#pragma once
// Adapted from exoteric33/ps2-native-recomp at f6d3068 (MIT).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace ps2stick {

// Stretch a circular gate along the input direction, keeping the original axis endpoints.
inline void toBytes(int vx, int vy, std::uint8_t &x, std::uint8_t &y) {
    const int m = std::max(std::abs(vx), std::abs(vy));
    const double scale = m ? std::min(std::hypot(static_cast<double>(vx), static_cast<double>(vy)), 32768.0) / m : 1.0;
    const auto byte = [scale](int v) {
        const long s = std::clamp(std::lround(v * scale), -32768L, 32767L);
        return static_cast<std::uint8_t>((s + 32768) >> 8);
    };
    x = byte(vx);
    y = byte(vy);
}

inline void toBytesLinear(int vx, int vy, std::uint8_t &x, std::uint8_t &y) {
    x = static_cast<std::uint8_t>((std::clamp(vx, -32768, 32767) + 32768) >> 8);
    y = static_cast<std::uint8_t>((std::clamp(vy, -32768, 32767) + 32768) >> 8);
}

inline bool squareMappingEnabled() {
    const char *value = std::getenv("PS2_STICK_SQUARE");
    if (!value || !*value) value = std::getenv("DOD_STICK_SQUARE");
    return !(value && value[0] == '0' && value[1] == '\0');
}

inline void mapPair(int vx, int vy, std::uint8_t &x, std::uint8_t &y, bool square) {
    if (square) toBytes(vx, vy, x, y);
    else toBytesLinear(vx, vy, x, y);
}

inline int floatAxisToS16(float v) {
    v = std::clamp(v, -1.0f, 1.0f);
    return static_cast<int>(std::lround(v * (v < 0 ? 32768.0f : 32767.0f)));
}

}  // namespace ps2stick
