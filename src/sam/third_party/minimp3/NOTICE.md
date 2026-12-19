# minimp3 (vendored)

- Source: https://github.com/lieff/minimp3
- Pinned commit: `a86cb039a949337a271c7a342a73b3392628a882`
- File: `minimp3.h` (81,429 B), SHA-256
  `4cad6217a2aacbe0a0b3daef92832dc8b3c9157fead653b22d8e725708fb49a1`
- Licence: CC0 1.0 Universal (public domain dedication); full text in
  `LICENSE` beside this file. The header itself carries the CC0 notice.
- Local changes: one SamOS patch to `minimp3.h` (2026-12-15):
  `mp3dec_decode_frame` obtains its ~16.6 KB `mp3dec_scratch_t`
  through `MINIMP3_SCRATCH_ALLOC`/`MINIMP3_SCRATCH_FREE` instead of
  keeping it on the stack, which overflowed the 12 KB audio playback
  task stack and crashed on the first MP3 frame (dictionary
  pronunciation). `src/sam/SamAudio.cpp` backs it with a preallocated
  PSRAM buffer; without the macros it falls back to malloc/free.
  Compile-time configuration in `src/sam/SamAudio.cpp`:
  `MINIMP3_ONLY_MP3` (Layer III only) and `MINIMP3_NO_SIMD`.
