# libopus notice (SamOS)

SamOS bundles the Xiph.Org Opus reference codec, release **v1.5.2**,
vendored trimmed and fixed-point-only under `lib/Opus/` for the Xiaozhi
AI app (16 kHz mono uplink encode, server-rate downlink decode).

- Upstream: https://gitlab.xiph.org/xiph/opus (tag `v1.5.2`, commit
  `ddbe48383984d56acd9e1ab6a090c54ca6b735a6`)
- License: **BSD-3-Clause**, with royalty-free patent licenses from
  Xiph.Org Foundation, Broadcom and others as specified in the license
  text. Full text: `licenses/samos/LICENSE-opus.txt` (identical to
  `lib/Opus/COPYING`). The copyright/license notice must be retained
  in source and binary distributions.
- What was kept/dropped and the exact build defines are documented in
  `lib/Opus/NOTICE.md`. No upstream source file contents were modified;
  only the directory layout was flattened for the PlatformIO library
  format.
