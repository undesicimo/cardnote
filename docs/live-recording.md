# Live recording over Wi-Fi

Server mode streams 16 kHz, 16-bit mono audio to CardNote while recording. The device uses bounded buffers and keeps the microphone and display independent from the network requests. Each acknowledged chunk has been synchronized to disk. If Wi-Fi fails beyond the brief on-device buffer, capture stops and the server finalizes the audio it received after two minutes of inactivity. It marks the recording as interrupted in the accompanying JSON.

## Run the receiver natively

Install the dependencies in a Python 3.12 virtual environment. Generate a token per receiver and store it in a private, Git-ignored file. Substitute the Mac's or server's IPv4 address on your home LAN for the example address.

```sh
python3.12 -m venv .venv
source .venv/bin/activate
python -m pip install -r backend/requirements.txt pyserial==3.5
mkdir -p data
umask 077
# Create this file once and retain it for subsequent sessions.
test -f data/device-token || python -c 'import secrets; print(secrets.token_hex(32))' > data/device-token
export CARDNOTE_DEVICE_TOKEN="$(cat data/device-token)"
python -m uvicorn --app-dir backend cardnote.server:create_app --factory \
  --host 192.168.1.10 --port 8765
```

The receiver sends health status at `/health`. Completed WAV and JSON files are stored in `data/live/` by default. Set `CARDNOTE_DATA_DIR` to another private directory on the same type of local filesystem. The receiver uses filesystem locks and directory synchronization.

## Run on a Docker Compose home server

On the server, copy `.env.example` to `.env`. Set `CARDNOTE_BIND_IP` to the server's private address, or leave the loopback default when using a reverse proxy on the same host. Generate the device token with `python3 -c 'import secrets; print(secrets.token_hex(32))'`, set `CARDNOTE_DEVICE_TOKEN` in `.env`, and restrict the file to your account. Run `docker compose up -d --build` on that server. The recording volume persists across container replacement.

For HTTPS, point a reverse proxy to the receiver and use its HTTPS origin when provisioning. The device verifies the server certificate with a supplied PEM CA certificate and synchronizes its clock before certificate validation. Plain HTTP is available on private IPv4 addresses for a trusted LAN test and sends audio and the device token without transport encryption. Keep the receiver's port off the public internet.

## Configure the Cardputer

Leave the Cardputer on the home screen and close any other serial monitor. From the Mac, run this after flashing the Wi-Fi firmware. If the receiver runs on another computer, omit the `export` and enter the receiver's token when prompted.

```sh
source .venv/bin/activate
export CARDNOTE_DEVICE_TOKEN="$(cat data/device-token)"
python scripts/provision.py --port /dev/cu.usbmodem101 --server http://192.168.1.10:8765
```

The script prompts locally for the Wi-Fi network and password. It sends them over USB and the device stores its settings in ESP32 nonvolatile storage. Use a network that offers 2.4 GHz Wi-Fi and can reach the receiver. For HTTPS, pass `--server https://cardnote.example.org --ca /path/to/ca.pem`. When changing a server address or credentials, run the same command again.

To move a configured device to a new receiver that uses the same device token, add `--keep-wifi`. This updates the receiver address while keeping the saved network and token.

Press **Space** and wait for **REC**. Press **Space** again to save. Use **Enter** to mark a point while recording. With a FAT32 microSD card inserted, recordings save locally and upload in the background when the configured receiver is reachable. With an empty slot, the device opens a server connection before showing **REC**.

## Verify a recording

```sh
ffprobe -v error -show_entries stream=codec_name,sample_rate,channels \
  -show_entries format=duration data/live/RECORDING_ID.wav
```

The [hardware checklist](hardware-acceptance.md) includes the no-card and Wi-Fi interruption tests. Run the receiver's HTTP integration tests from the repository root with `PYTHONPATH=backend python -m unittest discover -s backend/tests -v`.

## Receiver API

The API uses a bearer token and a stable 32-character hex recording ID. The following paths are relative to `/api/v1/live/{id}`.

| Method and path | Purpose |
|---|---|
| `POST /start?category=general&utc_seconds=0` | Open a recording or retry the same start. Zero means the device clock is unavailable. |
| `PUT /pcm?offset=0` | Write PCM at a byte offset. Identical retries reuse already persisted bytes. |
| `POST /bookmark?sample=8000` | Store a bookmark at a sample offset. |
| `POST /finish?pcm_bytes=32000` | Verify the exact number of received bytes, finalize the WAV, and confirm it is saved. |
| `GET /api/v1/live/{id}` | Read the recording JSON. |
| `GET /audio` | Download the finalized WAV. |
