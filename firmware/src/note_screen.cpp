#include "note_screen.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace cardnote {
namespace {
using Display = lgfx::LGFXBase;

constexpr uint32_t desk = 0x222923;
constexpr uint32_t shadow = 0x151b17;
constexpr uint32_t paperEdge = 0xbba787;
constexpr uint32_t paper = 0xf4ead6;
constexpr uint32_t rule = 0xdfd0b4;
constexpr uint32_t memoPaper = 0xebd6b7;
constexpr uint32_t memoMargin = 0xd3967e;
constexpr uint32_t ink = 0x262e25;
constexpr uint32_t softInk = 0x665c4c;
constexpr uint32_t chalk = 0xf3ebd7;
constexpr uint32_t subdued = 0xbcc6b7;
constexpr uint32_t green = 0x315b43;
constexpr uint32_t leaf = 0xc9e9a6;
constexpr uint32_t selection = 0xdee3bb;
constexpr uint32_t keyBackground = 0x3c473d;
constexpr uint32_t red = 0xa82e2a;
constexpr uint32_t coral = 0xcf4b40;
constexpr uint32_t rose = 0xefd4bf;
constexpr uint32_t amber = 0x825318;

void text(Display& d, const char* content, int x, int y, uint32_t color,
          const lgfx::IFont* font = &lgfx::fonts::Font0) {
    d.setFont(font);
    d.setTextSize(1);
    d.setTextDatum(lgfx::textdatum_t::top_left);
    d.setTextColor(color);
    d.drawString(content, x, y);
}

void wifiIcon(Display& d, int x, int y, uint32_t color) {
    d.drawLine(x, y + 3, x + 4, y, color);
    d.drawFastHLine(x + 4, y, 4, color);
    d.drawLine(x + 7, y, x + 11, y + 3, color);
    d.drawLine(x + 2, y + 5, x + 5, y + 3, color);
    d.drawFastHLine(x + 5, y + 3, 2, color);
    d.drawLine(x + 6, y + 3, x + 9, y + 5, color);
    d.fillCircle(x + 5, y + 7, 1, color);
}

bool isSD(NoteSource source) {
    return source == NoteSource::sdReady || source == NoteSource::sdMissing;
}

void header(Display& d, const NoteView& view) {
    d.fillRect(0, 0, 240, 28, desk);
    d.fillRoundRect(12, 8, 15, 14, 3, leaf);
    d.drawFastVLine(16, 14, 4, desk);
    d.drawFastVLine(19, 11, 8, desk);
    d.drawFastVLine(22, 13, 5, desk);
    text(d, "CardNote", 33, 8, chalk, &lgfx::fonts::FreeSansBold9pt7b);

    const bool sd = isSD(view.source);
    const bool online = view.source == NoteSource::wifiReady || view.source == NoteSource::sdReady;
    const uint32_t sourceColor = online ? leaf : subdued;
    if (sd) {
        d.drawRoundRect(141, 9, 9, 11, 1, sourceColor);
        d.drawFastHLine(143, 12, 5, sourceColor);
    } else {
        wifiIcon(d, 139, 11, sourceColor);
    }
    text(d, sd ? "SD" : "WI-FI", 155, 11, sourceColor);

    const bool batteryKnown = view.battery >= 0 && view.battery <= 100;
    const uint32_t batteryColor = batteryKnown && view.battery <= 15 ? 0xff9a81 : subdued;
    d.drawRoundRect(192, 11, 13, 8, 2, batteryColor);
    d.drawFastVLine(205, 13, 4, batteryColor);
    if (batteryKnown) {
        d.fillRect(194, 13, (view.battery * 9 + 99) / 100, 4, batteryColor);
    }
    char battery[5] = "--";
    if (batteryKnown) std::snprintf(battery, sizeof(battery), "%d%%", view.battery);
    text(d, battery, 209, 11, batteryColor);
}

void paperPanel(Display& d) {
    d.fillRoundRect(8, 31, 224, 79, 8, shadow);
    d.fillRoundRect(8, 29, 224, 79, 8, paperEdge);
    d.fillRoundRect(8, 28, 224, 78, 8, paper);
    d.drawFastHLine(16, 84, 208, rule);
}

void notebook(Display& d) {
    d.fillRoundRect(204, 43, 22, 31, 3, rule);
    d.fillRoundRect(200, 39, 22, 31, 3, memoPaper);
    d.drawFastVLine(205, 43, 23, memoMargin);
    d.drawFastHLine(209, 48, 9, softInk);
    d.drawFastHLine(209, 54, 9, softInk);
    d.drawFastHLine(209, 60, 6, softInk);
    d.fillRect(214, 38, 5, 11, coral);
    d.fillTriangle(214, 48, 218, 48, 216, 50, coral);
}

struct CategoryKey {
    const char* value;
    const char* key;
    const char* title;
    const char* shortTitle;
};

constexpr CategoryKey categories[] = {
    {"general", "G", "General", "Gen"},
    {"meeting", "M", "Meeting", "Meet"},
    {"business", "B", "Idea", "Idea"},
    {"reminder", "R", "To-do", "Task"},
    {"journal", "J", "Journal", "Log"},
};

const char* categoryTitle(const char* name) {
    for (const auto& item : categories) {
        if (std::strcmp(item.value, name) == 0) return item.title;
    }
    return categories[0].title;
}

void categoryKeys(Display& d, const char* selected) {
    int x = 15;
    for (const auto& item : categories) {
        const bool active = std::strcmp(item.value, selected) == 0;
        if (active) d.fillRoundRect(x - 2, 88, 41, 15, 4, selection);
        d.fillRoundRect(x, 90, 10, 11, 2, active ? green : rule);
        text(d, item.key, x + 2, 92, active ? chalk : ink);
        text(d, item.shortTitle, x + 13, 92, active ? green : softInk);
        x += 42;
    }
}

void keyHint(Display& d, int x, const char* key, const char* action, bool primary) {
    const int width = static_cast<int>(std::strlen(key)) * 6 + 10;
    d.fillRoundRect(x, 115, width, 15, 4, primary ? leaf : keyBackground);
    text(d, key, x + 5, 119, primary ? desk : chalk);
    text(d, action, x + width + 6, 119, primary ? chalk : subdued);
}

void timeText(uint32_t seconds, char (&label)[9]) {
    std::snprintf(label, sizeof(label), "%02u:%02u:%02u",
                  static_cast<unsigned>((seconds / 3600) % 100),
                  static_cast<unsigned>((seconds / 60) % 60),
                  static_cast<unsigned>(seconds % 60));
}

const char* readyText(NoteSource source) {
    switch (source) {
        case NoteSource::wifiReady: return "Ready on Wi-Fi";
        case NoteSource::wifiOffline: return "Waiting for Wi-Fi";
        case NoteSource::wifiSetup: return "Set up Wi-Fi over USB";
        case NoteSource::wifiClock: return "Waiting for clock";
        case NoteSource::sdReady: return "Ready on microSD";
        case NoteSource::sdMissing: return "Insert a microSD card";
    }
    return "Ready";
}

void home(Display& d, const NoteView& view) {
    const bool connecting = view.phase == ScreenPhase::connecting;
    notebook(d);
    text(d, connecting ? "Connecting" : "New voice note", 16, 42, ink,
         &lgfx::fonts::FreeSansBold12pt7b);
    const char* message = view.status;
    uint32_t tone = softInk;
    char saved[22];
    if (connecting) {
        message = "Opening the receiver";
    } else if (std::strcmp(view.status, "Ready") == 0) {
        message = readyText(view.source);
    } else if (std::strncmp(view.status, "Saved to ", 9) == 0) {
        char timer[9];
        timeText(view.seconds, timer);
        std::snprintf(saved, sizeof(saved), "Saved  %s", view.seconds < 3600 ? timer + 3 : timer);
        message = saved;
        tone = green;
    }
    text(d, message, 16, 74, tone);
    categoryKeys(d, view.category);
    if (!connecting) {
        keyHint(d, 12, "SPACE", "Record", true);
        keyHint(d, 150, "TAB", "Retry SD", false);
    }
}

void tag(Display& d, const NoteView& view, bool active) {
    char count[6];
    std::snprintf(count, sizeof(count), "%u", std::min(view.bookmarks, 9999u));
    d.fillRoundRect(174, 33, 48, 18, 5, active ? green : rule);
    const uint32_t tagInk = active ? chalk : ink;
    d.drawFastVLine(182, 38, 8, tagInk);
    d.drawFastVLine(188, 38, 8, tagInk);
    d.drawFastHLine(182, 38, 7, tagInk);
    d.drawLine(182, 45, 185, 42, tagInk);
    d.drawLine(185, 42, 188, 45, tagInk);
    text(d, count, 194, 39, tagInk);
}

void liveChrome(Display& d, const NoteView& view) {
    const bool live = view.phase == ScreenPhase::recording;
    d.fillCircle(21, 42, 5, live ? rose : rule);
    d.fillCircle(21, 42, 3, live ? coral : amber);
    text(d, live ? "REC" : "SAVING", 32, 39, live ? red : amber);
    text(d, categoryTitle(view.category), live ? 59 : 77, 39, softInk);
    if (live) {
        keyHint(d, 12, "SPACE", "Stop", true);
        keyHint(d, 137, "ENTER", "Bookmark", false);
    }
}
}

void NoteScreen::draw(Display& d, const NoteView& view, uint32_t now, bool redraw) {
    const bool live = view.phase == ScreenPhase::recording;
    const bool inNote = live || view.phase == ScreenPhase::saving;
    const bool changed = !initialized_ || view.phase != phase_ || view.source != source_;
    const bool full = redraw || changed;
    if (live && phase_ != ScreenPhase::recording) {
        waveform_.fill(1);
        lastWave_ = now;
        lastMark_ = now;
        bookmarks_ = 0;
    }
    if (live && view.bookmarks != bookmarks_) lastMark_ = now;
    const bool highlight = live && view.bookmarks > 0 && now - lastMark_ < 450;
    d.startWrite();
    if (full) {
        d.fillScreen(desk);
        paperPanel(d);
        if (inNote) liveChrome(d, view);
        else home(d, view);
    }
    if (full || battery_ != view.battery) header(d, view);
    if (inNote) {
        if (full || seconds_ != view.seconds) {
            char timer[9];
            timeText(view.seconds, timer);
            d.fillRect(16, 52, 204, 31, paper);
            text(d, timer, 15, 52, ink, &lgfx::fonts::FreeMonoBold18pt7b);
        }
        if (full || highlight != markHighlighted_ || bookmarks_ != view.bookmarks) tag(d, view, highlight);
        const bool sample = live && now - lastWave_ >= 90;
        if (sample) {
            std::move(waveform_.begin() + 1, waveform_.end(), waveform_.begin());
            const float normalized = static_cast<float>(std::min(view.level, 32768u)) / 32768.0f;
            waveform_.back() = static_cast<uint8_t>(1 + 7 * std::sqrt(normalized));
            lastWave_ = now;
        }
        if (full || sample) {
            const size_t bars = view.clipped ? 44 : waveform_.size();
            d.fillRect(15, 87, 210, 17, paper);
            for (size_t index = 0; index < bars; ++index) {
                const uint8_t amplitude = waveform_[waveform_.size() - bars + index];
                d.fillRect(16 + index * 4, 95 - amplitude, 2, amplitude * 2,
                           amplitude > 1 ? (live ? coral : green) : rule);
            }
            if (view.clipped) text(d, "CLIP", 196, 92, red);
        }
    }
    d.endWrite();
    initialized_ = true;
    phase_ = view.phase;
    source_ = view.source;
    battery_ = view.battery;
    seconds_ = view.seconds;
    bookmarks_ = view.bookmarks;
    markHighlighted_ = highlight;
}
}
