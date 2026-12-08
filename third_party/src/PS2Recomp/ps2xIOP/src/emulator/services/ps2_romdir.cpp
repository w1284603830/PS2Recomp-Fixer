// IOPRP ROMDIR diagnostic parser (see ps2_romdir.h).
// Ported from exoteric33/ps2-native-recomp f6d3068 (MIT, docs/licenses/ps2-native-recomp-MIT.txt); the ROMDIR
// format follows ps2sdk romimg (AFL-2.0).
#include "ps2x/iop/ps2_romdir.h"

#include <algorithm>
#include <cstring>
#include <iterator>

namespace ps2x::iop::romdir
{
    namespace
    {
        constexpr size_t kEntrySize = 16u;    // 10-byte name, u16 extinfo size, u32 file size
        constexpr size_t kMaxFiles = 1024u;   // real IOPRP images hold ~20 entries

        uint32_t readU32Le(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8u) |
                   (static_cast<uint32_t>(p[2]) << 16u) |
                   (static_cast<uint32_t>(p[3]) << 24u);
        }

        bool nameEquals(const uint8_t *entry, const char *name)
        {
            const size_t length = std::strlen(name);
            if (length > 10u || std::memcmp(entry, name, length) != 0)
                return false;
            for (size_t i = length; i < 10u; ++i)
            {
                if (entry[i] != 0u)
                    return false;
            }
            return true;
        }
    }

    Image parse(const uint8_t *data, size_t size)
    {
        Image out;
        if (!data || size < 2u * kEntrySize)
        {
            out.problem = "too short for a ROM directory (" + std::to_string(size) + " bytes)";
            return out;
        }

        size_t dir = 0u;
        while (dir + 2u * kEntrySize <= size &&
               !(nameEquals(data + dir, "RESET") && nameEquals(data + dir + kEntrySize, "ROMDIR")))
        {
            dir += kEntrySize;
        }
        if (dir + 2u * kEntrySize > size)
        {
            out.problem = "no ROM directory in it (no RESET and ROMDIR entries)";
            return out;
        }

        uint64_t at = 0u;
        for (size_t pos = dir;; pos += kEntrySize)
        {
            if (pos + kEntrySize > size)
            {
                out.problem = "the directory runs to the end of the file without an end mark";
                return out;
            }
            if (data[pos] == 0u)
                break;
            if (out.files.size() == kMaxFiles)
            {
                out.problem = "more than " + std::to_string(kMaxFiles) + " files in the directory";
                return out;
            }

            File f;
            for (size_t i = 0u; i < 10u && data[pos + i] != 0u; ++i)
            {
                const unsigned char ch = data[pos + i];
                if (ch < 0x21u || ch > 0x7Eu)
                {
                    out.problem = "an unreadable file name in the directory";
                    return out;
                }
                f.name.push_back(static_cast<char>(ch));
            }

            f.size = readU32Le(data + pos + 12u);
            if (at > size || static_cast<uint64_t>(f.size) > static_cast<uint64_t>(size) - at)
            {
                out.problem = f.name + " runs past the end of the file (" + std::to_string(size) + " bytes; a cut-short copy?)";
                return out;
            }
            f.offset = static_cast<uint32_t>(at);
            f.module = f.size >= 4u && std::memcmp(data + f.offset, "\x7f" "ELF", 4u) == 0;

            const uint64_t alignedSize = (static_cast<uint64_t>(f.size) + 15ull) & ~15ull;
            if (alignedSize > static_cast<uint64_t>(size) - at && f.size != 0u)
            {
                // Final file may end unpadded at EOF if no subsequent entry uses data past it;
                // clamp cursor advancement safely without overflow.
                at = static_cast<uint64_t>(size);
            }
            else
            {
                at += alignedSize;
            }
            out.files.push_back(std::move(f));
        }

        const auto romdirIt = std::find_if(out.files.begin(), out.files.end(),
                                           [](const File &f) { return f.name == "ROMDIR"; });
        if (romdirIt == out.files.end() || romdirIt->offset != dir)
        {
            out.problem = "its ROMDIR entry does not point at the directory";
            return out;
        }

        out.ok = true;
        for (const File &f : out.files)
        {
            if (f.name != "IOPBTCONF")
                continue;
            out.hasBootList = true;
            std::string line;
            const auto commitLine = [&]()
            {
                const size_t first = line.find_first_not_of(" \t\r");
                const size_t last = line.find_last_not_of(" \t\r");
                if (first != std::string::npos)
                {
                    const std::string entry = line.substr(first, last - first + 1u);
                    if (!entry.empty() && entry[0] != '@' && entry[0] != '!' && entry[0] != '#')
                        out.boot.push_back(entry);
                }
                line.clear();
            };
            for (uint32_t i = 0u; i < f.size && data[f.offset + i] != 0u; ++i)
            {
                const unsigned char ch = data[f.offset + i];
                if (ch == '\n')
                    commitLine();
                else if (ch >= 0x20u && ch < 0x7Fu)
                    line.push_back(static_cast<char>(ch));
                else if (ch == '\t' || ch == '\r')
                    line.push_back(' ');
            }
            commitLine();
            break;
        }
        return out;
    }

    bool stoodIn(std::string_view name)
    {
        static constexpr std::string_view kNativeModules[] = {
            "SYSMEM",    "LOADCORE",  "EXCEPMAN", "INTRMANP", "INTRMANI", "SSBUSC",
            "DMACMAN",   "TIMEMANI",  "TIMRMAN",  "SYSCLIB",  "HEAPLIB",  "EECONF",
            "THREADMAN", "THBASE",    "VBLANK",   "IOMAN",    "MODLOAD",  "ROMDRV",
            "STDIO",     "SIFMAN",    "IGREETING","SIFCMD",   "SIFINIT",  "REBOOT",
            "LOADFILE",  "CDVDMAN",   "CDVDFSV",  "FILEIO",   "SECRMAN",  "EESYNC",
        };
        return std::any_of(std::begin(kNativeModules), std::end(kNativeModules),
                           [&](std::string_view candidate) { return candidate == name; });
    }

    std::string describe(const Image &image, std::string_view path)
    {
        std::string out;
        if (image.files.empty() || !image.ok)
        {
            out = "[sif] the IOP image ";
            out.append(path);
            out += " could not be listed: ";
            out += image.problem.empty() ? "unknown layout" : image.problem;
            out += "\n";
            return out;
        }

        std::string ours;
        std::string others;
        std::string dataFiles;
        int nOurs = 0;
        int nOthers = 0;
        for (const File &f : image.files)
        {
            if (f.name == "RESET" || f.name == "ROMDIR" || f.name == "EXTINFO" || f.name == "IOPBTCONF")
                continue;
            const std::string item = f.name + " " + std::to_string(f.size);
            if (!f.module)
            {
                dataFiles += (dataFiles.empty() ? "" : ", ") + item;
            }
            else if (stoodIn(f.name))
            {
                ours += (ours.empty() ? "" : ", ") + item;
                ++nOurs;
            }
            else
            {
                others += (others.empty() ? "" : ", ") + item;
                ++nOthers;
            }
        }

        out += "[sif] the IOP image ";
        out.append(path);
        out += " holds " + std::to_string(nOurs + nOthers) + " modules (sizes in bytes); " +
               std::to_string(nOurs) + " we stand in for: " + (ours.empty() ? "none" : ours) + "\n";
        out += "[sif]   modules we do not stand in for (not run at the reboot): " +
               (others.empty() ? "none" : others) + "\n";
        if (!dataFiles.empty())
            out += "[sif]   other files in it: " + dataFiles + "\n";
        if (!image.hasBootList)
        {
            out += "[sif]   no boot list (IOPBTCONF) in it: the console's own list starts, with the image's modules in place of the same names\n";
            return out;
        }

        std::string list;
        bool inImageMark = false;
        bool romMark = false;
        for (const std::string &name : image.boot)
        {
            const bool held = std::any_of(image.files.begin(), image.files.end(),
                                          [&](const File &f) { return f.name == name && f.module; });
            list += (list.empty() ? "" : " ") + name;
            if (stoodIn(name))
                continue;
            if (held)
            {
                list += '*';
                inImageMark = true;
            }
            else
            {
                list += '?';
                romMark = true;
            }
        }

        out += "[sif]   its boot list (IOPBTCONF, " + std::to_string(image.boot.size()) + " names): " +
               (list.empty() ? "empty" : list);
        if (inImageMark && romMark)
            out += "  (not started by us; *: in the image, ?: from the console's ROM)";
        else if (inImageMark)
            out += "  (not started by us; *: in the image)";
        else if (romMark)
            out += "  (not started by us; ?: from the console's ROM)";
        out += "\n";
        return out;
    }
}
