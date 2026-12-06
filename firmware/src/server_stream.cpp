#include "server_stream.h"
#include "storage.h"
#include "wav.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/stream_buffer.h>
#include <memory>

namespace cardnote {
namespace server {
namespace {
struct Configuration {
    char ssid[33];
    char password[65];
    char url[193];
    char token[97];
    char ca[2049];
};

Configuration config{};
constexpr size_t chunkBytes = 8192;
constexpr size_t deferredChunkBytes = 16384;
constexpr size_t queueBytes = 16 * 1024;
constexpr unsigned markCapacity = 16;
constexpr uint16_t requestTimeout = 850;
constexpr int64_t earliestClock = 1704067200;  // 2024-01-01 UTC.
StaticStreamBuffer_t audioControl;
uint8_t audioStorage[queueBytes + 1];
uint8_t chunk[deferredChunkBytes];
StreamBufferHandle_t audioQueue;
StaticQueue_t markControl;
alignas(uint32_t) uint8_t markStorage[markCapacity * sizeof(uint32_t)];
QueueHandle_t markQueue;
TaskHandle_t worker = nullptr;
std::atomic<State> current{State::idle};
std::atomic<bool> closing{false};
std::atomic<bool> interrupted{false};
std::atomic<bool> storageSyncEnabled{false};
std::atomic<bool> scanRequested{false};
char recordingId[33]{};
const char* recordingCategory;
int64_t recordingTime;

bool privateAddress(const String& host) {
    IPAddress address;
    if (!address.fromString(host.c_str())) {
        return false;
    }
    // Match the exact literal accepted by the transport, with no host aliases.
    return address.toString() == host && (address[0] == 10 ||
           (address[0] == 172 && address[1] >= 16 && address[1] <= 31) ||
           (address[0] == 192 && address[1] == 168));
}

bool validConfig(const Configuration& value) {
    const String url(value.url);
    const bool tls = url.startsWith("https://");
    if (!tls && !url.startsWith("http://")) {
        return false;
    }
    const auto authority = url.substring(tls ? 8 : 7);
    const int colon = authority.indexOf(':');
    const auto host = colon < 0 ? authority : authority.substring(0, colon);
    if (!host.length()) {
        return false;
    }
    for (char ch : host) {
        if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '-')) {
            return false;
        }
    }
    if (colon >= 0) {
        const auto port = authority.substring(colon + 1);
        for (char ch : port) {
            if (ch < '0' || ch > '9') {
                return false;
            }
        }
        if (port.length() > 5 || port.toInt() < 1 || port.toInt() > 65535) {
            return false;
        }
    }
    if (tls ? std::strstr(value.ca, "-----BEGIN CERTIFICATE-----") == nullptr : !privateAddress(host)) {
        return false;
    }
    for (const char* token = value.token; *token; ++token) {
        if (!std::isalnum(static_cast<unsigned char>(*token))) {
            return false;
        }
    }
    return value.ssid[0] && std::strlen(value.token) >= 32;
}

int unhex(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    return -1;
}

bool decode(const char* raw, char* output, size_t capacity) {
    if (raw == nullptr) return false;
    if (std::strcmp(raw, "-") == 0) return true;
    const size_t length = std::strlen(raw);
    if (length % 2 || length / 2 >= capacity) return false;
    for (size_t index = 0; index < length; index += 2) {
        const int high = unhex(raw[index]);
        const int low = unhex(raw[index + 1]);
        if (high < 0 || low < 0 || (high == 0 && low == 0)) return false;
        output[index / 2] = static_cast<char>(high * 16 + low);
    }
    return true;
}

void connectWifi() {
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(config.ssid, config.password);
    configTime(0, 0, "time.cloudflare.com", "time.google.com");
}

bool provision(char* line) {
    char* remainder = nullptr;
    const char* command = strtok_r(line, " ", &remainder);
    if (!command) return false;
    const bool keepWifi = std::strcmp(command, "CARDNOTE_SET_SERVER") == 0;
    if (!keepWifi && std::strcmp(command, "CARDNOTE_SET") != 0) return false;
    Configuration candidate{};
    if (keepWifi) {
        if (!configured()) return false;
        candidate = config;
        std::memset(candidate.url, 0, sizeof(candidate.url));
        std::memset(candidate.ca, 0, sizeof(candidate.ca));
    } else if (!decode(strtok_r(nullptr, " ", &remainder), candidate.ssid, sizeof(candidate.ssid)) ||
               !decode(strtok_r(nullptr, " ", &remainder), candidate.password, sizeof(candidate.password))) {
        return false;
    }
    if (!decode(strtok_r(nullptr, " ", &remainder), candidate.url, sizeof(candidate.url)) ||
        (!keepWifi && !decode(strtok_r(nullptr, " ", &remainder), candidate.token, sizeof(candidate.token))) ||
        !decode(strtok_r(nullptr, " ", &remainder), candidate.ca, sizeof(candidate.ca)) ||
        strtok_r(nullptr, " ", &remainder) || !validConfig(candidate)) {
        return false;
    }
    Preferences nvs;
    if (!nvs.begin("cardnote", false) ||
        nvs.putBytes("stream-v1", &candidate, sizeof(candidate)) != sizeof(candidate)) {
        return false;
    }
    nvs.end();
    config = candidate;
    connectWifi();
    return true;
}

class Session {
public:
    Session(const Configuration& settings, const char* id)
        : settings_(settings), id_(id),
          client_(std::strncmp(settings.url, "https://", 8) == 0 ?
                  static_cast<WiFiClient&>(secure_) : plain_) {
        secure_.setCACert(settings.ca);
        secure_.setHandshakeTimeout(2);
        http_.setReuse(true);
        http_.setConnectTimeout(requestTimeout);
        http_.setTimeout(requestTimeout);
    }

    bool request(const char* method, const char* path, uint8_t* data = nullptr, size_t bytes = 0,
                 uint32_t* offset = nullptr) {
        const String url = String(settings_.url) + "/api/v1/live/" + id_ + path;
        retryable_ = false;
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            int code = -1;
            if (WiFi.status() == WL_CONNECTED && http_.begin(client_, url)) {
                const char* headers[] = {"CardNote-Offset"};
                if (offset) http_.collectHeaders(headers, 1);
                http_.addHeader("Authorization", String("Bearer ") + settings_.token);
                if (bytes) http_.addHeader("Content-Type", "application/octet-stream");
                code = http_.sendRequest(method, data, bytes);
                if (code == 204 && offset) {
                    const String value = http_.header(headers[0]);
                    char* end;
                    const auto parsed = std::strtoull(value.c_str(), &end, 10);
                    if (value.isEmpty() || *end || parsed > maxAudioBytes || parsed % bytesPerSample) {
                        code = 422;
                    } else {
                        *offset = static_cast<uint32_t>(parsed);
                    }
                }
                http_.end();
            }
            if (code == 204) return true;
            client_.stop();
            if (code >= 400 && code < 500 && code != 408 && code != 429) {
                retryable_ = code == 401 || code == 403 || code == 404;
                return false;
            }
            if (attempt == 0) delay(80);
        }
        retryable_ = true;
        return false;
    }

    bool retryable() const { return retryable_; }

private:
    const Configuration& settings_;
    const char* id_;
    WiFiClient plain_;
    WiFiClientSecure secure_;
    WiFiClient& client_;
    HTTPClient http_;
    bool retryable_ = false;
};

State transmit() {
    Session session(config, recordingId);
    char path[112];
    std::snprintf(path, sizeof(path), "/start?category=%s&utc_seconds=%lld",
                  recordingCategory, static_cast<long long>(recordingTime));
    if (!session.request("POST", path)) {
        return State::rejected;
    }
    current.store(State::active);
    size_t pending = 0;
    uint32_t acknowledged = 0;
    bool transportFailed = false;
    do {
        // Main writes complete blocks, and close follows its final write.
        pending += xStreamBufferReceive(audioQueue, chunk + pending, chunkBytes - pending,
                                       pdMS_TO_TICKS(70));
        const bool last = closing.load() && xStreamBufferIsEmpty(audioQueue);
        if (pending == chunkBytes || (last && pending != 0)) {
            std::snprintf(path, sizeof(path), "/pcm?offset=%lu", static_cast<unsigned long>(acknowledged));
            if (!session.request("PUT", path, chunk, pending)) {
                transportFailed = true;
                break;
            }
            acknowledged += pending;
            pending = 0;
        }
        uint32_t mark;
        while (xQueueReceive(markQueue, &mark, 0) == pdPASS) {
            std::snprintf(path, sizeof(path), "/bookmark?sample=%lu", static_cast<unsigned long>(mark));
            if (!session.request("POST", path)) {
                transportFailed = true;
                break;
            }
        }
        if (last) break;
    } while (!transportFailed);
    const bool partial = transportFailed || interrupted.load();
    std::snprintf(path, sizeof(path), "/finish?pcm_bytes=%lu&interrupted=%s",
                  static_cast<unsigned long>(acknowledged), partial ? "true" : "false");
    const bool saved = session.request("POST", path);
    return saved ? (partial ? State::partial : State::saved) : State::unconfirmed;
}

bool uploadRecording(Session& session, const char* stem) {
    char path[128];
    std::snprintf(path, sizeof(path), "%s.wav", stem);
    std::unique_ptr<FILE, decltype(&fclose)> audio(fopen(path, "rb"), fclose);
    struct stat info{};
    uint32_t bytes = 0;
    WavHeader header{};
    if (!audio || fstat(fileno(audio.get()), &info) != 0 ||
        !recoverableAudioBytes(info.st_size, bytes) ||
        fread(header.data(), 1, header.size(), audio.get()) != header.size() ||
        header != wavHeader(bytes) || info.st_size != static_cast<off_t>(header.size() + bytes)) {
        return false;
    }
    std::snprintf(path, sizeof(path), "%s.jsonl", stem);
    std::unique_ptr<FILE, decltype(&fclose)> metadata(fopen(path, "r"), fclose);
    char line[128];
    char category[16] = "general";
    char timestamp[24] = "null";
    bool incomplete = !metadata;
    if (!metadata && errno != ENOENT) return false;
    if (metadata && (!fgets(line, sizeof(line), metadata.get()) ||
        std::sscanf(line, "{\"event\":\"start\",\"category\":\"%15[a-z]\",\"utc_seconds\":%23[0-9nul]}",
                    category, timestamp) != 2)) {
        if (ferror(metadata.get())) return false;
        std::strcpy(category, "general");
        std::strcpy(timestamp, "null");
        incomplete = true;
    }
    const long long utc = std::strtoll(timestamp, nullptr, 10);
    std::snprintf(path, sizeof(path), "/deferred-start?category=%s&utc_seconds=%lld", category, utc);
    uint32_t offset = 0;
    if (!session.request("POST", path, nullptr, 0, &offset) || offset > bytes ||
        fseek(audio.get(), wavHeaderSize + offset, SEEK_SET) != 0) return false;
    while (offset < bytes) {
        const size_t count = std::min<size_t>(sizeof(chunk), bytes - offset);
        std::snprintf(path, sizeof(path), "/pcm?offset=%lu", static_cast<unsigned long>(offset));
        if (fread(chunk, 1, count, audio.get()) != count ||
            !session.request("PUT", path, chunk, count)) return false;
        offset += count;
    }
    unsigned marks = 0;
    unsigned long lastSample = 0;
    while (metadata && fgets(line, sizeof(line), metadata.get())) {
        unsigned long sample;
        if (std::sscanf(line, "{\"event\":\"bookmark\",\"sample_offset\":%lu}", &sample) == 1 &&
            sample <= bytes / bytesPerSample && marks < 1024 && (marks == 0 || sample > lastSample)) {
            std::snprintf(path, sizeof(path), "/bookmark?sample=%lu", sample);
            if (!session.request("POST", path)) return false;
            lastSample = sample;
            ++marks;
        } else if (std::strcmp(line, "{\"event\":\"interrupted\"}\n") == 0) {
            incomplete = true;
        }
    }
    if (metadata && ferror(metadata.get())) return false;
    std::snprintf(path, sizeof(path), "/finish?pcm_bytes=%lu&interrupted=%s",
                  static_cast<unsigned long>(bytes), incomplete ? "true" : "false");
    return session.request("POST", path);
}

bool syncStorage(const Configuration& settings) {
    DIR* files = opendir("/sd/cardnote");
    if (!files) return false;
    bool rescan = false;
    while (WiFi.status() == WL_CONNECTED) {
        const auto* entry = readdir(files);
        if (!entry) break;
        if (std::strlen(entry->d_name) != 36 || std::strcmp(entry->d_name + 32, ".wav") != 0 ||
            std::strspn(entry->d_name, "0123456789abcdef") != 32) continue;
        char id[33]{};
        std::memcpy(id, entry->d_name, 32);
        char stem[recordingPathSize];
        char marker[recordingPathSize];
        std::snprintf(stem, sizeof(stem), "/sd/cardnote/%s", id);
        std::snprintf(marker, sizeof(marker), "/sd/cardnote/%s.synced", id);
        struct stat info{};
        if (stat(marker, &info) == 0) continue;
        Session session(settings, id);
        if (uploadRecording(session, stem)) {
            if (FILE* saved = fopen(marker, "w")) fclose(saved);
            Serial.printf("CardNote: synced %s\n", id);
            rescan = true;
        } else if (session.retryable()) {
            rescan = true;
            break;
        }
    }
    closedir(files);
    return !rescan;
}

SemaphoreHandle_t configLock = nullptr;

void work(void*) {
    bool wasConnected = false;
    bool pending = true;
    uint32_t lastScan = 0;
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000)) == 0) {
            const bool connected = WiFi.status() == WL_CONNECTED;
            const bool shouldScan = scanRequested.exchange(false) || (connected && !wasConnected);
            wasConnected = connected;
            pending |= shouldScan;
            if (!storageSyncEnabled.load() || !connected || !pending ||
                (!shouldScan && millis() - lastScan < 15000)) continue;
            xSemaphoreTake(configLock, portMAX_DELAY);
            const Configuration settings = config;
            xSemaphoreGive(configLock);
            if (settings.ssid[0] &&
                (std::strncmp(settings.url, "https://", 8) != 0 || std::time(nullptr) >= earliestClock)) {
                pending = !syncStorage(settings);
                lastScan = millis();
            }
            continue;
        }
        const auto previousSleep = WiFi.getSleep();
        WiFi.setSleep(false);
        const auto result = transmit();
        WiFi.setSleep(previousSleep);
        current.store(result);
    }
}
}

void begin() {
    configLock = xSemaphoreCreateMutex();
    audioQueue = xStreamBufferCreateStatic(queueBytes, 1, audioStorage, &audioControl);
    markQueue = xQueueCreateStatic(markCapacity, sizeof(uint32_t), markStorage, &markControl);
    Preferences nvs;
    if (nvs.begin("cardnote", true) &&
        nvs.getBytes("stream-v1", &config, sizeof(config)) == sizeof(config) && validConfig(config)) {
        connectWifi();
    } else {
        config = {};
    }
    if (configLock) xTaskCreate(work, "CardNote network", 12288, nullptr, 1, &worker);
}

void enableStorageSync() {
    storageSyncEnabled.store(true);
    scanRequested.store(true);
}

bool pollSerial() {
    static char line[5000];
    static size_t size = 0;
    static bool overflow = false;
    bool changed = false;
    while (Serial.available()) {
        const char ch = static_cast<char>(Serial.read());
        if (ch == '\r') continue;
        if (ch == '\n') {
            line[size] = '\0';
            if (std::strcmp(line, "CARDNOTE_STATUS") == 0 && !overflow) {
                Serial.printf("CARDNOTE_STATUS %s %s\n", configured() ? "configured" : "unconfigured",
                              wifiConnected() ? "connected" : "disconnected");
            } else if (std::strcmp(line, "CARDNOTE_ENDPOINT") == 0 && !overflow) {
                Serial.printf("CARDNOTE_ENDPOINT %s\n", configured() ? config.url : "unconfigured");
            } else {
                if (configLock) xSemaphoreTake(configLock, portMAX_DELAY);
                const bool saved = !overflow && provision(line);
                if (configLock) xSemaphoreGive(configLock);
                changed |= saved;
                if (saved) scanRequested.store(true);
                Serial.println(saved ? "CARDNOTE_OK" : "CARDNOTE_INVALID_CONFIG");
            }
            std::memset(line, 0, size);
            size = 0;
            overflow = false;
        } else if (size < sizeof(line) - 1) {
            line[size++] = ch;
        } else {
            overflow = true;
        }
    }
    return changed;
}

bool configured() { return config.ssid[0] != '\0'; }
bool wifiConnected() { return configured() && WiFi.status() == WL_CONNECTED; }
bool waitingForClock() {
    return std::strncmp(config.url, "https://", 8) == 0 && std::time(nullptr) < earliestClock;
}
State state() { return current.load(); }
const char* id() { return recordingId; }

bool start(const char* category, int64_t utcSeconds) {
    if (!worker || !wifiConnected() || waitingForClock()) return false;
    xStreamBufferReset(audioQueue);
    xQueueReset(markQueue);
    uint8_t random[16];
    esp_fill_random(random, sizeof(random));
    for (size_t index = 0; index < sizeof(random); ++index) {
        std::snprintf(recordingId + index * 2, 3, "%02x", random[index]);
    }
    recordingCategory = category;
    recordingTime = utcSeconds >= earliestClock ? utcSeconds : 0;
    closing.store(false);
    interrupted.store(false);
    current.store(State::starting);
    xTaskNotifyGive(worker);
    return true;
}

bool canAppend(size_t bytes) {
    return state() == State::active && xStreamBufferSpacesAvailable(audioQueue) >= bytes;
}

bool append(const int16_t* samples, size_t count) {
    const auto bytes = count * bytesPerSample;
    return canAppend(bytes) && xStreamBufferSend(audioQueue, samples, bytes, 0) == bytes;
}

bool bookmark(uint32_t sample) {
    return state() == State::active && xQueueSend(markQueue, &sample, 0) == pdPASS;
}

void finish(bool incomplete) {
    interrupted.store(incomplete);
    closing.store(true);
}
}
}
