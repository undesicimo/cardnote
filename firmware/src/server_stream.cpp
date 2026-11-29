#include "server_stream.h"
#include "wav.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <atomic>
#include <cctype>
#include <cstring>
#include <ctime>
#include <freertos/queue.h>
#include <freertos/stream_buffer.h>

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
constexpr size_t queueBytes = 16 * 1024;
constexpr unsigned markCapacity = 16;
constexpr uint16_t requestTimeout = 850;
constexpr int64_t earliestClock = 1704067200;  // 2024-01-01 UTC.
StaticStreamBuffer_t audioControl;
uint8_t audioStorage[queueBytes + 1];
uint8_t chunk[chunkBytes];
StreamBufferHandle_t audioQueue;
StaticQueue_t markControl;
alignas(uint32_t) uint8_t markStorage[markCapacity * sizeof(uint32_t)];
QueueHandle_t markQueue;
TaskHandle_t worker = nullptr;
std::atomic<State> current{State::idle};
std::atomic<bool> closing{false};
std::atomic<bool> interrupted{false};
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
    if (std::strncmp(config.url, "https://", 8) == 0) {
        configTime(0, 0, "time.cloudflare.com", "time.google.com");
    }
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
    explicit Session(bool tls) : client_(tls ? static_cast<WiFiClient&>(secure_) : plain_) {
        secure_.setCACert(config.ca);
        secure_.setHandshakeTimeout(2);
        http_.setReuse(true);
        http_.setConnectTimeout(requestTimeout);
        http_.setTimeout(requestTimeout);
    }

    bool request(const char* method, const char* path, uint8_t* data = nullptr, size_t bytes = 0) {
        const String url = String(config.url) + "/api/v1/live/" + recordingId + path;
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            int code = -1;
            if (wifiConnected() && http_.begin(client_, url)) {
                http_.addHeader("Authorization", String("Bearer ") + config.token);
                if (bytes) http_.addHeader("Content-Type", "application/octet-stream");
                code = http_.sendRequest(method, data, bytes);
                http_.end();
            }
            if (code == 204) return true;
            client_.stop();
            if (code >= 400 && code < 500 && code != 408 && code != 429) return false;
            if (attempt == 0) delay(80);
        }
        return false;
    }

private:
    WiFiClient plain_;
    WiFiClientSecure secure_;
    WiFiClient& client_;
    HTTPClient http_;
};

State transmit() {
    Session session(std::strncmp(config.url, "https://", 8) == 0);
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

void work(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const auto previousSleep = WiFi.getSleep();
        WiFi.setSleep(false);
        const auto result = transmit();
        WiFi.setSleep(previousSleep);
        current.store(result);
    }
}
}

void begin() {
    audioQueue = xStreamBufferCreateStatic(queueBytes, 1, audioStorage, &audioControl);
    markQueue = xQueueCreateStatic(markCapacity, sizeof(uint32_t), markStorage, &markControl);
    xTaskCreate(work, "CardNote network", 8192, nullptr, 1, &worker);
    Preferences nvs;
    if (nvs.begin("cardnote", true) &&
        nvs.getBytes("stream-v1", &config, sizeof(config)) == sizeof(config) && validConfig(config)) {
        connectWifi();
    } else {
        config = {};
    }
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
                const bool saved = !overflow && provision(line);
                changed |= saved;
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
