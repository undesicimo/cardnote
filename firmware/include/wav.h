#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace cardnote {
constexpr uint32_t sampleRate = 16000;
constexpr uint32_t bytesPerSample = 2;
constexpr uint32_t bytesPerSecond = sampleRate * bytesPerSample;
constexpr size_t wavHeaderSize = 44;
constexpr uint32_t maxAudioBytes = 4 * 60 * 60 * bytesPerSecond;
using WavHeader = std::array<uint8_t, wavHeaderSize>;

WavHeader wavHeader(uint32_t audioBytes);
bool isRecorderHeader(const WavHeader& header);
// Returns the complete PCM payload after rounding down a torn 16-bit sample.
bool recoverableAudioBytes(uint64_t fileSize, uint32_t& audioBytes);
// Repairs the recorder format in place and synchronizes it before publication.
bool finalizeAudio(int audio);
}
