#include "storage.h"
#include "wav.h"

#include <SD.h>
#include <SPI.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <esp_system.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cardnote {
namespace {
constexpr char directory[] = "/sd/cardnote";
constexpr size_t idLength = 32;

bool validPartialName(const char* name) {
    return std::strlen(name) == idLength + 5 &&
           std::strspn(name, "0123456789abcdef") == idLength &&
           std::strcmp(name + idLength, ".part") == 0;
}

bool markInterrupted(int metadata) {
    constexpr char event[] = "\n{\"event\":\"interrupted\"}\n";
    return writeAll(metadata, event, sizeof(event) - 1) && fsync(metadata) == 0;
}

bool promote(const char* partial) {
    char finalPath[recordingPathSize];
    const size_t stemLength = std::strlen(partial) - 5;
    std::snprintf(finalPath, sizeof(finalPath), "%.*s.wav", static_cast<int>(stemLength), partial);
    struct stat existing;
    if (stat(finalPath, &existing) == 0 || errno != ENOENT) {
        return false;
    }
    return rename(partial, finalPath) == 0;
}

}

bool mountStorage() {
    SD.end();
    SPI.begin(40, 39, 14, 12);
    return SD.begin(12, SPI, 20000000, "/sd", 6, false) &&
           (mkdir(directory, 0775) == 0 || errno == EEXIST) &&
           SD.open("/cardnote").isDirectory();
}

uint64_t freeStorage() {
    const uint64_t total = SD.totalBytes();
    const uint64_t used = SD.usedBytes();
    return total > used ? total - used : 0;
}

RecoveryResult recoverRecordings() {
    RecoveryResult result;
    DIR* files = opendir(directory);
    if (files == nullptr) {
        result.pending = 1;
        return result;
    }
    // Finish one entry per scan. Renaming while iterating FAT can move entries.
    bool promoted;
    do {
        promoted = false;
        result.pending = 0;
        rewinddir(files);
        while (const auto* entry = readdir(files)) {
            if (!validPartialName(entry->d_name)) {
                continue;
            }
            char path[recordingPathSize];
            std::snprintf(path, sizeof(path), "%s/%.*s", directory,
                          static_cast<int>(idLength + 5), entry->d_name);
            const int audio = ::open(path, O_RDWR);
            if (audio >= 0) {
                const bool rebuilt = finalizeAudio(audio);
                const bool closed = close(audio) == 0;
                if (closed && rebuilt) {
                    char sidecar[recordingPathSize];
                    std::snprintf(sidecar, sizeof(sidecar), "%s/%.*s.jsonl", directory,
                                  static_cast<int>(idLength), entry->d_name);
                    const int metadata = ::open(sidecar, O_WRONLY | O_APPEND);
                    if (metadata >= 0) {
                        const bool marked = markInterrupted(metadata);
                        if (close(metadata) != 0 || !marked) {
                            ++result.pending;
                            continue;
                        }
                    }
                }
                if (closed && rebuilt && promote(path)) {
                    ++result.recovered;
                    promoted = true;
                    break;
                }
            }
            ++result.pending;
        }
    } while (promoted);
    closedir(files);
    return result;
}

bool writeAll(int file, const void* data, size_t bytes) {
    auto cursor = static_cast<const uint8_t*>(data);
    while (bytes != 0) {
        const ssize_t written = write(file, cursor, bytes);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return false;
        }
        cursor += written;
        bytes -= written;
    }
    return true;
}

bool RecordingFile::open(const char* category, int64_t utcSeconds) {
    audioBytes_ = 0;
    uint8_t random[16];
    esp_fill_random(random, sizeof(random));
    for (size_t index = 0; index < sizeof(random); ++index) {
        std::snprintf(id_ + index * 2, 3, "%02x", random[index]);
    }
    std::snprintf(partial_, sizeof(partial_), "%s/%s.part", directory, id_);
    char metadataPath[recordingPathSize];
    std::snprintf(metadataPath, sizeof(metadataPath), "%s/%s.jsonl", directory, id_);
    metadata_ = ::open(metadataPath, O_WRONLY | O_CREAT | O_EXCL, 0660);
    if (metadata_ < 0) {
        return false;
    }
    char timestamp[32] = "null";
    if (utcSeconds >= 1704067200) {
        std::snprintf(timestamp, sizeof(timestamp), "%lld", static_cast<long long>(utcSeconds));
    }
    char event[128];
    const int size = std::snprintf(event, sizeof(event),
        "{\"event\":\"start\",\"category\":\"%s\",\"utc_seconds\":%s}\n", category, timestamp);
    if (size <= 0 || size >= static_cast<int>(sizeof(event)) ||
        !writeAll(metadata_, event, size) || fsync(metadata_) != 0) {
        close(metadata_);
        metadata_ = -1;
        return false;
    }
    audio_ = ::open(partial_, O_RDWR | O_CREAT | O_EXCL, 0660);
    const auto header = wavHeader(0);
    if (audio_ < 0 || !writeAll(audio_, header.data(), header.size()) || !checkpoint()) {
        if (audio_ >= 0) {
            close(audio_);
        }
        close(metadata_);
        audio_ = metadata_ = -1;
        return false;
    }
    return true;
}

bool RecordingFile::append(const int16_t* samples, size_t count) {
    const size_t bytes = count * bytesPerSample;
    if (!writeAll(audio_, samples, bytes)) {
        return false;
    }
    audioBytes_ += bytes;
    return true;
}

bool RecordingFile::checkpoint() {
    return fsync(audio_) == 0;
}

bool RecordingFile::bookmark(uint32_t sampleOffset) {
    char event[66];
    const int size = std::snprintf(event, sizeof(event),
        "{\"event\":\"bookmark\",\"sample_offset\":%lu}\n",
        static_cast<unsigned long>(sampleOffset));
    return size > 0 && size < static_cast<int>(sizeof(event)) &&
           writeAll(metadata_, event, size) && fsync(metadata_) == 0;
}

bool RecordingFile::finish(bool interrupted) {
    const bool marked = !interrupted || markInterrupted(metadata_);
    const bool metadataClosed = close(metadata_) == 0;
    metadata_ = -1;
    const bool rebuilt = finalizeAudio(audio_);
    const bool closed = close(audio_) == 0;
    audio_ = -1;
    return marked && metadataClosed && rebuilt && closed && promote(partial_);
}
}
