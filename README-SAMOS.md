# SamOS

SamOS is a Traditional-Chinese (zh-TW) e-reader firmware for the
**Metalio-E-INK4** (ESP32-S3, 3.97" 480×800 e-paper), based on
[RickyOS](https://github.com/chinoryunqin/RickyOS) (itself a CrossMux /
CrossPoint derivative). Upstream license and attribution are retained;
see `LICENSE` and `licenses/`.

Current published source: **v3.52** (`0.3.52-dev` in `platformio.ini`).

Highlights: native 480×800 rendering, Zhuyin input, reader
Simplified/Traditional display switch, bidirectional dictionary +
vocabulary book, Sudoku, Pomodoro, recorder/music, BLE page turner,
Xiaozhi AI voice dialogue, WebDAV reading-progress sync, Taiwan
e-invoice carrier barcode (Code 39) on standby/shutdown screens.
No OTA: updates are wired full-image flashes from `0x0`.

## Build

```bash
git submodule update --init   # freeink-sdk @ 96de1be
git -C freeink-sdk apply ../patches/freeink-sdk-samos.patch
pio run -e metalio_eink4
```

`patches/freeink-sdk-samos.patch` carries the SamOS modifications to
the freeink-sdk submodule (SSD1677 LUT driver, audio, battery gauge,
board config). Without it the firmware will not behave like v3.52.

Runtime data (dictionaries, Zhuyin lexicon, pronunciation pack,
vocabulary) lives on the SD card under `samos/` and is not in this
repository.

## Publishing notes

This snapshot excludes binary assets (documentation images, font
source TTF/OTF, test EPUBs, backup archives), build output (`.pio/`),
and `.github/workflows/` (the publishing GitHub App cannot upload
workflow files). Generated font/icon headers needed to build are
included.

Internet radio AAC decoding uses the vendored Helix AAC decoder
under `src/sam/third_party/helix-aac/`, licensed under the
RealNetworks Public Source License (RPSL), not MIT; see
`licenses/samos/NOTICE-helix-aac.md`.
