# Xiaozhi protocol attribution (SamOS)

The SamOS「小智AI」app (`src/activities/apps/xiaozhi/`) is an original
client implementation of the open Xiaozhi device protocol, written from
the official documentation of the xiaozhi-esp32 project:

- `docs/websocket.md` — WebSocket hello/listen/abort, STT/LLM/TTS/MCP
  JSON messages, binary Opus framing (protocol v1).
- `docs/ota.md` — OTA check-in (`POST /xiaozhi/ota/`), activation code
  flow (`POST /xiaozhi/ota/activate`, 202 pending / 200 bound),
  `websocket{url,token}` configuration response.

Source: https://github.com/78/xiaozhi-esp32 (docs at `main`, read
2026-12-15). That project is released under the **MIT License**
("allowing anyone to use it for free, including for commercial
purposes"; the license requires preserving the copyright and license
notices). No upstream source code is copied into SamOS; only protocol
facts (endpoint paths, header names, JSON field names and message
shapes) are used, which is what the documentation exists for. This
notice is the attribution.

Service note: the app connects to the public Xiaozhi service operated
for xiaozhi.me (`api.tenclass.net`). First use requires the user to
register/sign in at xiaozhi.me, choose the open-source edition, and
bind the device with the 6-digit activation code shown on screen. The
service is currently free; its operator may impose limits or charges
in the future. Voice audio and conversation text are sent to that
service for speech recognition, LLM reply and TTS synthesis.
