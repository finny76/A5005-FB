#pragma once
// The output DAC model (Settings / Setup "Model the output DACs"): the unit's 44.1 kHz frames go to the host's rate the way
// its DAC and analogue output stage would put them on a wire that the host then samples.
//
//  * the DAC's 8x oversampling filter: linear phase, flat to its passband edge, its stopband attenuation from its stopband
//    edge on, and its own delay (a FIR of 2 x delay taps at 44.1 kHz, so no more latency than the chip has);
//  * the analogue stage after it (op-amp filters, output RC), as its magnitude: a second-order low-pass (f0, Q) and an
//    optional first-order pole, both unity at DC.
//
// One polyphase table (Kaiser-windowed, 512 phases, linear interpolation between phases) serves every channel: the
// coefficients are made once per output frame and applied to each channel.  At the unit's own rate (a 44.1 kHz host) the
// same filter runs at ratio 1 (the DAC's passband and the analogue curve, as on the unit).
//
// Specs (datasheets; the analogue curves are the schematics' circuits: A-Series README_Technical.md, RS7007 README_VST3.md):
//   A-Series PCM1716E: passband 0.454 fs, stopband 0.546 fs -75 dB (0.567 fs -82 dB), delay 30/fs, internal analogue
//            filter -3 dB at 100 kHz; output chain (IC806 / IC809 / RC) -0.94 dB at 20 kHz: f0 55.8 kHz, Q 0.516.
//   RS7000 AK4393: passband 0.4535 fs, stopband 0.546 fs -75 dB, delay 28/fs; IC87 / IC88: f0 30.9 kHz, Q 0.767
//            (+0.09 dB at 10 kHz, -0.21 dB at 20 kHz).
#include <algorithm>
#include <cmath>
#include <vector>

namespace dacmodel {

constexpr double kPi = 3.14159265358979323846;

struct Spec {
    double pass = 0.4535, stop = 0.546;   // band edges, fractions of the DAC's rate
    double atten_db = 82;                 // stopband attenuation the window is designed for
    int delay = 28;                       // the DAC filter's delay, frames at its rate (the FIR has 2 x delay taps)
    double f0 = 0, q = 0.7071;            // analogue second-order low-pass, Hz (0: none)
    double fp = 0;                        // analogue first-order pole, Hz (0: none)
};

inline Spec pcm1716_aseries() { Spec s; s.pass = 0.454; s.stop = 0.546; s.atten_db = 82; s.delay = 30; s.f0 = 55785; s.q = 0.5162; s.fp = 100000; return s; }
inline Spec ak4393_rs7000()   { Spec s; s.pass = 0.4535; s.stop = 0.546; s.atten_db = 82; s.delay = 28; s.f0 = 30903; s.q = 0.7671; return s; }

// the analogue stage's gain at f Hz
inline double analogue_mag(const Spec& s, double f)
{
    double g = 1;
    if (s.f0 > 0) {
        const double x = f / s.f0, re = 1 - x * x, im = x / s.q;
        g /= std::sqrt(re * re + im * im);
    }
    if (s.fp > 0) g /= std::sqrt(1 + (f / s.fp) * (f / s.fp));
    return g;
}

inline double bessel_i0(double x)
{
    double sum = 1, term = 1;
    for (int k = 1; k < 60; ++k) {
        term *= (x / (2 * k)) * (x / (2 * k));
        sum += term;
        if (term < 1e-17 * sum) break;
    }
    return sum;
}

class Resampler {
public:
    static constexpr int kPhases = 512;

    // (Re)design for fs_in -> fs_out and `channels` channels; does nothing when all three are as they were.  Not for the
    // audio thread's every block: a design takes some milliseconds.
    void prepare(const Spec& spec, double fs_in, double fs_out, int channels)
    {
        if (ready_ && fs_in == fs_in_ && fs_out == fs_out_ && channels == nch_ && same(spec)) return;
        spec_ = spec; fs_in_ = fs_in; fs_out_ = fs_out; nch_ = channels;
        ratio_ = fs_in / fs_out;
        design();
        hist_.assign(size_t(nch_) * size_t(2 * taps_), 0.0f);
        coef_.assign(size_t(taps_), 0.0f);
        reset();
        ready_ = true;
    }
    bool ready() const { return ready_; }
    void reset()
    {
        std::fill(hist_.begin(), hist_.end(), 0.0f);
        w_ = 0;
        frac_ = 1.0;
    }
    double ratio() const { return ratio_; }
    double delay_in() const { return taps_ * 0.5; }   // input frames
    int taps() const { return taps_; }

    // in[c]: `available` input frames of channel c (all channels in step); out[c]: n output frames (nullptr: computed for
    // nothing, the channel stays in step).  Returns the input frames used (as juce::LagrangeInterpolator::process).
    int process(const float* const* in, int available, float* const* out, int n)
    {
        int used = 0;
        const int T = taps_;
        for (int i = 0; i < n; ++i) {
            while (frac_ >= 1.0) {
                for (int c = 0; c < nch_; ++c) {
                    float* h = hist_.data() + size_t(c) * size_t(2 * T);
                    const float x = used < available ? in[c][used] : 0.0f;
                    h[w_] = x;
                    h[w_ + T] = x;
                }
                if (used < available) ++used;
                if (++w_ == T) w_ = 0;
                frac_ -= 1.0;
            }
            // this frame's coefficients: between phases p and p + 1
            const double fp = frac_ * kPhases;
            const int p = std::min(kPhases - 1, int(fp));
            const float t = float(fp - p);
            const float* a = table_.data() + size_t(p) * size_t(T);
            const float* b = a + T;
            for (int k = 0; k < T; ++k) coef_[size_t(k)] = a[k] + t * (b[k] - a[k]);
            for (int c = 0; c < nch_; ++c) {
                if (!out[c]) continue;
                const float* h = hist_.data() + size_t(c) * size_t(2 * T) + w_;   // oldest .. newest
                float acc = 0;
                for (int k = 0; k < T; ++k) acc += h[k] * coef_[size_t(k)];
                out[c][i] = acc;
            }
            frac_ += ratio_;
        }
        return used;
    }

    // magnitude response at f Hz of the whole (continuous) filter: every phase, as one filter at kPhases x the input rate
    double response(double f) const
    {
        double re = 0, im = 0, dc = 0;
        for (int k = 0; k < taps_; ++k)
            for (int p = 0; p < kPhases; ++p) {
                const double v = table_[size_t(p) * size_t(taps_) + size_t(k)];
                const double t = (k - p / double(kPhases)) / fs_in_;
                re += v * std::cos(2 * kPi * f * t);
                im -= v * std::sin(2 * kPi * f * t);
                dc += v;
            }
        return std::sqrt(re * re + im * im) / dc;
    }

private:
    bool same(const Spec& s) const
    {
        return s.pass == spec_.pass && s.stop == spec_.stop && s.atten_db == spec_.atten_db && s.delay == spec_.delay && s.f0 == spec_.f0 &&
               s.q == spec_.q && s.fp == spec_.fp;
    }

    // The prototype h(tau) (tau in input frames, |tau| < taps / 2): the inverse transform of the analogue magnitude up to
    // the cut-off (the band edges' midpoint), times a Kaiser window.  Below the unit's rate (a host under 44.1 kHz) the
    // band edges scale down with the output rate and the filter grows to keep the same transition in output terms.
    void design()
    {
        const double scale = std::min(1.0, fs_out_ / fs_in_);
        const double fc = 0.5 * (spec_.pass + spec_.stop) * scale;   // cycles per input frame
        taps_ = int(std::ceil(2 * spec_.delay / scale));
        const double half = taps_ * 0.5;
        const double a = spec_.atten_db;
        const double beta = a > 50 ? 0.1102 * (a - 8.7) : a >= 21 ? 0.5842 * std::pow(a - 21, 0.4) + 0.07886 * (a - 21) : 0;
        const double i0b = bessel_i0(beta);
        // the magnitude on a Simpson grid over [0, fc]
        const int M = 1024;
        std::vector<double> wgt(static_cast<size_t>(M + 1));
        const double df = fc / M;
        for (int j = 0; j <= M; ++j) {
            const double simpson = (j == 0 || j == M) ? 1 : (j & 1) ? 4 : 2;
            wgt[size_t(j)] = analogue_mag(spec_, j * df * fs_in_) * simpson * df / 3;
        }
        table_.assign(size_t(kPhases + 1) * size_t(taps_), 0.0f);
        std::vector<double> row(static_cast<size_t>(taps_));
        for (int p = 0; p <= kPhases; ++p) {
            const double fr = double(p) / kPhases;
            double sum = 0;
            for (int k = 0; k < taps_; ++k) {
                // tap k (oldest = 0) at time half - 1 - k + fr from the output instant
                const double tau = half - 1 - k + fr;
                double h = 0;
                if (std::fabs(tau) < half) {
                    // 2 * integral of A(f) cos(2 pi f tau) df, the cosine by rotation
                    const double th = 2 * kPi * df * tau;
                    const double cr = std::cos(th), sr = std::sin(th);
                    double c = 1, s = 0;
                    for (int j = 0; j <= M; ++j) {
                        h += wgt[size_t(j)] * c;
                        const double cn = c * cr - s * sr;
                        s = s * cr + c * sr;
                        c = cn;
                    }
                    h *= 2;
                    const double r = tau / half;
                    h *= bessel_i0(beta * std::sqrt(std::max(0.0, 1 - r * r))) / i0b;
                }
                row[size_t(k)] = h;
                sum += h;
            }
            // unity at DC in every phase (no tone at the phase rate from the window's ripple)
            for (int k = 0; k < taps_; ++k) table_[size_t(p) * size_t(taps_) + size_t(k)] = float(row[size_t(k)] / sum);
        }
    }

    Spec spec_;
    double fs_in_ = 0, fs_out_ = 0, ratio_ = 1;
    int nch_ = 0, taps_ = 0, w_ = 0;
    double frac_ = 1.0;
    bool ready_ = false;
    std::vector<float> table_, hist_, coef_;
};

}  // namespace dacmodel
