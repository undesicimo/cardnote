#pragma once

#include <cstddef>
#include <cstdint>

namespace cardnote {
constexpr size_t recordingPathSize = 80;

struct RecoveryResult {
    unsigned recovered = 0;
    unsigned pending = 0;
};

bool mountStorage();
uint64_t freeStorage();
RecoveryResult recoverRecordings();
bool writeAll(int file, const void* data, size_t bytes);

class RecordingFile {
public:
    bool open(const char* category, int64_t utcSeconds);
    bool append(const int16_t* samples, size_t count);
    bool checkpoint();
    bool bookmark(uint32_t sampleOffset);
    bool finish(bool interrupted);
    uint32_t audioBytes() const { return audioBytes_; }
    const char* id() const { return id_; }

private:
    int audio_ = -1;
    int metadata_ = -1;
    uint32_t audioBytes_ = 0;
    char id_[33]{};
    char partial_[recordingPathSize]{};
};
}
