#include "wav.h"

#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace cardnote {
namespace {
void put16(WavHeader& header, size_t offset, uint16_t value) {
    header[offset] = value & 0xff;
    header[offset + 1] = value >> 8;
}

void put32(WavHeader& header, size_t offset, uint32_t value) {
    put16(header, offset, value & 0xffff);
    put16(header, offset + 2, value >> 16);
}
}

WavHeader wavHeader(uint32_t audioBytes) {
    WavHeader header{};
    std::memcpy(header.data(), "RIFF", 4);
    put32(header, 4, 36 + audioBytes);
    std::memcpy(header.data() + 8, "WAVEfmt ", 8);
    put32(header, 16, 16);
    put16(header, 20, 1);  // Linear PCM.
    put16(header, 22, 1);  // Mono.
    put32(header, 24, sampleRate);
    put32(header, 28, bytesPerSecond);
    put16(header, 32, bytesPerSample);
    put16(header, 34, 16);
    std::memcpy(header.data() + 36, "data", 4);
    put32(header, 40, audioBytes);
    return header;
}

bool isRecorderHeader(const WavHeader& header) {
    const auto expected = wavHeader(0);
    // Ignore the two length fields, which may be stale or torn.
    return std::memcmp(header.data(), expected.data(), 4) == 0 &&
           std::memcmp(header.data() + 8, expected.data() + 8, 32) == 0;
}

bool recoverableAudioBytes(uint64_t fileSize, uint32_t& audioBytes) {
    if (fileSize < wavHeaderSize + bytesPerSample ||
        fileSize > wavHeaderSize + maxAudioBytes + 1) {
        return false;
    }
    const uint64_t payload = fileSize - wavHeaderSize;
    audioBytes = payload - payload % bytesPerSample;
    return true;
}

bool finalizeAudio(int audio) {
    struct stat info;
    uint32_t bytes;
    WavHeader previous{};
    if (fstat(audio, &info) != 0 || info.st_size < 0 ||
        !recoverableAudioBytes(info.st_size, bytes) ||
        pread(audio, previous.data(), previous.size(), 0) != static_cast<ssize_t>(previous.size()) ||
        !isRecorderHeader(previous)) {
        return false;
    }
    if (static_cast<uint64_t>(info.st_size) != wavHeaderSize + bytes &&
        ftruncate(audio, wavHeaderSize + bytes) != 0) {
        return false;
    }
    const auto header = wavHeader(bytes);
    // Rewrite only the lengths so a failed write leaves the format signature intact.
    return pwrite(audio, header.data() + 4, 4, 4) == 4 &&
           pwrite(audio, header.data() + 40, 4, 40) == 4 &&
           fsync(audio) == 0;
}
}
