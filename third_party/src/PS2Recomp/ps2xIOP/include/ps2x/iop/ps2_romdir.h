#pragma once

// Diagnostic parser for PS2 IOP reboot images (IOPRP*.IMG / DNAS*.IMG):
// inspects the ROMDIR file table and optional IOPBTCONF boot list without
// executing any module inside the image.
// Ported from exoteric33/ps2-native-recomp (MIT); ROMDIR format follows ps2sdk romimg (AFL-2.0).

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop::romdir
{
    struct File
    {
        std::string name;
        uint32_t offset = 0u;
        uint32_t size = 0u;
        bool module = false; // payload begins with "\x7fELF" (IRX module)
    };

    struct Image
    {
        bool ok = false;                // valid ROMDIR located and all file spans lie inside the image
        std::string problem;            // concise diagnostic when !ok
        std::vector<File> files;        // in ROMDIR order (including RESET, ROMDIR, EXTINFO)
        bool hasBootList = false;       // true when IOPBTCONF is present
        std::vector<std::string> boot;  // module names in boot order (directives/comments excluded)
    };

    [[nodiscard]] Image parse(const uint8_t *data, size_t size);

    // True when a ROM module name corresponds to a Sony IOP system module
    // provided natively by the runtime/IOP kernel.
    [[nodiscard]] bool stoodIn(std::string_view name);

    // Multi-line summary (each line prefixed with "[sif] " and ending with '\n')
    // listing modules, sizes, native stand-in status, and IOPBTCONF entries.
    [[nodiscard]] std::string describe(const Image &image, std::string_view path);
}
