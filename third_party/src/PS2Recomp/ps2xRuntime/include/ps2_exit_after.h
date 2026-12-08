#pragma once
// [Fixer] PS2_EXIT_AFTER_SECONDS / PS2_EXIT_AFTER_FIELDS: an automated run (PGO training, A/B timing, sweeps) stops
// itself through the normal shutdown once a limit is reached, so the GS thread stops first, logs and memory cards are
// flushed and the runner's exit path runs (a PGO training build writes its profile there). Killing the process
// instead loses all of that.
//
// - PS2_EXIT_AFTER_SECONDS=<s>: host seconds since PS2Runtime::run() started (fractions allowed).
// - PS2_EXIT_AFTER_FIELDS=<n>: guest VBlank fields (about 59.94 per second NTSC, 50 PAL). Steadier than seconds when
//   the host is slow, e.g. in an instrumented build.
// Both set: whichever comes first. Unset, empty, zero or malformed: off. DOD_ names work as for every PS2_ switch.
// When the limit is reached PS2Runtime::run() prints "[run] exit-after: ... stopping cleanly".
//
// Not to be confused with DOD_TEST_EXIT_AFTER (and its PS2_TEST_EXIT_AFTER alias), which counts from the new game the
// DoD reference runner detects and does nothing in other runners.

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace ps2x
{
    struct ExitAfter
    {
        double seconds = 0.0; // 0: off
        uint64_t fields = 0;  // 0: off

        bool enabled() const { return seconds > 0.0 || fields > 0; }

        // Empty when no limit is reached yet, else what was reached ("95.0 s", "5700 fields").
        std::string reached(double hostSeconds, uint64_t guestFields) const
        {
            char text[64] = {};
            if (seconds > 0.0 && hostSeconds >= seconds)
                std::snprintf(text, sizeof(text), "%.1f s", hostSeconds);
            else if (fields > 0 && guestFields >= fields)
                std::snprintf(text, sizeof(text), "%llu fields", static_cast<unsigned long long>(guestFields));
            return text;
        }

        static double parseSeconds(const char *text)
        {
            if (!text || !*text)
                return 0.0;
            char *end = nullptr;
            errno = 0;
            const double v = std::strtod(text, &end);
            if (errno != 0 || end == text || *end != '\0' || !std::isfinite(v) || v <= 0.0)
                return 0.0;
            return v;
        }

        static uint64_t parseFields(const char *text)
        {
            if (!text || !*text || *text == '-')
                return 0;
            char *end = nullptr;
            errno = 0;
            const unsigned long long v = std::strtoull(text, &end, 10);
            if (errno != 0 || end == text || *end != '\0')
                return 0;
            return static_cast<uint64_t>(v);
        }

        static const char *variable(const char *ps2Name, const char *dodName)
        {
            const char *v = std::getenv(ps2Name);
            return (v && *v) ? v : std::getenv(dodName);
        }

        static ExitAfter fromEnvironment()
        {
            ExitAfter limits;
            limits.seconds = parseSeconds(variable("PS2_EXIT_AFTER_SECONDS", "DOD_EXIT_AFTER_SECONDS"));
            limits.fields = parseFields(variable("PS2_EXIT_AFTER_FIELDS", "DOD_EXIT_AFTER_FIELDS"));
            return limits;
        }
    };
}
