#!/usr/bin/env python3
"""Generate SamOS CJK builtin font headers (8/10/12/16pt).

Charset union: Simplified common (cn_common_chars) + GB2312 level-1 +
Big5 level-1 common (big5_samos_chars) + every CJK char in the ZH_TW UI
strings + Bopomofo (U+3105-312F, U+31A0-31BF) and tone marks.
Glyph source stack: Noto Sans TC Medium first (Taiwan shapes), Noto Sans SC
Medium as fallback for Simplified-only codepoints TC lacks, and the repo's
Noto Sans Regular for IPA phonetics (ECDICT dictionary readings) that the
CJK faces do not carry. All SIL OFL 1.1 (see About page licence row).
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
SCRIPTS = ROOT / "lib/EpdFont/scripts"
OUT = ROOT / "lib/EpdFont/builtinFonts"
# Source faces are not in the repo (same policy as NotoSansSC-Regular.otf):
# point SAMOS_FONT_TC / SAMOS_FONT_SC at NotoSansTC-Medium.ttf and
# NotoSansSC-Medium.ttf (SIL OFL 1.1, googlefonts/noto-cjk).
import os
TC = Path(os.environ.get("SAMOS_FONT_TC", "NotoSansTC-Medium.ttf"))
SC = Path(os.environ.get("SAMOS_FONT_SC", "NotoSansSC-Medium.ttf"))
IPA = ROOT / "lib/EpdFont/builtinFonts/source/NotoSans/NotoSans-Regular.ttf"
TMP = Path("/tmp/samos-fonts")
TMP.mkdir(exist_ok=True)


def read_chars(name):
    return set(c for c in (SCRIPTS / name).read_text(encoding="utf-8") if not c.isspace())


def main():
    union = read_chars("cn_common_chars.txt") | read_chars("gb2312_lv1.txt") | read_chars("big5_samos_chars.txt")
    tw = (ROOT / "lib/I18n/translations/chinese-tw.yaml").read_text(encoding="utf-8")
    union |= set(c for c in tw if ord(c) > 0x2FFF)
    union |= set(chr(c) for c in range(0x3105, 0x3130))
    union |= set(chr(c) for c in range(0x31A0, 0x31C0))
    # Conversational particles Xiaozhi replies use (v2.8: 欸/誒/唄 were missing).
    union |= set("欸誒唄耶啊喔哦啦嘛呢吧嗎呀哇哎唉嗯哼哈嘿喲囉嘍咯麼呃唔噢哩咧咦嗨")
    # v3.3: 喵 rendered as the missing-glyph box in the system UI.
    union |= set("喵")
    # v3.37: 芫荽 is the Iansui face's name in the 系統字型 picker; the
    # default face must carry both or the label boxes while 思源黑體 is
    # the active family (neither char is in the Big5 set above). Same
    # addition as build-samos-ui-fonts.py.
    union |= set("芫荽")
    # v3.13: 瑋 (U+744B, Big5 level-2) rendered as □ in a music track title
    # (郭家瑋). The charset above is Big5 level-1 minus its 300 least
    # frequent, so common Taiwan given-name characters from Big5 level-2
    # (玉/日/女 radicals, 甯/彧) were missing from every built-in face and
    # per-character fallback had nowhere to fall back to. Keep this list in
    # sync with build-samos-ui-fonts.py. Every char is in the TC face.
    union |= set("瑋瑄瑗瑀瑢璇璐珈珉珩珣琇琨琬琰甯彧"
                 "昳昴昶晟晡晢晥晪晬晱晲晸晹晻晼"
                 "婕婧婞婠婤婥婩婭婰婸婺婻婼婽媃媄媊媋媌媎媏媐媓媔媕媗")
    charset_file = SCRIPTS / "samos_chars.txt"
    charset_file.write_text("".join(sorted(union)), encoding="utf-8")
    print("union charset:", len(union), "->", charset_file)

    subsets = []
    for src, tag in [(TC, "tc"), (SC, "sc"), (IPA, "ipa")]:
        out = TMP / f"notosans-{tag}-samos.ttf"
        subprocess.run(
            [sys.executable, "-m", "fontTools.subset", str(src),
             f"--output-file={out}",
             f"--text-file={charset_file}",
             "--unicodes=U+0020-007E,U+00A0-024F,U+0250-02FF,U+0370-03FF,U+0400-04FF,U+2010-2026,U+3000-303F,U+3100-31BF,U+FF00-FF9F,U+FFA1-FFEF,U+FFFD",
             "--layout-features=*", "--notdef-outline", "--recommended-glyphs",
             "--no-hinting", "--drop-tables+=DSIG,GSUB,GPOS"],
            check=True)
        subsets.append(out)
        print("subset", out, out.stat().st_size)

    for size in (8, 10, 12, 16):
        name = f"notosans_cjk_{size}_samos"
        header = OUT / f"{name}.h"
        with open(header, "w", encoding="utf-8") as fh:
            subprocess.run(
                [sys.executable, str(SCRIPTS / "fontconvert.py"), name, str(size),
                 str(subsets[0]), str(subsets[1]), str(subsets[2]),
                 "--2bit",
                 "--additional-intervals", "0x0100,0x02FF",
                 "--additional-intervals", "0x0370,0x03FF",
                 "--additional-intervals", "0x0400,0x04FF",
                 "--additional-intervals", "0x3100,0x31BF",
                 "--additional-intervals", "0x4E00,0x9FFF",
                 "--additional-intervals", "0x3000,0x303F",
                 "--additional-intervals", "0xFF00,0xFFEF"],
                check=True, stdout=fh)
        print("wrote", header, header.stat().st_size)

    # The three faces share one charset, so share one interval table
    # (saves two copies, ~100 KB of flash).
    tables = []
    texts = {}
    for size in (8, 10, 12, 16):
        name = f"notosans_cjk_{size}_samos"
        path = OUT / f"{name}.h"
        text = path.read_text(encoding="utf-8")
        match = re.search(
            rf"static const EpdUnicodeInterval {name}Intervals\[\] = \{{(.*?)\n\}};\n",
            text, re.S)
        if not match:
            raise SystemExit(f"{path}: missing interval table")
        tables.append(match.group(1))
        text = text[:match.start()] + text[match.end():]
        text = text.replace(f"{name}Intervals,", "notosans_cjk_samosIntervals,")
        text = text.replace('#include "EpdFontData.h"',
                            '#include "EpdFontData.h"\n#include "notosans_cjk_samos_intervals.h"', 1)
        texts[path] = text
    if len(set(tables)) != 1:
        raise SystemExit("SamOS interval tables differ; refusing to share")
    shared = ("// Generated from the SamOS CJK headers; the 8/10/12/16pt faces share one\n"
              "// charset, so they share one interval table. Regenerate with\n"
              "// lib/EpdFont/scripts/build-samos-cjk-fonts.py.\n"
              '#pragma once\n#include "EpdFontData.h"\n\n'
              "inline constexpr EpdUnicodeInterval notosans_cjk_samosIntervals[] = {"
              + tables[0] + "\n};\n")
    (OUT / "notosans_cjk_samos_intervals.h").write_text(shared, encoding="utf-8")
    for path, text in texts.items():
        path.write_text(text, encoding="utf-8")
    print("shared interval table written")


if __name__ == "__main__":
    main()
