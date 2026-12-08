// ISO9660 directory and DVD9 layout adapted from exoteric33/ps2-native-recomp 02c8c22 (MIT).
// Sector layouts follow ECMA-119, ECMA-130/CD-ROM XA and the CISO v1/v2 specification.
#include "ps2x/iop/ps2_disc_image.h"
#include "chd_reader.h"
#include "chd_inflate.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <iterator>
#include <list>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ps2x::iop
{
namespace
{
    using disc_detail::DiscFile;
    constexpr uint32_t kSector = Ps2DiscImage::kSectorSize;
    constexpr uint32_t kRawSector = 2352;
    constexpr uint32_t kChdFrame = 2448;
    constexpr uint32_t kMaxDirectory = 16u << 20;
    constexpr std::string_view kSpace = " \t\r\n\v\f";

    uint32_t le32(const uint8_t *p)
    {
        return uint32_t{p[0]} | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24);
    }

    std::string_view trimmed(std::string_view s)
    {
        const auto first = s.find_first_not_of(kSpace);
        return first == s.npos ? std::string_view{} : s.substr(first, s.find_last_not_of(kSpace) - first + 1);
    }

    std::string upper(std::string_view s)
    {
        std::string result(s);
        for (char &c : result)
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        return result;
    }

    std::string isoKey(std::string_view path)
    {
        std::string key = upper(trimmed(path));
        std::replace(key.begin(), key.end(), '\\', '/');
        std::string_view name(key);
        if (name.starts_with("CDROM0:")) name.remove_prefix(7);
        else if (name.starts_with("CDROM:")) name.remove_prefix(6);
        name = trimmed(name);
        while (name.starts_with('/')) name.remove_prefix(1);
        const auto version = name.rfind(';');
        if (version != name.npos && version + 1 < name.size() &&
            name.find_first_not_of("0123456789", version + 1) == name.npos)
            name = name.substr(0, version);
        return std::string(name);
    }

    unsigned rawMode(const uint8_t *p)
    {
        static constexpr uint8_t sync[] = {0,255,255,255,255,255,255,255,255,255,255,0};
        return std::memcmp(p, sync, sizeof sync) == 0 && (p[15] == 1 || p[15] == 2) ? p[15] : 0;
    }

    unsigned probeMode(DiscFile &file, uint64_t frame)
    {
        std::array<uint8_t, 16> header{};
        return file.read_at(frame * kRawSector, header.data(), header.size()) == header.size() ? rawMode(header.data()) : 0;
    }

    uint32_t number(std::string_view s)
    {
        uint32_t result = 0;
        auto parsed = std::from_chars(s.data(), s.data() + s.size(), result);
        if (parsed.ec != std::errc{} || parsed.ptr != s.data() + s.size())
            throw std::runtime_error("invalid CUE number");
        return result;
    }

    uint64_t cueTime(std::string_view time)
    {
        const auto first = time.find(':'), last = time.rfind(':');
        if (first == last) throw std::runtime_error("invalid CUE time");
        const auto minutes = number(time.substr(0, first));
        const auto seconds = number(time.substr(first + 1, last - first - 1));
        const auto frames = number(time.substr(last + 1));
        if (seconds >= 60 || frames >= 75) throw std::runtime_error("invalid CUE time");
        return (uint64_t{minutes} * 60 + seconds) * 75 + frames;
    }

    struct CueTrack
    {
        size_t file;
        std::string mode;
        std::optional<uint64_t> index0, index1;

        uint32_t stride() const
        {
            if (mode == "MODE1/2352" || mode == "MODE2/2352" || mode == "AUDIO") return kRawSector;
            if (mode == "MODE1/2048" || mode == "MODE2/2048") return kSector;
            throw std::runtime_error("unsupported CUE track mode");
        }
        uint64_t firstIndex() const
        {
            if (!index1 || (index0 && *index0 > *index1)) throw std::runtime_error("invalid CUE track indexes");
            return index0.value_or(*index1);
        }
    };

    struct TrackRange
    {
        uint64_t offset = 0, sectors = 0;
        uint32_t stride = kSector, payload = 0;
    };

    TrackRange openCue(const std::filesystem::path &path, DiscFile &file)
    {
        if (file.size() > (4u << 20)) throw std::runtime_error("CUE sheet is too large");
        std::string text(static_cast<size_t>(file.size()), '\0');
        file.read(0, text.data(), text.size());
        if (text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3);
        std::istringstream lines(std::move(text));
        struct CueFile { std::filesystem::path path; bool binary; };
        std::vector<CueFile> files;
        std::vector<CueTrack> tracks;
        for (std::string line; std::getline(lines, line);)
        {
            std::istringstream fields(line);
            std::string command, arg, value;
            fields >> command;
            command = upper(command);
            if (command == "FILE")
            {
                std::getline(fields, arg);
                const std::string_view rest = trimmed(arg);
                const auto space = rest.find_last_of(kSpace);
                if (space == rest.npos) throw std::runtime_error("invalid CUE FILE");
                auto name = trimmed(rest.substr(0, space));
                if (name.starts_with('"') && name.ends_with('"') && name.size() >= 2)
                    name = name.substr(1, name.size() - 2);
                if (name.empty() || name.find('"') != name.npos) throw std::runtime_error("invalid CUE filename");
                files.push_back({path.parent_path() / std::u8string(name.begin(), name.end()),
                                 upper(rest.substr(space + 1)) == "BINARY"});
            }
            else if (command == "TRACK")
            {
                if (files.empty() || !(fields >> arg >> value) || number(arg) == 0)
                    throw std::runtime_error("invalid CUE TRACK");
                tracks.push_back({files.size() - 1, upper(value), {}, {}});
            }
            else if (command == "INDEX")
            {
                if (tracks.empty() || tracks.back().file + 1 != files.size() || !(fields >> arg >> value))
                    throw std::runtime_error("invalid CUE INDEX");
                if (arg == "00") tracks.back().index0 = cueTime(value);
                if (arg == "01") tracks.back().index1 = cueTime(value);
            }
        }

        const auto data = std::find_if(tracks.begin(), tracks.end(), [](const CueTrack &t){ return t.mode != "AUDIO"; });
        if (data == tracks.end() || !files[data->file].binary) throw std::runtime_error("no supported CUE data track");
        file = DiscFile(files[data->file].path);

        // INDEX times are per FILE. Accumulate bytes at each track's own stride, including stored pregaps.
        uint64_t frame = 0, offset = 0;
        TrackRange range;
        for (auto it = tracks.begin(); it != tracks.end(); ++it)
        {
            if (it->file != data->file) continue;
            const uint32_t stride = it->stride();
            const uint64_t begin = it->firstIndex();
            const auto next = std::next(it);
            const bool last = next == tracks.end() || next->file != it->file;
            const uint64_t available = file.size() - offset;
            const uint64_t end = last ? frame + available / stride : next->firstIndex();
            if (begin < frame || *it->index1 >= end || end - frame > available / stride ||
                (last && available % stride != 0))
                throw std::runtime_error("CUE track range is outside the BIN");
            if (it == data)
                range = {offset + (*it->index1 - frame) * stride, end - *it->index1, stride,
                         stride == kSector ? 0u : (it->mode == "MODE1/2352" ? 16u : 24u)};
            offset += (end - frame) * stride;
            frame = end;
        }
        return range;
    }

    struct CsoIndex
    {
        uint32_t blockSize = 0;
        uint64_t logical = 0;
        uint8_t version = 0, shift = 0;
        std::vector<uint32_t> entries;

        uint64_t offset(size_t i) const { return uint64_t{entries[i] & 0x7fffffffu} << shift; }
        bool stored(size_t i, uint64_t bytes) const
        {
            return version == 2 ? bytes >= blockSize : (entries[i] >> 31) != 0;
        }

        explicit CsoIndex(DiscFile &file)
        {
            uint8_t header[24];
            file.read(0, header, sizeof header);
            version = header[20];
            shift = header[21];
            const uint32_t headerSize = le32(header + 4);
            if (std::memcmp(header, "CISO", 4) || (version != 1 && version != 2) ||
                (headerSize != 24 && !(version == 1 && headerSize == 0)) ||
                (version == 2 && (header[22] || header[23])))
                throw std::runtime_error("unsupported CISO header");
            blockSize = le32(header + 16);
            logical = (uint64_t{le32(header + 12)} << 32) | le32(header + 8);
            if (!logical || logical % kSector || blockSize < kSector || blockSize > (16u << 20) ||
                (blockSize & (blockSize - 1)) || shift > 31)
                throw std::runtime_error("invalid CISO geometry");
            const uint64_t blocks = 1 + (logical - 1) / blockSize;
            if (blocks + 1 > (file.size() - sizeof header) / 4 ||
                blocks > (32u << 20))
                throw std::runtime_error("invalid CISO index size");
            entries.resize(static_cast<size_t>(blocks + 1));
            file.read(sizeof header, entries.data(), entries.size() * 4);
            for (auto &entry : entries)
                entry = le32(reinterpret_cast<const uint8_t *>(&entry));
            if (offset(0) < sizeof header + entries.size() * 4 || offset(entries.size() - 1) > file.size() ||
                (version == 2 && entries.back() >> 31))
                throw std::runtime_error("CISO index is outside the file");
            for (size_t i = 0; i + 1 < entries.size(); ++i)
            {
                if (offset(i + 1) <= offset(i)) throw std::runtime_error("invalid CISO block offsets");
                const uint64_t bytes = offset(i + 1) - offset(i);
                const uint64_t wanted = std::min<uint64_t>(blockSize, logical - uint64_t{i} * blockSize);
                if (stored(i, bytes) && bytes < wanted) throw std::runtime_error("truncated stored CISO block");
                if (!stored(i, bytes) && version == 2 && entries[i] >> 31)
                    throw std::runtime_error("CISO v2 LZ4 blocks are unsupported");
            }
        }

        void decode(DiscFile &file, size_t i, uint8_t *out) const
        {
            const uint64_t start = offset(i), length = offset(i + 1) - start;
            const size_t wanted = static_cast<size_t>(std::min<uint64_t>(blockSize, logical - uint64_t{i} * blockSize));
            if (stored(i, length))
            {
                file.read(start, out, wanted);
                return;
            }
            if (chd_detail::inflate_file(file, start, length, out, blockSize) < wanted)
                throw std::runtime_error("truncated CISO deflate block");
        }
    };
}

std::array<uint8_t, 32> packCdlFile(const DiscFileEntry &entry)
{
    std::array<uint8_t, 32> out{};
    for (unsigned i = 0; i < 4; ++i)
    {
        out[i] = static_cast<uint8_t>(entry.lbn >> (i * 8));
        out[4 + i] = static_cast<uint8_t>(entry.size >> (i * 8));
    }
    std::memcpy(out.data() + 8, entry.identifier.data(), std::min<size_t>(16, entry.identifier.size()));
    const auto &r = entry.recorded;
    const unsigned year = 1900u + r[0];
    out[24] = entry.isDirectory ? 2u : 0u;
    out[25] = r[5]; // second
    out[26] = r[4]; // minute
    out[27] = r[3]; // hour
    out[28] = r[2]; // day
    out[29] = r[1]; // month
    out[30] = static_cast<uint8_t>(year);
    out[31] = static_cast<uint8_t>(year >> 8);
    return out;
}

struct Ps2DiscImage::Impl
{
    std::filesystem::path path;
    DiscFile file;
    DiscContainerFormat format = DiscContainerFormat::Iso2048;
    DiscMediaType media = DiscMediaType::Ps2Dvd;
    TrackRange track;
    std::optional<chd_detail::ChdReader> chd;
    std::optional<CsoIndex> cso;
    uint32_t layer1Start = 0;
    using Index = std::unordered_map<std::string, DiscFileEntry>;
    Index layer0Files_, layer1Files_;

    size_t budget;
    DiscCacheStats stats;
    struct CachedBlock { uint32_t id; std::vector<uint8_t> bytes; };
    std::list<CachedBlock> lru;
    std::unordered_map<uint32_t, decltype(lru)::iterator> byBlock;

    Impl(const std::filesystem::path &source, size_t cacheBudget)
        : path(source), file(path), budget(cacheBudget)
    {
        const auto ext = path.extension().u8string();
        const std::string suffix = upper(std::string(ext.begin(), ext.end()));
        std::array<uint8_t, 8> magic{};
        file.read_at(0, magic.data(), magic.size());
        if (suffix == ".CUE")
        {
            format = DiscContainerFormat::CueBin;
            track = openCue(path, file);
        }
        else if (suffix == ".CHD" || !std::memcmp(magic.data(), "MComprHD", 8))
        {
            format = DiscContainerFormat::Chd;
            chd.emplace(file);
            track.sectors = chd->sectorCount();
            if (chd->isCd()) media = DiscMediaType::Ps2Cd;
        }
        else if (suffix == ".CSO" || !std::memcmp(magic.data(), "CISO", 4))
        {
            format = DiscContainerFormat::Cso;
            cso.emplace(file);
            track.sectors = cso->logical / kSector;
        }
        else
        {
            const unsigned mode = suffix == ".BIN" ? probeMode(file, 16) : 0;
            if (mode)
            {
                format = DiscContainerFormat::Bin2352;
                track.stride = kRawSector;
                track.payload = mode == 1 ? 16 : 24;
            }
            if (file.size() % track.stride) throw std::runtime_error("partial sector at the end of the disc");
            track.sectors = file.size() / track.stride;
            if (mode && !probeMode(file, track.sectors - 1))
            {
                // A bare BIN can end in audio. Locate the end of the first contiguous data track.
                uint64_t lo = 17, hi = track.sectors;
                while (lo < hi)
                {
                    const uint64_t mid = lo + (hi - lo) / 2;
                    if (probeMode(file, mid)) lo = mid + 1;
                    else hi = mid;
                }
                track.sectors = lo;
            }
        }
        if (!track.sectors || track.sectors > uint64_t{UINT32_MAX} + 1)
            throw std::runtime_error("invalid disc sector count");
        if (track.stride == kRawSector) media = DiscMediaType::Ps2Cd;
        indexDisc();
    }

    const std::vector<uint8_t> &block(uint32_t id)
    {
        if (chd) id = chd->resolveHunk(id);
        auto it = byBlock.find(id);
        if (it != byBlock.end())
        {
            ++stats.hits;
            lru.splice(lru.begin(), lru, it->second);
            return it->second->bytes;
        }

        ++stats.misses;
        std::vector<uint8_t> bytes(chd ? chd->hunkBytes() : cso->blockSize);
        if (chd) chd->decodeHunk(id, bytes.data());
        else cso->decode(file, id, bytes.data());

        lru.push_front({id, std::move(bytes)});
        try { byBlock.emplace(id, lru.begin()); }
        catch (...) { lru.pop_front(); throw; }
        stats.cachedBytes += lru.front().bytes.size();
        while (stats.cachedBytes > budget && lru.size() > 1)
        {
            const auto &old = lru.back();
            stats.cachedBytes -= old.bytes.size();
            byBlock.erase(old.id);
            lru.pop_back();
            ++stats.evictions;
        }
        stats.cachedEntries = lru.size();
        return lru.front().bytes;
    }

    void read(uint32_t lbn, uint32_t count, uint8_t *dst)
    {
        if (uint64_t{lbn} + count > track.sectors || uint64_t{count} * kSector > SIZE_MAX || (count && !dst))
            throw std::runtime_error("sector read outside the disc or destination");
        if (!count) return;
        if (!chd && !cso)
        {
            uint64_t offset = track.offset + uint64_t{lbn} * track.stride;
            if (track.stride == kSector)
            {
                file.read(offset, dst, size_t{count} * kSector);
                return;
            }
            if (count == 1)
            {
                file.read(offset + track.payload, dst, kSector);
                return;
            }
            std::array<uint8_t, 16 * kRawSector> raw;
            while (count)
            {
                const auto n = std::min(count, 16u);
                file.read(offset, raw.data(), n * kRawSector);
                for (uint32_t i = 0; i < n; ++i)
                    std::memcpy(dst + i * kSector, raw.data() + i * kRawSector + track.payload, kSector);
                dst += n * kSector;
                offset += n * kRawSector;
                count -= n;
            }
            return;
        }

        const uint32_t unit = chd ? chd->hunkBytes() : cso->blockSize;
        if (chd && chd->isCd())
        {
            uint64_t frame = chd->firstFrame() + lbn;
            const uint32_t framesPerHunk = unit / kChdFrame;
            while (count)
            {
                const auto &hunk = block(static_cast<uint32_t>(frame / framesPerHunk));
                const auto within = static_cast<uint32_t>(frame % framesPerHunk);
                const auto n = std::min(count, framesPerHunk - within);
                for (uint32_t i = 0; i < n; ++i)
                    std::memcpy(dst + i * kSector, chd->userData(hunk.data() + (within + i) * kChdFrame), kSector);
                dst += n * kSector;
                frame += n;
                count -= n;
            }
            return;
        }

        uint64_t pos = uint64_t{lbn} * kSector;
        size_t left = size_t{count} * kSector;
        while (left)
        {
            const auto &data = block(static_cast<uint32_t>(pos / unit));
            const size_t within = static_cast<size_t>(pos % unit);
            const size_t n = std::min(left, data.size() - within);
            std::memcpy(dst, data.data() + within, n);
            dst += n;
            pos += n;
            left -= n;
        }
    }

    void walk(Index &files, std::unordered_set<uint64_t> &seen, uint32_t base, uint32_t dir,
              uint32_t size, const std::string &prefix, unsigned depth)
    {
        if (depth > 16 || size < 34 || size > kMaxDirectory) return;
        const uint64_t start = uint64_t{base} + dir;
        const uint32_t sectors = (size + kSector - 1) / kSector;
        if (start + sectors > track.sectors || !seen.insert(start).second) return;

        // ECMA-119 records cannot straddle a logical sector. Damage in one sector does not hide later siblings.
        std::array<uint8_t, kSector> data;
        for (uint32_t s = 0; s < sectors; ++s)
        {
            read(static_cast<uint32_t>(start + s), 1, data.data());
            const size_t end = std::min(kSector, size - s * kSector);
            for (size_t off = 0; off < end;)
            {
                const auto *record = data.data() + off;
                const uint8_t length = record[0];
                if (!length || off + length > end) break;
                off += length;
                if (length < 34) continue;
                const uint8_t nameLen = record[32];
                if (!nameLen || 33u + nameLen > length || (nameLen == 1 && record[33] <= 1)) continue;
                const std::string_view name(reinterpret_cast<const char *>(record + 33), nameLen);
                if (name.find_first_of("/\\") != name.npos || name.find('\0') != name.npos) continue;
                const std::string leaf = isoKey(name);
                if (leaf.empty()) continue;
                const std::string key = prefix.empty() ? leaf : prefix + '/' + leaf;
                const uint32_t lba = le32(record + 2), bytes = le32(record + 10);
                const uint64_t absolute = uint64_t{base} + lba;
                if (absolute > UINT32_MAX) continue;
                const bool dirFlag = (record[25] & 2) != 0;
                DiscFileEntry entry{static_cast<uint32_t>(absolute), bytes, dirFlag, std::string(name), {}};
                std::copy_n(record + 18, entry.recorded.size(), entry.recorded.begin());
                files.try_emplace(key, std::move(entry));
                if (dirFlag) walk(files, seen, base, lba, bytes, key, depth + 1);
            }
        }
    }

    void indexLayer(Index &files, const uint8_t *pvd, uint32_t base)
    {
        const uint32_t root = le32(pvd + 158);
        uint32_t size = le32(pvd + 166);
        if (size < 34 && uint64_t{base} + root < track.sectors)
        {
            std::array<uint8_t, kSector> self;
            read(base + root, 1, self.data());
            if (self[0] >= 34 && le32(self.data() + 2) == root && self[32] == 1 && self[33] == 0)
                size = le32(self.data() + 10);
        }
        std::unordered_set<uint64_t> seen;
        walk(files, seen, base, root, size, {}, 0);
    }

    void indexDisc()
    {
        if (track.sectors <= 16) return;
        std::array<uint8_t, kSector> pvd;
        read(16, 1, pvd.data());
        auto valid = [&pvd] { return pvd[0] == 1 && !std::memcmp(pvd.data() + 1, "CD001", 5); };
        if (!valid()) return;
        if (!std::memcmp(pvd.data() + 1024, "CD-XA001", 8)) media = DiscMediaType::Ps2Cd;
        const uint64_t volume = le32(pvd.data() + 80);
        indexLayer(layer0Files_, pvd.data(), 0);
        if (volume < 32) return;
        const uint64_t end = std::min(volume + 64, track.sectors);
        for (uint64_t s = volume; s < end; ++s)
        {
            read(static_cast<uint32_t>(s), 1, pvd.data());
            if (valid())
            {
                layer1Start = static_cast<uint32_t>(s - 16);
                indexLayer(layer1Files_, pvd.data(), layer1Start);
                break;
            }
        }
    }
};

Ps2DiscImage::Ps2DiscImage() = default;
Ps2DiscImage::~Ps2DiscImage() = default;

bool Ps2DiscImage::open(const std::filesystem::path &path, size_t budget, std::string *errorOut)
{
    try
    {
        std::lock_guard lock(mutex_);
        auto previous = std::move(image_);
        const auto source = path; // May be in the previous image.
        previous.reset();
        image_ = std::make_unique<Impl>(source, budget);
        if (errorOut) errorOut->clear();
        return true;
    }
    catch (const std::exception &e)
    {
        if (errorOut) { try { *errorOut = e.what(); } catch (...) { errorOut->clear(); } }
    }
    catch (...)
    {
        if (errorOut) { try { *errorOut = "disc open failed"; } catch (...) { errorOut->clear(); } }
    }
    return false;
}

void Ps2DiscImage::close() { std::lock_guard lock(mutex_); image_.reset(); }
bool Ps2DiscImage::isOpen() const { std::lock_guard lock(mutex_); return image_ != nullptr; }
const std::filesystem::path &Ps2DiscImage::path() const
{
    static const std::filesystem::path empty;
    std::lock_guard lock(mutex_);
    return image_ ? image_->path : empty;
}
DiscContainerFormat Ps2DiscImage::format() const
{
    std::lock_guard lock(mutex_);
    return image_ ? image_->format : DiscContainerFormat::None;
}
DiscMediaType Ps2DiscImage::mediaType() const
{
    std::lock_guard lock(mutex_);
    return image_ ? image_->media : DiscMediaType::Unknown;
}
uint64_t Ps2DiscImage::sectorCount() const { std::lock_guard lock(mutex_); return image_ ? image_->track.sectors : 0; }
uint32_t Ps2DiscImage::layer1Start() const { std::lock_guard lock(mutex_); return image_ ? image_->layer1Start : 0; }
size_t Ps2DiscImage::fileCount() const
{
    std::lock_guard lock(mutex_);
    return image_ ? image_->layer0Files_.size() + image_->layer1Files_.size() : 0;
}
DiscCacheStats Ps2DiscImage::cacheStats() const
{
    std::lock_guard lock(mutex_);
    return image_ ? image_->stats : DiscCacheStats{};
}

bool Ps2DiscImage::readSectors(uint32_t lbn, uint32_t count, uint8_t *dst) const
{
    try
    {
        std::lock_guard lock(mutex_);
        if (!image_) return false;
        image_->read(lbn, count, dst);
        return true;
    }
    catch (...) { return false; }
}

bool Ps2DiscImage::findFile(std::string_view path, DiscFileEntry &out, int layer) const
{
    try
    {
        std::lock_guard lock(mutex_);
        if (!image_) return false;
        const std::string key = isoKey(path);
        const auto *first = &image_->layer0Files_, *second = &image_->layer1Files_;
        if (layer != 0) std::swap(first, second);
        for (const auto *files : {first, second})
        {
            auto it = files->find(key);
            if (it != files->end()) { out = it->second; return true; }
        }
    }
    catch (...) {}
    return false;
}
} // namespace ps2x::iop
