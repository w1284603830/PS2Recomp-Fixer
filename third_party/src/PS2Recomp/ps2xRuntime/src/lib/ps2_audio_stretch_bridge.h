#pragma once

// [Fixer] Host output policy shared by the IOP producer and the offline audio tests.
#include "ps2_audio_stretch.h"
#include "ps2_output_resampler.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace ps2sound {

inline bool stretchEnabled() {
    const char *primary = std::getenv("PS2_AUDIO_STRETCH");
    const char *alias = std::getenv("DOD_AUDIO_STRETCH");
    return !(primary && std::strcmp(primary, "0") == 0) && !(alias && std::strcmp(alias, "0") == 0);
}

inline double driftStep(double tempo, double queuedMs, double targetMs) {
    if (tempo < 0.995 || queuedMs < 40.0) return 1.0;
    return 1.0 + std::clamp((queuedMs - targetMs) / 1000.0 * 0.1, -0.005, 0.005);
}

class StretchBridge {
public:
    SoundPipe pipe;

    // [Fixer] All rate measurements and notifications belong to the one producer.
    template<class Record>
    void push(ps2audio::OutputResampler &resampler, const std::int16_t *samples, std::size_t frames,
              double now, bool linear, Record&& record) {
        const double step = driftStep(pipe.tempo(), pipe.queued_ms(), pipe.config().target_ms);
        m_stretchScratch.clear();
        resampler.process(samples, frames, step, linear, [&](std::int16_t left, std::int16_t right) {
            record(left, right);
            m_stretchScratch.push_back(left);
            m_stretchScratch.push_back(right);
        });
        const std::size_t outFrames = m_stretchScratch.size() / 2;
        pipe.push(m_stretchScratch.data(), outFrames, now);
        m_stretchFieldFrames += outFrames;
        if (m_lastFrameNotify < 0.0) m_lastFrameNotify = now;
        constexpr std::size_t fieldFrames = kRate / 60;
        if (m_stretchFieldFrames >= fieldFrames || now - m_lastFrameNotify >= 0.025) {
            pipe.frame(now);
            m_lastFrameNotify = now;
            m_stretchFieldFrames = m_stretchFieldFrames >= fieldFrames ? m_stretchFieldFrames - fieldFrames : 0;
        }
    }

private:
    std::vector<std::int16_t> m_stretchScratch;
    std::size_t m_stretchFieldFrames = 0;
    double m_lastFrameNotify = -1.0;
};

} // namespace ps2sound
