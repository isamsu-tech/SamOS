# 英文發音包聲明 / English pronunciation pack notice

## 內容 / Contents

`samos/dict/pronunciation.bin`（KPRON001 格式）內含 21,695 個英文單字
的短 MP3 發音片段（16 kHz 單聲道、24 kbps），供字典查詞結果頁與
生詞本離線播放。詞目選自 ECDICT 英漢辭典（MIT，見
`LICENSE-ECDICT.txt`、`NOTICE-ecdict.md`）：以 min(正值 frq, 正值 bnc)
排名取前 20,000 詞，另納入全部 tag 含 zk/gk/cet4/cet6/ielts/toefl
的考試詞，去重後共 21,695 詞（與 `dict/ecdict.bin` 的 50,512 詞目
交集即全數）。未收錄的英文詞僅顯示音標，無發音按鈕。

## 語音來源與授權 / Voice source and licence

- 發音片段以 Piper TTS 的 `en_US-ljspeech-medium` 語音模型在本機
  合成（美式英語女聲），未使用任何真人錄音檔或雲端 TTS 服務。
- 該模型以 LJ Speech 資料集從零訓練（trained from scratch，非
  lessac 等受限資料集的微調衍生）。LJ Speech 為公共領域
  （public domain）：文本與 LibriVox 錄音均無使用限制。
  - 資料集：https://keithito.com/LJ-Speech-Dataset/
    （"This dataset is in the public domain in the US... There are
    no restrictions on its use."）
  - 模型卡：`MODEL_CARD-ljspeech-medium.txt`（隨本包附上，載明
    Dataset License: public domain、Trained from scratch）
  - 模型來源：https://huggingface.co/rhasspy/piper-voices
    （`en/en_US/ljspeech/medium/`）
- Piper 引擎（GPL-3.0）與其音素化元件 eSpeak NG（GPL-3.0-or-later）
  僅在製作端執行，未隨本包或韌體散布；本包僅含合成產生的音訊
  片段與詞目索引。
- 合成方式：每詞以句號結尾單獨合成，去頭尾靜音（保留 30 ms）、
  峰值正規化、重採樣至 16 kHz 後以 LAME 編碼為 MP3。

## 散布 / Redistribution

散布發音包時請一併附上本聲明與 `MODEL_CARD-ljspeech-medium.txt`。
本聲明記錄來源與授權鏈，不是法律意見。

---

`pronunciation.bin` (KPRON001) holds short MP3 clips (16 kHz mono,
24 kbps) for 21,695 English headwords, synthesized locally with the
Piper `en_US-ljspeech-medium` voice. That model was trained from
scratch on the LJ Speech dataset, which is in the public domain with
no restrictions on use (see the bundled model card). No human
recordings and no cloud TTS service were used. The Piper engine and
eSpeak NG phonemizer (both GPL) ran only on the build machine and
are not distributed with this pack or the firmware; the pack contains
only the synthesized clips and a headword index. Headword selection
follows ECDICT (MIT): top 20,000 by min(frq, bnc) rank plus all
zk/gk/cet4/cet6/ielts/toefl-tagged words. This notice records
provenance and is not legal advice.
