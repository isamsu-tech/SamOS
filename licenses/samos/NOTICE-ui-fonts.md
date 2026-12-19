# SamOS system UI fonts

Built-in system UI faces selectable in Settings → Display → 系統字型.
All are SIL Open Font License 1.1; the generated bitmap subsets in
`lib/EpdFont/builtinFonts/` are Modified Versions under the OFL and are
distributed only as part of SamOS, never sold by themselves.

| Face | Source | Licence |
| --- | --- | --- |
| 思源黑體 Noto Sans TC Medium (default, full subset) + Noto Sans SC Medium fallback glyphs | googlefonts/noto-cjk | OFL 1.1 (`LICENSE-NotoSerifCJK.txt` is the same Noto CJK licence text) |
| 思源宋體 Noto Serif CJK TC Regular v2.002 | notofonts/noto-cjk (system fonts-noto-cjk `NotoSerifCJK-Regular.ttc`, TC face) | OFL 1.1, `LICENSE-NotoSerifCJK.txt` |
| 霞鶩文楷 LXGW WenKai TC Medium v1.530 | https://github.com/lxgw/LxgwWenkaiTC/releases/download/v1.530/LXGWWenKaiTC-Medium.ttf (SHA-256 `649efd8516f42d36eacc05480d5dbd2713fb28fbd2bbee8ea76fc40875045c49`), based on Klee One by FONTWORKS | OFL 1.1, `LICENSE-LXGWWenKaiTC.txt` (Copyright 2022-2026 The LXGW WenKai Project Authors) |

Regeneration: `lib/EpdFont/scripts/build-samos-cjk-fonts.py` (default)
and `lib/EpdFont/scripts/build-samos-ui-fonts.py` (alternates).
