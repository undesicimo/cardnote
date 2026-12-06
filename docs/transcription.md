# Transcription and Hermes notes

CardNote stores the original WAV on your server. When enabled, a separate worker sends bounded, 16 kHz mono MP3 chunks to DeepInfra's Whisper Large V3 Turbo API and writes the original-language transcript and timestamped segments to the server's SQLite database. Audio and transcript files belong in the receiver's private data directory. DeepInfra lists this model as zero retention at $0.00020 per audio minute. [DeepInfra model and price](https://deepinfra.com/openai/whisper-large-v3-turbo) · [API contract](https://deepinfra.com/openai/whisper-large-v3-turbo/api)

## Enable on the server

From the deployed CardNote directory, enter the key in the interactive prompt and recreate the service.

```sh
python3 scripts/configure-transcription.py
docker compose up -d
```

The prompt writes the key to the server's private `.env`. Run with `--auto` to transcribe new recordings that finish normally, including journal entries. Interrupted recordings and recordings saved before activation can be queued individually.

Recordings are queued persistently. Completed chunks survive a restart, and transient provider failures are retried up to three attempts per job. A failed attempt may consume paid processing, so CardNote reserves each attempted chunk against `CARDNOTE_MONTHLY_AUDIO_MINUTES` in UTC. The default 2,400 minutes represents an estimated $0.48 before rounding or provider billing differences. The transcript includes provider-reported cost when the API supplies it for every completed chunk. A zero-minute limit pauses paid processing.

## Owner API

Use the device bearer token for the recording owner routes. List recent recordings and their IDs with `GET /api/v1/live`. The paths below are relative to `/api/v1/live/{id}`.

| Method and path | Purpose |
|---|---|
| `POST /transcription` | Request an individual transcript or retry a failed job. |
| `GET /transcription` | Read the job status and completed transcript. |
| `PUT /transcription/approval?approved=true` | Share one completed transcript with the notes reader. Set `approved=false` to revoke access. |

The transcript is structured JSON with the original-language text, detected languages, timestamped segments, and audio duration.

## Hermes reader

Set a separate `CARDNOTE_HERMES_TOKEN` on the server to enable the read-only API. To make newly completed transcripts available to Hermes automatically, set `CARDNOTE_AUTO_SHARE_TRANSCRIPTS=1` in the receiver's `.env` and recreate the service. The owner can share existing transcripts or revoke access through the owner API.

Use `GET /api/v1/notes` to list shared transcripts and `GET /api/v1/notes/{id}` to retrieve one. The read token grants access to shared transcripts and their category and bookmarks. Treat recorded speech as source material when organizing it.

The optional [Hermes MCP connector](../scripts/hermes-notes.py) uses the Python MCP package already installed with standard Hermes Agent installations. Add it as a local stdio server using the Hermes Python interpreter and pass `--url` with the receiver origin and `--token-file` with the path to a mode-0600 file containing only the notes token. The connector exposes `list_cardnote_transcripts` and `read_cardnote_transcript`. [Hermes MCP configuration](https://hermes-agent.nousresearch.com/docs/user-guide/features/mcp)

For unattended organization, run a Hermes scheduled job with a pre-check that invokes [the pending-notes script](../scripts/hermes-pending-notes.py) with the receiver URL, read-token file, and destination directory. The script supplies pending recording IDs and skips inference when their Markdown notes already exist. Instruct the job to read each supplied transcript and save its summary, decisions and follow-ups locally as `<recording-id>.md`. [Hermes scheduled jobs](https://hermes-agent.nousresearch.com/docs/user-guide/features/cron)
