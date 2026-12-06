#pragma once

#include <cstddef>
#include <cstdint>

namespace cardnote {
namespace server {
enum class State { idle, starting, active, saved, partial, unconfirmed, rejected };

void begin();
void enableStorageSync();
bool pollSerial();
bool configured();
bool wifiConnected();
bool waitingForClock();
State state();
const char* id();
bool start(const char* category, int64_t utcSeconds);
bool canAppend(size_t bytes);
bool append(const int16_t* samples, size_t count);
bool bookmark(uint32_t sample);
void finish(bool interrupted);
}
}
