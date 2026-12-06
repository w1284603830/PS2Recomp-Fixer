#include "Common.h"
#include "MemoryCard.h"
#include "ps2_host_os.h"
#include "runtime/ps2_path_utf8.h"
#include <cerrno>
#include <charconv>
#include <chrono>
#include <memory>

namespace ps2_stubs
{
    namespace
    {
        constexpr int32_t kMcCmdGetInfo = 0x01;
        constexpr int32_t kMcCmdOpen = 0x02;
        constexpr int32_t kMcCmdClose = 0x03;
        constexpr int32_t kMcCmdSeek = 0x04;
        constexpr int32_t kMcCmdRead = 0x05;
        constexpr int32_t kMcCmdWrite = 0x06;
        constexpr int32_t kMcCmdFlush = 0x0A;
        constexpr int32_t kMcCmdMkdir = 0x0B;
        constexpr int32_t kMcCmdChdir = 0x0C;
        constexpr int32_t kMcCmdGetDir = 0x0D;
        constexpr int32_t kMcCmdSetFileInfo = 0x0E;
        constexpr int32_t kMcCmdDelete = 0x0F;
        constexpr int32_t kMcCmdFormat = 0x10;
        constexpr int32_t kMcCmdUnformat = 0x11;
        constexpr int32_t kMcCmdGetEntSpace = 0x12;
        constexpr int32_t kMcCmdRename = 0x13;

        constexpr int32_t kMcResultSucceed = 0;
        constexpr int32_t kMcResultChangedCard = -1;
        constexpr int32_t kMcResultNoFormat = -2;
        constexpr int32_t kMcResultNoEntry = -4;
        constexpr int32_t kMcResultDeniedPermit = -5;
        constexpr int32_t kMcResultNotEmpty = -6;
        constexpr int32_t kMcResultUpLimitHandle = -7;

        constexpr int32_t kMcTypePs2 = 2;
        constexpr int32_t kMcFormatted = 1;
        constexpr int32_t kMcUnformatted = 0;
        constexpr int32_t kMcFreeClusters = 0x2000;
        constexpr size_t kMcMaxPathLen = 1024;
        constexpr size_t kMcMaxOpenFiles = 32;

        constexpr uint16_t kMcAttrReadable = 0x0001;
        constexpr uint16_t kMcAttrWriteable = 0x0002;
        constexpr uint16_t kMcAttrFile = 0x0010;
        constexpr uint16_t kMcAttrSubdir = 0x0020;
        constexpr uint16_t kMcAttrClosed = 0x0080;
        constexpr uint16_t kMcAttrExists = 0x8000;

        struct SceMcStDateTime
        {
            uint8_t Resv2 = 0;
            uint8_t Sec = 0;
            uint8_t Min = 0;
            uint8_t Hour = 0;
            uint8_t Day = 0;
            uint8_t Month = 0;
            uint16_t Year = 0;
        };

        struct SceMcTblGetDir
        {
            SceMcStDateTime _Create{};
            SceMcStDateTime _Modify{};
            uint32_t FileSizeByte = 0;
            uint16_t AttrFile = 0;
            uint16_t Reserve1 = 0;
            uint32_t Reserve2 = 0;
            uint32_t PdaAplNo = 0;
            char EntryName[32]{};
        };

        static_assert(sizeof(SceMcTblGetDir) == 64, "sceMcTblGetDir size mismatch");

        struct McOpenFile
        {
            FILE *file = nullptr;
            int32_t port = 0;
            std::filesystem::path hostPath;
            std::filesystem::path stagePath;
            bool staged = false;
            bool dirty = false;
            bool writeFailed = false;
        };

        struct McPortState
        {
            std::string currentDir = "/";
            bool formatted = true;
            std::filesystem::path lockedRootPath;
            ps2host::FileLock lock;
            bool lockBusy = false;
            bool lockWarningLogged = false;
            bool backedUp = false;
            std::chrono::steady_clock::time_point backupTime{};
        };

        std::mutex g_mcStateMutex;
        int32_t g_mcLastCmd = 0;
        bool g_mcCommandPending = false;
        int32_t g_mcLastResult = 0;
        std::unordered_map<int32_t, McOpenFile> g_mcFiles;
        std::array<McPortState, 2> g_mcPorts{};
        uint64_t g_mcStageSeq = 0;
        int32_t g_cvMcFileCursor = 0;

        constexpr int32_t kCvMcSaveFileBytes = 0x838;
        constexpr int32_t kCvMcConfigFileBytes = 0x34;
        constexpr int32_t kCvMcIconInfoBytes = 0x3C4;
        constexpr int32_t kCvMcIconFileBytes = 0xB3F8;

        constexpr int32_t cvMcKilobytes(int32_t bytes)
        {
            return (bytes + 1023) / 1024;
        }

        constexpr int32_t kCvMcRequiredFreeKb =
            cvMcKilobytes(kCvMcSaveFileBytes) * 15 +
            cvMcKilobytes(kCvMcConfigFileBytes) +
            cvMcKilobytes(kCvMcIconInfoBytes) +
            cvMcKilobytes(kCvMcIconFileBytes) + 11;

        bool isValidMcPortSlot(int32_t port, int32_t slot)
        {
            return port >= 0 && port < static_cast<int32_t>(g_mcPorts.size()) && slot == 0;
        }

        std::string mcPathUtf8(const std::filesystem::path &path)
        {
            const auto text = path.u8string();
            return {text.begin(), text.end()};
        }

        std::filesystem::path mcGuestRelativePath(const std::string &bytes)
        {
            if (ps2::paths::validUtf8(bytes))
                return std::filesystem::path(std::u8string(bytes.begin(), bytes.end()));
            return std::filesystem::path(bytes); // [Fixer] Preserve the native legacy guest encoding.
        }

        std::filesystem::path &mcRootLocked()
        {
            static std::filesystem::path root = PS2Runtime::getIoPaths().mcRoot;
            return root;
        }

        std::filesystem::path getMcRootPath(int32_t port)
        {
            auto root = mcRootLocked();
            if (port <= 0)
            {
                return root;
            }

            const std::filesystem::path parent = root.parent_path();
            const std::string leaf = mcPathUtf8(root.filename());
            const std::string lowerLeaf = toLowerAscii(leaf);
            if (lowerLeaf == "mc0")
            {
                return (parent / "mc1").lexically_normal();
            }
            if (leaf.empty())
            {
                return (root / "mc1").lexically_normal();
            }

            root += "_slot" + std::to_string(port);
            return root;
        }

        void ensureMcRootExists(int32_t port)
        {
            std::error_code ec;
            std::filesystem::create_directories(getMcRootPath(port), ec);
        }

        std::vector<std::string> splitMcPathComponents(const std::string &value)
        {
            std::vector<std::string> parts;
            std::string current;
            for (char c : value)
            {
                if (c == '/' || c == '\\')
                {
                    if (!current.empty())
                    {
                        parts.push_back(current);
                        current.clear();
                    }
                }
                else
                {
                    current.push_back(c);
                }
            }

            if (!current.empty())
            {
                parts.push_back(current);
            }

            return parts;
        }

        std::string joinMcPathComponents(const std::vector<std::string> &parts)
        {
            if (parts.empty())
            {
                return "/";
            }

            std::string joined = "/";
            for (size_t i = 0; i < parts.size(); ++i)
            {
                if (i != 0u)
                {
                    joined.push_back('/');
                }
                joined.append(parts[i]);
            }
            return joined;
        }

        std::string normalizeGuestMcPathLocked(int32_t port, std::string path)
        {
            std::replace(path.begin(), path.end(), '\\', '/');
            const std::string lower = toLowerAscii(path);
            if (lower.rfind("mc0:", 0) == 0 || lower.rfind("mc1:", 0) == 0)
            {
                path = path.substr(4);
            }

            const bool absolute = !path.empty() && path.front() == '/';
            std::vector<std::string> parts;
            if (!absolute && port >= 0 && port < static_cast<int32_t>(g_mcPorts.size()))
            {
                parts = splitMcPathComponents(g_mcPorts[static_cast<size_t>(port)].currentDir);
            }

            for (const std::string &part : splitMcPathComponents(path))
            {
                if (part.empty() || part == ".")
                {
                    continue;
                }

                if (part == "..")
                {
                    if (!parts.empty())
                    {
                        parts.pop_back();
                    }
                    continue;
                }

                parts.push_back(part);
            }

            return joinMcPathComponents(parts);
        }

        std::filesystem::path guestMcPathToHostPath(int32_t port, const std::string &guestPath)
        {
            std::filesystem::path resolved = getMcRootPath(port);
            if (guestPath.size() > 1u)
            {
                resolved /= mcGuestRelativePath(guestPath.substr(1));
            }
            return resolved.lexically_normal();
        }

        // Diagnostic only. Call with g_mcStateMutex held; never changes card state.
        void traceMcPathCommandLocked(const char *command, R5900Context *ctx,
                                      int32_t port, int32_t slot, const std::string &path,
                                      uint32_t flags, int32_t result, const char *reason,
                                      int hostError = 0)
        {
            static const bool enabled = []() {
                const char *value = std::getenv("DOD_MC_TRACE");
                return value && value[0] != '\0' && value[0] != '0';
            }();
            static unsigned count = 0;
            if (!enabled || count >= 128u)
            {
                return;
            }
            const bool valid = isValidMcPortSlot(port, slot);
            const std::string guestPath = valid ? normalizeGuestMcPathLocked(port, path) : "";
            const std::string hostPath = valid ? mcPathUtf8(guestMcPathToHostPath(port, guestPath)) : "";
            const char *cwd = valid ? g_mcPorts[static_cast<size_t>(port)].currentDir.c_str() : "";
            std::fprintf(stderr,
                         "[mc-path] n=%u op=%s ra=%08x port=%d slot=%d flags=%08x "
                         "path='%.256s' cwd='%.256s' guest='%.256s' host='%.512s' "
                         "result=%d reason=%s errno=%d\n",
                         ++count, command, getRegU32(ctx, 31), port, slot, flags,
                         path.c_str(), cwd, guestPath.c_str(), hostPath.c_str(),
                         result, reason, hostError);
        }

        bool localtimeSafeMc(const std::time_t *value, std::tm *out)
        {
#ifdef _WIN32
            return localtime_s(out, value) == 0;
#else
            return localtime_r(value, out) != nullptr;
#endif
        }

        std::time_t fileTimeToTimeTMc(std::filesystem::file_time_type value)
        {
            const auto systemTime = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                value - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
            return std::chrono::system_clock::to_time_t(systemTime);
        }

        void writeMcCString(uint8_t *rdram, uint32_t addr, const std::string &value)
        {
            if (addr == 0u)
            {
                return;
            }

            uint8_t *dst = getMemPtr(rdram, addr, value.size() + 1u);
            if (!dst)
            {
                return;
            }

            std::memcpy(dst, value.c_str(), value.size() + 1u);
        }

        void writeMcDateTime(SceMcStDateTime &out, std::time_t value)
        {
            std::tm tm{};
            if (!localtimeSafeMc(&value, &tm))
            {
                std::memset(&out, 0, sizeof(out));
                return;
            }

            out.Resv2 = 0;
            out.Sec = static_cast<uint8_t>(tm.tm_sec);
            out.Min = static_cast<uint8_t>(tm.tm_min);
            out.Hour = static_cast<uint8_t>(tm.tm_hour);
            out.Day = static_cast<uint8_t>(tm.tm_mday);
            out.Month = static_cast<uint8_t>(tm.tm_mon + 1);
            out.Year = static_cast<uint16_t>(tm.tm_year + 1900);
        }

        void fillMcDirTableEntry(SceMcTblGetDir &entry,
                                 const std::string &name,
                                 bool isDirectory,
                                 uint32_t sizeBytes,
                                 std::time_t modifiedTime)
        {
            std::memset(&entry, 0, sizeof(entry));
            writeMcDateTime(entry._Create, modifiedTime);
            writeMcDateTime(entry._Modify, modifiedTime);
            entry.FileSizeByte = isDirectory ? 0u : sizeBytes;
            entry.AttrFile = static_cast<uint16_t>(kMcAttrReadable |
                                                   kMcAttrWriteable |
                                                   (isDirectory ? kMcAttrSubdir : kMcAttrFile) |
                                                   kMcAttrClosed |
                                                   kMcAttrExists);
            std::strncpy(entry.EntryName, name.c_str(), sizeof(entry.EntryName) - 1u);
            entry.EntryName[sizeof(entry.EntryName) - 1u] = '\0';
        }

        bool wildcardMatch(const std::string &pattern, const std::string &value)
        {
            size_t patternPos = 0u;
            size_t valuePos = 0u;
            size_t starPos = std::string::npos;
            size_t matchPos = 0u;

            while (valuePos < value.size())
            {
                if (patternPos < pattern.size() &&
                    (pattern[patternPos] == '?' || pattern[patternPos] == value[valuePos]))
                {
                    ++patternPos;
                    ++valuePos;
                }
                else if (patternPos < pattern.size() && pattern[patternPos] == '*')
                {
                    starPos = patternPos++;
                    matchPos = valuePos;
                }
                else if (starPos != std::string::npos)
                {
                    patternPos = starPos + 1u;
                    valuePos = ++matchPos;
                }
                else
                {
                    return false;
                }
            }

            while (patternPos < pattern.size() && pattern[patternPos] == '*')
            {
                ++patternPos;
            }

            return patternPos == pattern.size();
        }

        void setMcCommandResultLocked(int32_t cmd, int32_t result)
        {
            g_mcLastCmd = cmd;
            g_mcLastResult = result;
            g_mcCommandPending = true;
        }

        namespace fs = std::filesystem;
        using McFilePtr = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
        constexpr size_t kMcCopyChunk = 16384;
        constexpr size_t kKeepBackups = 10;
        constexpr int64_t kDefaultBackupIntervalSec = 900;

        bool mcOptionDisabled(const char *name)
        {
            const char *value = std::getenv(name);
            return value && std::strcmp(value, "0") == 0;
        }

        void releaseMcPortLockLocked(McPortState &state)
        {
            state.lock.release();
            state.lockBusy = false;
            state.lockWarningLogged = false;
        }

        bool mcPortWritableLocked(int32_t port)
        {
            auto &state = g_mcPorts[port];
            const auto root = getMcRootPath(port);
            if (state.lockedRootPath != root)
            {
                releaseMcPortLockLocked(state);
                state.lockedRootPath = root;
                state.backedUp = false;
                state.backupTime = {};
            }
            if (mcOptionDisabled("PS2_MC_LOCK"))
            {
                releaseMcPortLockLocked(state);
                return true;
            }
            if (state.lock.held())
                return true;

            fs::path lockPath = root;
            lockPath += ".lock";
            std::error_code ec;
            if (!lockPath.parent_path().empty())
                fs::create_directories(lockPath.parent_path(), ec);
            std::string why;
            if (!ec && state.lock.take(lockPath, state.lockBusy, why))
            {
                state.lockWarningLogged = false;
                return true;
            }
            if (!state.lockWarningLogged)
            {
                if (state.lockBusy)
                    std::fprintf(stderr, "[mc] port %d is locked by another process; writes blocked\n", port);
                else
                    std::fprintf(stderr, "[mc] cannot lock port %d: %s\n", port, ec ? ec.message().c_str() : why.c_str());
                state.lockWarningLogged = true;
            }
            return false;
        }

        template<class Consume>
        bool readMcChunks(const fs::path &source, Consume consume)
        {
            McFilePtr input(ps2host::openFile(source, "rb"), std::fclose);
            if (!input)
                return false;
            std::array<unsigned char, kMcCopyChunk> block;
            for (;;)
            {
                const size_t count = std::fread(block.data(), 1, block.size(), input.get());
                if (count && !consume(block.data(), count))
                    return false;
                if (count < block.size())
                    return !std::ferror(input.get());
            }
        }

        bool copyMcBytes(const fs::path &source, std::FILE *output)
        {
            return readMcChunks(source, [output](const unsigned char *bytes, size_t count) {
                return std::fwrite(bytes, 1, count, output) == count;
            });
        }

        bool sameMcBytes(const fs::path &source, const fs::path &other)
        {
            McFilePtr input(ps2host::openFile(other, "rb"), std::fclose);
            std::array<unsigned char, kMcCopyChunk> block;
            return input && readMcChunks(source, [&](const unsigned char *bytes, size_t count) {
                return std::fread(block.data(), 1, count, input.get()) == count &&
                       std::memcmp(bytes, block.data(), count) == 0;
            }) && std::fgetc(input.get()) == EOF && !std::ferror(input.get());
        }

        bool mcStageName(const std::string &name)
        {
            return name.find(".ps2mc_tmp") != std::string::npos;
        }

        struct McTree
        {
            std::vector<fs::path> directories;
            std::vector<fs::path> files;
        };

        McTree mcTree(const fs::path &root)
        {
            McTree tree;
            for (fs::recursive_directory_iterator it(root), end; it != end; ++it)
            {
                if (mcStageName(mcPathUtf8(it->path().filename())))
                {
                    it.disable_recursion_pending();
                    continue;
                }
                const auto status = it->symlink_status();
                if (fs::is_directory(status))
                    tree.directories.push_back(it->path().lexically_relative(root));
                else if (fs::is_regular_file(status))
                    tree.files.push_back(it->path().lexically_relative(root));
            }
            std::sort(tree.directories.begin(), tree.directories.end());
            std::sort(tree.files.begin(), tree.files.end());
            return tree;
        }

        bool isMcSnapshotName(const std::string &name)
        {
            constexpr std::string_view pattern = "mc_0000-00-00_00-00-00";
            if (name.size() < pattern.size())
                return false;
            for (size_t i = 0; i < pattern.size(); ++i)
            {
                if (pattern[i] == '0' ? name[i] < '0' || name[i] > '9' : name[i] != pattern[i])
                    return false;
            }
            if (name.size() == pattern.size())
                return true;
            const auto suffix = std::string_view(name).substr(pattern.size());
            return suffix.size() >= 2 && suffix.front() == '_' && suffix[1] != '0' && suffix != "_1" &&
                   suffix.find_first_not_of("0123456789", 1) == std::string_view::npos;
        }

        using McSnapshot = std::pair<fs::file_time_type, fs::path>;
        std::vector<McSnapshot> mcSnapshots(const fs::path &dir)
        {
            std::vector<McSnapshot> snapshots;
            for (const auto &entry : fs::directory_iterator(dir))
            {
                if (fs::is_directory(entry.symlink_status()) && isMcSnapshotName(mcPathUtf8(entry.path().filename())))
                    snapshots.emplace_back(entry.last_write_time(), entry.path());
            }
            std::sort(snapshots.begin(), snapshots.end(), std::greater<>());
            return snapshots;
        }

        bool matchesNewestMcSnapshot(const fs::path &root, const McTree &tree, const std::vector<McSnapshot> &snapshots)
        {
            for (const auto &[time, path] : snapshots)
            {
                const auto snapshot = mcTree(path);
                if (snapshot.files.empty())
                    continue;
                return tree.directories == snapshot.directories && tree.files == snapshot.files &&
                       std::all_of(tree.files.begin(), tree.files.end(), [&](const fs::path &file) {
                           return sameMcBytes(root / file, path / file);
                       });
            }
            return false;
        }

        bool writeMcSnapshot(const fs::path &root, const McTree &tree, const fs::path &dir)
        {
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            char stamp[32]{};
            if (!localtimeSafeMc(&now, &local) || !std::strftime(stamp, sizeof(stamp), "mc_%Y-%m-%d_%H-%M-%S", &local))
                return false;
            fs::path target, temp;
            for (uint64_t ordinal = 1; ; ++ordinal)
            {
                target = dir / stamp;
                if (ordinal > 1)
                    target += "_" + std::to_string(ordinal);
                temp = target;
                temp += ".tmp";
                if (!fs::exists(target) && !fs::exists(temp) && fs::create_directory(temp))
                    break;
            }

            // [Fixer] Only the final rename publishes this tree. Clean up just the directory we reserved.
            struct PartialSnapshot
            {
                const fs::path &path;
                bool published = false;
                ~PartialSnapshot()
                {
                    if (!published)
                    {
                        std::error_code ignored;
                        fs::remove_all(path, ignored);
                    }
                }
            } partial{temp};
            for (const auto &subdir : tree.directories)
                fs::create_directory(temp / subdir);
            for (const auto &file : tree.files)
            {
                McFilePtr out(ps2host::openFile(temp / file, "wb"), std::fclose);
                if (!out || !copyMcBytes(root / file, out.get()) || !ps2host::flushFileToDisk(out.get()) ||
                    std::fclose(out.release()) != 0)
                    return false;
            }
            fs::last_write_time(temp, fs::file_time_type::clock::now());
            // [Fixer] target does not exist; renaming a directory without MOVEFILE_REPLACE_EXISTING works on NTFS, FAT32, exFAT and POSIX.
            std::error_code renameEc;
            fs::rename(temp, target, renameEc);
            partial.published = !renameEc;
            return partial.published;
        }

        int64_t mcBackupInterval()
        {
            const char *value = std::getenv("PS2_MC_BACKUP_INTERVAL_SEC");
            if (value)
            {
                int64_t seconds = 0;
                const char *end = value + std::strlen(value);
                const auto parsed = std::from_chars(value, end, seconds);
                if (parsed.ec == std::errc{} && parsed.ptr == end && seconds >= 0)
                    return seconds;
            }
            return kDefaultBackupIntervalSec;
        }

        void maybeBackupMcPortLocked(int32_t port)
        {
            if (mcOptionDisabled("PS2_MC_BACKUP"))
                return;
            auto &state = g_mcPorts[port];
            const auto now = std::chrono::steady_clock::now();
            if (state.backedUp && std::chrono::duration_cast<std::chrono::seconds>(now - state.backupTime).count() < mcBackupInterval())
                return;
            try
            {
                const auto root = getMcRootPath(port);
                if (!fs::is_directory(root))
                    return;
                const auto tree = mcTree(root);
                if (tree.files.empty())
                    return;
                fs::path dir = root;
                dir += ".backups";
                fs::create_directories(dir);
                auto snapshots = mcSnapshots(dir);
                if (!matchesNewestMcSnapshot(root, tree, snapshots))
                {
                    if (!writeMcSnapshot(root, tree, dir))
                    {
                        std::fprintf(stderr, "[mc] could not write backup for port %d\n", port);
                        return;
                    }
                    snapshots = mcSnapshots(dir);
                }
                for (size_t i = kKeepBackups; i < snapshots.size(); ++i)
                    fs::remove_all(snapshots[i].second);
                state.backedUp = true;
                state.backupTime = now;
            }
            catch (const fs::filesystem_error &error)
            {
                std::fprintf(stderr, "[mc] backup for port %d failed: %s\n", port, error.code().message().c_str());
            }
        }

        int32_t flushMcFileLocked(McOpenFile &openFile)
        {
            if (!openFile.staged)
                return kMcResultSucceed; // [Fixer] Read-only handle: FlushFileBuffers fails on read-only handles on Windows.
            if (!openFile.dirty)
                return ps2host::flushFileToDisk(openFile.file) ? kMcResultSucceed : kMcResultDeniedPermit;
            if (openFile.writeFailed || !mcPortWritableLocked(openFile.port))
                return kMcResultDeniedPermit;
            maybeBackupMcPortLocked(openFile.port);
            if (!ps2host::flushFileToDisk(openFile.file))
                return kMcResultDeniedPermit;
            // [Fixer] An independent reader preserves append mode and the guest's seek position.
            std::vector<unsigned char> bytes;
            try
            {
                if (!readMcChunks(openFile.stagePath, [&](const unsigned char *data, size_t count) {
                    bytes.insert(bytes.end(), data, data + count);
                    return true;
                }))
                    return kMcResultDeniedPermit;
            }
            catch (const std::bad_alloc &)
            {
                return kMcResultDeniedPermit;
            }
            std::string why;
            if (!ps2host::replaceFileAtomic(openFile.hostPath, bytes.data(), bytes.size(), &why))
                return kMcResultDeniedPermit;
            openFile.dirty = false;
            return kMcResultSucceed;
        }

        int32_t closeMcFileLocked(McOpenFile &openFile, bool commitDirty)
        {
            const bool commit = openFile.staged && openFile.dirty && commitDirty;
            bool ok = true;
            if (commit)
            {
                ok = !openFile.writeFailed && mcPortWritableLocked(openFile.port);
                if (ok)
                {
                    maybeBackupMcPortLocked(openFile.port);
                    ok = ps2host::flushFileToDisk(openFile.file);
                }
            }
            if (openFile.file)
                ok = std::fclose(openFile.file) == 0 && ok;
            openFile.file = nullptr;
            if (commit && ok)
            {
                std::string why;
                if (ps2host::commitStagedFile(openFile.stagePath, openFile.hostPath, &why))
                    return kMcResultSucceed;
                ok = false;
            }
            if (openFile.staged)
            {
                std::error_code ignored;
                fs::remove(openFile.stagePath, ignored);
            }
            return ok ? kMcResultSucceed : kMcResultDeniedPermit;
        }

        void closeMcFilesLocked(bool commitDirty)
        {
            for (auto &[fd, openFile] : g_mcFiles)
            {
                if (closeMcFileLocked(openFile, commitDirty) < 0)
                    std::fprintf(stderr, "[mc] failed to close file on port %d\n", openFile.port);
            }
            g_mcFiles.clear();
        }

        void closeMcFilesForPortLocked(int32_t port, bool commitDirty)
        {
            for (auto it = g_mcFiles.begin(); it != g_mcFiles.end();)
            {
                if (it->second.port == port)
                {
                    closeMcFileLocked(it->second, commitDirty);
                    it = g_mcFiles.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        int32_t nextAvailableMcFdLocked()
        {
            // MCMAN scans its handle table from zero on every open. Descriptor
            // zero is valid, and closing a file makes that slot reusable.
            for (int32_t fd = 0; fd < static_cast<int32_t>(kMcMaxOpenFiles); ++fd)
            {
                if (g_mcFiles.find(fd) == g_mcFiles.end())
                {
                    return fd;
                }
            }
            return kMcResultUpLimitHandle;
        }

        void finishMcSessionLocked()
        {
            closeMcFilesLocked(true);
            g_mcLastCmd = 0;
            g_mcLastResult = 0;
            g_mcCommandPending = false;
            for (auto &state : g_mcPorts)
            {
                releaseMcPortLockLocked(state);
                state.lockedRootPath.clear();
                state.backedUp = false;
                state.backupTime = {};
                state.currentDir = "/";
            }
        }

        bool openMcHostFile(McOpenFile &out, uint32_t flags, bool exists)
        {
            const bool create = (flags & PS2_FIO_O_CREAT) != 0;
            const bool truncate = (flags & PS2_FIO_O_TRUNC) != 0;
            const bool append = (flags & PS2_FIO_O_APPEND) != 0;
            const bool read = (flags & PS2_FIO_O_RDONLY) != 0;
            // [Fixer] MCMAN makes create-only opens writable.
            if (!(flags & PS2_FIO_O_WRONLY) && !create && !truncate)
            {
                out.file = ps2host::openFile(out.hostPath, "rb");
                return out.file != nullptr;
            }

            McFilePtr seed(nullptr, std::fclose);
            do
            {
                out.stagePath = out.hostPath;
                out.stagePath += ".ps2mc_tmp." + std::to_string(++g_mcStageSeq);
                seed.reset(ps2host::openFile(out.stagePath, "wbx"));
            } while (!seed && errno == EEXIST);
            if (!seed)
                return false;

            bool ok = !exists || truncate || copyMcBytes(out.hostPath, seed.get());
            ok = std::fclose(seed.release()) == 0 && ok;
            if (ok)
            {
                const char *mode = "r+b";
                if (append)
                    mode = read ? "a+b" : "ab";
                else if (!exists || truncate)
                    mode = read ? "w+b" : "wb";
                out.file = ps2host::openFile(out.stagePath, mode);
            }
            if (!out.file)
            {
                std::error_code ignored;
                fs::remove(out.stagePath, ignored);
                return false;
            }
            out.staged = true;
            out.dirty = truncate || (create && !exists);
            return true;
        }

        int32_t formatMcPortLocked(int32_t port, bool formatted)
        {
            if (!mcPortWritableLocked(port))
                return kMcResultDeniedPermit;
            maybeBackupMcPortLocked(port);
            closeMcFilesForPortLocked(port, false);
            const auto root = getMcRootPath(port);
            std::error_code ec;
            fs::remove_all(root, ec);
            if (!ec)
                fs::create_directories(root, ec);
            if (ec)
                return kMcResultDeniedPermit;
            g_mcPorts[port].currentDir = "/";
            g_mcPorts[port].formatted = formatted;
            return kMcResultSucceed;
        }
    }

    MemoryCardDebugSnapshot getMemoryCardDebugSnapshot()
    {
        MemoryCardDebugSnapshot snapshot{};
        std::lock_guard<std::mutex> lock(g_mcStateMutex);
        snapshot.nextFd = nextAvailableMcFdLocked();
        snapshot.lastCmd = g_mcLastCmd;
        snapshot.lastResult = g_mcLastResult;
        snapshot.cvFileCursor = g_cvMcFileCursor;

        for (size_t i = 0; i < g_mcPorts.size(); ++i)
        {
            snapshot.ports[i].port = static_cast<int32_t>(i);
            snapshot.ports[i].currentDir = g_mcPorts[i].currentDir;
            snapshot.ports[i].formatted = g_mcPorts[i].formatted;
            snapshot.ports[i].rootPath = getMcRootPath(static_cast<int32_t>(i));
        }

        snapshot.openFiles.reserve(g_mcFiles.size());
        for (const auto &[fd, file] : g_mcFiles)
        {
            MemoryCardDebugOpenFile row{};
            row.fd = fd;
            row.port = file.port;
            row.hostPath = file.hostPath;
            snapshot.openFiles.push_back(std::move(row));
        }
        std::sort(snapshot.openFiles.begin(), snapshot.openFiles.end(), [](const MemoryCardDebugOpenFile &a, const MemoryCardDebugOpenFile &b)
                  { return a.fd < b.fd; });
        return snapshot;
    }

    void sceMcChangeThreadPriority(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceMcChdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const uint32_t pathAddr = getRegU32(ctx, 6);
        const uint32_t currentDirAddr = getRegU32(ctx, 7);
        const std::string requestedDir =
            (pathAddr != 0u) ? readPs2CStringBounded(rdram, pathAddr, kMcMaxPathLen) : std::string{};

        std::string currentDir = "/";
        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                currentDir = state.currentDir;
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    ensureMcRootExists(port);
                    const std::string resolvedDir =
                        requestedDir.empty() ? state.currentDir : normalizeGuestMcPathLocked(port, requestedDir);
                    const std::filesystem::path hostDir = guestMcPathToHostPath(port, resolvedDir);
                    std::error_code ec;
                    if (std::filesystem::exists(hostDir, ec) && !ec &&
                        std::filesystem::is_directory(hostDir, ec))
                    {
                        state.currentDir = resolvedDir;
                        currentDir = resolvedDir;
                        result = kMcResultSucceed;
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdChdir, result);
        }

        RUNTIME_LOG("[MC] Chdir port=" << port << " '" << requestedDir
                                       << "' -> result=" << result << " cwd='" << currentDir << "'");
        writeMcCString(rdram, currentDirAddr, currentDir);
        setReturnS32(ctx, 0);
    }

    void sceMcClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (it != g_mcFiles.end())
            {
                result = closeMcFileLocked(it->second, true);
                g_mcFiles.erase(it);
            }
            setMcCommandResultLocked(kMcCmdClose, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcDelete(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string path = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!mcPortWritableLocked(port))
                {
                    result = kMcResultDeniedPermit;
                }
                else if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    const std::string guestPath = normalizeGuestMcPathLocked(port, path);
                    if (guestPath != "/")
                    {
                        const std::filesystem::path hostPath = guestMcPathToHostPath(port, guestPath);
                        std::error_code ec;
                        if (std::filesystem::exists(hostPath, ec) && !ec)
                        {
                            if (std::filesystem::is_directory(hostPath, ec) &&
                                !std::filesystem::is_empty(hostPath, ec))
                            {
                                result = kMcResultNotEmpty;
                            }
                            else
                            {
                                maybeBackupMcPortLocked(port);
                                result = fs::remove(hostPath, ec) && !ec ? kMcResultSucceed : kMcResultDeniedPermit;
                            }
                        }
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdDelete, result);
        }
        setReturnS32(ctx, 0);
    }

    void releaseMemoryCardLocks()
    {
        std::lock_guard<std::mutex> lock(g_mcStateMutex);
        finishMcSessionLocked();
    }

    void setMemoryCardRootPath(std::filesystem::path root)
    {
        root = root.lexically_normal();
        if (!root.has_filename() && root.has_relative_path())
            root = root.parent_path();
        std::lock_guard<std::mutex> lock(g_mcStateMutex);
        if (mcRootLocked() == root)
            return;
        // [Fixer] Commit old descriptors and switch both ports in the same critical section.
        finishMcSessionLocked();
        mcRootLocked() = std::move(root);
        for (auto &state : g_mcPorts)
            state.formatted = true;
    }

    void sceMcEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        releaseMemoryCardLocks();
        setReturnS32(ctx, 0);
    }

    void sceMcFlush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (it != g_mcFiles.end() && it->second.file)
            {
                result = flushMcFileLocked(it->second);
            }
            setMcCommandResultLocked(kMcCmdFlush, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcFormat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                result = formatMcPortLocked(port, true);
            }

            setMcCommandResultLocked(kMcCmdFormat, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcGetDir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string rawPath = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);
        const int32_t maxEntries = static_cast<int32_t>(getRegU32(ctx, 8));
        const uint32_t tableAddr = getRegU32(ctx, 9);

        std::vector<SceMcTblGetDir> entries;
        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    ensureMcRootExists(port);
                    const std::string guestQuery =
                        normalizeGuestMcPathLocked(port, rawPath.empty() ? "." : rawPath);
                    const bool hasWildcard =
                        guestQuery.find('*') != std::string::npos || guestQuery.find('?') != std::string::npos;

                    const std::filesystem::path queryRel =
                        (guestQuery.size() > 1u) ? mcGuestRelativePath(guestQuery.substr(1)) : std::filesystem::path{};

                    std::filesystem::path parentRel;
                    std::string pattern;
                    if (hasWildcard)
                    {
                        parentRel = queryRel.parent_path();
                        pattern = mcPathUtf8(queryRel.filename());
                    }
                    else
                    {
                        const std::filesystem::path queryHostPath = guestMcPathToHostPath(port, guestQuery);
                        std::error_code queryEc;
                        if (std::filesystem::exists(queryHostPath, queryEc) && !queryEc &&
                            std::filesystem::is_directory(queryHostPath, queryEc))
                        {
                            parentRel = queryRel;
                            pattern = "*";
                        }
                        else
                        {
                            parentRel = queryRel.parent_path();
                            pattern = mcPathUtf8(queryRel.filename());
                        }
                    }

                    if (pattern.empty())
                    {
                        pattern = "*";
                    }

                    std::filesystem::path hostDir = getMcRootPath(port);
                    if (!parentRel.empty())
                    {
                        hostDir /= parentRel;
                    }
                    hostDir = hostDir.lexically_normal();

                    std::error_code ec;
                    if (std::filesystem::exists(hostDir, ec) && !ec &&
                        std::filesystem::is_directory(hostDir, ec))
                    {
                        const std::time_t now = std::time(nullptr);
                        auto appendSpecial = [&](const std::string &name)
                        {
                            if (!wildcardMatch(pattern, name))
                            {
                                return;
                            }
                            SceMcTblGetDir entry{};
                            fillMcDirTableEntry(entry, name, true, 0u, now);
                            entries.push_back(entry);
                        };

                        appendSpecial(".");
                        appendSpecial("..");

                        std::vector<std::filesystem::directory_entry> dirEntries;
                        for (const auto &entry : std::filesystem::directory_iterator(
                                 hostDir, std::filesystem::directory_options::skip_permission_denied, ec))
                        {
                            if (ec)
                            {
                                break;
                            }
                            const auto name = mcPathUtf8(entry.path().filename());
                            if (!mcStageName(name) && !name.ends_with(".tmp"))
                                dirEntries.push_back(entry);
                        }

                        std::sort(dirEntries.begin(), dirEntries.end(),
                                  [](const std::filesystem::directory_entry &lhs,
                                     const std::filesystem::directory_entry &rhs)
                                  {
                                      return toLowerAscii(mcPathUtf8(lhs.path().filename())) <
                                             toLowerAscii(mcPathUtf8(rhs.path().filename()));
                                  });

                        for (const auto &entry : dirEntries)
                        {
                            const std::string name = mcPathUtf8(entry.path().filename());
                            if (!wildcardMatch(pattern, name))
                            {
                                continue;
                            }

                            std::error_code entryEc;
                            const bool isDirectory = entry.is_directory(entryEc) && !entryEc;
                            const uint32_t sizeBytes =
                                isDirectory ? 0u : static_cast<uint32_t>(entry.file_size(entryEc));
                            entryEc.clear();
                            const std::time_t modifiedTime = fileTimeToTimeTMc(entry.last_write_time(entryEc));
                            SceMcTblGetDir tableEntry{};
                            fillMcDirTableEntry(tableEntry,
                                                name,
                                                isDirectory,
                                                sizeBytes,
                                                entryEc ? now : modifiedTime);
                            entries.push_back(tableEntry);
                        }

                        const size_t entryCount =
                            std::min(entries.size(), maxEntries > 0 ? static_cast<size_t>(maxEntries) : 0u);
                        if (entryCount == 0u || tableAddr == 0u)
                        {
                            result = static_cast<int32_t>(entryCount);
                        }
                        else if (uint8_t *dst = getMemPtr(rdram, tableAddr))
                        {
                            std::memcpy(dst, entries.data(), entryCount * sizeof(SceMcTblGetDir));
                            result = static_cast<int32_t>(entryCount);
                        }
                        else
                        {
                            result = kMcResultDeniedPermit;
                        }
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdGetDir, result);
        }
        RUNTIME_LOG("[MC] GetDir port=" << port << " '" << rawPath
                                        << "' maxent=" << maxEntries << " -> result=" << result);
        setReturnS32(ctx, 0);
    }

    void sceMcGetEntSpace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            setMcCommandResultLocked(kMcCmdGetEntSpace, 1024);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcGetInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const uint32_t typePtr = getRegU32(ctx, 6);
        const uint32_t freePtr = getRegU32(ctx, 7);
        const uint32_t formatPtr = getRegU32(ctx, 8);

        int32_t cardType = 0;
        int32_t freeBlocks = 0;
        int32_t format = kMcUnformatted;
        int32_t result = kMcResultNoEntry;

        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                cardType = kMcTypePs2;
                freeBlocks = state.formatted ? kMcFreeClusters : 0;
                format = state.formatted ? kMcFormatted : kMcUnformatted;
                result = state.formatted ? kMcResultSucceed : kMcResultNoFormat;
            }

            setMcCommandResultLocked(kMcCmdGetInfo, result);
        }

        if (typePtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, typePtr))
            {
                std::memcpy(out, &cardType, sizeof(cardType));
            }
        }
        if (freePtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, freePtr))
            {
                std::memcpy(out, &freeBlocks, sizeof(freeBlocks));
            }
        }
        if (formatPtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, formatPtr))
            {
                std::memcpy(out, &format, sizeof(format));
            }
        }

        RUNTIME_LOG("[MC] GetInfo port=" << port << " type=" << cardType
                                         << " free=" << freeBlocks << " format=" << format
                                         << " result=" << result);
        setReturnS32(ctx, 0);
    }

    void sceMcGetSlotMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void sceMcInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            closeMcFilesLocked(true);
            g_mcLastCmd = 0;
            g_mcLastResult = 0;
            g_mcCommandPending = false;
            for (McPortState &state : g_mcPorts)
            {
                state.currentDir = "/";
                state.formatted = true;
            }
            ensureMcRootExists(0);
            ensureMcRootExists(1);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcMkdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string path = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!mcPortWritableLocked(port))
                {
                    result = kMcResultDeniedPermit;
                }
                else if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    ensureMcRootExists(port);
                    const std::string guestPath = normalizeGuestMcPathLocked(port, path);
                    const std::filesystem::path hostPath = guestMcPathToHostPath(port, guestPath);
                    std::error_code ec;
                    if (std::filesystem::exists(hostPath, ec) && !ec)
                    {
                        result = std::filesystem::is_directory(hostPath, ec) ? kMcResultSucceed : kMcResultDeniedPermit;
                    }
                    else
                    {
                        maybeBackupMcPortLocked(port);
                        if (std::filesystem::create_directory(hostPath, ec))
                            result = kMcResultSucceed;
                        else
                            result = std::filesystem::exists(hostPath.parent_path(), ec) && !ec
                                         ? kMcResultDeniedPermit : kMcResultNoEntry;
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdMkdir, result);
            traceMcPathCommandLocked("Mkdir", ctx, port, slot, path, 0x40u, result,
                                     result == 0 ? "success" : "failed");
        }
        setReturnS32(ctx, 0);
    }

    void sceMcOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string path = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);
        const uint32_t flags = getRegU32(ctx, 7);

        int32_t result = kMcResultNoEntry;
        const char *reason = "invalid-port-slot";
        int hostError = 0;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if ((flags & (PS2_FIO_O_WRONLY | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC)) && !mcPortWritableLocked(port))
                {
                    result = kMcResultDeniedPermit;
                    reason = "port-locked";
                }
                else if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                    reason = "unformatted";
                }
                else
                {
                    const std::string guestPath = normalizeGuestMcPathLocked(port, path);
                    const std::filesystem::path hostPath = guestMcPathToHostPath(port, guestPath);
                    std::error_code ec;
                    const bool create = (flags & PS2_FIO_O_CREAT) != 0u;
                    const bool exists = std::filesystem::exists(hostPath, ec) && !ec;
                    if (guestPath == "/")
                    {
                        result = kMcResultDeniedPermit;
                        reason = "root-is-directory";
                    }
                    else if (exists && std::filesystem::is_directory(hostPath, ec))
                    {
                        result = kMcResultDeniedPermit;
                        reason = "target-is-directory";
                    }
                    else if (!exists && !create)
                    {
                        result = kMcResultNoEntry;
                        reason = "missing-without-create";
                    }
                    else if (!std::filesystem::exists(hostPath.parent_path(), ec) || ec)
                    {
                        result = kMcResultNoEntry;
                        reason = "parent-missing-or-error";
                        hostError = ec.value();
                    }
                    else
                    {
                        result = nextAvailableMcFdLocked();
                        reason = "fd-allocation-failed";
                        if (result >= 0)
                        {
                            McOpenFile file;
                            file.port = port;
                            file.hostPath = hostPath;
                            if (openMcHostFile(file, flags, exists))
                            {
                                g_mcFiles.emplace(result, std::move(file));
                                reason = "success";
                            }
                            else
                            {
                                result = exists ? kMcResultDeniedPermit : kMcResultNoEntry;
                                reason = "fopen-failed";
                                hostError = errno;
                            }
                        }
                    }
                }
            }
            setMcCommandResultLocked(kMcCmdOpen, result);
            traceMcPathCommandLocked("Open", ctx, port, slot, path, flags, result, reason, hostError);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        const uint32_t dstAddr = getRegU32(ctx, 5);
        const int32_t size = static_cast<int32_t>(getRegU32(ctx, 6));
        uint8_t *dst = (size > 0) ? getMemPtr(rdram, dstAddr) : nullptr;

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (size <= 0)
            {
                result = 0;
            }
            else if (it == g_mcFiles.end() || !it->second.file)
            {
                result = kMcResultNoEntry;
            }
            else if (!dst)
            {
                result = kMcResultDeniedPermit;
            }
            else
            {
                const size_t bytesRead = std::fread(dst, 1u, static_cast<size_t>(size), it->second.file);
                result = std::ferror(it->second.file) ? kMcResultDeniedPermit : static_cast<int32_t>(bytesRead);
                if (std::ferror(it->second.file))
                {
                    std::clearerr(it->second.file);
                }
            }

            setMcCommandResultLocked(kMcCmdRead, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcRename(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string oldPath = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);
        const std::string newPath = readPs2CStringBounded(rdram, getRegU32(ctx, 7), kMcMaxPathLen);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!mcPortWritableLocked(port))
                {
                    result = kMcResultDeniedPermit;
                }
                else if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    const std::filesystem::path oldHostPath =
                        guestMcPathToHostPath(port, normalizeGuestMcPathLocked(port, oldPath));
                    const std::filesystem::path newHostPath =
                        guestMcPathToHostPath(port, normalizeGuestMcPathLocked(port, newPath));
                    std::error_code ec;
                    if (std::filesystem::exists(oldHostPath, ec) && !ec &&
                        std::filesystem::exists(newHostPath.parent_path(), ec) && !ec)
                    {
                        maybeBackupMcPortLocked(port);
                        if (fs::is_regular_file(oldHostPath, ec))
                            result = ps2host::moveFileReplacing(oldHostPath, newHostPath) ? kMcResultSucceed : kMcResultDeniedPermit;
                        else
                        {
                            fs::rename(oldHostPath, newHostPath, ec);
                            result = ec ? kMcResultDeniedPermit : kMcResultSucceed;
                        }
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdRename, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcSeek(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t offset = static_cast<int32_t>(getRegU32(ctx, 5));
        const int32_t origin = static_cast<int32_t>(getRegU32(ctx, 6));

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (it != g_mcFiles.end() && it->second.file)
            {
                int whence = SEEK_SET;
                if (origin == PS2_FIO_SEEK_CUR)
                {
                    whence = SEEK_CUR;
                }
                else if (origin == PS2_FIO_SEEK_END)
                {
                    whence = SEEK_END;
                }

                if (std::fseek(it->second.file, offset, whence) == 0)
                {
                    const long position = std::ftell(it->second.file);
                    result = (position >= 0) ? static_cast<int32_t>(position) : kMcResultDeniedPermit;
                }
                else
                {
                    result = kMcResultDeniedPermit;
                }
            }

            setMcCommandResultLocked(kMcCmdSeek, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcSetFileInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string path = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    const std::filesystem::path hostPath =
                        guestMcPathToHostPath(port, normalizeGuestMcPathLocked(port, path));
                    std::error_code ec;
                    if (std::filesystem::exists(hostPath, ec) && !ec)
                    {
                        result = kMcResultSucceed;
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdSetFileInfo, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcSync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cmdPtr = getRegU32(ctx, 5);
        const uint32_t resultPtr = getRegU32(ctx, 6);
        int32_t cmd = 0;
        int32_t result = 0;
        bool hadPending = false;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            hadPending = g_mcCommandPending;
            g_mcCommandPending = false;
            cmd = g_mcLastCmd;
            result = g_mcLastResult;
        }

        // libmc semantics: -1 means no async operation was executing; games rely
        // on it to tell idle polling apart from command completion.
        if (!hadPending)
        {
            setReturnS32(ctx, -1);
            return;
        }

        RUNTIME_LOG("[MC] Sync cmd=" << cmd << " result=" << result);

        if (cmdPtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, cmdPtr))
            {
                std::memcpy(out, &cmd, sizeof(cmd));
            }
        }
        if (resultPtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, resultPtr))
            {
                std::memcpy(out, &result, sizeof(result));
            }
        }

        // 1 = command finished in this runtime's immediate model.
        setReturnS32(ctx, 1);
    }

    void sceMcUnformat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                result = formatMcPortLocked(port, false);
            }

            setMcCommandResultLocked(kMcCmdUnformat, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        const uint32_t srcAddr = getRegU32(ctx, 5);
        const int32_t size = static_cast<int32_t>(getRegU32(ctx, 6));
        const uint8_t *src = (size > 0) ? getConstMemPtr(rdram, srcAddr) : nullptr;

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (size <= 0)
            {
                result = 0;
            }
            else if (it == g_mcFiles.end() || !it->second.file)
            {
                result = kMcResultNoEntry;
            }
            else if (!src || !it->second.staged || !mcPortWritableLocked(it->second.port))
            {
                result = kMcResultDeniedPermit;
            }
            else
            {
                auto &file = it->second;
                const size_t count = static_cast<size_t>(size);
                file.dirty = true;
                if (file.writeFailed || std::fwrite(src, 1, count, file.file) != count || std::fflush(file.file) != 0)
                {
                    file.writeFailed = true;
                    result = kMcResultDeniedPermit;
                }
                else
                {
                    result = size;
                }
            }

            setMcCommandResultLocked(kMcCmdWrite, result);
        }
        setReturnS32(ctx, 0);
    }

    void mcCallMessageTypeSe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcCheckReadStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCheckReadStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCheckWriteStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCheckWriteStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCreateConfigInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCreateFileSelectWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCreateIconInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCreateSaveFileInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcDispFileName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDispFileNumber(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDisplayFileSelectWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDisplaySelectFileInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDisplaySelectFileInfoMesCount(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDispWindowCurSol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDispWindowFoundtion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mceGetInfoApdx(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mceIntrReadFixAlign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mceStorePwd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcGetConfigCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcConfigFileBytes);
    }

    void mcGetFileSelectWindowCursol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, g_cvMcFileCursor);
    }

    void mcGetFreeCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcRequiredFreeKb);
    }

    void mcGetIconCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcIconInfoBytes);
    }

    void mcGetIconFileCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcIconFileBytes);
    }

    void mcGetPortSelectDirInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcGetSaveFileCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcSaveFileBytes);
    }

    void mcGetStringEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t strAddr = getRegU32(ctx, 4);
        const std::string value = readPs2CStringBounded(rdram, runtime, strAddr, 1024);
        setReturnU32(ctx, strAddr + static_cast<uint32_t>(value.size()));
    }

    void mcMoveFileSelectWindowCursor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t delta = static_cast<int32_t>(getRegU32(ctx, 5));
        g_cvMcFileCursor += delta;
        g_cvMcFileCursor = std::clamp(g_cvMcFileCursor, -1, 15);
        setReturnS32(ctx, 0);
    }

    void mcNewCreateConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcNewCreateIcon(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcNewCreateSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcReadIconData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcReadStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcReadStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcSelectFileInfoInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_cvMcFileCursor = 0;
        setReturnS32(ctx, 1);
    }

    void mcSelectSaveFileCheck(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcSetFileSelectWindowCursol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_cvMcFileCursor = static_cast<int32_t>(getRegU32(ctx, 5));
        g_cvMcFileCursor = std::clamp(g_cvMcFileCursor, -1, 15);
        setReturnS32(ctx, 0);
    }

    void mcSetFileSelectWindowCursolInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_cvMcFileCursor = 0;
        setReturnS32(ctx, 0);
    }

    void mcSetStringSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcSetTyepWriteMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcWriteIconData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcWriteStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcWriteStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }
}
