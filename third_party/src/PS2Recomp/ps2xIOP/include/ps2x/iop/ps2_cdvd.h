#pragma once

#include <array>
#include <cstdint>

namespace ps2x::iop
{
    // Retail drive identity replies, shared by the EE and IOP cdvd libraries.
    inline constexpr char kCdModel[16] = "SCPH-39001";
    inline constexpr std::array<uint8_t, 8> kCdConsoleId{};

    bool formatPs2ClockJst(int64_t unixSeconds, uint8_t out8[8]);
}
