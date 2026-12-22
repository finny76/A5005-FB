// The A/D input: the host's audio to what the board's A/D converter (the PCM1800, IC807 -> the SPF) delivers: 44.1 kHz stereo,
// signed 16 bit.  A windowed-sinc sample-rate converter (Blackman, 32 lobes), with its pass band at 0.454 fs as the A/D converter's
// digital filter (the DAC model's pass band, DacModel.h) and REC VOL's gain in front of it; a host at 44.1 kHz passes straight through.
// The converter's own filter and delay are not modelled beyond that.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace aseries {

class AdcIn {
public:
    static constexpr double kOutRate = 44100.0;

    void prepare(double host_rate)
    {
        rate_ = (std::isfinite(host_rate) && host_rate > 0) ? host_rate : kOutRate;
        step_ = rate_ / kOutRate;                                    // host samples per output frame
        const double fc = std::min(0.454 * kOutRate, 0.45 * rate_) / rate_;   // cut-off, in cycles per host sample
        half_ = std::max(8.0, kLobes / (2 * fc));                    // half-width in host samples: 32 zero crossings each side
        kern_.assign(size_t(half_ * kRes) + 2, 0.0f);
        for (size_t i = 0; i < kern_.size(); i++) {
            const double x = double(i) / kRes;
            const double w = x >= half_ ? 0.0 : 0.42 + 0.5 * std::cos(kPi * x / half_) + 0.08 * std::cos(2 * kPi * x / half_);
            const double a = 2 * fc * x;
            kern_[i] = float(2 * fc * (a < 1e-9 ? 1.0 : std::sin(kPi * a) / (kPi * a)) * w);
        }
        const size_t cap = 4096 + 2 * size_t(std::ceil(half_)) + 1024;
        for (auto& b : buf_) b.reserve(cap);
        reset();
    }
    double rate() const { return rate_; }
    void reset() { for (auto& b : buf_) b.clear(); pos_ = 0; }

    // n host frames (l, r; r may equal l) with the gain applied, appended to out as interleaved frames at 44.1 kHz.
    void process(const float* l, const float* r, int n, float gain, std::vector<int16_t>& out)
    {
        if (n <= 0) return;
        auto to16 = [&](float v) -> int16_t {
            const float s = v * gain * 32767.0f;
            if (!std::isfinite(s)) return std::isnan(s) ? int16_t(0) : (s > 0.0f ? int16_t(32767) : int16_t(-32768));
            return int16_t(std::lround(std::clamp(s, -32768.0f, 32767.0f)));
        };
        if (std::fabs(rate_ - kOutRate) < 0.5) {
            for (int i = 0; i < n; i++) { out.push_back(to16(l[i])); out.push_back(to16(r[i])); }
            return;
        }
        buf_[0].insert(buf_[0].end(), l, l + n);
        buf_[1].insert(buf_[1].end(), r, r + n);
        const std::ptrdiff_t w = std::ptrdiff_t(std::ceil(half_));
        // an output frame at host position pos_ needs samples floor(pos_) - w + 1 .. floor(pos_) + w
        while (std::ptrdiff_t(std::floor(pos_)) + w < std::ptrdiff_t(buf_[0].size())) {
            const std::ptrdiff_t c = std::ptrdiff_t(std::floor(pos_));
            float acc[2] = {};
            for (std::ptrdiff_t k = std::max<std::ptrdiff_t>(0, c - w + 1); k <= c + w; k++) {
                const double x = std::fabs(double(k) - pos_) * kRes;
                const size_t xi = size_t(x);
                if (xi + 1 >= kern_.size()) continue;
                const float h = kern_[xi] + (kern_[xi + 1] - kern_[xi]) * float(x - double(xi));
                acc[0] += h * buf_[0][size_t(k)];
                acc[1] += h * buf_[1][size_t(k)];
            }
            out.push_back(to16(acc[0]));
            out.push_back(to16(acc[1]));
            pos_ += step_;
        }
        // drop what no later frame needs, keeping pos_ bounded
        const std::ptrdiff_t drop = std::ptrdiff_t(std::floor(pos_)) - w + 1;
        if (drop > 4096) {
            for (auto& b : buf_) b.erase(b.begin(), b.begin() + drop);
            pos_ -= double(drop);
        }
    }

private:
    static constexpr double kLobes = 32, kRes = 256, kPi = 3.14159265358979323846;
    double rate_ = 44100, step_ = 1, half_ = 16, pos_ = 0;
    std::vector<float> kern_;
    std::vector<float> buf_[2];
};

}  // namespace aseries
