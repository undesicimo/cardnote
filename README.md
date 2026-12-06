# CardNote

CardNote streams voice recordings from the M5Stack Cardputer ADV to a home server over Wi-Fi. A microSD card is optional for offline recording. The receiver can [transcribe recordings with DeepInfra and share approved transcripts with Hermes](docs/transcription.md). The [architecture and build plan](docs/architecture.md) describes the dashboard and structured note generation.

## Record directly to a server

1. [Start the recording receiver](docs/live-recording.md) on your Mac for a test or on your home server.
2. [Build and flash](#build-the-firmware) the Cardputer ADV firmware and [configure its Wi-Fi and server over USB](docs/live-recording.md#configure-the-cardputer).
3. When the home screen says **Ready on Wi-Fi**, press **Space** and wait for **REC** before speaking. Press **Enter** to add a bookmark and **Space** again to stop. **Saved** with the recording duration confirms the WAV is ready.

## Build the firmware

Install PlatformIO Core in a Python virtual environment, then run this from the repository root.

```sh
python3 -m venv .venv
source .venv/bin/activate
python -m pip install platformio==6.1.19
pio run -d firmware -e cardputer-adv
```

## Flash and use microSD mode

Flashing replaces the installed firmware. Back up any existing firmware or device data you need. Use a data-capable USB cable.

```sh
pio device list
pio run -d firmware -e cardputer-adv -t upload --upload-port /dev/cu.usbmodem101
```

Use the port reported by `pio device list` when it differs. If upload cannot connect, enter download mode using the **G0** button and the power sequence in the [official Cardputer ADV guide](https://docs.m5stack.com/en/core/Cardputer-Adv). Reset the board after the upload if it stays in download mode.

- Insert a FAT32 microSD card to record anywhere. Press **Space** to start and stop. CardNote saves locally and uploads in the background when the configured Wi-Fi and receiver are reachable. Keep the Cardputer powered on while it syncs.
- Update the receiver before using automatic sync. A dropped connection resumes from the server's saved audio offset. Completed uploads retain their WAV files on the card. With an empty card slot, recording streams directly to the receiver.
- Press **Space** to start or stop. The red recording indicator stays visible while the microphone is capturing.
- Press **Enter** while recording to save a bookmark.
- Choose a category with **B** for business, **M** for meeting, **R** for reminder, **J** for journal, or **G** for general.

After the device reports the file saved, turn it off and read the card on a computer. Each recording is a 16 kHz, 16-bit mono WAV under `cardnote/`, with a JSONL sidecar for its category and bookmark sample offsets. The sidecar records UTC seconds when the device clock has a plausible date and `null` otherwise. Interrupted recordings are recovered from `.part` files on mount if their WAV format and PCM payload can be verified.

```sh
ffprobe -v error -show_entries stream=codec_name,sample_rate,channels \
  -show_entries format=duration "/path/to/recording.wav"
```

## Verify

Run the host WAV recovery tests on macOS or Linux.

```sh
c++ -std=c++11 -Wall -Wextra -Werror -I firmware/include \
  firmware/src/wav.cpp firmware/test/test_wav.cpp -o /tmp/cardnote-wav-test
/tmp/cardnote-wav-test
```

Use the [hardware acceptance checklist](docs/hardware-acceptance.md) to verify microphone capture, SD behavior, and long recordings on the ADV.

## Restore the previous firmware

The same device can be restored from a full 8 MiB backup using Espressif's esptool. Verify the saved checksum before writing the image at offset zero.

```sh
python -m pip install esptool==4.14.0
python -m esptool --chip esp32s3 --port /dev/cu.usbmodem101 --baud 921600 \
  write_flash --flash_mode keep --flash_freq keep --flash_size keep 0x0 "/path/to/backup.bin"
```

## License

[MIT](LICENSE)
