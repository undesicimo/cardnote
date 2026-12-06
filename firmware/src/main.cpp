#include <Arduino.h>
#include <M5Cardputer.h>
#include <algorithm>
#include <atomic>
#include <ctime>
#include <freertos/queue.h>

#include "note_screen.h"
#include "server_stream.h"
#include "storage.h"
#include "wav.h"

namespace {
namespace server = cardnote::server;
constexpr size_t samplesPerBuffer = 2048;
constexpr size_t bufferCount = 8;
constexpr size_t bufferBytes = samplesPerBuffer * cardnote::bytesPerSample;
constexpr uint32_t checkpointIntervalMs = 2000;
constexpr uint32_t captureTimeoutMs = 1500;
constexpr uint64_t storageReserve = 128 * 1024;
constexpr uint16_t background = 0x1082;

using Buffer = int16_t*;
int16_t buffers[bufferCount][samplesPerBuffer];
StaticQueue_t freeControl, readyControl;
alignas(Buffer) uint8_t freeSlots[bufferCount * sizeof(Buffer)];
alignas(Buffer) uint8_t readySlots[bufferCount * sizeof(Buffer)];
QueueHandle_t freeBuffers, readyBuffers;

std::atomic<bool> accepting{false};
std::atomic<bool> captureError{false};
std::atomic<unsigned> outstanding{0};
std::atomic<uint32_t> capturedSamples{0};

cardnote::RecordingFile file;
cardnote::NoteScreen noteScreen;
enum class State { idle, connecting, recording, stopping, saving };
State state = State::idle;
bool streamToServer = true;
bool storageReady = false;
bool micReady = false;
bool writeFailed = false;
bool recordingInterrupted = false;
bool clipped = false;
bool previousSpace = false;
bool previousEnter = false;
bool previousTab = false;
const char* category = "general";
const char* status = "Ready";
const char* stopReason = nullptr;
uint64_t available = 0;
uint32_t payloadLimit = 0;
uint32_t recordedBytes = 0;
uint32_t recordingStart = 0;
uint32_t lastProgress = 0;
uint32_t lastCapturedSamples = 0;
uint32_t lastCheckpoint = 0;
uint32_t lastDraw = 0;
uint32_t lastBattery = 0;
unsigned bookmarks = 0;
unsigned peak = 0;
int battery = -1;
bool redraw = true;

bool requestBuffer() {
    Buffer next;
    if (xQueueReceive(freeBuffers, &next, 0) != pdPASS) {
        return false;
    }
    outstanding.fetch_add(1);
    if (M5Cardputer.Mic.record(next, samplesPerBuffer)) {
        return true;
    }
    outstanding.fetch_sub(1);
    xQueueSend(freeBuffers, &next, 0);
    return false;
}

void releaseBuffer(void*, void* data, size_t count) {
    Buffer ready = static_cast<Buffer>(data);
    if (count == samplesPerBuffer && xQueueSend(readyBuffers, &ready, 0) == pdPASS) {
        capturedSamples.fetch_add(samplesPerBuffer);
        if (accepting.load() && !requestBuffer()) {
            captureError.store(true);
            accepting.store(false);
        }
    } else {
        captureError.store(true);
        accepting.store(false);
    }
    outstanding.fetch_sub(1);
}

void mountCard() {
    available = 0;
    storageReady = cardnote::mountStorage();
    if (!storageReady) {
        status = "Insert microSD to record";
        Serial.println("CardNote: microSD unavailable");
        return;
    }
    const auto recovery = cardnote::recoverRecordings();
    available = cardnote::freeStorage();
    status = recovery.pending ? "Some partial files need review" :
             recovery.recovered ? "Recovered interrupted audio" : "Ready";
    server::enableStorageSync();
    Serial.printf("WAV recovery: %u recovered, %u retained\n", recovery.recovered, recovery.pending);
}

bool startMicrophone() {
    const bool started = M5Cardputer.Mic.begin();
    if (started) {
        // The ES8311 may initially return zero samples while its ADC warms up.
        delay(1100);
    }
    return started;
}

void startCapture() {
    xQueueReset(readyBuffers);
    xQueueReset(freeBuffers);
    for (auto& buffer : buffers) {
        Buffer item = buffer;
        xQueueSend(freeBuffers, &item, 0);
    }
    capturedSamples.store(0);
    lastCapturedSamples = 0;
    captureError.store(false);
    writeFailed = false;
    recordingInterrupted = false;
    clipped = false;
    stopReason = nullptr;
    peak = bookmarks = 0;
    recordedBytes = 0;
    state = State::recording;
    recordingStart = lastProgress = lastCheckpoint = millis();
    accepting.store(true);
    if (!requestBuffer() || !requestBuffer()) {
        captureError.store(true);
        accepting.store(false);
    }
    redraw = true;
}

void startRecording() {
    if (!micReady) {
        status = "Microphone unavailable";
        return;
    }
    if (!storageReady) {
        mountCard();
    }
    streamToServer = !storageReady;
    if (streamToServer) {
        if (!server::configured()) {
            status = "Set up Wi-Fi and server via USB";
            return;
        }
        if (!server::wifiConnected()) {
            status = "Connect to Wi-Fi before recording";
            return;
        }
        if (server::waitingForClock()) {
            status = "Waiting for clock to sync";
            return;
        }
        if (!server::start(category, std::time(nullptr))) {
            status = "Could not start server stream";
            return;
        }
        payloadLimit = cardnote::maxAudioBytes;
        status = "Connecting to server...";
        state = State::connecting;
        return;
    }
    available = cardnote::freeStorage();
    if (available < storageReserve + bufferBytes) {
        status = "microSD full or unavailable";
        return;
    }
    const auto usable = std::min<uint64_t>(available - storageReserve, cardnote::maxAudioBytes);
    payloadLimit = usable - usable % bufferBytes;
    if (file.open(category, std::time(nullptr))) {
        startCapture();
    } else {
        status = "SD write failed";
        Serial.println("CardNote: could not open recording files");
    }
}

void stopRecording(const char* reason, bool incomplete = false) {
    accepting.store(false);
    state = State::stopping;
    recordingInterrupted |= incomplete;
    if (reason != nullptr) {
        stopReason = reason;
    }
}

void drainAudio() {
    Buffer buffer;
    for (;;) {
        // Leave captured audio in the microphone queue while the network
        // queue is full. Only its consumer can change the available space.
        if (streamToServer && !writeFailed && recordedBytes < payloadLimit &&
            server::state() == server::State::active && !server::canAppend(bufferBytes)) {
            return;
        }
        if (xQueueReceive(readyBuffers, &buffer, 0) != pdPASS) {
            return;
        }
        if (!writeFailed && recordedBytes < payloadLimit) {
            const bool written = streamToServer ? server::append(buffer, samplesPerBuffer) :
                                                  file.append(buffer, samplesPerBuffer);
            if (written) {
                recordedBytes += bufferBytes;
                unsigned blockPeak = 0;
                for (size_t index = 0; index < samplesPerBuffer; ++index) {
                    const int sample = buffer[index];
                    const unsigned magnitude = sample < 0 ? -sample : sample;
                    blockPeak = std::max(blockPeak, magnitude);
                }
                peak = std::max(blockPeak, peak * 3 / 4);
                clipped |= blockPeak >= 32750;
            } else {
                writeFailed = true;
                stopRecording(streamToServer ? "Server recording interrupted" : "SD write error", true);
            }
        }
        xQueueSend(freeBuffers, &buffer, 0);
    }
}

void serviceRecording() {
    drainAudio();
    if (recordedBytes >= payloadLimit && state == State::recording) {
        stopRecording("Recording limit reached");
    }
    if (captureError.exchange(false) && !writeFailed) {
        stopRecording("Audio buffer overrun", true);
    }
    if (streamToServer && state == State::recording && server::state() != server::State::active) {
        stopRecording("Server recording interrupted", true);
    }
    const auto now = millis();
    if (!streamToServer && state == State::recording && now - lastCheckpoint >= checkpointIntervalMs) {
        if (!file.checkpoint()) {
            writeFailed = true;
            stopRecording("SD flush failed", true);
        }
        lastCheckpoint = millis();
    }
    const auto samples = capturedSamples.load();
    if (samples != lastCapturedSamples) {
        lastCapturedSamples = samples;
        lastProgress = millis();
    }
    if (outstanding.load() != 0 && millis() - lastProgress >= captureTimeoutMs) {
        stopRecording("Microphone timed out", true);
        M5Cardputer.Mic.end();
        outstanding.store(0);
        micReady = false;
    }
    if (state != State::stopping || outstanding.load() != 0) {
        return;
    }
    // A final callback can publish just after the first drain. Zero outstanding
    // guarantees every submitted buffer has now been published or cancelled.
    drainAudio();
    if (uxQueueMessagesWaiting(readyBuffers) != 0) {
        return;
    }
    if (streamToServer) {
        server::finish(recordingInterrupted);
        state = State::saving;
        redraw = true;
        return;
    }
    const bool saved = file.finish(recordingInterrupted);
    if (saved) server::enableStorageSync();
    Serial.printf("Recording %s: %s, %lu PCM bytes (%s)\n", file.id(),
                  saved ? "saved" : "partial retained", static_cast<unsigned long>(file.audioBytes()),
                  stopReason != nullptr ? stopReason : "manual stop");
    status = !saved ? "Partial retained on microSD" :
             stopReason != nullptr ? stopReason : "Saved to microSD";
    available = cardnote::freeStorage();
    state = State::idle;
    redraw = true;
}

void serviceServer() {
    const auto remote = server::state();
    if (state == State::connecting) {
        if (remote == server::State::active) {
            startCapture();
        } else if (remote == server::State::rejected) {
            status = "Server rejected or unreachable";
            state = State::idle;
            redraw = true;
        }
        return;
    }
    if (remote == server::State::active) return;
    const bool saved = remote == server::State::saved;
    status = saved ? (stopReason ? stopReason : "Saved to server") :
             remote == server::State::partial ? "Partial audio saved to server" :
             "Interrupted - check server";
    Serial.printf("Recording %s: %s, %lu PCM bytes (%s)\n", server::id(), status,
                  static_cast<unsigned long>(recordedBytes), stopReason ? stopReason : "manual stop");
    state = State::idle;
    redraw = true;
}

void handleKeys() {
    const auto& keys = M5Cardputer.Keyboard.keysState();
    const bool tab = M5Cardputer.Keyboard.isKeyPressed(KEY_TAB);
    const bool spacePressed = keys.space && !previousSpace;
    const bool enterPressed = keys.enter && !previousEnter;
    const bool tabPressed = tab && !previousTab;
    previousSpace = keys.space;
    previousEnter = keys.enter;
    previousTab = tab;

    if (state == State::idle) {
        if (tabPressed) {
            if (!storageReady) {
                mountCard();
                streamToServer = !storageReady;
            }
            if (!micReady) {
                micReady = startMicrophone();
            }
            redraw = true;
        }
        if (M5Cardputer.Keyboard.isChange()) {
            const char* previousCategory = category;
            if (M5Cardputer.Keyboard.isKeyPressed('b')) category = "business";
            if (M5Cardputer.Keyboard.isKeyPressed('m')) category = "meeting";
            if (M5Cardputer.Keyboard.isKeyPressed('r')) category = "reminder";
            if (M5Cardputer.Keyboard.isKeyPressed('j')) category = "journal";
            if (M5Cardputer.Keyboard.isKeyPressed('g')) category = "general";
            redraw |= previousCategory != category;
        }
        if (spacePressed) {
            startRecording();
            redraw = true;
        }
    } else if (state == State::recording) {
        if (spacePressed && millis() - recordingStart >= 500) {
            stopRecording(nullptr);
            redraw = true;
        } else if (enterPressed && bookmarks < 1024) {
            const auto sample = capturedSamples.load();
            if (streamToServer ? server::bookmark(sample) : file.bookmark(sample)) {
                ++bookmarks;
            } else {
                stopRecording("Bookmark write failed", true);
                redraw = true;
            }
        }
    }
}

void drawScreen(uint32_t now) {
    if (now - lastBattery >= 2000 || lastBattery == 0) {
        battery = M5Cardputer.Power.getBatteryLevel();
        lastBattery = now;
    }
    using cardnote::NoteSource;
    using cardnote::ScreenPhase;
    auto phase = ScreenPhase::home;
    switch (state) {
        case State::idle: break;
        case State::connecting: phase = ScreenPhase::connecting; break;
        case State::recording: phase = ScreenPhase::recording; break;
        case State::stopping:
        case State::saving: phase = ScreenPhase::saving; break;
    }
    NoteSource source;
    if (!streamToServer) {
        source = storageReady ? NoteSource::sdReady : NoteSource::sdMissing;
    } else if (!server::configured()) {
        source = NoteSource::wifiSetup;
    } else if (!server::wifiConnected()) {
        source = NoteSource::wifiOffline;
    } else {
        source = server::waitingForClock() ? NoteSource::wifiClock : NoteSource::wifiReady;
    }
    const cardnote::NoteView view{
        phase, source, category, status, recordedBytes / cardnote::bytesPerSecond,
        peak, bookmarks, battery, clipped,
    };
    noteScreen.draw(M5Cardputer.Display, view, now, redraw);
    redraw = false;
}

}

void setup() {
    Serial.begin(115200);
    auto config = M5.config();
    config.internal_spk = false;
    M5Cardputer.begin(config, true);
    M5Cardputer.Display.setBrightness(96);
    if (M5.getBoard() != m5::board_t::board_M5CardputerADV) {
        M5Cardputer.Display.fillScreen(background);
        M5Cardputer.Display.setTextColor(TFT_WHITE, background);
        M5Cardputer.Display.drawString("Cardputer ADV required", 12, 20);
        Serial.println("CardNote requires the Cardputer ADV");
        while (true) {
            delay(1000);
        }
    }
    freeBuffers = xQueueCreateStatic(bufferCount, sizeof(Buffer), freeSlots, &freeControl);
    readyBuffers = xQueueCreateStatic(bufferCount, sizeof(Buffer), readySlots, &readyControl);
    M5Cardputer.Speaker.end();
    M5Cardputer.Mic.end();
    M5Cardputer.Mic.setSampleRate(cardnote::sampleRate);
    M5Cardputer.Mic.setBufferReleaseCallback(nullptr, releaseBuffer);
    micReady = startMicrophone();
    server::begin();
    mountCard();
    streamToServer = !storageReady;
    Serial.printf("CardNote: ADV microphone %s\n", micReady ? "ready" : "unavailable");
    if (!micReady) {
        status = "Microphone unavailable";
    } else if (!storageReady && !server::configured()) {
        status = "Set up Wi-Fi and server via USB";
    } else if (!storageReady) {
        status = "Ready";
    }
}

void loop() {
    if (state == State::idle && server::pollSerial()) {
        streamToServer = !storageReady;
        status = micReady ? "Ready" : "Microphone unavailable";
        redraw = true;
    }
    if (state == State::recording || state == State::stopping) {
        serviceRecording();
    } else if (state == State::connecting || state == State::saving) {
        serviceServer();
    }
    M5Cardputer.update();
    handleKeys();
    const auto now = millis();
    if (redraw || now - lastDraw >= (state == State::idle || state == State::connecting ? 500 : 100)) {
        drawScreen(now);
        lastDraw = now;
    }
    delay(2);
}
