// Raw PS2 card protocol/storage adapted from ps2-native-recomp (MIT).
// ECC follows Ross Ridge's public-domain mymc and ps2sdk mcman's McDataChecksum.
#include "ps2x/iop/ps2_mc_card.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace ps2x::iop::mc_card
{
    namespace fs = std::filesystem;
    namespace
    {
        constexpr uint8_t kPop4[16] = {0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4};
        constexpr unsigned bits(uint8_t v) { return kPop4[v & 15] + kPop4[v >> 4]; }
        struct EccTables
        {
            uint8_t odd[256]{}, column[256]{};
            constexpr EccTables()
            {
                constexpr uint8_t masks[] = {0x55, 0x33, 0x0F, 0, 0xAA, 0xCC, 0xF0};
                for (unsigned b = 0; b < 256; ++b)
                {
                    odd[b] = bits(static_cast<uint8_t>(b)) & 1u;
                    for (unsigned i = 0; i < 7; ++i)
                        column[b] |= static_cast<uint8_t>((bits(static_cast<uint8_t>(b & masks[i])) & 1u) << i);
                }
            }
        };
        constexpr EccTables kEcc{};

        bool option(const char *name, std::string_view value)
        {
            const char *env = std::getenv(name);
            return env && env == value;
        }

        class CardFileLock
        {
        public:
            CardFileLock() = default;
            CardFileLock(const CardFileLock &) = delete;
            CardFileLock &operator=(const CardFileLock &) = delete;
            bool take(const fs::path &card)
            {
                fs::path file = card;
                file += ".lock";
#ifdef _WIN32
                handle = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
                return handle != INVALID_HANDLE_VALUE;
#else
                fd = ::open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
                return fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) == 0;
#endif
            }
            ~CardFileLock()
            {
#ifdef _WIN32
                if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
#else
                if (fd >= 0) ::close(fd); // Keep the inode so all contenders lock the same file.
#endif
            }
        private:
#ifdef _WIN32
            HANDLE handle = INVALID_HANDLE_VALUE;
#else
            int fd = -1;
#endif
        };

        using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
        File openFile(const fs::path &path, bool exclusiveWrite)
        {
#ifdef _WIN32
            return File(_wfopen(path.c_str(), exclusiveWrite ? L"wbx" : L"rb"), std::fclose);
#else
            return File(std::fopen(path.c_str(), exclusiveWrite ? "wbx" : "rb"), std::fclose);
#endif
        }

        void warn(const fs::path &file, const char *message)
        {
            const auto utf8 = file.u8string();
            std::fprintf(stderr, "[mc] %s: %s\n", reinterpret_cast<const char *>(utf8.c_str()), message);
        }

        bool syncFile(std::FILE *file)
        {
            if (std::fflush(file) != 0) return false;
#ifdef _WIN32
            return _commit(_fileno(file)) == 0;
#else
            int result;
            do { result = ::fsync(fileno(file)); } while (result < 0 && errno == EINTR);
            return result == 0;
#endif
        }

        bool publish(const fs::path &temp, const fs::path &path, bool replace)
        {
#ifdef _WIN32
            for (int attempt = 1; ; ++attempt)
            {
                if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0)))
                    return true;
                const auto code = GetLastError();
                if (attempt == 20 || (code != ERROR_SHARING_VIOLATION && code != ERROR_ACCESS_DENIED))
                    return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
#else
            if (replace)
            {
                if (::rename(temp.c_str(), path.c_str()) != 0) return false;
            }
            else
            {
                if (::link(temp.c_str(), path.c_str()) != 0) return false;
                ::unlink(temp.c_str());
            }
            const auto parent = path.parent_path();
            const int dir = ::open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_CLOEXEC);
            if (dir >= 0)
            {
                while (::fsync(dir) < 0 && errno == EINTR) {}
                ::close(dir);
            }
            return true;
#endif
        }

        template <class Writer>
        bool writeAtomic(const fs::path &path, Writer write, bool replace, bool cut = false)
        {
            fs::path temp = path;
            temp += ".tmp";
            auto file = openFile(temp, true);
            // A process cut before publication may have left its stage behind.
            for (unsigned suffix = 1; !file && errno == EEXIST && suffix <= 1000; ++suffix)
            {
                temp = path;
                temp += ".tmp." + std::to_string(suffix);
                file = openFile(temp, true);
            }
            if (!file) return false;
            const bool synced = write(file.get()) && syncFile(file.get());
            const bool closed = std::fclose(file.release()) == 0;
            if (synced && closed)
            {
                if (cut && option("PS2_TEST_CUT_BEFORE_RENAME", "1")) std::_Exit(3);
                if (publish(temp, path, replace)) return true;
            }
            std::error_code ec;
            fs::remove(temp, ec);
            return false;
        }

        using Bytes = std::vector<uint8_t>;
        bool writeImage(const fs::path &file, const Bytes &bytes, bool replace, bool cut = false)
        {
            return writeAtomic(file, [&](std::FILE *f) {
                return std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
            }, replace, cut);
        }

        fs::path beside(const fs::path &file, const std::string &tag)
        {
            fs::path name = file.stem();
            name += "." + tag + ".ps2";
            return file.parent_path() / name;
        }

        fs::path backupDir(const fs::path &file)
        {
            fs::path dir = file.stem();
            dir += ".backups";
            return file.parent_path() / dir;
        }

        // Sort by modification time, then name if two publications have the same timestamp.
        using Backup = std::pair<fs::file_time_type, fs::path>;
        std::vector<Backup> backups(const fs::path &file)
        {
            const auto prefix = (fs::path(file.stem()) += "_").native();
            std::vector<Backup> found;
            std::error_code ec;
            for (fs::directory_iterator it(backupDir(file), ec), end; !ec && it != end; it.increment(ec))
            {
                const auto &p = it->path();
                if (p.extension() != ".ps2" || !p.filename().native().starts_with(prefix)) continue;
                std::error_code error;
                if (!fs::is_regular_file(it->symlink_status(error))) continue;
                const auto time = it->last_write_time(error);
                if (!error) found.emplace_back(time, p);
            }
            std::sort(found.rbegin(), found.rend());
            return found;
        }

        std::string timestamp()
        {
            const auto now = std::chrono::system_clock::now();
            const auto time = std::chrono::system_clock::to_time_t(now);
            std::tm tm{};
#ifdef _WIN32
            gmtime_s(&tm, &time);
#else
            gmtime_r(&time, &tm);
#endif
            char date[32]{};
            std::strftime(date, sizeof(date), "%Y%m%d-%H%M%S", &tm);
            char us[16]{};
            std::snprintf(us, sizeof(us), "-%06lld", static_cast<long long>(
                std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count() % 1000000));
            return std::string(date) + us;
        }

        enum class Status { Missing, Empty, Good, Damaged, Unusable };

        Status inspect(const fs::path &file, Bytes &data, bool writable = false)
        {
            data.clear();
            std::error_code ec;
            const auto status = fs::symlink_status(file, ec);
            if (status.type() == fs::file_type::not_found) return Status::Missing;
            if (ec || !fs::is_regular_file(status)) return Status::Unusable;
#ifdef _WIN32
            if (writable)
            {
                // An application may permit reads but deny replacing the open file.
                HANDLE probe = CreateFileW(file.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (probe == INVALID_HANDLE_VALUE) return Status::Unusable;
                CloseHandle(probe);
                if (GetFileAttributesW(file.c_str()) & FILE_ATTRIBUTE_READONLY) return Status::Unusable;
            }
#else
            (void)writable;
#endif
            const auto size = fs::file_size(file, ec);
            if (ec) return Status::Unusable;
            auto f = openFile(file, false);
            if (!f) return Status::Unusable;
            if (size == 0) return Status::Empty;
            if (size != kCardBytes) return Status::Damaged;
            Bytes bytes(kCardBytes);
            if (std::fread(bytes.data(), 1, bytes.size(), f.get()) != bytes.size() ||
                std::fgetc(f.get()) != EOF || std::ferror(f.get())) return Status::Unusable;
            data.swap(bytes);
            return cardProblem(data.data(), data.size()).empty() ? Status::Good : Status::Damaged;
        }

        // Keep the original in place until its durable quarantine copy and replacement both exist.
        bool quarantine(const fs::path &file)
        {
            auto original = openFile(file, false);
            if (!original) return false;
            const auto aside = beside(file, "damaged-" + timestamp());
            return writeAtomic(aside, [&](std::FILE *out) {
                std::array<uint8_t, 16384> block;
                for (;;)
                {
                    const auto count = std::fread(block.data(), 1, block.size(), original.get());
                    if (std::fwrite(block.data(), 1, count, out) != count) return false;
                    if (count < block.size()) return std::feof(original.get()) && !std::ferror(original.get());
                }
            }, false);
        }

        std::chrono::seconds backupInterval()
        {
            if (const char *text = std::getenv("PS2_MC_BACKUP_INTERVAL_SEC"))
            {
                const char *end = text + std::strlen(text);
                int value = 0;
                const auto parsed = std::from_chars(text, end, value);
                if (parsed.ec == std::errc{} && parsed.ptr == end && value >= 0)
                    return std::chrono::seconds(value);
            }
            return std::chrono::seconds(900);
        }

        enum class BackupResult { Kept, NoValidPreimage, Failed };

        BackupResult backUp(const fs::path &file)
        {
            Bytes current;
            const auto state = inspect(file, current);
            if (state == Status::Missing || state == Status::Empty || state == Status::Damaged) return BackupResult::NoValidPreimage;
            if (state != Status::Good) return BackupResult::Failed;
            auto copies = backups(file);
            Bytes latest;
            if (copies.empty() || inspect(copies.front().second, latest) != Status::Good || latest != current)
            {
                std::error_code ec;
                fs::create_directories(backupDir(file), ec);
                if (ec) return BackupResult::Failed;
                auto name = file.stem();
                name += "_" + timestamp() + ".ps2";
                if (!writeImage(backupDir(file) / name, current, false)) return BackupResult::Failed;
                copies = backups(file);
            }
            for (size_t i = 10; i < copies.size(); ++i)
            {
                std::error_code ec;
                fs::remove(copies[i].second, ec);
                if (ec) return BackupResult::Failed;
            }
            return BackupResult::Kept;
        }

        bool lockBriefly(std::unique_lock<std::mutex> &lock)
        {
            for (int i = 0; i < 20; ++i)
            {
                if (lock.try_lock()) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return false;
        }
    }

    void chunkEcc(const uint8_t *chunk, uint8_t *ecc)
    {
        uint8_t column = 0x77, line0 = 0x7F, line1 = 0x7F;
        for (unsigned i = 0; i < 128; ++i)
        {
            column ^= kEcc.column[chunk[i]];
            if (kEcc.odd[chunk[i]])
            {
                line0 ^= static_cast<uint8_t>(~i);
                line1 ^= static_cast<uint8_t>(i);
            }
        }
        ecc[0] = column;
        ecc[1] = line0 & 0x7F;
        ecc[2] = line1 & 0x7F;
    }

    void pageEcc(const uint8_t *page, uint8_t *spare)
    {
        for (unsigned i = 0; i < 4; ++i) chunkEcc(page + i * 128, spare + i * 3);
        std::fill_n(spare + 12, 4, uint8_t{0});
    }

    bool chunkReadable(const uint8_t *chunk, const uint8_t *stored)
    {
        uint8_t ecc[3];
        chunkEcc(chunk, ecc);
        const uint8_t col = ecc[0] ^ stored[0], lo = ecc[1] ^ stored[1], hi = ecc[2] ^ stored[2];
        if (bits(col) + bits(lo) + bits(hi) <= 1) return true;
        // A single data error flips exactly one member of every complementary parity pair.
        return !(col & 0x88) && !(lo & 0x80) && !(hi & 0x80) &&
               (lo ^ hi) == 0x7F && ((col >> 4) ^ (col & 7)) == 7;
    }

    std::string cardProblem(const uint8_t *data, size_t size)
    {
        if (!data || size != kCardBytes) return "expected " + std::to_string(kCardBytes) + " card bytes";
        for (size_t page = 0; page < kPages; ++page)
        {
            const uint8_t *p = data + page * kPageBytes, *spare = p + kPageDataBytes;
            if (spare[15] == 0xFF) continue;
            for (unsigned i = 0; i < 4; ++i)
                if (!chunkReadable(p + i * 128, spare + i * 3)) return "unreadable ECC on page " + std::to_string(page);
        }
        if (data[kPageBytes - 1] != 0xFF)
        {
            constexpr char magic[] = "Sony PS2 Memory Card Format ";
            constexpr uint8_t geometry[] = {0, 2, 2, 0, 16, 0};
            constexpr uint8_t clusters[] = {0, 0x20, 0, 0};
            if (std::memcmp(data, magic, sizeof(magic) - 1) || std::memcmp(data + 40, geometry, sizeof(geometry)) ||
                std::memcmp(data + 48, clusters, sizeof(clusters))) return "invalid 8 MiB card superblock";
        }
        return {};
    }

    struct RawMemoryCard::State
    {
        CardFileLock namedLock, freshLock;
        fs::path path;
        Bytes data;
        Usage usage;
        bool dirty = false, warned = false, backedUp = false;
        unsigned quiet = 0;
        std::chrono::steady_clock::time_point lastBackup;
    };

    RawMemoryCard::RawMemoryCard() = default;
    RawMemoryCard::~RawMemoryCard() { close(); }

    bool RawMemoryCard::open(const fs::path &path)
    {
        std::lock_guard lock(m_mutex);
        if (!flushLocked()) return false;
        m_state.reset();
        if (path.empty()) return false;
        std::error_code ec;
        const auto named = fs::absolute(path, ec);
        if (ec) return false;
        fs::create_directories(named.parent_path(), ec);
        if (ec) { warn(named, "cannot open card directory; slot empty"); return false; }
        auto state = std::make_unique<State>();
        if (!state->namedLock.take(named))
        {
            warn(named, "cannot acquire exclusive card lock; slot empty");
            return false;
        }
        state->path = named;
        auto status = inspect(named, state->data, true);
        if (status == Status::Damaged || status == Status::Empty)
        {
            const auto copies = backups(named);
            if (status == Status::Empty && !copies.empty()) status = Status::Damaged;
            if (status == Status::Damaged)
            {
                Bytes restored;
                for (const auto &copy : copies)
                {
                    if (inspect(copy.second, restored) != Status::Good) continue;
                    if (!quarantine(named))
                    {
                        warn(named, "could not preserve damaged original");
                        status = Status::Unusable;
                        break;
                    }
                    state->dirty = !writeImage(named, restored, true, true);
                    warn(named, state->dirty ? "quarantined original; recovered image pending publication"
                                             : "damaged original quarantined; restored a verified backup");
                    state->data.swap(restored);
                    status = Status::Good;
                    break;
                }
                if (status == Status::Damaged && state->data.size() == kCardBytes && quarantine(named))
                {
                    warn(named, "unreadable pages preserved in quarantine; mounting original image");
                    status = Status::Good;
                }
            }
        }
        if (status == Status::Damaged || status == Status::Unusable)
        {
            state->path = beside(named, "fresh");
            warn(named, "cannot mount original; checking sibling fresh card");
            if (!state->freshLock.take(state->path))
            {
                warn(state->path, "cannot acquire exclusive card lock; slot empty");
                return false;
            }
            status = inspect(state->path, state->data, true);
            if (status == Status::Damaged || status == Status::Unusable ||
                (status == Status::Empty && !backups(state->path).empty()))
            {
                warn(state->path, "unusable fresh card; slot empty");
                return false;
            }
        }
        if (status != Status::Good) state->data.assign(kCardBytes, 0xFF);
        m_state = std::move(state);
        return true;
    }

    bool RawMemoryCard::flushLocked()
    {
        if (!m_state || !m_state->dirty) return true;
        auto &s = *m_state;
        const auto issue = cardProblem(s.data.data(), s.data.size());
        const bool must = !issue.empty();
        if (must && !s.warned)
        {
            warn(s.path, issue.c_str());
            s.warned = true;
        }
        const auto now = std::chrono::steady_clock::now();
        if (must || (!option("PS2_MC_BACKUP", "0") && (!s.backedUp || now - s.lastBackup >= backupInterval())))
        {
            const auto result = backUp(s.path);
            if (result == BackupResult::Failed)
            {
                warn(s.path, "backup failed; keeping previous file and pending writes");
                return false;
            }
            s.lastBackup = now;
            s.backedUp = result == BackupResult::Kept;
        }
        if (!writeImage(s.path, s.data, true, true))
        {
            warn(s.path, "atomic publication failed; keeping pending writes");
            return false;
        }
        s.dirty = false;
        return true;
    }

    bool RawMemoryCard::flush(bool hurry)
    {
        std::unique_lock lock(m_mutex, std::defer_lock);
        if (!hurry) lock.lock();
        else if (!lockBriefly(lock)) return false;
        return flushLocked();
    }

    void RawMemoryCard::tick()
    {
        std::lock_guard lock(m_mutex);
        if (m_state && m_state->dirty && ++m_state->quiet >= 50)
        {
            m_state->quiet = 0;
            flushLocked();
        }
    }

    bool RawMemoryCard::saveAfterCrash(fs::path *outPath)
    {
        std::unique_lock lock(m_mutex, std::defer_lock);
        if (!lockBriefly(lock) || !m_state || !m_state->dirty) return false;
        const auto crash = beside(m_state->path, "crash");
        CardFileLock guard;
        if (!guard.take(crash) || !writeImage(crash, m_state->data, true)) return false;
        if (outPath) *outPath = crash;
        return true;
    }

    bool RawMemoryCard::close(bool flushPending)
    {
        std::lock_guard lock(m_mutex);
        if (flushPending && !flushLocked()) return false;
        m_state.reset();
        return true;
    }

    bool RawMemoryCard::present() const
    {
        std::lock_guard lock(m_mutex);
        return m_state != nullptr;
    }

    size_t RawMemoryCard::readBytes(size_t address, uint8_t *out, size_t count)
    {
        std::lock_guard lock(m_mutex);
        if (!m_state || !out || !count || address >= kCardBytes) return 0;
        count = std::min(count, kCardBytes - address);
        std::memcpy(out, m_state->data.data() + address, count);
        ++m_state->usage.reads;
        return count;
    }

    size_t RawMemoryCard::writeBytes(size_t address, const uint8_t *data, size_t count)
    {
        std::lock_guard lock(m_mutex);
        if (!m_state || !data || !count || address >= kCardBytes) return 0;
        count = std::min(count, kCardBytes - address);
        std::memcpy(m_state->data.data() + address, data, count);
        ++m_state->usage.writes;
        m_state->dirty = true;
        m_state->quiet = 0;
        return count;
    }

    bool RawMemoryCard::eraseBlock(uint32_t page)
    {
        std::lock_guard lock(m_mutex);
        if (!m_state || page >= kPages) return false;
        const auto start = (page / kBlockPages) * kBlockPages * kPageBytes;
        std::fill_n(m_state->data.begin() + start, kPageBytes * kBlockPages, uint8_t{0xFF});
        ++m_state->usage.erases;
        m_state->dirty = true;
        m_state->quiet = 0;
        return true;
    }

    std::vector<uint8_t> RawMemoryCard::snapshot() const
    {
        std::lock_guard lock(m_mutex);
        return m_state ? m_state->data : Bytes{};
    }

    Usage RawMemoryCard::usage() const
    {
        std::lock_guard lock(m_mutex);
        return m_state ? m_state->usage : Usage{};
    }
}
