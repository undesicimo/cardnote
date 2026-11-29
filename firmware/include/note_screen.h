#pragma once

#include <M5GFX.h>
#include <array>
#include <cstdint>

namespace cardnote {
enum class ScreenPhase { home, connecting, recording, saving };
enum class NoteSource { wifiReady, wifiOffline, wifiSetup, wifiClock, sdReady, sdMissing };

struct NoteView {
    ScreenPhase phase;
    NoteSource source;
    const char* category;
    const char* status;
    uint32_t seconds;
    unsigned level;
    unsigned bookmarks;
    int battery;
    bool clipped;
};

class NoteScreen {
public:
    void draw(lgfx::LGFXBase& display, const NoteView& view, uint32_t now, bool redraw);

private:
    ScreenPhase phase_ = ScreenPhase::home;
    NoteSource source_ = NoteSource::wifiSetup;
    int battery_ = -2;
    uint32_t seconds_ = UINT32_MAX;
    uint32_t lastWave_ = 0;
    uint32_t lastMark_ = 0;
    unsigned bookmarks_ = 0;
    bool initialized_ = false;
    bool markHighlighted_ = false;
    std::array<uint8_t, 52> waveform_{};
};
}
