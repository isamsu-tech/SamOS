#!/usr/bin/env python3
"""Generate the SamOS alternate system-UI font headers (8/10/12pt).

Faces (all SIL OFL 1.1; licence texts in licenses/samos/):
  * notoserif_cjk_{8,10,12}_samosui -- Noto Serif CJK TC Regular
    (思源宋體 TC), face 3 of the system NotoSerifCJK-Regular.ttc
    (fonts-noto-cjk; upstream https://github.com/notofonts/noto-cjk).
  * lxgwwenkai_tc_{8,10,12}_samosui -- LXGW WenKai TC Medium (霞鶩文楷 TC)
    v1.530, https://github.com/lxgw/LxgwWenkaiTC/releases/download/v1.530/
    LXGWWenKaiTC-Medium.ttf (SHA-256
    649efd8516f42d36eacc05480d5dbd2713fb28fbd2bbee8ea76fc40875045c49).

The default UI face stays the full SamOS Noto Sans TC subset
(build-samos-cjk-fonts.py). These alternates are UI-only subsets to bound
flash: every CJK char in the zh-TW UI strings and in src/, the common
Traditional set (big5_rickyos_chars n chars_3500_common, so book titles /
file names usually stay in the chosen face), Bopomofo
(U+3105-312F, U+31A0-31BF), Latin, tone marks, CJK punctuation and
fullwidth forms. A run containing a glyph outside the subset falls back
whole-run to the default face (GfxRenderer best-coverage resolution), and
glyphs the alternate face itself lacks are baked in from the default
stack below, so coverage claims are never blank glyphs.

Source faces are not in the repo (same policy as the default subset):
  SAMOS_FONT_SERIF_TTC  NotoSerifCJK-Regular.ttc
                        (default /usr/share/fonts/opentype/noto/...)
  SAMOS_FONT_WENKAI     LXGWWenKaiTC-Medium.ttf (default /tmp/samfonts/...)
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

SERIF_TTC = Path(os.environ.get(
    "SAMOS_FONT_SERIF_TTC", "/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc"))
WENKAI = Path(os.environ.get("SAMOS_FONT_WENKAI", "/tmp/samfonts/LXGWWenKaiTC-Medium.ttf"))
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
    union |= read_chars("big5_rickyos_chars.txt") & read_chars("chars_3500_common.txt")
    # v3.3: 喵 rendered as the missing-glyph box in the system UI.
    union |= set("喵")
    for lo, hi in RANGES:
        union |= {chr(c) for c in range(lo, hi + 1)}
    return union


def extract_serif_tc():
    from fontTools.ttLib import TTCollection
    ttc = TTCollection(str(SERIF_TTC))
    for face in ttc.fonts:
        if face["name"].getDebugName(4) == "Noto Serif CJK TC":
            out = TMP / "NotoSerifCJKtc-Regular.otf"
            face.save(str(out))
            return out
    raise SystemExit(f"{SERIF_TTC}: no Noto Serif CJK TC face")


def main():
    chars = charset()
    charset_file = SCRIPTS / "samos_ui_chars.txt"
    charset_file.write_text("".join(sorted(chars)), encoding="utf-8")
    print("UI charset:", len(chars), "->", charset_file)

    faces = [("notoserif_cjk", extract_serif_tc()), ("lxgwwenkai_tc", WENKAI)]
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
    # one interval table per face (serif/wenkai coverage differs slightly).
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
