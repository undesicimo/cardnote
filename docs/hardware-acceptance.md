# Cardputer ADV hardware acceptance

Record the firmware revision, microSD model and capacity, powering method, and result for each check. Run the card-removal and full-card checks with a spare card.

## Direct server recording

- [ ] Leave the microSD slot empty, configure the 2.4 GHz network and receiver over USB, and confirm the home screen shows **Ready on Wi-Fi**.
- [ ] Press Space and wait for **REC**. Record speech for ten seconds, press Enter to add a bookmark, and stop. Confirm **Saved** with the recording duration and verify the WAV is audible and has one corresponding bookmark.
- [ ] Interrupt the network during a recording. Confirm the device reports an interruption and the receiver eventually preserves the audio already received as a playable WAV with `interrupted: true`.
- [ ] Take a 60-minute recording on a representative Wi-Fi connection. Compare its WAV duration with elapsed time and check the sound for gaps and clipping.

## Offline recorder

- [ ] Boot with a FAT32 microSD card. Confirm the battery, storage, and recording controls are visible.
- [ ] Start with Space, speak a phrase, add a bookmark with Enter, and stop with Space. Verify mic meter response, visible recording status, correct category, and exactly one bookmark.
- [ ] Verify the WAV with `ffprobe` and listen for audible speech, silence, clipping, dropouts, and startup artifacts.
- [ ] Check Space and Enter edge handling by holding each key, and verify a second press during the first 500 ms cannot accidentally stop capture.
- [ ] Record for at least 60 minutes offline. Compare WAV duration with elapsed time, listen at the start and end and around intermediate checkpoints, and inspect battery consumption.
- [ ] Force a reboot during recording after at least five seconds. Check that the device recovers a playable WAV and retains the sidecar. Repeat with sudden power loss.
- [ ] Boot with no card, insert one, and remount with Tab. Try an almost-full card and a removal during recording. Check that prior files survive and that errors are visible.
- [ ] Record multiple files and reboot. Confirm each file retains a distinct identifier and can be played.

## Synchronization and AI

- [ ] Interrupt Wi-Fi during an upload, reboot, and verify the upload resumes.
- [ ] Turn off the backend during synchronization. Verify the local file survives and synchronizes once the server returns.
- [ ] Retry a completed upload and confirm the server returns the same recording without adding a duplicate.
- [ ] Transcribe Japanese, English, and a recording containing both. Compare to the source audio and verify the original speech remains in the transcript.
