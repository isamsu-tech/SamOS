# Helix AAC decoder (network radio, v3.38)

`src/sam/third_party/helix-aac/` is the Helix AAC decoder from
RealNetworks, vendored unmodified from ESP8266Audio 2.0.0
(`src/libhelix-aac/`), compiled with
`HELIX_FEATURE_AUDIO_CODEC_AAC_SBR` for HE-AAC.

Licence: RealNetworks Public Source License (RPSL) — the full
licence block travels in every vendored source file header.
This is NOT MIT: RPSL is a copyleft-style source licence with
patent terms. It is included so the device can decode AAC radio
streams; disclose this notice whenever the source or firmware is
redistributed, and do not relicense these files as MIT.
