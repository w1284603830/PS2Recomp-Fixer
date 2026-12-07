#include "sio2_card_fixture.h"
#include "emulator/core/iop_sio2.h"
#include <array>
#include <iostream>
#include <string_view>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
    using namespace sio2_test;
    using namespace ps2x::iop;
    using detail::IopSio2;

    void ecc()
    {
        std::array<uint8_t, 528> page{};
        page[0] = 1;
        mc::pageEcc(page.data(), page.data() + 512);
        const std::array<uint8_t, 16> expected{0x70,0,0x7F, 0x77,0x7F,0x7F, 0x77,0x7F,0x7F, 0x77,0x7F,0x7F, 0,0,0,0};
        check(std::equal(expected.begin(), expected.end(), page.begin() + 512), "known ECC vector");
        for (size_t bit = 0; bit < 1024; ++bit)
        {
            page[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
            check(mc::chunkReadable(page.data(), expected.data()), "one data bit is repairable");
            page[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
        }
        for (unsigned bit = 0; bit < 24; ++bit)
        {
            auto e = expected;
            e[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
            check(mc::chunkReadable(page.data(), e.data()), "one ECC bit is repairable");
        }
        page[6] ^= 3;
        check(!mc::chunkReadable(page.data(), expected.data()), "two-bit error");
        Bytes card(mc::kCardBytes, 0xFF);
        std::copy(page.begin(), page.end(), card.begin() + mc::kPageBytes);
        check(!mc::cardProblem(card.data(), card.size()).empty(), "page error propagated");
        card[2 * mc::kPageBytes - 1] = 0xFF;
        check(mc::cardProblem(card.data(), card.size()).empty(), "erased marker");
        card = withSpare(rawImage());
        check(mc::cardProblem(card.data(), card.size()).empty(), "formatted card");
        for (size_t at : {0, 40, 42, 44, 48})
        {
            card[at] ^= 1;
            mc::pageEcc(card.data(), card.data() + 512);
            check(!mc::cardProblem(card.data(), card.size()).empty(), "superblock check independent of ECC");
            card[at] ^= 1;
        }
        check(!mc::cardProblem(nullptr, mc::kCardBytes).empty() && !mc::cardProblem(card.data(), 512).empty(), "image bounds");
    }

    void filesystem()
    {
        auto raw = rawImage();
        for (bool spare : {false, true})
        {
            const auto image = spare ? withSpare(raw) : raw;
            mcfs::Card card(image.data(), image.size());
            std::string why;
            Bytes got;
            std::vector<mcfs::Entry> items;
            mcfs::Entry entry;
            check(card.ok() && card.spare() == spare && card.clusterBytes() == 1024, "detect geometry");
            check(card.list("/", items, why) && items.size() == 2 && items[0].name == "DIR" && items[1].name == "TOP", "list root");
            check(card.list("DIR", items, why) && items.size() == 1 && items[0].name == "SAVE", "list live entries only");
            check(card.find("/DIR/./SAVE", entry, why) && entry.length == 2603 && !entry.folder(), "find nested file");
            check(card.read("/DIR//SAVE", got, why) && got == payload(), "multi-cluster file contents");
            check(card.read("/DIR/../TOP", got, why) && got == Bytes({'t','o','p','!'}), "parent and root file");
            check(!card.read("/dir/SAVE", got, why) && got.empty() && !why.empty(), "case sensitive missing file");
            check(!card.list("DIR/SAVE", items, why) && !card.read("DIR", got, why), "wrong entry type");
            check(card.read("TOP", got, why) && why.empty(), "clear stale diagnostic");
        }
        auto bad = [&](size_t at, uint32_t value, bool rootInvalid) {
            auto image = raw;
            put32(image, at, value);
            mcfs::Card card(image.data(), image.size());
            Bytes out;
            std::string why;
            if (rootInvalid) check(!card.ok(), "corrupt root rejected at construction");
            check(!card.read("DIR/SAVE", out, why) && !why.empty() && out.empty(), "malformed traversal fails cleanly");
        };
        bad(0, 0, true);
        bad(44, 0, true);
        bad(48, UINT32_MAX, true);
        bad(56, UINT32_MAX, true);
        bad(80, UINT32_MAX, true);
        bad(kCluster, UINT32_MAX, true);
        bad(cluster(0) + 64, 0, true);
        bad(cluster(0) + 512 + 64, 0, true);
        bad(cluster(0) + 4, UINT32_MAX, true);
        bad(cluster(1) + 512 + 64, 0, false);
        bad(kFat + 32, 0x80000002u, false);
        bad(kFat + 12, 0x80000002u, false); // a cycle only after the last logical byte
        bad(kFat + 8, 0x8FFFFFFFu, false);
        bad(kFat + 8, 0xFFFFFFFFu, false);
        bad(kFat + 8, 0, false);
        bad(cluster(7) + 16, UINT32_MAX, false);
        bad(cluster(7) + 4, UINT32_MAX, false);
        bad(cluster(5) + 16, 0, false); // directory entry points to an ancestor
        for (size_t n : {0, 1, 511, 512, 1000}) check(!mcfs::Card(raw.data(), n).ok(), "short image");
    }

    constexpr uint32_t sio = 0x1F808200u;
    Bytes packet(IopSio2 &bus, int port, const Bytes &in, size_t out, uint32_t *status = nullptr)
    {
        bus.write32(sio, static_cast<uint32_t>(port | (in.size() << 8) | (out << 18)));
        for (auto b : in) bus.write32(sio + 0x60, b);
        if (status) *status = bus.read32(sio + 0x6C);
        Bytes result(out ? out : in.size());
        for (auto &b : result) b = static_cast<uint8_t>(bus.read32(sio + 0x64));
        return result;
    }

    void protocol()
    {
        TempDir dir;
        setEnv("PS2_SIO2_MC0", {}); setEnv("PS2_SIO2_MC1", {});
        IopSio2 bus;
        uint32_t status;
        for (int p = 0; p < 4; ++p)
        {
            check(packet(bus, p, {0x81,0x26}, 2, &status) == Bytes(2,0xFF) && status == 0x1D100, "default disconnected");
        }
        const auto later = dir.path / "subdir" / "later.ps2";
        setEnv("PS2_SIO2_MC0", later);
        {
            IopSio2 lazy;
            lazy.write32(sio, 0x200u | (13u << 18));
            const uint8_t specIn[4] = {0x81,0x26,0,0};
            lazy.dmaIn(specIn, sizeof(specIn), 4);
            uint8_t result[13]{};
            lazy.dmaOut(result, sizeof(result));
            check(result[2] == 0x2B && result[11] == 0x52, "lazy mount and DMA reply longer than input");
            packet(lazy, 0, {0x81,0x22,11,0,0,0}, 8);
            packet(lazy, 2, {0x81,0x42,1,123}, 6);
        }
        check(readFile(later)[11 * 528] == 123, "destructor flushes a dirty image");
        bus.reset();
        packet(bus, 0, {0x81,0x26}, 13, &status);
        check(status == 0x1100 && bus.clearMemoryCard(0), "empty slot can read configuration on reset");
        const auto slot0 = dir.path / u8"卡 A.ps2", slot1 = dir.path / "B.ps2";
        setEnv("PS2_SIO2_MC0", dir.path / "ignored.ps2");
        setEnv("PS2_SIO2_MC1", slot1);
        IopSio2 cards;
        check(cards.configureMemoryCard(0, slot0), "explicit mount");
        check(!cards.configureMemoryCard(2, slot0), "reject invalid slot");
        cards.reset();
        for (int p = 0; p < 4; ++p)
        {
            const auto spec = packet(cards, p, {0x81,0x26}, 13, &status);
            check(spec == Bytes({0xFF,0xFF,0x2B,0,2,16,0,0,0x40,0,0,0x52,0x55}) && status == 0x1100, "spec via both addressing schemes");
        }
        for (int p = 0; p < 2; ++p)
        {
            const auto t = static_cast<uint8_t>(0x61 + p);
            check(packet(cards, p + 2, {0x81,0x27,t}, 5) == Bytes({0xFF,0xFF,0,0x2B,0x55}), "old terminator");
            check(packet(cards, p, {0x81,0x28}, 5) == Bytes({0xFF,0xFF,0x2B,t,0x55}), "per-slot terminator");
            packet(cards, p, {0x81,0x21,33,0,0,0}, 8);
            check(packet(cards, p + 2, {0x81,0x82}, 0) == Bytes({0x2B,t}), "erase acknowledgement");
            packet(cards, p, {0x81,0x22,33,0,0,0}, 8);
            check(packet(cards, p + 2, {0x81,0x42,3,12,34,t}, 9) ==
                  Bytes({0xFF,0xFF,0x2B,t,0,0,0,0,t}), "write acknowledgement and length");
            packet(cards, p, {0x81,0x81}, 4);
        }
        for (int p = 0; p < 4; ++p)
        {
            const auto t = static_cast<uint8_t>(0x61 + (p & 1));
            packet(cards, p, {0x81,0x23,33,0,0,0}, 8);
            check(packet(cards, p ^ 2, {0x81,0x43,3}, 9) ==
                  Bytes({0xFF,0xFF,0x2B,t,12,34,t,static_cast<uint8_t>(12 ^ 34 ^ t),t}), "read payload, XOR and independent slot");
        }
        cards.saveMemoryCardsAfterCrash();
        check(fs::exists(dir.path / u8"卡 A.crash.ps2") && fs::exists(dir.path / "B.crash.ps2"), "both crash siblings");
        for (int i = 0; i < 49; ++i) cards.tickMemoryCardFlush();
        check(!fs::exists(slot0) && !fs::exists(slot1), "defer writes for 49 ticks");
        cards.tickMemoryCardFlush();
        check(readFile(slot0)[33 * 528 + 2] == 0x61 && readFile(slot1)[33 * 528 + 2] == 0x62, "tick 50 writes both cards");
        packet(cards, 2, {0x81,0x21,32,0,0,0}, 8);
        packet(cards, 0, {0x81,0x82}, 4);
        cards.reset();
        check(readFile(slot0)[33 * 528 + 2] == 0xFF, "reset publishes pending erase");
        check(packet(cards, 2, {0x81,0x28}, 5)[3] == 0x55, "reset keeps mount with default terminator");
        check(cards.clearMemoryCard(1), "explicit unmount");
        cards.reset();
        packet(cards, 3, {0x81,0x26}, 2, &status);
        check(status == 0x1D100 && !fs::exists(dir.path / "ignored.ps2"), "explicit choices survive reset");

        // A CTRL queue reset drops pending bytes from both FIFOs.
        cards.write32(sio, 0x200);
        cards.write32(sio + 0x60, 0x81);
        cards.write32(sio + 0x68, 0x0C);
        cards.write32(sio + 0x60, 0x81);
        cards.write32(sio + 0x60, 0x81);
        check(cards.read32(sio + 0x64) == 0x2B, "discard partial input");
        cards.write32(sio + 0x68, 0x0C);
        check(cards.read32(sio + 0x64) == 0xFF, "discard pending output");
    }

    std::array<std::array<uint8_t, 2>, 2> motors{};
    unsigned queries[2]{}, polls[2]{};
    bool secondPresent = true;
    bool padState(int port, uint8_t *data)
    {
        ++queries[port];
        if (port == 1 && !secondPresent) return false;
        data[2] = port ? 0xFE : 0xFF;
        data[3] = port ? 0xBF : 0xDF;
        data[14] = port ? 111 : 0; // pressure on the second controller’s cross button
        for (int i = 4; i < 8; ++i) data[i] = static_cast<uint8_t>(i + port * 70);
        return true;
    }
    void pads()
    {
        setEnv("PS2_SIO2_MC0", {}); setEnv("PS2_SIO2_MC1", {});
        g_dodPadStateProvider = padState;
        g_dodPadPollStateProvider = [](int p, uint8_t *d) { ++polls[p]; return padState(p,d); };
        g_dodPadRumbleOutput = [](int p, uint8_t large, uint8_t small) { motors.at(p) = {large,small}; };
        IopSio2 bus;
        auto pad = [&](int p, uint8_t cmd, Bytes args = {}, size_t length = 9, uint32_t *status = nullptr) {
            Bytes data{1,cmd,0};
            data.insert(data.end(), args.begin(), args.end());
            data.resize(length);
            return packet(bus, p, data, length, status);
        };
        bus.reset();
        check(pad(0,0x43,{1})[1] == 0x41 && pad(1,0x42)[1] == 0x41, "config independent");
        check(pad(0,0x44,{1,3})[1] == 0xF3, "P1 config");
        pad(0,0x4D,{0,1,255,255,255,255});
        pad(0,0x43,{0});
        check(pad(1,0x43,{1})[1] == 0x41, "P2 still digital");
        pad(1,0x4F,{255,255,3});
        pad(1,0x4D,{1,0,255,255,255,255});
        pad(1,0x43,{0});
        auto one = pad(0,0x42,{1,80});
        auto two = pad(1,0x42,{120,1},21);
        check(one[1] == 0x73 && two[1] == 0x79, "independent pad modes");
        check(one[3] == 0xFF && one[4] == 0xDF && two[3] == 0xFE && two[4] == 0xBF, "independent buttons");
        for (size_t i = 5; i < 9; ++i) check(one[i] == i - 1 && two[i] == i - 1 + 70, "independent sticks");
        check(two[15] == 111 && two[14] == 0, "P2 pressure");
        check(motors[0] == std::array<uint8_t,2>{80,1} && motors[1] == std::array<uint8_t,2>{120,1}, "independent motor maps");
        check(polls[0] == 1 && polls[1] == 2, "only normal input polls consume");
        const auto before = queries[0] + queries[1];
        uint32_t status;
        for (int p : {2,3}) { pad(p,0x42,{},9,&status); check(status == 0x1D100, "raw ports 2/3 reject pad"); }
        check(queries[0] + queries[1] == before, "no pad alias");
        secondPresent = false;
        check(pad(1,0x42,{},9,&status) == Bytes(9,255) && status == 0x2D000, "missing port 2");
        check(motors[0][0] == 80 && motors[1][0] == 0 && pad(0,0x42,{1,90})[1] == 0x73, "P2 detach isolates P1");
        bus.reset();
        check(motors[0][0] == 0 && motors[1][0] == 0, "reset stops both motors");
        g_dodPadStateProvider = g_dodPadPollStateProvider = nullptr;
        g_dodPadRumbleOutput = nullptr;
    }

    constexpr size_t markerAt = 4000 * mc::kPageBytes;
    Bytes markedPage(uint8_t value)
    {
        Bytes page(mc::kPageBytes, value);
        mc::pageEcc(page.data(), page.data() + mc::kPageDataBytes);
        return page;
    }

    Bytes marked(Bytes original, uint8_t value)
    {
        const auto page = markedPage(value);
        std::copy(page.begin(), page.end(), original.begin() + markerAt);
        return original;
    }

    void writeMarker(mc::RawMemoryCard &card, uint8_t value)
    {
        const auto page = markedPage(value);
        check(card.writeBytes(markerAt, page.data(), page.size()) == page.size(), "write marked page");
    }

    constexpr auto cardName = u8"卡 A.ps2";
    int childAction(std::string_view mode)
    {
        mc::RawMemoryCard card;
        const bool mounted = card.open(cardName);
        if (mode == "child-empty") return !mounted && !card.present() ? 0 : 2;
        check(mounted, "child mount");
        if (mode == "child-open") return 0;
        writeMarker(card, 17);
        if (mode == "child-cut") setEnv("PS2_TEST_CUT_BEFORE_RENAME", "1");
        if (mode == "child-crash")
        {
            fs::path saved;
            check(card.saveAfterCrash(&saved) && saved.filename() == u8"卡 A.crash.ps2", "child crash path");
            check(card.close(false), "simulate abandoned main");
            return 0;
        }
        check(card.flush(), "child flush");
        check(card.usage().writes == 1, "write accounting");
        return 0;
    }

    int child(const fs::path &exe, const fs::path &dir, const char *mode)
    {
#ifdef _WIN32
        std::wstring cmd = L"\"" + exe.wstring() + L"\" " + fs::path(mode).wstring();
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION pi{};
        check(CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                             nullptr, dir.c_str(), &startup, &pi) != FALSE, "launch child");
        CloseHandle(pi.hThread);
        DWORD code = 0;
        const bool ok = WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        check(ok, "child completed");
        return static_cast<int>(code);
#else
        const pid_t pid = fork();
        check(pid >= 0, "fork");
        if (!pid)
        {
            if (chdir(dir.c_str()) == 0) execl(exe.c_str(), exe.c_str(), mode, static_cast<char *>(nullptr));
            std::_Exit(126);
        }
        int status = 0;
        pid_t result;
        do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
        check(result == pid && WIFEXITED(status), "child completed");
        return WEXITSTATUS(status);
#endif
    }

    std::vector<fs::path> matching(const fs::path &dir, const fs::path &prefix)
    {
        std::vector<fs::path> result;
        if (fs::exists(dir))
            for (const auto &e : fs::directory_iterator(dir))
                if (e.path().filename().native().starts_with(prefix.native()) && e.path().extension() == ".ps2")
                    result.push_back(e.path());
        std::sort(result.begin(), result.end());
        return result;
    }

    void durability(const fs::path &exe)
    {
        setEnv("PS2_MC_BACKUP", {});
        setEnv("PS2_MC_BACKUP_INTERVAL_SEC", {});
        setEnv("PS2_TEST_CUT_BEFORE_RENAME", {});
        const Bytes blank(mc::kCardBytes, 0xFF), good = withSpare(rawImage());
        {
            TempDir t;
            const auto main = t.path / cardName;
            check(child(exe,t.path,"child-write") == 0 && readFile(main) == marked(blank,17), "new card created");
            writeFile(main, {});
            check(child(exe,t.path,"child-write") == 0 && readFile(main) == marked(blank,17), "zero length with no backups");
            writeFile(main, good);
            check(child(exe,t.path,"child-cut") == 3 && readFile(main) == good, "cut leaves previous image intact");
            check(child(exe,t.path,"child-crash") == 0 && readFile(main) == good &&
                  readFile(t.path / u8"卡 A.crash.ps2") == marked(good,17), "crash snapshot and main bytes");
            check(child(exe,t.path,"child-write") == 0 && readFile(main) == marked(good,17), "single-page update after cut");
        }
        for (size_t size : {size_t{27}, size_t{512} * mc::kPages, mc::kCardBytes + 528})
        {
            TempDir t;
            const Bytes source(size, 0x3C);
            writeFile(t.path / cardName, source);
            check(child(exe,t.path,"child-write") == 0 && readFile(t.path / cardName) == source &&
                  readFile(t.path / u8"卡 A.fresh.ps2") == marked(blank,17), "bad size preserved beside fresh card");
            writeFile(t.path / u8"卡 A.fresh.ps2", {12,34});
            check(child(exe,t.path,"child-empty") == 0 && readFile(t.path / u8"卡 A.fresh.ps2") == Bytes({12,34}),
                  "damaged fallback preserved");
        }
        {
            TempDir t;
            const auto main = t.path / cardName;
            fs::create_directory(main); writeFile(main / "keep", {42});
            check(child(exe,t.path,"child-write") == 0 && readFile(main / "keep") == Bytes{42} &&
                  readFile(t.path / u8"卡 A.fresh.ps2") == marked(blank,17), "directory preserved");
            mc::RawMemoryCard owner;
            check(owner.open(t.path / u8"卡 A.fresh.ps2") && child(exe,t.path,"child-empty") == 0, "fallback lock alias");
        }
        {
            TempDir t;
            const auto main = t.path / cardName;
            writeFile(main, good);
            mc::RawMemoryCard owner;
            check(owner.open(main) && child(exe,t.path,"child-empty") == 0 && readFile(main) == good, "cross-process exclusive lock");
            check(!fs::exists(t.path / u8"卡 A.fresh.ps2") && !fs::exists(t.path / u8"卡 A.backups"), "busy child writes nothing");
            check(owner.close() && child(exe,t.path,"child-write") == 0, "lock release");
#ifdef _WIN32
            HANDLE held = CreateFileW(main.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            check(held != INVALID_HANDLE_VALUE, "external app holds image");
            const int result = child(exe,t.path,"child-write");
            CloseHandle(held);
            check(result == 0 && readFile(main) == marked(good,17) &&
                  readFile(t.path / u8"卡 A.fresh.ps2") == marked(blank,17), "external file lock fallback");
#endif
        }
        {
            TempDir t;
            const auto main = t.path / cardName, dir = t.path / u8"卡 A.backups";
            writeFile(main, good);
            mc::RawMemoryCard card;
            check(card.open(main), "rotation mount");
            setEnv("PS2_MC_BACKUP_INTERVAL_SEC", "0");
            for (uint8_t i = 1; i <= 13; ++i) { writeMarker(card, i); check(card.flush(), "rotate backup"); }
            auto copies = matching(dir, u8"卡 A_");
            check(copies.size() == 10, "retain ten");
            std::array<bool, 13> kept{};
            for (const auto &copy : copies)
            {
                const auto bytes = readFile(copy);
                const auto n = bytes.at(markerAt);
                check(n >= 3 && n <= 12 && bytes == marked(good,n), "ten newest valid preimages");
                kept[n] = true;
            }
            check(std::all_of(kept.begin()+3, kept.end(), [](bool b){return b;}), "retained distinct versions");
            writeMarker(card, 13); check(card.flush(), "back up newest main");
            const auto same = matching(dir, u8"卡 A_");
            writeMarker(card, 13); check(card.flush() && matching(dir, u8"卡 A_") == same, "dedup newest backup");
            check(card.close(), "rotation close");
            const auto broken = Bytes{3,2,1};
            writeFile(main, broken);
            const auto badBackup = dir / u8"卡 A_new.ps2";
            writeFile(badBackup, {0});
            fs::last_write_time(badBackup, fs::file_time_type::clock::now() + std::chrono::hours(1));
            check(child(exe,t.path,"child-open") == 0 && readFile(main) == marked(good,13), "restore newest valid preimage");
            auto aside = matching(t.path, u8"卡 A.damaged-");
            check(aside.size() == 1 && readFile(aside.front()) == broken, "wrong-size damage quarantined byte for byte");
            writeFile(main, {});
            check(child(exe,t.path,"child-open") == 0 && readFile(main) == marked(good,13) &&
                  matching(t.path, u8"卡 A.damaged-").size() == 2, "empty main and backups restore");
        }
        {
            TempDir t;
            const auto main = t.path / cardName;
            Bytes damaged = good;
            damaged[1] ^= 3;
            writeFile(main, damaged);
            check(child(exe,t.path,"child-write") == 0 && readFile(main) == marked(damaged,17), "mount exact-size damage as-is");
            const auto aside = matching(t.path, u8"卡 A.damaged-");
            check(aside.size() == 1 && readFile(aside.front()) == damaged, "exact-size damage quarantined");
        }
        {
            TempDir t;
            const auto main = t.path / cardName, dir = t.path / u8"卡 A.backups";
            writeFile(main, good);
            setEnv("PS2_MC_BACKUP_INTERVAL_SEC", {});
            mc::RawMemoryCard card;
            check(card.open(main), "default cadence mount");
            for (uint8_t v : {uint8_t{1}, uint8_t{2}}) { writeMarker(card, v); check(card.flush(), "scheduled save"); }
            auto copies = matching(dir, u8"卡 A_");
            check(copies.size() == 1 && readFile(copies.front()) == good, "default cadence keeps first preimage");
            const uint8_t invalid = 0;
            check(card.writeBytes(0, &invalid, 1) == 1 && card.flush(), "force within cadence");
            copies = matching(dir, u8"卡 A_");
            const auto lastGood = marked(good,2);
            check(copies.size() == 2 && (readFile(copies[0]) == lastGood || readFile(copies[1]) == lastGood),
                  "invalid write preserves latest verified preimage despite cadence");
        }
        {
            TempDir t;
            const auto main = t.path / cardName, dir = t.path / u8"卡 A.backups";
            writeFile(main, good);
            mc::RawMemoryCard card;
            setEnv("PS2_MC_BACKUP", "0"); setEnv("PS2_MC_BACKUP_INTERVAL_SEC", {});
            check(card.open(main), "opt-out mount");
            writeMarker(card, 55); check(card.flush() && !fs::exists(dir), "opt out of scheduled backups");
            const uint8_t invalid = 0;
            check(card.writeBytes(0,&invalid,1) == 1 && card.flush(), "invalid write forces backup");
            auto copies = matching(dir,u8"卡 A_");
            check(copies.size() == 1 && readFile(copies.front()) == marked(good,55), "preserve last good image even on forced backup");
            uint8_t value = 0;
            check(card.readBytes(markerAt,&value,1) == 1 && value == 55 &&
                  card.readBytes(SIZE_MAX,&value,1) == 0 && !card.eraseBlock(mc::kPages), "bounded I/O and usage");
            check(card.usage().reads == 1 && card.eraseBlock(4000) && card.usage().erases == 1, "usage counters");
            check(card.close(false), "discard pending erase for fixture");
        }
    }
}

int main(int argc, char **argv)
{
    try
    {
        if (argc != 2) return 2;
        const std::string_view which = argv[1];
        if (which.starts_with("child-")) return childAction(which);
        if (which == "ecc") ecc();
        else if (which == "mcfs") filesystem();
        else if (which == "protocol") protocol();
        else if (which == "durability") durability(std::filesystem::absolute(argv[0]));
        else if (which == "pad-2p") pads();
        else return 2;
        return 0;
    }
    catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
