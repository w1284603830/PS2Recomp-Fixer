// Neutral host-utility cases adapted from exoteric33/ps2-native-recomp at f6d3068 (MIT).
#include "ps2_hide_home.h"
#include "ps2_host_os.h"
#include "ps2_picture_pace.h"
#include "ps2_stick_map.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string_view>
#include <vector>

namespace {

int g_failed = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++g_failed;
    }
}

void env(const char *name, const char *value) {
#ifdef _WIN32
    check(_putenv_s(name, value) == 0, "set environment");
#else
    check((*value ? setenv(name, value, 1) : unsetenv(name)) == 0, "set environment");
#endif
}

void expect(const char *what, int vx, int vy, int bx, int by, int tol = 0) {
    std::uint8_t x = 0, y = 0;
    ps2stick::toBytes(vx, vy, x, y);
    const bool ok = std::abs(x - bx) <= tol && std::abs(y - by) <= tol;
    std::printf("%s %-34s in %6d %6d -> %3u %3u (want %3d %3d)\n", ok ? "ok  " : "FAIL", what, vx, vy, x, y, bx, by);
    if (!ok) ++g_failed;
}

void stickMap() {
    expect("centre", 0, 0, 0x80, 0x80);
    expect("cardinal: right", 32767, 0, 255, 128);
    expect("cardinal: left", -32768, 0, 0, 128);
    expect("cardinal: down", 0, 32767, 128, 255);
    expect("cardinal: up", 0, -32768, 128, 0);
    expect("cardinal half push is not stretched", 16384, 0, 192, 128);
    // a round gate pushed fully on a diagonal reads about 0.707 per axis: the corner of the square
    expect("diagonal full, down-right", 23170, 23170, 255, 255);
    expect("diagonal full, up-left", -23170, -23170, 0, 0);
    expect("diagonal full, up-right", 23170, -23170, 255, 0);
    expect("diagonal full, down-left", -23170, 23170, 0, 255);
    // the direction is kept: 30 degrees, full push
    expect("30 degrees, full push", 28378, 16384, 255, 201, 1);  // y = x * tan 30 deg
    // half push on the diagonal: still half the length, now 0.5 per axis (the console's pad would read about the same)
    expect("diagonal half push", 11585, 11585, 192, 192, 1);
    // a push already in the corner (a square-gate pad) stays there; nothing is pushed past the byte range
    expect("square-gate corner", 32767, 32767, 255, 255);
    expect("square-gate corner, negative", -32768, -32768, 0, 0);
    // the dead zone is the game's own: small pushes stay small, near the middle, and a drift on one axis does not move
    expect("small drift on one axis", 800, 0, 0x80 + 3, 128);
    expect("small diagonal push", 800, 800, 0x80 + 4, 0x80 + 4, 1);
    // never shorter than before: each byte moves away from the middle by at least what the plain mapping gave
    int worse = 0;
    for (int vx = -32768; vx <= 32767; vx += 257)
        for (int vy = -32768; vy <= 32767; vy += 251) {
            std::uint8_t x, y;
            ps2stick::toBytes(vx, vy, x, y);
            const int px = (vx + 32768) >> 8, py = (vy + 32768) >> 8;
            const bool xs = std::abs(static_cast<int>(x) - 128) + 1 >= std::abs(px - 128);
            const bool ys = std::abs(static_cast<int>(y) - 128) + 1 >= std::abs(py - 128);
            const bool same_side = (vx == 0 || (x >= 128) == (vx > 0) || x == 128) && (vy == 0 || (y >= 128) == (vy > 0) || y == 128);
            if (!xs || !ys || !same_side) ++worse;
        }
    std::printf("%s a sweep of the whole range: no byte moves toward the middle or across it (%d odd)\n", worse ? "FAIL" : "ok  ", worse);
    if (worse) ++g_failed;
    check(ps2stick::floatAxisToS16(-1) == -32768 && ps2stick::floatAxisToS16(0) == 0 &&
          ps2stick::floatAxisToS16(1) == 32767, "raylib signed endpoints and centre");
    check(ps2stick::floatAxisToS16(-2) == -32768 && ps2stick::floatAxisToS16(2) == 32767, "raylib clamps");
    env("PS2_STICK_SQUARE", "");
    env("DOD_STICK_SQUARE", "");
    check(ps2stick::squareMappingEnabled(), "default square gate");
    env("DOD_STICK_SQUARE", "0");
    check(!ps2stick::squareMappingEnabled(), "legacy disable");
    env("PS2_STICK_SQUARE", "1");
    check(ps2stick::squareMappingEnabled(), "primary enables over legacy disable");
    env("DOD_STICK_SQUARE", "1");
    env("PS2_STICK_SQUARE", "0");
    check(!ps2stick::squareMappingEnabled(), "primary disables over legacy enable");
    std::uint8_t x, y;
    ps2stick::mapPair(23170, -23170, x, y, ps2stick::squareMappingEnabled());
    check(x == 218 && y == 37, "legacy linear pair");
    env("PS2_STICK_SQUARE", "00");
    ps2stick::mapPair(23170, -23170, x, y, ps2stick::squareMappingEnabled());
    check(x == 255 && y == 0, "only an exact zero opts out");
    ps2stick::toBytesLinear(-45000, 45000, x, y);
    check(x == 0 && y == 255, "linear pair clamps");
}

using ps2host::HomeNames;

void checkText(const char *what, const std::string &got, const std::string &want) {
    if (got == want) return;
    ++g_failed;
    std::printf("FAIL %s\n  got:  %s\n  want: %s\n", what, got.c_str(), want.c_str());
}

// the text fed in pieces of `piece` bytes, as the log copy gets it from its pipe
static std::string streamed(const std::string &text, const HomeNames &h, std::size_t piece) {
    std::string held, out;
    char prev = 0;
    for (std::size_t at = 0; at <= text.size(); at += piece) {
        const bool last = at + piece > text.size();
        held += text.substr(at, piece);
        const ps2host::Hidden r = ps2host::hideHome(held.data(), held.size(), h, last, prev);
        out.append(held, 0, r.out);
        held.erase(0, r.used);
        if (last) break;
    }
    return out + held;
}

static void both(const char *what, const HomeNames &h, const std::string &text, const std::string &want) {
    checkText(what, ps2host::hideHome(text, h), want);
    for (std::size_t piece : {1u, 2u, 3u, 7u, 16u}) checkText((std::string(what) + " (in pieces of " + std::to_string(piece) + ")").c_str(), streamed(text, h, piece), want);
}

void hideHome() {
    HomeNames win;
    ps2host::addHome(win, "C:\\Users\\al", true);
    ps2host::addHome(win, "C:\\Users\\AL~1", true);
    ps2host::addHome(win, "/c/Users/al", true);
    both("windows path", win, "[log] this log is also written to C:\\Users\\al\\Desktop\\x\\games\\sample\\logs\\a.log\n",
         "[log] this log is also written to ~\\Desktop\\x\\games\\sample\\logs\\a.log\n");
    both("forward slashes", win, "[vu-live] compiler C:/Users/al/Desktop/x/tools/portable/llvm/bin/clang++.exe\n",
         "[vu-live] compiler ~/Desktop/x/tools/portable/llvm/bin/clang++.exe\n");
    both("mixed slashes and case", win, "program: c:/users\\AL\\Desktop/x\\program.elf", "program: ~\\Desktop/x\\program.elf");
    both("the folder alone", win, "home is C:\\Users\\al.", "home is ~.");
    both("closing slash", win, "\"C:\\Users\\al\\\"", "\"~\\\"");
    both("short form", win, "C:\\Users\\AL~1\\AppData\\Local\\Temp\\x", "~\\AppData\\Local\\Temp\\x");
    both("git bash form", win, "cd /c/Users/al/Desktop && ls", "cd ~/Desktop && ls");
    both("two in a line", win, "--disc C:\\Users\\al\\a.iso --memcard C:\\Users\\al\\b.ps2", "--disc ~\\a.iso --memcard ~\\b.ps2");
    both("another user", win, "C:\\Users\\alice\\Desktop\\x", "C:\\Users\\alice\\Desktop\\x");
    both("another user, dotted", win, "C:\\Users\\al.bob\\x and C:\\Users\\al_2", "C:\\Users\\al.bob\\x and C:\\Users\\al_2");
    both("outside the home folder", win, "D:\\games\\C:\\Users\\al\\x E:\\Users\\al\\x", "D:\\games\\C:\\Users\\al\\x E:\\Users\\al\\x");
    both("only starts like it", win, "C:\\Users\\a and C:\\Users\\", "C:\\Users\\a and C:\\Users\\");
    both("nothing to do", win, "[gpu] adapter Intel(R) UHD Graphics\n", "[gpu] adapter Intel(R) UHD Graphics\n");
    both("non-ASCII after it", win, "C:\\Users\\al\xC3\xA9\\x", "C:\\Users\\al\xC3\xA9\\x");

    HomeNames prefix_of_other;  // C:\Users\al is a prefix of C:\Users\alice: only al's own paths change
    ps2host::addHome(prefix_of_other, "C:\\Users\\alice", true);
    ps2host::addHome(prefix_of_other, "C:\\Users\\al", true);
    both("al vs alice", prefix_of_other, "C:\\Users\\al\\x C:\\Users\\alice\\y C:\\Users\\alicex\\z", "~\\x ~\\y C:\\Users\\alicex\\z");

    HomeNames posix;
    ps2host::addHome(posix, "/home/al/", false);
    both("linux", posix, "[log] this log is also written to /home/al/ps2/games/sample/logs/a.log", "[log] this log is also written to ~/ps2/games/sample/logs/a.log");
    both("linux: case counts", posix, "/HOME/AL/x /home/al", "/HOME/AL/x ~");
    both("linux: backslash is a name", posix, "/home/al\\x", "/home/al\\x");
    both("linux: inside another path", posix, "/mnt/old/home/al/x", "/mnt/old/home/al/x");
    both("linux: another user", posix, "/home/alice/x /home/al:/usr/bin", "/home/alice/x ~:/usr/bin");
    HomeNames mac;
    ps2host::addHome(mac, "/Users/al", false);
    both("macos", mac, "card: /Users/al/Library/x.ps2 (and /Users/al)", "card: ~/Library/x.ps2 (and ~)");

    HomeNames none;  // too short to replace: never touched
    checkText("drive root refused", std::to_string(ps2host::addHome(none, "C:\\", true)), "0");
    checkText("root refused", std::to_string(ps2host::addHome(none, "/", false)), "0");
    checkText("short refused", std::to_string(ps2host::addHome(none, "/a", false)), "0");
    both("no home folder", none, "C:\\Users\\al\\x /home/al", "C:\\Users\\al\\x /home/al");

    // the crash handler's in-place call: never longer, no allocation
    char crash[] = "[mc] the newest card is kept in C:\\Users\\al\\x\\sample.crash.ps2\n";
    char prev = 0;
    const ps2host::Hidden r = ps2host::hideHome(crash, sizeof crash - 1, win, true, prev);
    checkText("in place", std::string(crash, r.out), "[mc] the newest card is kept in ~\\x\\sample.crash.ps2\n");

}

void processHome(bool full, bool legacy) {
#ifdef _WIN32
    check(_wputenv_s(L"USERPROFILE", L"C:\\Users\\\u5b89") == 0, "set wide home");
    const std::string path = "C:/Users/\xe5\xae\x89";
#else
    const std::string path = "/home/\xe5\xae\x89";
    env("HOME", path.c_str());
#endif
    env("PS2_LOG_FULL_PATHS", legacy ? "" : (full ? "1" : "0"));
    env("DOD_LOG_FULL_PATHS", legacy || !full ? "1" : "0");
    if (full) ps2host::installCrashHandler();
    else ps2host::configureHostProcess();
    env("PS2_LOG_FULL_PATHS", full ? "0" : "1");
    check((ps2host::homeNames().count == 0) == full, "process home cached during setup");
    checkText("Unicode process home", ps2host::hideHome(path + "/file"), full ? path + "/file" : "~/file");
#ifdef _WIN32
    const std::string bash = "/c" + path.substr(2);
    checkText("process Git Bash home", ps2host::hideHome(bash + "/file"), full ? bash + "/file" : "~/file");
#endif
}

struct Run {
    std::vector<std::uint64_t> pictures;  // the refresh of each picture
    int holds = 0;
};

// `work`: refreshes of work after a picture before the game waits for the next vertical blank. Refresh k starts at time k.
Run play(int every, double work, int count) {
    ps2pace::Hold hold;
    hold.every = every;
    Run run;
    double t = 0.25;  // the game starts a quarter into refresh 0
    for (int i = 0; i < count; ++i) {
        const auto shown = static_cast<std::uint64_t>(std::floor(t + work)) + 1;  // the vertical blank after its work
        run.pictures.push_back(shown);
        const std::uint64_t until = hold.picture(shown);
        hold.picture(shown);  // the second display buffer register in the same refresh: the same picture, no second hold
        if (until) ++run.holds, t = static_cast<double>(until);
        else t = static_cast<double>(shown);
    }
    return run;
}

// Every gap between two pictures after the first few, which settle.
bool gaps_are(const Run &r, std::uint64_t gap) {
    for (std::size_t i = 3; i < r.pictures.size(); ++i)
        if (r.pictures[i] - r.pictures[i - 1] != gap) return false;
    return true;
}

void paceFlip() {
    // A game whose work fits in one refresh shows a picture every refresh; held to 30 it shows one every second refresh.
    const Run off = play(1, 0.4, 40), on = play(2, 0.4, 40);
    check(gaps_are(off, 1) && off.holds == 0, "off: a quick game shows a picture every refresh, never held");
    check(gaps_are(on, 2), "pace 30: a quick game shows a picture every second refresh");
    check(on.holds >= 38, "pace 30: a quick game is held once for every picture");
    // 30 pictures a second: once settled (the first hold comes at the second picture), 30 more pictures take 60 refreshes
    const Run sixty = play(2, 0.4, 32);
    check(sixty.pictures[31] - sixty.pictures[1] == 60, "pace 30: 30 pictures in 60 refreshes");
    // A game that already needs more than one refresh is not slowed further.
    const Run slow = play(2, 1.5, 40), slow_off = play(1, 1.5, 40);
    check(gaps_are(slow, 2) && slow.holds == 0 && slow.pictures == slow_off.pictures, "pace 30: a game at 30 on its own runs the same, never held");
    const Run slower = play(2, 2.5, 40), slower_off = play(1, 2.5, 40);
    check(gaps_are(slower, 3) && slower.holds == 0 && slower.pictures == slower_off.pictures, "pace 30: a game at 20 stays at 20, never held");
    // A game that is quick in some pictures and slow in others: held only in the quick ones.
    {
        ps2pace::Hold hold;
        hold.every = 2;
        std::uint64_t t = 0;
        int held = 0;
        const double works[] = {0.3, 0.3, 1.6, 0.3, 2.2, 0.3, 0.3};
        std::vector<std::uint64_t> shown;
        double now = 0.1;
        for (double w : works) {
            const auto at = static_cast<std::uint64_t>(std::floor(now + w)) + 1;
            shown.push_back(at);
            t = hold.picture(at);
            if (t) ++held, now = static_cast<double>(t);
            else now = static_cast<double>(at);
        }
        // A picture is shown at once and the game held after it, so a quick picture right after a slow one comes one refresh
        // later; the game is held then and the next quick one is two refreshes on again.
        const std::vector<std::uint64_t> expected = {1, 2, 5, 6, 10, 11, 13};
        check(shown == expected && held == 4, "pace 30: mixed quick and slow pictures, held only after the quick ones");
    }
    check(gaps_are(play(3, 0.4, 40), 3), "pace 20: a quick game shows a picture every third refresh");

    // Films (#44): while the video decoder is given work the game is not held; a few refreshes after it stops, it is again.
    // The made-up game works 0.4 refresh a picture; the decoder is busy in refreshes 20 to 59 (the kernel notes it once a refresh,
    // at the vertical blank, before the game's picture of that refresh).
    {
        ps2pace::Hold hold;
        hold.every = 2;
        std::vector<std::uint64_t> shown, held_at;
        double t = 0.25;
        for (int i = 0; i < 120; ++i) {
            const auto at = static_cast<std::uint64_t>(std::floor(t + 0.4)) + 1;
            for (std::uint64_t f = shown.empty() ? 0 : shown.back() + 1; f <= at; ++f)
                if (f >= 20 && f < 60) hold.decoder(f);
            shown.push_back(at);
            const std::uint64_t until = hold.picture(at);
            if (until) held_at.push_back(at), t = static_cast<double>(until);
            else t = static_cast<double>(at);
        }
        bool before = true, during = true, after = true;
        std::uint64_t first_after = 0;
        for (std::size_t i = 1; i < shown.size(); ++i) {
            const std::uint64_t gap = shown[i] - shown[i - 1];
            if (shown[i] < 20 && i > 3) before = before && gap == 2;
            if (shown[i] >= 22 && shown[i] < 60) during = during && gap == 1;
            if (shown[i] >= 60 + ps2pace::kFilmRefreshes + 3 && !first_after) first_after = i;
        }
        for (std::size_t i = first_after; i < shown.size(); ++i) after = after && shown[i] - shown[i - 1] == 2;
        bool none_held_in_film = true;
        std::uint64_t first_held_after = 0;
        for (std::uint64_t h : held_at) {
            if (h >= 20 && h < 60) none_held_in_film = false;
            if (h >= 60 && !first_held_after) first_held_after = h;
        }
        check(before, "film: before the decoder starts, a quick game is held to every second refresh");
        check(during && none_held_in_film, "film: while the decoder is busy, a picture every refresh and never held");
        check(first_held_after && first_held_after <= 60 + ps2pace::kFilmRefreshes + 2, "film: held again a few refreshes after the decoder stops");
        check(after, "film: after it, every second refresh again");
    }

    // The end-of-run count.
    {
        ps2pace::Count n;
        for (std::uint64_t f : {1, 2, 2, 4, 7, 12}) n.picture(f);
        check(n.pictures == 5 && n.gaps[0] == 1 && n.gaps[1] == 1 && n.gaps[2] == 1 && n.gaps[3] == 1, "count: five pictures, one gap of each size");
    }

    // Setting syntax.
    check(ps2pace::parse("30") == 2 && ps2pace::parse(" 30 flip ") == 2 && ps2pace::parse("20") == 3 && ps2pace::parse("15") == 4,
          "setting: 30, '30 flip', 20, 15");
    check(ps2pace::parse("off") == 1 && ps2pace::parse("60") == 1 && ps2pace::parse("OFF") == 1, "setting: off and 60 turn it off");
    check(!ps2pace::parse("45") && !ps2pace::parse("30 swap") && !ps2pace::parse(""), "setting: 45, '30 swap' and nothing are not settings");
    check(ps2pace::parse("30 copy") == 2 && ps2pace::parseSetting("30 copy").sign == ps2pace::Sign::Copy &&
              ps2pace::parseSetting("30").sign == ps2pace::Sign::Flip && ps2pace::parseSetting("30 flip").sign == ps2pace::Sign::Flip,
          "setting: '30 copy' is 30 with the copy sign, '30' and '30 flip' the swap sign");
    check(gaps_are(play(4, 0.4, 40), 4), "pace 15: one picture every fourth refresh");
    for (const char *word : {"no", "none", "0", "50", "60", "off"})
        check(ps2pace::parse(word) == 1, "off aliases");
    check(ps2pace::parse("25") == 2, "25 uses every second refresh");
    env("PS2_PACE", "");
    env("DOD_PACE", "");
    check(ps2pace::readSettingFromEnv().every == 1, "pace is opt-in");
    env("DOD_PACE", "20 copy");
    const auto legacy = ps2pace::readSettingFromEnv();
    check(legacy.every == 3 && legacy.sign == ps2pace::Sign::Copy, "legacy pace fallback");
    env("PS2_PACE", "30");
    check(ps2pace::readSettingFromEnv().every == 2 && ps2pace::readSettingFromEnv().sign == ps2pace::Sign::Flip, "primary pace wins");
    env("PS2_PACE", "30 flip copy");
    const auto invalid = ps2pace::readSettingFromEnv();
    check(invalid.every == 1 && invalid.sign == ps2pace::Sign::Flip, "invalid primary pace is off");
}

// FRAME_1: FBP in bits 0-8 (units of 2048 words), FBW in bits 16-21, PSM in bits 24-29, FBMSK in bits 32-63 (GS manual).
std::uint64_t frame_reg(std::uint64_t fbp, std::uint64_t fbw = 10, std::uint64_t psm = 0, std::uint64_t mask = 0) {
    return fbp | fbw << 16 | psm << 24 | mask << 32;
}
// DISPFB1/2: FBP in bits 0-8 (the same unit), FBW in bits 9-14, PSM in bits 15-19, DBX/DBY above.
std::uint64_t dispfb_reg(std::uint64_t fbp, std::uint64_t fbw = 10, std::uint64_t psm = 0, std::uint64_t dbx = 0, std::uint64_t dby = 0) {
    return fbp | fbw << 9 | psm << 15 | dbx << 32 | dby << 43;
}

struct Gs {
    std::uint64_t pmode = 1, dispfb1 = 0, dispfb2 = 0;
};

// What the kernel does with a FRAME write (gs::frame_set, kernel::pace_copy), for a game whose pace uses the copy sign.
struct Kernel {
    ps2pace::Hold hold;
    ps2pace::Count copies;
    int holds = 0;
    std::uint64_t until = 0;
    void frame_write(const Gs &gs, std::uint64_t value, std::uint64_t refresh) {
        if (!ps2pace::intoShown(value, gs.pmode, gs.dispfb1, gs.dispfb2)) return;
        copies.picture(refresh);
        if (const std::uint64_t u = hold.copied(refresh)) ++holds, until = u;
    }
};

constexpr std::uint64_t kShown = 0x000, kWork = 0x070;  // the TV's buffer at base 0, the game's own picture at 0x70 * 2048 words

// A one-buffer game: it draws its picture into the work buffer for `work` refreshes, copies it into the shown buffer (FRAME at the shown
// base, then a second pass for the overlay, the same refresh), waits for the next vertical blank and starts the next picture. Refresh k
// starts at time k. Returns the refresh of each copy.
std::vector<std::uint64_t> one_buffer(Kernel &k, double work, int count) {
    Gs gs;
    gs.dispfb1 = dispfb_reg(kShown);
    std::vector<std::uint64_t> copied;
    double t = 0.25;
    for (int i = 0; i < count; ++i) {
        const auto start = static_cast<std::uint64_t>(std::floor(t));
        k.frame_write(gs, frame_reg(kWork), start);                       // the 3D picture
        k.frame_write(gs, frame_reg(0x0A0, 4, 0x02), start);              // a shadow map somewhere else
        const auto done = static_cast<std::uint64_t>(std::floor(t + work));
        k.until = 0;
        k.frame_write(gs, frame_reg(kShown), done);                       // the copy into the shown buffer
        k.frame_write(gs, frame_reg(kShown, 10, 0, 0xFF000000u), done);   // the overlay on top, the same refresh: the same picture
        copied.push_back(done);
        t = k.until ? static_cast<double>(k.until) : static_cast<double>(done + 1);  // held to that vertical blank, or the next one
    }
    return copied;
}

bool gaps_are(const std::vector<std::uint64_t> &r, std::uint64_t gap) {
    for (std::size_t i = 3; i < r.size(); ++i)
        if (r[i] - r[i - 1] != gap) return false;
    return true;
}

void paceCopy() {
    // The sign itself.
    check(ps2pace::intoShown(frame_reg(0), 1, dispfb_reg(0), 0), "FRAME_1 at the base DISPFB1 shows (EN1 on): into the shown buffer");
    check(ps2pace::intoShown(frame_reg(0x46, 10, 0x02, 0xFFFFFFFFu), 1, dispfb_reg(0x46, 10, 0x00, 5, 7), 0),
          "only the base counts: FBW, PSM, the write mask and DBX/DBY do not");
    check(!ps2pace::intoShown(frame_reg(0x70), 1, dispfb_reg(0), 0), "FRAME_1 at another base: not the shown buffer");
    check(!ps2pace::intoShown(frame_reg(0), 0, dispfb_reg(0), dispfb_reg(0)), "no read circuit on (PMODE 0): nothing is shown");
    check(!ps2pace::intoShown(frame_reg(0x46), 1, dispfb_reg(0), dispfb_reg(0x46)), "DISPFB2's base with only EN1 on: not shown");
    check(ps2pace::intoShown(frame_reg(0x46), 2, dispfb_reg(0), dispfb_reg(0x46)), "DISPFB2's base with EN2 on: shown");
    check(ps2pace::intoShown(frame_reg(0x46), 3, dispfb_reg(0), dispfb_reg(0x46)) && ps2pace::intoShown(frame_reg(0), 3, dispfb_reg(0), dispfb_reg(0x46)),
          "both circuits on: either base is shown");
    check(ps2pace::intoShown(frame_reg(0x100), 1, dispfb_reg(0x100, 1), 0),
          "FBP is 9 bits in both: bit 9 of DISPFB (the lowest bit of FBW) is not part of the base");

    // A one-buffer game that is quick (0.4 of a refresh): a copy every refresh with the pace off, every second one with 'pace = 30 copy'.
    {
        Kernel off;
        const std::vector<std::uint64_t> r = one_buffer(off, 0.4, 40);
        check(gaps_are(r, 1) && off.holds == 0, "one buffer, pace off: a picture every refresh, never held");
        check(off.copies.pictures == 40, "one buffer, pace off: the count sees 40 pictures in 40 refreshes (two FRAME writes a refresh count once)");
        check(off.copies.gaps[0] == 39, "one buffer, pace off: 39 gaps of 1 refresh");
    }
    {
        Kernel on;
        on.hold.every = 2;
        const std::vector<std::uint64_t> r = one_buffer(on, 0.4, 40);
        check(gaps_are(r, 2), "one buffer, 'pace = 30 copy': a picture every second refresh");
        check(on.holds >= 38, "one buffer, 'pace = 30 copy': held once for every picture");
        check(r[31] - r[1] == 60, "one buffer, 'pace = 30 copy': 30 pictures in 60 refreshes");
        check(on.copies.gaps[1] >= 38 && on.copies.gaps[0] <= 1, "one buffer, 'pace = 30 copy': the count sees the gaps of 2 (one gap of 1 before the first hold)");
    }
    {
        Kernel twenty;
        twenty.hold.every = 3;
        check(gaps_are(one_buffer(twenty, 0.4, 40), 3), "one buffer, 'pace = 20 copy': a picture every third refresh");
    }
    {   // a game that already needs 1.5 refreshes a picture is not held, the same as with the pace off
        Kernel slow, slow_off;
        slow.hold.every = 2;
        const std::vector<std::uint64_t> a = one_buffer(slow, 1.5, 40), b = one_buffer(slow_off, 1.5, 40);
        check(a == b && slow.holds == 0, "one buffer, slow (1.5 refreshes a picture): not held, the same pictures as with the pace off");
    }

    // A two-buffer game: it draws into the buffer the TV does not show and swaps DISPFB at the vertical blank. Its FRAME is never the
    // shown buffer, so the copy count stays at 0 and the swap count is what the line uses.
    {
        Gs gs;
        Kernel k;
        ps2pace::Count flips;
        std::uint64_t front = 0x000, back = 0x046;
        gs.dispfb1 = dispfb_reg(front);
        for (std::uint64_t refresh = 0; refresh < 60; ++refresh) {
            k.frame_write(gs, frame_reg(back), refresh);
            std::swap(front, back);
            gs.dispfb1 = dispfb_reg(front);
            flips.picture(refresh);
        }
        check(k.copies.pictures == 0 && flips.pictures == 60, "two buffers: no copy sign, 60 swaps in 60 refreshes");
    }

    // The setting's words.
    check(ps2pace::parseSetting("30 copy").every == 2 && ps2pace::parseSetting("30 copy").sign == ps2pace::Sign::Copy,
          "setting: '30 copy' is one picture every 2 refreshes by the copy sign");
    check(ps2pace::parseSetting(" 20 COPY ").every == 3 && ps2pace::parseSetting("20 copy").sign == ps2pace::Sign::Copy, "setting: '20 copy', any case");
    check(ps2pace::parseSetting("30").sign == ps2pace::Sign::Flip && ps2pace::parseSetting("30 flip").sign == ps2pace::Sign::Flip,
          "setting: '30' and '30 flip' keep the swap sign");
    check(ps2pace::parseSetting("off copy").every == 1, "setting: 'off copy' is off");
    check(!ps2pace::parseSetting("30 copies").every && !ps2pace::parseSetting("copy").every, "setting: '30 copies' and 'copy' alone are not settings");

}

}  // namespace

// The crash handler keeps the terminate handler installed before it (a runner's own logger) and calls it after the
// minidump. Exit code 0 only if it ran: without the chain, the crash handler aborts.
[[noreturn]] void terminateChain() {
    std::set_terminate([] {
        std::printf("terminate-chain: the earlier handler ran\n");
        std::fflush(stdout);
        std::_Exit(0);
    });
    ps2host::installCrashHandler();
    std::terminate();
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const std::string_view action(argv[1]);
    if (action == "terminate-chain") terminateChain();
    if (action == "stick-map") stickMap();
    else if (action == "hide-home") { hideHome(); processHome(false, false); }
    else if (action == "hide-home-full-paths") processHome(true, false);
    else if (action == "hide-home-legacy-full-paths") processHome(true, true);
    else if (action == "picture-pace") { paceFlip(); paceCopy(); }
    else return 2;
    std::printf("%s: %d failed\n", argv[1], g_failed);
    return g_failed ? 1 : 0;
}
