// [Fixer] Exercise the host operations with real files and independent processes.
#include "ps2_host_os.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
    void check(bool ok, const char *message)
    {
        if (!ok)
            throw std::runtime_error(message);
    }

    struct TempDir
    {
        fs::path root;
        TempDir()
        {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            for (unsigned n = 0; ; ++n)
            {
                root = fs::temp_directory_path() / ("ps2-mc-test-" + std::to_string(stamp) + "-" + std::to_string(n));
                if (fs::create_directory(root))
                    return;
            }
        }
        ~TempDir()
        {
            std::error_code ignored;
            fs::remove_all(root, ignored);
        }
    };

    std::string contents(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        check(in.is_open(), "open for verification");
        return {std::istreambuf_iterator<char>(in), {}};
    }

    void cutSwitch(const char *value)
    {
#ifdef _WIN32
        check(_putenv_s("PS2_TEST_CUT_BEFORE_RENAME", value) == 0, "set cut switch");
#else
        check(setenv("PS2_TEST_CUT_BEFORE_RENAME", value, 1) == 0, "set cut switch");
#endif
    }

    int childProcess(const char *argv0, const char *mode, const fs::path &dir)
    {
#ifdef _WIN32
        std::wstring executable(32768, L'\0');
        const DWORD count = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
        check(count > 0 && count < executable.size(), "resolve test executable");
        executable.resize(count);
        const std::string action(mode);
        std::wstring command = L"\"" + executable + L"\" " + std::wstring(action.begin(), action.end());
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        check(CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                             dir.c_str(), &startup, &child) != FALSE, "create child process");
        CloseHandle(child.hThread);
        DWORD code = 0;
        const bool ok = WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0 && GetExitCodeProcess(child.hProcess, &code);
        CloseHandle(child.hProcess);
        check(ok, "wait for child process");
        return static_cast<int>(code);
#else
        const fs::path executable = fs::absolute(argv0);
        const pid_t pid = fork();
        check(pid >= 0, "fork child process");
        if (!pid)
        {
            if (chdir(dir.c_str()) == 0)
                execl(executable.c_str(), executable.c_str(), mode, static_cast<char *>(nullptr));
            std::_Exit(126);
        }
        int status = 0;
        pid_t result;
        do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
        check(result == pid && WIFEXITED(status), "wait for child process");
        return WEXITSTATUS(status);
#endif
    }

    int childAction(std::string_view mode)
    {
        if (mode == "child-cut")
        {
            cutSwitch("10");
            check(ps2host::replaceFileAtomic("warmup", nullptr, 0), "only the exact value 1 cuts a write");
            cutSwitch("1");
            ps2host::replaceFileAtomic("save", "new\0data", 8);
            return 9;
        }
        ps2host::FileLock lock;
        bool busy = true;
        std::string why = "stale";
        const bool taken = lock.take("port.lock", busy, why);
        if (mode == "child-busy")
            return !taken && busy && !lock.held() && !why.empty() ? 0 : 8;
        return taken && !busy && lock.held() && why.empty() ? 0 : 8;
    }

    void unicodeOpen(const fs::path &root)
    {
        const auto folder = root / u8"測試_中文_存档";
        fs::create_directory(folder);
        const auto path = folder / u8"記憶.bin";
        auto *output = ps2host::openFile(path, "wb");
        check(output != nullptr, "open Unicode path for writing");
        check(std::fwrite("a\0b", 1, 3, output) == 3 && ps2host::flushFileToDisk(output), "write and sync Unicode path");
        check(std::fclose(output) == 0, "close Unicode output");
        auto *input = ps2host::openFile(path, "rb");
        check(input != nullptr, "open Unicode path for reading");
        std::array<char, 3> data{};
        check(std::fread(data.data(), 1, data.size(), input) == data.size(), "read Unicode path");
        check(std::fclose(input) == 0 && std::string_view(data.data(), data.size()) == std::string_view("a\0b", 3), "Unicode bytes");
        check(!ps2host::flushFileToDisk(nullptr), "null stream fails");
    }

    void directoryRename(const fs::path &root)
    {
        const auto staged = root / "snapshot.tmp", target = root / "snapshot";
        fs::create_directory(staged);
        std::ofstream(staged / "save").put('x');
        std::string why;
#ifdef _WIN32
        HANDLE file = CreateFileW((staged / "save").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(file != INVALID_HANDLE_VALUE, "hold snapshot member without delete sharing");
        const BOOL moved = MoveFileExW(staged.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH);
        const DWORD error = GetLastError();
        std::thread release([file] {
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            CloseHandle(file);
        });
        const bool published = ps2host::renameDirectoryAtomic(staged, target, &why);
        release.join();
        check(!moved && (error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED),
              "open member blocks a single directory rename");
#else
        const bool published = ps2host::renameDirectoryAtomic(staged, target, &why);
#endif
        check(published && why.empty() && !fs::exists(staged) && contents(target / "save") == "x",
              "publish complete snapshot after release");
        fs::create_directory(staged);
        std::ofstream(staged / "save").put('y');
        check(!ps2host::renameDirectoryAtomic(staged, target, &why) && !why.empty(), "report occupied target");
        check(contents(staged / "save") == "y" && contents(target / "save") == "x", "collision preserves both snapshots");
    }

    void atomicReplace(const fs::path &root)
    {
        const auto save = root / "save", temp = root / "save.tmp";
        std::string why;
        check(ps2host::replaceFileAtomic(save, "first", 5, &why), "create first save");
        fs::create_directory(temp);
        std::ofstream(temp / "marker").put('x');
        check(!ps2host::replaceFileAtomic(save, "second", 6, &why) && !why.empty(), "blocked temporary file returns an error");
        check(contents(save) == "first" && contents(temp / "marker") == "x", "blocked write preserves original and obstruction");
        fs::remove(temp / "marker");
        fs::remove(temp);
        check(ps2host::replaceFileAtomic(save, "second", 6, &why), "replace save");
        check(contents(save) == "second" && !fs::exists(temp), "replacement bytes and cleanup");
#ifdef _WIN32
        HANDLE held = CreateFileW(save.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "hold target without delete sharing");
        std::thread release([held] {
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            CloseHandle(held);
        });
        const bool replaced = ps2host::replaceFileAtomic(save, "third", 5, &why);
        release.join();
        check(replaced && contents(save) == "third", "retry a transient Windows sharing violation");
#endif
        check(ps2host::replaceFileAtomic(save, nullptr, 0, &why) && fs::file_size(save) == 0, "empty atomic replacement");
    }
}

int main(int argc, char **argv)
{
    try
    {
        check(argc == 2, "expected a case name");
        const std::string_view mode = argv[1];
        if (mode.starts_with("child-"))
            return childAction(mode);
        cutSwitch("0");
        TempDir temp;
        if (mode == "unicode-open")
            unicodeOpen(temp.root);
        else if (mode == "dir-rename")
            directoryRename(temp.root);
        else if (mode == "atomic-replace")
            atomicReplace(temp.root);
        else if (mode == "cut-before-rename")
        {
            const auto save = temp.root / "save";
            check(ps2host::replaceFileAtomic(save, "old\0save", 8), "create old bytes");
            check(childProcess(argv[0], "child-cut", temp.root) == 3, "child must exit at the rename hook with code 3");
            check(contents(save) == std::string("old\0save", 8), "old file survived the cut");
            check(contents(temp.root / "save.tmp") == std::string("new\0data", 8), "complete new bytes survived in the stage");
        }
        else if (mode == "file-lock")
        {
            const auto path = temp.root / "port.lock";
            ps2host::FileLock lock;
            bool busy = true;
            std::string why = "stale";
            check(lock.take(path, busy, why) && lock.held() && !busy && why.empty(), "take parent lock");
            check(childProcess(argv[0], "child-busy", temp.root) == 0, "child detects external owner");
            lock.release();
            check(!lock.held(), "parent releases lock");
#ifdef _WIN32
            check(!fs::exists(path), "Windows deletes the released lock file");
#endif
            check(childProcess(argv[0], "child-free", temp.root) == 0, "child acquires released lock");
        }
        else
            throw std::runtime_error("unknown case");
        std::cout << "PASS " << mode << '\n';
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
