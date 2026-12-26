#include "extra_pomodoro.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct extra_pomodoro {
    extra_pomo_config_t cfg;
    extra_pomo_callback_t cb;
    void *user;
    extra_pomo_state_t state;
    extra_pomo_state_t paused_from;
    extra_pomo_state_t idle_phase; /* IDLE 時選定的下一階段，預設 FOCUS */
    int64_t phase_end_ms;
    int64_t paused_remaining_ms;
    uint32_t completed_cycles;
};

static uint32_t clamp_u(uint32_t v,uint32_t lo,uint32_t hi){ return v<lo?lo:(v>hi?hi:v); }
static extra_pomo_config_t sanitize(extra_pomo_config_t c){
    /* 上限與 UI 可輸入最大值一致（見 extra_pomodoro.h 範圍常數）：
     * 長休息上限曾是 2*3600=120 分，UI 設 121..180 分會被默默夾成
     * 120 分運行、畫面卻顯示設定值。短休息下限 30 秒是秒級引擎
     * 範圍，UI 最小 1 分鐘在其內，不會被夾。 */
    c.focus_sec=clamp_u(c.focus_sec,60,EXTRA_POMO_FOCUS_MINUTES_MAX*60);
    c.short_break_sec=clamp_u(c.short_break_sec,30,EXTRA_POMO_SHORT_MINUTES_MAX*60);
    c.long_break_sec=clamp_u(c.long_break_sec,60,EXTRA_POMO_LONG_MINUTES_MAX*60);
    c.cycles_before_long=clamp_u(c.cycles_before_long,EXTRA_POMO_CYCLES_MIN,EXTRA_POMO_CYCLES_MAX);
    if(c.alert_mode<EXTRA_POMO_ALERT_VIBRATE||c.alert_mode>EXTRA_POMO_ALERT_BOTH)
        c.alert_mode=EXTRA_POMO_ALERT_VIBRATE;
    return c;
}
extra_pomo_config_t extra_pomo_default_config(void){
    extra_pomo_config_t c={25*60,5*60,15*60,4,0,EXTRA_POMO_ALERT_VIBRATE};
    return c;
}
extra_pomodoro_t *extra_pomo_create(const extra_pomo_config_t *config,
                                    extra_pomo_callback_t cb,void *user){
    extra_pomodoro_t *p=calloc(1,sizeof(*p));
    if(!p) return NULL;
    p->cfg=sanitize(config?*config:extra_pomo_default_config());
    p->cb=cb; p->user=user; p->state=EXTRA_POMO_IDLE; p->idle_phase=EXTRA_POMO_FOCUS;
    return p;
}
void extra_pomo_destroy(extra_pomodoro_t *p){ free(p); }
void extra_pomo_set_config(extra_pomodoro_t *p,const extra_pomo_config_t *config){
    if(p&&config) p->cfg=sanitize(*config); /* 進行中階段不回溯改時長，下一階段生效 */
}
extra_pomo_config_t extra_pomo_get_config(const extra_pomodoro_t *p){
    return p?p->cfg:extra_pomo_default_config();
}
static uint32_t phase_sec(const extra_pomodoro_t *p,extra_pomo_state_t s){
    switch(s){
        case EXTRA_POMO_FOCUS: return p->cfg.focus_sec;
        case EXTRA_POMO_SHORT_BREAK: return p->cfg.short_break_sec;
        case EXTRA_POMO_LONG_BREAK: return p->cfg.long_break_sec;
        default: return 0;
    }
}
static void emit(extra_pomodoro_t *p,extra_pomo_event_t ev,extra_pomo_state_t phase,
                 extra_pomo_vibrate_t vib,extra_pomo_sound_t snd){
    if(!p->cb) return;
    /* 依提醒方式過濾通道：震動/聲音/兩者 */
    if(p->cfg.alert_mode==EXTRA_POMO_ALERT_SOUND) vib=EXTRA_POMO_VIBRATE_NONE;
    if(p->cfg.alert_mode==EXTRA_POMO_ALERT_VIBRATE) snd=EXTRA_POMO_SOUND_NONE;
    p->cb(p->user,ev,phase,vib,snd,p->completed_cycles);
}
static void begin_phase(extra_pomodoro_t *p,extra_pomo_state_t s,int64_t now_ms){
    p->state=s;
    p->phase_end_ms=now_ms+(int64_t)phase_sec(p,s)*1000;
    emit(p,EXTRA_POMO_EVENT_PHASE_STARTED,s,EXTRA_POMO_VIBRATE_NONE,EXTRA_POMO_SOUND_NONE);
}
void extra_pomo_start(extra_pomodoro_t *p,int64_t now_ms){
    if(!p||(p->state!=EXTRA_POMO_IDLE&&p->state!=EXTRA_POMO_DONE)) return;
    p->completed_cycles=0;
    begin_phase(p,p->idle_phase,now_ms);
}
void extra_pomo_pause(extra_pomodoro_t *p,int64_t now_ms){
    if(!p||(p->state!=EXTRA_POMO_FOCUS&&p->state!=EXTRA_POMO_SHORT_BREAK&&
             p->state!=EXTRA_POMO_LONG_BREAK)) return;
    p->paused_from=p->state;
    p->paused_remaining_ms=p->phase_end_ms>now_ms?p->phase_end_ms-now_ms:0;
    p->state=EXTRA_POMO_PAUSED;
    emit(p,EXTRA_POMO_EVENT_PAUSED,p->paused_from,EXTRA_POMO_VIBRATE_NONE,EXTRA_POMO_SOUND_NONE);
}
void extra_pomo_resume(extra_pomodoro_t *p,int64_t now_ms){
    if(!p||p->state!=EXTRA_POMO_PAUSED) return;
    p->state=p->paused_from;
    p->phase_end_ms=now_ms+p->paused_remaining_ms;
    emit(p,EXTRA_POMO_EVENT_RESUMED,p->state,EXTRA_POMO_VIBRATE_NONE,EXTRA_POMO_SOUND_NONE);
}
void extra_pomo_reset(extra_pomodoro_t *p){
    if(!p) return;
    /* 重設回到目前階段的待開始狀態（DONE 回 FOCUS），UI 切換不被打亂。 */
    extra_pomo_state_t cur=extra_pomo_current_phase(p);
    p->idle_phase=(cur==EXTRA_POMO_SHORT_BREAK||cur==EXTRA_POMO_LONG_BREAK)?cur:EXTRA_POMO_FOCUS;
    p->state=EXTRA_POMO_IDLE; p->completed_cycles=0; p->paused_remaining_ms=0;
}
void extra_pomo_set_idle_phase(extra_pomodoro_t *p,extra_pomo_state_t phase){
    if(!p||(p->state!=EXTRA_POMO_IDLE&&p->state!=EXTRA_POMO_DONE)) return;
    if(phase!=EXTRA_POMO_FOCUS&&phase!=EXTRA_POMO_SHORT_BREAK&&phase!=EXTRA_POMO_LONG_BREAK) return;
    p->idle_phase=phase; p->state=EXTRA_POMO_IDLE; p->completed_cycles=0;
}
/* 階段結束（自然到期或 skip）-> 下一階段。finished 決定是否發提醒。 */
static void advance(extra_pomodoro_t *p,int64_t now_ms,bool finished){
    extra_pomo_state_t cur=(p->state==EXTRA_POMO_PAUSED)?p->paused_from:p->state;
    if(cur==EXTRA_POMO_FOCUS){
        p->completed_cycles++;
        emit(p,EXTRA_POMO_EVENT_CYCLE_COMPLETED,cur,EXTRA_POMO_VIBRATE_NONE,EXTRA_POMO_SOUND_NONE);
        if(p->cfg.total_cycles&&p->completed_cycles>=p->cfg.total_cycles){
            p->state=EXTRA_POMO_DONE;
            if(finished) emit(p,EXTRA_POMO_EVENT_ALL_DONE,cur,
                              EXTRA_POMO_VIBRATE_ALL_DONE,EXTRA_POMO_SOUND_ALL_DONE);
            return;
        }
        if(finished) emit(p,EXTRA_POMO_EVENT_PHASE_FINISHED,cur,
                          EXTRA_POMO_VIBRATE_FOCUS_DONE,EXTRA_POMO_SOUND_FOCUS_DONE);
        bool long_break=(p->completed_cycles%p->cfg.cycles_before_long)==0;
        begin_phase(p,long_break?EXTRA_POMO_LONG_BREAK:EXTRA_POMO_SHORT_BREAK,now_ms);
    }else if(cur==EXTRA_POMO_SHORT_BREAK||cur==EXTRA_POMO_LONG_BREAK){
        if(finished) emit(p,EXTRA_POMO_EVENT_PHASE_FINISHED,cur,
                          EXTRA_POMO_VIBRATE_BREAK_DONE,EXTRA_POMO_SOUND_BREAK_DONE);
        begin_phase(p,EXTRA_POMO_FOCUS,now_ms);
    }
}
void extra_pomo_skip(extra_pomodoro_t *p,int64_t now_ms){
    if(!p||p->state==EXTRA_POMO_IDLE||p->state==EXTRA_POMO_DONE) return;
    advance(p,now_ms,false); /* 手動跳過不震動/不響鈴 */
}
void extra_pomo_tick(extra_pomodoro_t *p,int64_t now_ms){
    if(!p) return;
    if(p->state!=EXTRA_POMO_FOCUS&&p->state!=EXTRA_POMO_SHORT_BREAK&&
       p->state!=EXTRA_POMO_LONG_BREAK) return;
    if(now_ms>=p->phase_end_ms) advance(p,now_ms,true); /* 休眠追趕只跳一階段 */
}
extra_pomo_state_t extra_pomo_state(const extra_pomodoro_t *p){
    return p?p->state:EXTRA_POMO_IDLE;
}
extra_pomo_state_t extra_pomo_current_phase(const extra_pomodoro_t *p){
    if(!p) return EXTRA_POMO_IDLE;
    if(p->state==EXTRA_POMO_PAUSED) return p->paused_from;
    if(p->state==EXTRA_POMO_IDLE) return p->idle_phase;
    if(p->state==EXTRA_POMO_DONE) return EXTRA_POMO_FOCUS;
    return p->state;
}
uint32_t extra_pomo_remaining_sec(const extra_pomodoro_t *p,int64_t now_ms){
    if(!p) return 0;
    int64_t ms=0;
    if(p->state==EXTRA_POMO_PAUSED) ms=p->paused_remaining_ms;
    else if(p->state==EXTRA_POMO_FOCUS||p->state==EXTRA_POMO_SHORT_BREAK||
            p->state==EXTRA_POMO_LONG_BREAK) ms=p->phase_end_ms-now_ms;
    else if(p->state==EXTRA_POMO_IDLE) return phase_sec(p,p->idle_phase);
    else return 0;
    if(ms<=0) return 0;
    return (uint32_t)((ms+999)/1000); /* 向上取整，顯示 25:00 起跳 */
}
uint32_t extra_pomo_completed_cycles(const extra_pomodoro_t *p){
    return p?p->completed_cycles:0;
}
bool extra_pomo_config_serialize(const extra_pomo_config_t *c,char *buf,size_t len){
    if(!c||!buf||len<48) return false;
    extra_pomo_config_t s=sanitize(*c);
    return snprintf(buf,len,"POMO1 %u %u %u %u %u %d",(unsigned)s.focus_sec,
                    (unsigned)s.short_break_sec,(unsigned)s.long_break_sec,
                    (unsigned)s.cycles_before_long,(unsigned)s.total_cycles,
                    (int)s.alert_mode)>0;
}
bool extra_pomo_config_deserialize(const char *buf,extra_pomo_config_t *out){
    if(!buf||!out) return false;
    unsigned f=0,sb=0,lb=0,before=0,total=0; int alert=0;
    int n=sscanf(buf,"POMO1 %u %u %u %u %u %d",&f,&sb,&lb,&before,&total,&alert);
    if(n<5) return false;
    extra_pomo_config_t c={f,sb,lb,before,total,
        n>=6?(extra_pomo_alert_mode_t)alert:EXTRA_POMO_ALERT_VIBRATE};
    *out=sanitize(c); return true;
}
