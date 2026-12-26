#pragma once
// Smooths the emulator's 48 kHz stereo audio for a device that pulls it at a
// fixed rate (AAudio's callback). When the emulation runs a little slow, it is
// played a little slower (up to kMinStep: a slight pitch drop, changed slowly) instead of
// running dry; when it does run dry, the sound fades out instead of stopping on
// a step (the crackle), and it comes back, faded in, once kTarget frames are
// queued again (fewer, longer gaps instead of many tiny ones). Not thread safe:
// one caller (the audio callback).
#include "orca/core/bits.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <span>
#include <vector>

namespace orca::frontend {

class AudioOut {
public:
    static constexpr std::size_t kTarget = 3840;   // frames queued (80 ms) before playing, and kept
    static constexpr std::size_t kMax = 4 * kTarget; // more than this: the oldest frames go
    static constexpr std::size_t kRamp = 96;       // frames of fade in / out (2 ms)
    static constexpr double kMinStep = 0.95;       // input frames per output frame when short
    static constexpr double kMaxStep = 1.02;       // ... when ahead (catches up on latency)

    // `pull` appends what the emulator produced (interleaved stereo) and returns
    // how many samples it wrote into its span.
    using Pull = std::function<std::size_t(std::span<s16>)>;

    // fills `out` (interleaved stereo); returns the frames that were silence
    std::size_t render(std::span<s16> out, const Pull& pull) {
        // take everything waiting
        for (;;) {
            const std::size_t at = buf_.size();
            buf_.resize(at + 4096);
            const std::size_t got = pull(std::span<s16>(buf_.data() + at, 4096));
            buf_.resize(at + got);
            if (got < 4096) break;
        }
        if (buf_.size() / 2U > kMax) { // far behind the emulator: drop the oldest
            const std::size_t drop = (buf_.size() / 2U - kTarget) * 2U;
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(drop));
            pos_ = 0.0;
        }
        const std::size_t frames = out.size() / 2U;
        std::size_t silent = 0;
        // the playback rate moves slowly, once a callback (a rate that followed the queue
        // sample by sample made the pitch wobble)
        {
            const double fill = static_cast<double>(buf_.size() / 2U) / static_cast<double>(kTarget);
            const double want = std::clamp(1.0 + 0.1 * (fill - 1.0), kMinStep, kMaxStep);
            step_ += (want - step_) * 0.05;
        }
        for (std::size_t f = 0; f < frames; ++f) {
            const std::size_t have = buf_.size() / 2U;
            if (!playing_ && have >= kTarget) { playing_ = true; ramp_in_ = 0; }
            const auto i = static_cast<std::size_t>(pos_);
            if (playing_ && i + 1U >= have) { // ran dry: fade out from the last frame
                playing_ = false;
                ramp_out_ = kRamp;
                ++underruns_;
            }
            if (!playing_) {
                if (ramp_out_ > 0U) {
                    const double g = static_cast<double>(ramp_out_) / static_cast<double>(kRamp + 1U);
                    out[2U * f] = static_cast<s16>(std::lround(last_[0] * g));
                    out[2U * f + 1U] = static_cast<s16>(std::lround(last_[1] * g));
                    --ramp_out_;
                } else {
                    out[2U * f] = out[2U * f + 1U] = 0;
                }
                ++silent;
                continue;
            }
            const double fr = pos_ - static_cast<double>(i);
            const double gain = ramp_in_ < kRamp ? static_cast<double>(++ramp_in_) / static_cast<double>(kRamp) : 1.0;
            for (unsigned c = 0; c < 2U; ++c) {
                const double a = buf_[2U * i + c], b = buf_[2U * (i + 1U) + c];
                last_[c] = (a + (b - a) * fr) * gain;
                out[2U * f + c] = static_cast<s16>(std::clamp(std::lround(last_[c]), -32768L, 32767L));
            }
            pos_ += step_; // a little slower while the queue is under the target, a little faster over it
        }
        const auto used = static_cast<std::size_t>(pos_);
        const std::size_t keep_from = std::min(used, buf_.size() / 2U);
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(keep_from * 2U));
        pos_ -= static_cast<double>(keep_from);
        if (!playing_) pos_ = 0.0;
        return silent;
    }

    std::size_t queued_frames() const noexcept { return buf_.size() / 2U; }
    u64 underruns() const noexcept { return underruns_; }

private:
    std::vector<s16> buf_;
    double pos_{0.0};
    double step_{1.0};
    bool playing_{false};
    std::size_t ramp_in_{kRamp}, ramp_out_{0};
    double last_[2]{0.0, 0.0};
    u64 underruns_{0};
};

} // namespace orca::frontend
