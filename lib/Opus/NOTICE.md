# Vendored libopus (SamOS)

- Upstream: Xiph.Org Opus reference implementation, release **v1.5.2**
  (tag commit `ddbe48383984d56acd9e1ab6a090c54ca6b735a6`, 2024-04-10),
  https://gitlab.xiph.org/xiph/opus
- License: **BSD-3-Clause** (plus royalty-free patent grants). The full
  upstream license text is in `COPYING` next to this file and must be
  retained in source and binary distributions. A copy also lives at
  `licenses/samos/LICENSE-opus.txt` with `licenses/samos/NOTICE-opus.md`.
- Why vendored: no PlatformIO-registry Opus package could be fetched in the
  build environment, and the ESP-IDF component form (78/esp-opus) does not
  plug into this Arduino/PlatformIO build. Vendoring keeps the build
  self-contained and reproducible offline.

## What was kept / changed

Kept verbatim (no source edits): the public headers (`opus.h`,
`opus_custom.h`, `opus_defines.h`, `opus_types.h`), `src/` core
(`opus.c`, `opus_encoder.c`, `opus_decoder.c`, `repacketizer.c`,
`extensions.c` and their headers), all of `celt/*.c|*.h`, `silk/*.c|*.h`
and `silk/fixed/*.c|*.h`.

Layout change only: `celt/`, `silk/` and `src/` files are flattened into
`src/` (PlatformIO library layout), `silk/fixed/` becomes `src/fixed/`,
`silk/fixed/main_FIX.h` moved to `src/main_FIX.h`, and
`silk/fixed/structs_FIX.h` is present both as `src/structs_FIX.h` and
`src/fixed/structs_FIX.h` (identical copies; upstream includes it both
ways). No file contents were modified.

Dropped: `dnn/` (deep-learning redundancy/OSCE, ~11 MB), `silk/float/`,
`celt/arm/`, `silk/arm/`, `celt/dump_modes/`, tests, demos
(`opus_demo.c`, `opus_custom_demo.c`, `opus_compare.c`,
`repacketizer_demo.c`), multistream/projection sources, and the
autotools/CMake/meson build files.

## Build configuration (library.json)

Fixed-point only: `OPUS_BUILD`, `FIXED_POINT=1`, `DISABLE_FLOAT_API`,
`USE_ALLOCA`, `VAR_ARRAYS`, `HAVE_LRINT`, `HAVE_LRINTF`, `HAVE_STDINT_H`.
No `config.h` (`HAVE_CONFIG_H` unset). Measured on the ESP32-S3 toolchain
(`-Os`, function/data sections): ~165 KB text+rodata+literal before
linker garbage collection of unused parts (repacketizer etc.), against
~3.86 MB of free app space in SamOS v1.3.

Used by `src/activities/apps/xiaozhi/` only (16 kHz mono uplink encode,
server-rate downlink decode). Other firmware profiles never include
`opus.h`, so the library is not linked there.
