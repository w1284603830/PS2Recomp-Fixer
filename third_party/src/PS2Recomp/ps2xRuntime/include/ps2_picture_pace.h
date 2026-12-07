#pragma once
// Adapted from exoteric33/ps2-native-recomp at f6d3068 (MIT).

#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>

namespace ps2pace {

enum class Sign { Flip, Copy };

struct Setting {
    int every = 0;  // refreshes per picture (1 = off), 0 when the text is not a setting
    Sign sign = Sign::Flip;
};

// Reads a setting's value: "30", "30 flip", "30 copy", "20", "15", "60", "off".
inline Setting parseSetting(std::string text) {
    Setting out;
    std::string word;
    for (char c : text) word += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    while (!word.empty() && (word.back() == ' ' || word.back() == '\t' || word.back() == '\r')) word.pop_back();
    while (!word.empty() && (word.front() == ' ' || word.front() == '\t')) word.erase(word.begin());
    if (const std::size_t space = word.find_first_of(" \t"); space != std::string::npos) {
        std::string method = word.substr(space);
        while (!method.empty() && (method.front() == ' ' || method.front() == '\t')) method.erase(method.begin());
        if (method == "copy") out.sign = Sign::Copy;
        else if (method != "flip") return {};
        word.resize(space);
    }
    if (word == "off" || word == "no" || word == "none" || word == "0" || word == "60" || word == "50") out.every = 1;
    else if (word == "30" || word == "25") out.every = 2;
    else if (word == "20") out.every = 3;
    else if (word == "15") out.every = 4;
    else return {};
    return out;
}

// The refreshes per picture of a setting (1 = off), or 0 when the text is not a setting.
inline int parse(std::string text) { return parseSetting(std::move(text)).every; }

inline Setting readSettingFromEnv() {
    const char *value = std::getenv("PS2_PACE");
    if (!value || !*value) value = std::getenv("DOD_PACE");
    const Setting setting = value ? parseSetting(value) : Setting{};
    return setting.every ? setting : Setting{1, Sign::Flip};
}

// FRAME and DISPFB both encode the buffer base in bits 0..8, in units of 2048 words.
inline bool intoShown(std::uint64_t frame, std::uint64_t pmode, std::uint64_t dispfb1, std::uint64_t dispfb2) {
    const std::uint64_t fbp = frame & 0x1FFu;
    return ((pmode & 1u) && (dispfb1 & 0x1FFu) == fbp) || ((pmode & 2u) && (dispfb2 & 0x1FFu) == fbp);
}

// Bypass holds while the IPU is decoding and for the short gap between film pictures.
inline constexpr std::uint64_t kFilmRefreshes = 4;

// The rule of the hold, fed with the refresh count (vertical blanks since power-on) at every new picture.
struct Hold {
    int every = 1;              // refreshes per picture the game is held to; 1 = off
    bool have_last = false;
    std::uint64_t last = 0;     // the refresh the last picture counts for: when it was shown, or when a hold ended
    std::uint64_t film_until = 0;  // no hold before this refresh: the decoder was busy at or after film_until - kFilmRefreshes

    // The video decoder was given work in refresh `frame` (noted once a refresh, from the kernel's vertical blank).
    void decoder(std::uint64_t frame) { film_until = frame + kFilmRefreshes; }

    // A new picture at refresh `frame`. Returns the refresh until which the game is held (it runs again at that vertical
    // blank), or 0 when it is not held. A second change in the same refresh (DISPFB1 and DISPFB2, or a write while a hold still
    // runs) belongs to the same picture.
    std::uint64_t picture(std::uint64_t frame) {
        if (have_last && frame <= last) return 0;
        if (every > 1 && have_last && frame >= film_until && frame < last + static_cast<std::uint64_t>(every)) {
            last += static_cast<std::uint64_t>(every);
            return last;
        }
        have_last = true;
        last = frame;
        return 0;
    }

    // The copy sign (intoShown) in refresh `frame`: the game is copying a finished picture into the shown buffer, which the TV shows
    // from the next vertical blank on, where a swapping game would have changed DISPFB. So it counts for frame + 1. Fed with `frame`
    // itself, a game held until vertical blank V copies its next picture in refresh V, which the rule above would take for the picture
    // the hold already counted at V: never held again, and still a picture every refresh (tests/pace_copy.cpp).
    std::uint64_t copied(std::uint64_t frame) { return picture(frame + 1); }
};

// Counters for the end-of-run line of every game (cheap: touched only when the shown buffer changes and once a refresh).
struct Count {
    std::uint64_t refreshes = 0;   // vertical blanks of this run
    std::uint64_t pictures = 0;    // refreshes in which the shown buffer changed
    std::uint64_t holds = 0;
    std::uint64_t gaps[4] = {};    // refreshes between two pictures: 1, 2, 3, 4 or more
    bool have_seen = false;
    std::uint64_t seen = 0;        // the refresh of the last picture counted

    void picture(std::uint64_t frame) {
        if (have_seen && frame == seen) return;
        if (have_seen && frame > seen) ++gaps[frame - seen >= 4 ? 3 : frame - seen - 1];
        have_seen = true;
        seen = frame;
        ++pictures;
    }
};

}  // namespace ps2pace
