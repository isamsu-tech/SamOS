#!/usr/bin/env python3
"""Generate the SamOS alternate system-UI font headers (8/10/12pt) plus
the 14pt reader/text-settings menu faces (v3.51, `menu` argument).

Faces (all SIL OFL 1.1; licence texts in licenses/samos/):
  * huninn_{8,10,12}_samosui -- jf open 粉圓 2.1 (粉圓體, v3.38
    replaces the former Noto Serif TC UI subset in the same
    settings slot), jf-openhuninn-2.1.ttf from
    https://github.com/justfont/open-huninn-font/releases (ttf
    SHA-256
    9d5bf4932d31fe94c18cd8cfddc98bc1b14ce10f4e354c682179db290a99c825).
  * iansui_{8,10,12}_samosui -- Iansui Regular (芫荽) v1.020 (font
    version string 1.012), Iansui-Regular.ttf from
    https://github.com/ButTaiwan/iansui/releases/download/v1.020/iansui.zip
    (ttf SHA-256
    7f1aa62e9dcbf40d0ce41a5d3f1e5ea602e66c295778ac6fefb6b84d8ed08bd5),
    derived from Klee One SemiBold (FONTWORKS), adjusted toward the
    Taiwan MOE standard glyphs by But Ko.

The default UI face stays the full SamOS Noto Sans TC subset
(build-samos-cjk-fonts.py). These alternates are UI-only subsets to bound
flash: every CJK char in the zh-TW UI strings and in src/, the common
Traditional set (big5_samos_chars n chars_3500_common, so book titles /
file names usually stay in the chosen face), Bopomofo
(U+3105-312F, U+31A0-31BF), Latin, tone marks, CJK punctuation and
fullwidth forms. A run containing a glyph outside the subset falls back
whole-run to the default face (GfxRenderer best-coverage resolution), and
glyphs the alternate face itself lacks are baked in from the default
stack below, so coverage claims are never blank glyphs.

Menu faces (v3.51): huninn_14_samosui / iansui_14_samosui /
notosans_cjk_14_samosui -- the reader menu and text-settings list draw
half a size step above bodyText (12pt -> 14pt at the middle 系統字號
levels; see sam/SamUiFont.h). A full UI-charset 14pt set for all three
families is ~1.9 MB of bitmaps, over the app partition headroom, so the
alternate menu faces carry a menu charset instead: every CJK char in
the zh-TW UI strings and in src/ (all fixed menu labels/values),
common font-family name chars (the text-settings font list shows SD
family names), Latin, Bopomofo, CJK punctuation and fullwidth forms.
Regenerate with `build-samos-ui-fonts.py menu` after adding UI strings.

Default 14pt face (v3.52): chapter-list rows and the reader menu's
book title also draw at the menu size, and their text is arbitrary
book content, so notosans_cjk_14_samosui alone carries an expanded
charset -- menu + UI charset + samos_trad_common_chars (Traditional
equivalents of the cn_common simplified set via OpenCC STCharacters,
so common Traditional title chars like 劍/誰 are covered). It is the
per-codepoint fallback behind either alternate 14pt face; a glyph
outside it falls back to the full 12pt default subset, smaller for
that one glyph, never blank and never shrinking the whole title.
Regenerate just this face with `build-samos-ui-fonts.py menu-noto`.

Source faces are not in the repo (same policy as the default subset):
  SAMOS_FONT_HUNINN     jf-openhuninn-2.1.ttf
                        (default /tmp/samfonts/...)
  SAMOS_FONT_IANSUI     Iansui-Regular.ttf (default /tmp/samfonts/...)
  SAMOS_FONT_TC / SAMOS_FONT_SC  NotoSansTC/SC-Medium.ttf (fallback stack)
"""
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
SCRIPTS = ROOT / "lib/EpdFont/scripts"
OUT = ROOT / "lib/EpdFont/builtinFonts"
TMP = Path("/tmp/samos-ui-fonts")
TMP.mkdir(exist_ok=True)

HUNINN = Path(os.environ.get(
    "SAMOS_FONT_HUNINN", "/tmp/samfonts/jf-openhuninn-2.1.ttf"))
IANSUI = Path(os.environ.get("SAMOS_FONT_IANSUI", "/tmp/samfonts/Iansui-Regular.ttf"))
TC = Path(os.environ.get("SAMOS_FONT_TC", "NotoSansTC-Medium.ttf"))
SC = Path(os.environ.get("SAMOS_FONT_SC", "NotoSansSC-Medium.ttf"))
IPA = ROOT / "lib/EpdFont/builtinFonts/source/NotoSans/NotoSans-Regular.ttf"

RANGES = [(0x0020, 0x007E), (0x00A0, 0x017F), (0x02B0, 0x02FF),
          (0x2010, 0x2026), (0x3000, 0x303F), (0x3105, 0x312F),
          (0x31A0, 0x31BF), (0xFF00, 0xFFEF)]


def read_chars(name):
    return set(c for c in (SCRIPTS / name).read_text(encoding="utf-8") if not c.isspace())


def charset():
    tw = (ROOT / "lib/I18n/translations/chinese-tw.yaml").read_text(encoding="utf-8")
    union = set(c for c in tw if ord(c) > 0x2FFF)
    for path in (ROOT / "src").rglob("*"):
        if path.suffix in (".cpp", ".h"):
            union |= set(c for c in path.read_text(encoding="utf-8", errors="ignore")
                         if ord(c) > 0x2FFF)
    union |= read_chars("big5_samos_chars.txt") & read_chars("chars_3500_common.txt")
    # v3.3: 喵 rendered as the missing-glyph box in the system UI.
    union |= set("喵")
    # v3.37: 芫荽 is the Iansui face's own name in the 系統字型 picker;
    # neither char is in the Big5-common subset above, so add both
    # explicitly (the picker label in chinese-tw.yaml also scans in,
    # but the subset must not depend on that string staying).
    union |= set("芫荽粉圓")
    # v3.13: common Taiwan given-name characters (瑋 in 郭家瑋 rendered as
    # □ in the music title; Big5 level-2, absent from the subset above and
    # from the default face). Same list as build-samos-cjk-fonts.py, plus
    # 穎/們 from the same title, so alternate-face titles stay in-face
    # instead of whole-run falling back to the default face.
    union |= set("瑋瑄瑗瑀瑢璇璐珈珉珩珣琇琨琬琰甯彧"
                 "昳昴昶晟晡晢晥晪晬晱晲晸晹晻晼"
                 "婕婧婞婠婤婥婩婭婰婸婺婻婼婽媃媄媊媋媌媎媏媐媓媔媕媗"
                 "穎們")
    for lo, hi in RANGES:
        union |= {chr(c) for c in range(lo, hi + 1)}
    return union


def menu_charset():
    tw = (ROOT / "lib/I18n/translations/chinese-tw.yaml").read_text(encoding="utf-8")
    union = set(c for c in tw if ord(c) > 0x2FFF)
    for path in (ROOT / "src").rglob("*"):
        if path.suffix in (".cpp", ".h"):
            union |= set(c for c in path.read_text(encoding="utf-8", errors="ignore")
                         if ord(c) > 0x2FFF)
    # Font-family names the text-settings list can show (built-in picker
    # labels scan in above; SD family names are arbitrary, so cover the
    # common Traditional font-name vocabulary).
    union |= set("思源黑體宋體粉圓芫荽楷明圓隸仿霞鶩文蘋方微軟正華康儷金標新細全真蘭亭雅繁簡靜讀天下喵")
    for lo, hi in RANGES:
        union |= {chr(c) for c in range(lo, hi + 1)}
    return union


def noto14_charset():
    # v3.52 expanded default-face charset (see module header).
    return menu_charset() | charset() | read_chars("samos_trad_common_chars.txt")


def generate_menu14(only_noto=False):
    chars = menu_charset()
    charset_file = SCRIPTS / "samos_menu_chars.txt"
    charset_file.write_text("".join(sorted(chars)), encoding="utf-8")
    print("menu charset:", len(chars), "->", charset_file)
    noto_chars = noto14_charset()
    noto_charset_file = SCRIPTS / "samos_menu14_noto_chars.txt"
    noto_charset_file.write_text("".join(sorted(noto_chars)), encoding="utf-8")
    print("noto14 charset:", len(noto_chars), "->", noto_charset_file)
    faces = [("huninn_14_samosui", [HUNINN, TC, SC, IPA], chars),
             ("iansui_14_samosui", [IANSUI, TC, SC, IPA], chars),
             ("notosans_cjk_14_samosui", [TC, SC, IPA], noto_chars)]
    if only_noto:
        faces = faces[2:]
    for _name, stack, _chars in faces:
        for src in stack:
            if not src.exists():
                raise SystemExit(f"missing source face: {src} (see header for env vars)")
    for name, stack, face_chars in faces:
        header = OUT / f"{name}.h"
        with open(header, "w", encoding="utf-8") as fh:
            subprocess.run(
                [sys.executable, str(SCRIPTS / "fontconvert.py"), name, "14"]
                + [str(s) for s in stack]
                + ["--2bit", "--characters", "".join(sorted(face_chars))],
                check=True, stdout=fh)
        print("wrote", header, header.stat().st_size)


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "menu":
        generate_menu14()
        return
    if len(sys.argv) > 1 and sys.argv[1] == "menu-noto":
        generate_menu14(only_noto=True)
        return
    chars = charset()
    charset_file = SCRIPTS / "samos_ui_chars.txt"
    charset_file.write_text("".join(sorted(chars)), encoding="utf-8")
    print("UI charset:", len(chars), "->", charset_file)

    faces = [("huninn", HUNINN), ("iansui", IANSUI)]
    if len(sys.argv) > 1:  # regenerate one face only, e.g. huninn
        faces = [f for f in faces if f[0] == sys.argv[1]]
        if not faces:
            raise SystemExit(f"unknown face filter: {sys.argv[1]}")
    for src in [f for _, f in faces] + [TC, SC, IPA]:
        if not src.exists():
            raise SystemExit(f"missing source face: {src} (see header for env vars)")

    headers = []
    for prefix, face in faces:
        for size in (8, 10, 12):
            name = f"{prefix}_{size}_samosui"
            header = OUT / f"{name}.h"
            with open(header, "w", encoding="utf-8") as fh:
                subprocess.run(
                    [sys.executable, str(SCRIPTS / "fontconvert.py"), name, str(size),
                     str(face), str(TC), str(SC), str(IPA),
                     "--2bit", "--characters", "".join(sorted(chars))],
                    check=True, stdout=fh)
            headers.append((name, header))
            print("wrote", header, header.stat().st_size)

    # The three sizes of one face share a charset and coverage, so share
    # one interval table per face (serif/iansui coverage differs slightly).
    for prefix, _face in faces:
        group = [(n, h) for n, h in headers if n.startswith(prefix)]
        tables = []
        texts = {}
        shared_name = f"samosui_{prefix}_intervals"
        for name, path in group:
            text = path.read_text(encoding="utf-8")
            match = re.search(rf"static const EpdUnicodeInterval {name}Intervals\[\] = \{{(.*?)\n\}};\n",
                              text, re.S)
            if not match:
                raise SystemExit(f"{path}: missing interval table")
            tables.append(match.group(1))
            text = text[:match.start()] + text[match.end():]
            text = text.replace(f"{name}Intervals,", f"{shared_name},")
            text = text.replace('#include "EpdFontData.h"',
                                f'#include "EpdFontData.h"\n#include "{shared_name}.h"', 1)
            texts[path] = text
        if len(set(tables)) != 1:
            raise SystemExit(f"{prefix} interval tables differ; refusing to share")
        shared = ("// Generated from the SamOS alternate UI font headers; the 8/10/12pt\n"
                  "// faces share one charset, so they share one interval table.\n"
                  "// Regenerate with lib/EpdFont/scripts/build-samos-ui-fonts.py.\n"
                  '#pragma once\n#include "EpdFontData.h"\n\n'
                  f"inline constexpr EpdUnicodeInterval {shared_name}[] = {{"
                  + tables[0] + "\n};\n")
        (OUT / f"{shared_name}.h").write_text(shared, encoding="utf-8")
        for path, text in texts.items():
            path.write_text(text, encoding="utf-8")
    print("shared interval table written")


if __name__ == "__main__":
    main()
