#include "wav.h"

#include <array>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

using namespace cardnote;

int main() {
    constexpr std::array<uint8_t, 44> expected = {{
        'R', 'I', 'F', 'F', 40, 0, 0, 0, 'W', 'A', 'V', 'E',
        'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0,
        0x80, 0x3e, 0, 0, 0x00, 0x7d, 0, 0, 2, 0, 16, 0,
        'd', 'a', 't', 'a', 4, 0, 0, 0,
    }};
    assert(wavHeader(4) == expected);

    uint32_t bytes = 0;
    assert(!recoverableAudioBytes(44, bytes));
    assert(!recoverableAudioBytes(45, bytes));
    assert(recoverableAudioBytes(49, bytes) && bytes == 4);
    assert(recoverableAudioBytes(wavHeaderSize + maxAudioBytes, bytes) && bytes == maxAudioBytes);
    assert(!recoverableAudioBytes(wavHeaderSize + maxAudioBytes + 2, bytes));

    char path[] = "/tmp/cardnote-recovery-XXXXXX";
    const int file = mkstemp(path);
    assert(file >= 0);
    assert(unlink(path) == 0);
    auto interrupted = wavHeader(0);
    interrupted[4] = 0xff;
    interrupted[40] = 0xff;
    assert(write(file, interrupted.data(), interrupted.size()) == 44);
    const uint8_t pcm[] = {1, 2, 3, 4, 5};
    assert(write(file, pcm, sizeof(pcm)) == 5);

    assert(finalizeAudio(file));
    assert(finalizeAudio(file));
    struct stat info;
    assert(fstat(file, &info) == 0 && info.st_size == 48);
    WavHeader header{};
    assert(pread(file, header.data(), header.size(), 0) == 44);
    assert(header == expected);
    uint8_t restored[4]{};
    assert(pread(file, restored, sizeof(restored), wavHeaderSize) == 4);
    assert(std::memcmp(restored, pcm, sizeof(restored)) == 0);

    const uint8_t unknown = '?';
    assert(pwrite(file, &unknown, 1, 0) == 1);
    assert(!finalizeAudio(file));
    assert(pread(file, header.data(), header.size(), 0) == 44 && header[0] == '?');
    assert(close(file) == 0);
}
