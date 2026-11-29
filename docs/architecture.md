# CardNote architecture and build plan

## Default recording mode

Direct-to-server recording is the default for home use. The Cardputer sends bounded PCM chunks and uses byte offsets to retry without duplicating audio. The receiver stores acknowledged chunks durably and converts an abandoned recording to an interrupted WAV when it becomes stale. MicroSD remains an optional mode for recording away from a reachable server. [Receiver setup and API](live-recording.md)

## Recording on the Cardputer ADV

The ADV uses an ES8311 audio codec and a TCA8418 keyboard controller. The firmware uses M5Unified for the microphone and the ADV-aware M5Cardputer keyboard driver. The SD interface uses SPI with CS 12, MOSI 14, SCK 40, and MISO 39. PlatformIO follows M5Stack's ESP32-S3 Arduino configuration and pins the platform and libraries. M5Unified 0.3.1 includes an ADV microphone pin fix and provides a capture completion callback. These M5Stack libraries are MIT-licensed. [ADV hardware and wiring](https://docs.m5stack.com/en/core/Cardputer-Adv) · [Microphone setup](https://docs.m5stack.com/en/arduino/m5cardputer/mic) · [SD setup](https://docs.m5stack.com/en/arduino/m5cardputer/sdcard) · [M5Unified release](https://github.com/m5stack/M5Unified/releases/tag/0.3.1) · [M5Cardputer source](https://github.com/m5stack/M5Cardputer/tree/1.2.0) · [M5GFX source](https://github.com/m5stack/M5GFX/tree/0.3.1)

PCM capture hands completed buffers to a separate writer through fixed-size FreeRTOS queues. Eight 4 KiB buffers bound audio memory to 32 KiB. PCM consumes 32,000 bytes per second, or about 110 MiB per hour. The first build caps each recording at four hours and reserves 128 KiB of free card space before recording. A sustained write stall stops capture and preserves the verified audio prefix.

Audio is written to a `.part` file, with a checkpoint every two seconds during normal capture. Finalization repairs the WAV lengths, synchronizes the file, closes it, and renames it to `.wav`. At mount, recovery uses retained bytes to rebuild the lengths and discards only a final incomplete 16-bit sample. A failed repair or rename leaves the partial file in place. Actual power-loss behavior depends on the card and FAT filesystem and needs hardware testing. Timestamped bookmarks use sample offsets independently of whether wall-clock time is available.

## Server ownership and notes

The home server will own the original audio, transcript, validated generated note, and user edits. The FastAPI receiver stores audio and recording metadata in a persistent directory. For AI processing, add a SQLite queue with WAL and independently retryable stages. SQLite FTS5 will index the text. In microSD mode, the card will retain the local copy when deferred synchronization is added.

Use the existing DeepInfra account for opt-in hosted processing. DeepInfra lists Whisper Large V3 Turbo at **$0.00020 per audio minute** or **$0.012 per hour**. Ten hours is $0.12 for transcription before note generation. The native multipart API documents an `audio` field, a transcription task, and a response with text, language, timestamped segments, and usage fields. Its example uses MP3. The provider marks the model zero retention. Confirm effective file-size, duration, and format limits with the selected endpoint before enabling production jobs. Process long audio in bounded server-side chunks and keep the original audio and source-language transcript. [DeepInfra model and pricing](https://deepinfra.com/openai/whisper-large-v3-turbo) · [DeepInfra API contract](https://deepinfra.com/openai/whisper-large-v3-turbo/api)

Generate notes with a configurable OpenAI-compatible LLM through a model-only request. The worker will validate a schema for summaries, decisions, actions, and other note fields. Keep user edits separate so regeneration preserves them. Record estimated and provider-reported costs separately, and pause paid jobs when the configured budget is exhausted.

Hermes is an optional consumer for approved notes. Give it a scoped, read-only CardNote API or Markdown export for questions, cross-note synthesis, and review drafts. Keep journal notes private by default. Treat note text as untrusted input and require an explicit user action before publishing, emailing, or creating tasks. Hermes supports programmatic API integration. [Hermes Agent API documentation](https://hermes-agent.nousresearch.com/docs/user-guide/features/api-server)

## Build sequence

| Phase | Completion check |
|---|---|
| 1. Offline capture | Build for ADV, record a playable microSD WAV, verify recovery and a 60-minute recording. |
| 2. Direct streaming and synchronization | Verify a no-card recording, recovery after Wi-Fi loss, durable server storage, and duplicate-free retries. Deferred microSD synchronization follows. |
| 3. Processing | Verify job recovery, source-language transcription, validated notes, and budget limits. |
| 4. Dashboard | Search, play, edit, retry, and export recordings through the authenticated dashboard. |
| 5. Deployment | Validate security controls and restore procedures, push to private GitHub, and deploy on the home server. |

Recordings, databases, keys, and firmware backups are local data. The GitHub repository contains source and setup instructions.
