# SamOS system UI fonts

Built-in system UI faces selectable in Settings → Display → 系統字型.
All are SIL Open Font License 1.1; the generated bitmap subsets in
`lib/EpdFont/builtinFonts/` are Modified Versions under the OFL and are
distributed only as part of SamOS, never sold by themselves.

| Face | Source | Licence |
| --- | --- | --- |
| 思源黑體 Noto Sans TC Medium (default, full subset) + Noto Sans SC Medium fallback glyphs | googlefonts/noto-cjk | OFL 1.1 (`LICENSE-NotoSerifCJK.txt` is the same Noto CJK licence text) |
| 粉圓體 jf open 粉圓 2.1 | https://github.com/justfont/open-huninn-font/releases `jf-openhuninn-2.1.ttf` (SHA-256 `9d5bf4932d31fe94c18cd8cfddc98bc1b14ce10f4e354c682179db290a99c825`), derived from Kosugi Maru (MOTOYA) + Varela Round, localized by justfont | OFL 1.1, `LICENSE-huninn.txt` (Reserved Font Names 'open huninn'/'huninn') |
| 芫荽 Iansui Regular v1.020 (font version string 1.012) | https://github.com/ButTaiwan/iansui/releases/download/v1.020/iansui.zip, `Iansui-Regular.ttf` (SHA-256 `7f1aa62e9dcbf40d0ce41a5d3f1e5ea602e66c295778ac6fefb6b84d8ed08bd5`), derived from Klee One SemiBold by FONTWORKS, adjusted toward Taiwan MOE standard glyphs | OFL 1.1, `LICENSE-Iansui.txt` (Copyright 2025 The Iansui Project Authors) |

Regeneration: `lib/EpdFont/scripts/build-samos-cjk-fonts.py` (default)
and `lib/EpdFont/scripts/build-samos-ui-fonts.py` (alternates).
