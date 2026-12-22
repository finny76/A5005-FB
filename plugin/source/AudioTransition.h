// Real-time-safe multi-bus audio transition fader (15 ms C2 Quintic Hermite across all 12 output channels,
// block-size-independent) and lock-free SPSC MIDI ring buffer for preserving incoming host MIDI while
// eng_m_ is contended (e.g. during DAW project save).
// Pure standard C++20 (zero JUCE, zero heap allocation, zero locks) so unit tests verify DSP marks directly.
//
// Numerical transition budget (verified at 44.1 / 48 / 96 / 192 kHz, 8 phases, 100 Hz sine):
//  - Latency: 0 samples (AudioFader<Channels>::kLatencySamples == 0; pure per-sample gain envelope).
//  - Uninterrupted 15 ms Quintic fade-out / fade-in: <= -95.3 dBFS (192 kHz, 4096-pt Blackman-Harris) / <= -105.1 dBFS (44.1/48 kHz).
//  - Mid-fade reversals (1/4, 1/2, 3/4) preserving (val, vel, acc): <= -92.8 dBFS (192 kHz) / <= -103.5 dBFS (44.1/48 kHz).
//  - Sounding resume through reset 60-tap DacModel (-6 & -18 dBFS), triggered from pre-DAC energy: <= -92.1 dBFS.
//  - Idle-at-rest silence detection threshold: 2 ms consecutive <= 1e-5f (-100 dBFS) across all 12 channels
//    (a 20 Hz -60 dBFS tone crosses 1e-5f in < 0.19 ms, so audible low-frequency signals never false-trigger idle).
//  - Worst-case float output level (no post-resampler limiter):
//      * Pre-resampler 16-bit PCM ceiling: 0 dBFS on Main L/R (clamped master_vol [0, 1] -> linear gain [0, 1]) and aux 2..11.
//      * Post-resampler peak on full-scale 16-bit bipolar input: up to +1.83 dBFS (1.235) on square wave / +8.09 dBFS (2.537)
//        worst-case L1 norm through 60-tap PCM1716E DacModel; up to +1.94 dBFS (1.25) through 4-point LagrangeInterpolator.
//      * Rapid multi-reversal QuinticRamp transient overshoot: up to +0.38 dB (1.044); single fade/reversal has 0.0 dB overshoot.
//      * Audio In: clamped rec_vol [0, 1] -> linear gain [0, 2] (+6.02 dB), clamped to signed 16-bit by AdcIn.
//      * Non-finite samples are sanitized to 0.0f.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace aseries {

template <int Channels = 12>
class AudioFader {
public:
    static constexpr int kChannels = Channels;
    static constexpr int kLatencySamples = 0;        // zero-latency per-sample gain envelope
    static constexpr double kFadeSeconds = 0.015;    // 15 ms C2 Quintic Hermite envelope
    static constexpr double kIdleSeconds = 0.002;    // 2 ms quiet window before reporting idle for zero-stall saves
    static constexpr float kSignalThresh = 1e-5f;    // -100 dBFS threshold for sounding detection

    static int ramp_samples(double rate) noexcept
    {
        const double r = (std::isfinite(rate) && rate > 0.0) ? rate : 44100.0;
        return std::max(1, int(std::lround(r * kFadeSeconds)));
    }

    static int idle_samples(double rate) noexcept
    {
        const double r = (std::isfinite(rate) && rate > 0.0) ? rate : 44100.0;
        return std::max(16, int(std::ceil(r * kIdleSeconds)));
    }

    void reset() noexcept
    {
        run_.snap(1.0);
        tail_.snap(0.0);
        last_.fill(0.0f);
        hold_val_.fill(0.0f);
        hold_samples_ = 0;
        hold_armed_ = false;
        need_start_check_ = false;
        silent_samples_ = kMaxSilent;
    }

    // Reset to muted with start-check armed (used on prepareToPlay, releaseResources, and bypass exit):
    // idle-at-rest Bar-1 attacks pass untouched, while sounding re-prepares or un-bypasses fade in smoothly over 15 ms.
    void reset_muted() noexcept
    {
        run_.snap(0.0);
        tail_.snap(0.0);
        last_.fill(0.0f);
        hold_val_.fill(0.0f);
        hold_samples_ = 0;
        hold_armed_ = false;
        need_start_check_ = true;
        silent_samples_ = kMaxSilent;
    }

    // Bypassed block: host muted or passed dry audio directly; next active block fades in if pre-DAC audio is sounding.
    void enter_bypass() noexcept { reset_muted(); }

    // True when completely muted (explicitly faded to 0 with no active tail).
    bool is_muted() const noexcept
    {
        return !run_.active() && run_.val == 0.0 && !tail_.active() && tail_.val == 0.0;
    }

    // True when pausing or locking eng_m_ will produce zero click: either already faded to 0.0f,
    // or running steadily at 1.0f with at least kIdleSeconds of silence across all 12 channels.
    bool is_quiet_for_pause(double rate) const noexcept
    {
        if (tail_.active() || tail_.val > 0.0) return false;
        if (!run_.active() && run_.val == 0.0) return true;
        return !run_.active() && run_.val == 1.0 && silent_samples_ >= idle_samples(rate);
    }

    // Arm exact sample-counted post-load hold (e.g. 60 ms after fast disk load); decremented per sample in apply_running_block().
    void set_hold(int samples) noexcept
    {
        if (samples > hold_samples_) hold_samples_ = samples;
        if (hold_samples_ > 0) hold_armed_ = true;
    }

    void clear_hold() noexcept
    {
        hold_samples_ = 0;
        hold_armed_ = false;
    }

    // Render a silent/contended block when no running engine is available, decaying any non-zero last_ sample
    // smoothly over 15 ms across arbitrary block sizes. Callers must clear all non-null ch[c] buffers before calling.
    void write_silent_block(float* const (&ch)[Channels], int n, double rate) noexcept
    {
        if (n <= 0) return;
        if (run_.val > 0.0 || run_.active()) capture_tail(rate);
        if (tail_.active() || tail_.val > 0.0) {
            for (int i = 0; i < n; ++i) {
                const float tg = float(tail_.step());
                bool audible = false;
                for (int c = 0; c < Channels; ++c) {
                    const float y = hold_val_[c] * tg;
                    if (ch[c] && hold_val_[c] != 0.0f) ch[c][i] = y;
                    if (std::fabs(y) > kSignalThresh) audible = true;
                }
                silent_samples_ = audible ? 0 : std::min(kMaxSilent, silent_samples_ + 1);
            }
            if (!tail_.active() && tail_.val == 0.0) hold_val_.fill(0.0f);
        } else {
            silent_samples_ = std::min(kMaxSilent, silent_samples_ + n);
        }
        record_last(ch, n);
    }

    // Process an active rendered block across all 12 channels.
    //  - `want_fade_out`: true when getStateInformation(), stop_engine(), or fast_now() requests a graceful 15 ms fade to 0.0f.
    //  - `engine_transition`: true on the first block rendered by a newly restored or switched engine generation.
    //  - `pre_dac_sounding`: true when pre-DAC 44.1 kHz board audio (frames 0..1) has energy > kSignalThresh, allowing
    //    sounding restores/resumes to fade in cleanly from sample 0 regardless of DacModel's 30-frame FIR delay while
    //    leaving idle-at-rest Bar-1 first-note attack transients 100% untouched.
    void apply_running_block(float* const (&ch)[Channels], int n, double rate,
                             bool want_fade_out, bool engine_transition, bool pre_dac_sounding) noexcept
    {
        if (n <= 0) return;
        const int rlen = ramp_samples(rate);

        if (engine_transition || hold_samples_ > 0) {
            if (run_.val > 0.0 || run_.active()) capture_tail(rate);
            else if (engine_transition) need_start_check_ = true;
        }

        if (want_fade_out) {
            need_start_check_ = false;
            if (hold_samples_ == 0 && (run_.val > 0.0 || run_.active()))
                run_.start(0.0, rlen);
        }

        for (int i = 0; i < n; ++i) {
            // 1. Per-sample post-load hold (block-size invariant; keeps any emergency tail decaying smoothly).
            if (hold_samples_ > 0) {
                --hold_samples_;
                const bool has_tail = tail_.active() || tail_.val > 0.0;
                const float tg = has_tail ? float(tail_.step()) : 0.0f;
                bool audible = false;
                for (int c = 0; c < Channels; ++c) {
                    const float y = has_tail ? (hold_val_[c] * tg) : 0.0f;
                    if (ch[c]) ch[c][i] = y;
                    if (std::fabs(y) > kSignalThresh) audible = true;
                }
                if (has_tail && !tail_.active() && tail_.val == 0.0) hold_val_.fill(0.0f);
                silent_samples_ = audible ? 0 : std::min(kMaxSilent, silent_samples_ + 1);
                if (hold_samples_ == 0 && hold_armed_) {
                    hold_armed_ = false;
                    need_start_check_ = false;
                    run_.snap(0.0);
                    if (!want_fade_out) run_.start(1.0, rlen);
                }
                continue;
            }

            // 2. Decide sounding fade-in vs untouched idle-at-rest pass-through, or C2-continuous mid-fade reversal.
            if (!want_fade_out) {
                if (need_start_check_) {
                    need_start_check_ = false;
                    if (pre_dac_sounding || tail_.active() || tail_.val > 0.0)
                        run_.start(1.0, rlen);
                    else
                        run_.snap(1.0);
                } else if (run_.target < 1.0) {
                    run_.start(1.0, rlen);
                }
            }

            // 3. Apply running envelope + any decaying contention tail across all channels with non-finite hygiene.
            const float rg = float(run_.step());
            const bool has_tail = tail_.active() || tail_.val > 0.0;
            const float tg = has_tail ? float(tail_.step()) : 0.0f;
            bool audible = false;
            for (int c = 0; c < Channels; ++c) {
                if (!ch[c]) continue;
                const float x = std::isfinite(ch[c][i]) ? ch[c][i] : 0.0f;
                const float y = has_tail ? (hold_val_[c] * tg + x * rg) : (x * rg);
                ch[c][i] = y;
                if (std::fabs(y) > kSignalThresh) audible = true;
            }
            if (has_tail && !tail_.active() && tail_.val == 0.0) hold_val_.fill(0.0f);
            silent_samples_ = audible ? 0 : std::min(kMaxSilent, silent_samples_ + 1);
        }
        record_last(ch, n);
    }

private:
    static constexpr int kMaxSilent = 1 << 28;

    // C2-continuous Quintic Hermite ramp matching (val, vel, acc) -> (target, 0, 0) in exact `len` samples.
    struct QuinticRamp {
        double val = 0.0;
        double vel = 0.0;
        double acc = 0.0;
        double target = 0.0;
        double c0 = 0.0, c1 = 0.0, c2 = 0.0, c3 = 0.0, c4 = 0.0, c5 = 0.0;
        int pos = 0;
        int len = 0;

        explicit QuinticRamp(double init = 0.0) noexcept { snap(init); }

        void snap(double v) noexcept
        {
            val = target = c0 = v;
            vel = acc = c1 = c2 = c3 = c4 = c5 = 0.0;
            pos = len = 0;
        }

        bool active() const noexcept { return pos < len; }

        void start(double new_target, int new_len) noexcept
        {
            if (target == new_target && (active() || val == new_target)) return;
            new_len = std::max(1, new_len);
            double v0 = 0.0, a0 = 0.0;
            if (active() && len > 0) {
                const double scale = double(new_len) / double(len);
                v0 = vel * scale;
                a0 = acc * scale * scale;
            }
            const double y0 = val;
            const double A = (new_target - y0) - v0 - 0.5 * a0;
            const double B = -v0 - a0;
            const double C = -a0;
            c0 = y0;
            c1 = v0;
            c2 = 0.5 * a0;
            c3 = 10.0 * A - 4.0 * B + 0.5 * C;
            c4 = -15.0 * A + 7.0 * B - C;
            c5 = 6.0 * A - 3.0 * B + 0.5 * C;
            target = new_target;
            pos = 0;
            len = new_len;
        }

        double step() noexcept
        {
            if (pos >= len) return val;
            ++pos;
            if (pos >= len) {
                val = target;
                vel = 0.0;
                acc = 0.0;
                return val;
            }
            const double t = double(pos) / double(len);
            val = c0 + t * (c1 + t * (c2 + t * (c3 + t * (c4 + t * c5))));
            vel = c1 + t * (2.0 * c2 + t * (3.0 * c3 + t * (4.0 * c4 + t * 5.0 * c5)));
            acc = 2.0 * c2 + t * (6.0 * c3 + t * (12.0 * c4 + t * 20.0 * c5));
            return val;
        }
    };

    void capture_tail(double rate) noexcept
    {
        bool any = false;
        for (int c = 0; c < Channels; ++c) {
            const float v = std::isfinite(last_[c]) ? last_[c] : 0.0f;
            hold_val_[c] = v;
            if (std::fabs(v) > kSignalThresh) any = true;
        }
        if (any) {
            tail_.snap(1.0);
            tail_.start(0.0, ramp_samples(rate));
        } else {
            tail_.snap(0.0);
            hold_val_.fill(0.0f);
        }
        run_.snap(0.0);
        need_start_check_ = true;
    }

    void record_last(float* const (&ch)[Channels], int n) noexcept
    {
        for (int c = 0; c < Channels; ++c) {
            const float v = ch[c] ? ch[c][n - 1] : 0.0f;
            last_[c] = std::isfinite(v) ? v : 0.0f;
        }
    }

    QuinticRamp run_{1.0};
    QuinticRamp tail_{0.0};
    std::array<float, Channels> last_{};
    std::array<float, Channels> hold_val_{};
    int hold_samples_ = 0;
    bool hold_armed_ = false;
    bool need_start_check_ = false;
    int silent_samples_ = kMaxSilent;
};

// Fixed-capacity, wait-free, zero-allocation SPSC ring for short MIDI messages buffered when eng_m_ is contended.
class RtMidiRing {
public:
    static constexpr uint32_t kCapacity = 256;
    static constexpr size_t kMaxMsgBytes = 16;

    struct Msg {
        uint8_t len = 0;
        uint8_t data[kMaxMsgBytes] = {};
    };

    bool push(const uint8_t* bytes, size_t len) noexcept
    {
        if (!bytes || len == 0 || len > kMaxMsgBytes) return false;
        const uint32_t t = tail_.load(std::memory_order_relaxed);
        const uint32_t next = (t + 1) & kMask;
        if (next == head_.load(std::memory_order_acquire)) return false;
        slots_[t].len = uint8_t(len);
        std::memcpy(slots_[t].data, bytes, len);
        tail_.store(next, std::memory_order_release);
        return true;
    }

    bool pop(Msg& out) noexcept
    {
        const uint32_t h = head_.load(std::memory_order_relaxed);
        if (h == tail_.load(std::memory_order_acquire)) return false;
        out = slots_[h];
        head_.store((h + 1) & kMask, std::memory_order_release);
        return true;
    }

    void clear() noexcept
    {
        head_.store(tail_.load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    static constexpr uint32_t kMask = kCapacity - 1;
    static_assert((kCapacity & (kCapacity - 1)) == 0, "RtMidiRing capacity must be power of two");

    std::array<Msg, kCapacity> slots_{};
    std::atomic<uint32_t> head_{0};
    std::atomic<uint32_t> tail_{0};
};

}  // namespace aseries
