// adc_in_test: unit tests for plugin/source/AdcIn.h (passthrough, REC VOL gain/clipping, resampling, reset after history drop).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <vector>

#include "AdcIn.h"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

int main()
{
    constexpr double kTwoPi = 6.28318530717958647692;

    // 1. 44.1 kHz passthrough, gain scaling, and 16-bit clipping
    {
        aseries::AdcIn adc;
        adc.prepare(44100.0);
        const float l[4] = {0.0f, 0.5f, -0.5f, 1.0f};
        const float r[4] = {0.25f, -1.0f, 0.75f, -1.0f};
        std::vector<int16_t> out;
        adc.process(l, r, 4, 1.0f, out);
        CHECK(out.size() == 8);
        CHECK(out[0] == 0 && out[1] == 8192);
        CHECK(out[2] == 16384 && out[3] == -32767);
        CHECK(out[4] == -16384 && out[5] == 24575);
        CHECK(out[6] == 32767 && out[7] == -32767);

        // REC VOL = 0 -> silence
        out.clear();
        adc.process(l, r, 4, 0.0f, out);
        CHECK(out.size() == 8);
        for (int16_t s : out) CHECK(s == 0);

        // REC VOL = 2.0 (+6 dB) -> clips cleanly to [-32768, 32767]
        out.clear();
        adc.process(l, r, 4, 2.0f, out);
        CHECK(out.size() == 8);
        CHECK(out[2] == 32767 && out[3] == -32768 && out[6] == 32767 && out[7] == -32768);

        // Hot overload, +/-Inf, NaN, and 0-sample block: never wrap polarity or inject DC on NaN
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        const float bad_l[4] = {qnan, inf, -inf, 1e6f};
        const float bad_r[4] = {-1e6f, qnan, 1e20f, -1e20f};
        out.clear();
        adc.process(bad_l, bad_r, 0, 1.0f, out);
        CHECK(out.empty());
        adc.process(bad_l, bad_r, 4, 1.0f, out);
        CHECK(out.size() == 8);
        CHECK(out[0] == 0 && out[1] == -32768);
        CHECK(out[2] == 32767 && out[3] == 0);
        CHECK(out[4] == -32768 && out[5] == 32767);
        CHECK(out[6] == 32767 && out[7] == -32768);
    }

    // 1b. Resampling path with NaN/overload recovers cleanly once the impulse leaves the FIR window
    {
        aseries::AdcIn adc;
        adc.prepare(48000.0);
        std::vector<float> l(256, 0.5f), r(256, -0.5f);
        l[0] = std::numeric_limits<float>::quiet_NaN();
        r[0] = 1e6f;
        std::vector<int16_t> out;
        adc.process(l.data(), r.data(), 256, 1.0f, out);
        CHECK(out.size() > 200);
        CHECK(out[0] == 0);                         // NaN -> 0 (not -32768)
        CHECK(out[1] == 32767);                     // hot positive -> +32767 (not wrapped negative)
        const size_t last = out.size() / 2 - 1;
        CHECK(out[2 * last] > 15500 && out[2 * last] < 17000);
        CHECK(out[2 * last + 1] < -15500 && out[2 * last + 1] > -17000);
    }

    // 2. Resampling at 48 kHz and 96 kHz: 1 kHz stereo sine (opposite polarity on R) + mono duplication
    for (double rate : {48000.0, 96000.0}) {
        aseries::AdcIn adc;
        adc.prepare(rate);
        const int block = 256;
        const int total_in = int(rate * 0.25);   // 250 ms (> 4096 samples so history eviction runs)
        std::vector<float> l(static_cast<size_t>(block), 0.0f), r(static_cast<size_t>(block), 0.0f);
        std::vector<int16_t> out;
        for (int pos = 0; pos < total_in; pos += block) {
            const int n = std::min(block, total_in - pos);
            for (int i = 0; i < n; ++i) {
                const float v = 0.5f * float(std::sin(kTwoPi * 1000.0 * double(pos + i) / rate));
                l[size_t(i)] = v;
                r[size_t(i)] = -v;
            }
            adc.process(l.data(), r.data(), n, 1.0f, out);
        }
        const size_t frames = out.size() / 2;
        const size_t expect = size_t(double(total_in) * 44100.0 / rate);
        CHECK(frames + 100 >= expect && frames <= expect + 10);

        // Skip filter startup transient (first 200 frames) and verify peak amplitude & frequency (zero crossings)
        int16_t peak_l = 0, peak_r = 0;
        int crossings = 0;
        int max_sum = 0;
        for (size_t f = 200; f < frames; ++f) {
            const int16_t sl = out[2 * f], sr = out[2 * f + 1];
            peak_l = std::max<int16_t>(peak_l, int16_t(std::abs(int(sl))));
            peak_r = std::max<int16_t>(peak_r, int16_t(std::abs(int(sr))));
            max_sum = std::max(max_sum, std::abs(int(sl) + int(sr)));
            if (f > 200 && out[2 * (f - 1)] <= 0 && sl > 0) ++crossings;
        }
        CHECK(peak_l > 15500 && peak_l < 17000);   // 0.5 * 32767 = 16383.5
        CHECK(peak_r > 15500 && peak_r < 17000);
        CHECK(max_sum <= 2);                       // L == -R preserved
        const double hz = double(crossings) * 44100.0 / double(frames - 200);
        CHECK(std::fabs(hz - 1000.0) < 15.0);

        // 3. reset() after base_ > 0 (history eviction happened above): next block must produce normal frame count and clean signal
        adc.reset();
        std::vector<int16_t> after_reset;
        for (int i = 0; i < block; ++i) {
            const float v = 0.5f * float(std::sin(kTwoPi * 1000.0 * double(i) / rate));
            l[size_t(i)] = v;
        }
        adc.process(l.data(), l.data(), block, 1.0f, after_reset);   // mono (r == l)
        const size_t after_frames = after_reset.size() / 2;
        CHECK(after_frames > 0 && after_frames <= size_t(block));
        int16_t mono_peak = 0;
        for (size_t f = 0; f < after_frames; ++f) {
            CHECK(after_reset[2 * f] == after_reset[2 * f + 1]);
            mono_peak = std::max<int16_t>(mono_peak, int16_t(std::abs(int(after_reset[2 * f]))));
        }
        CHECK(mono_peak > 14000);
    }

    if (fails) return 1;
    std::printf("adc_in: ok\n");
    return 0;
}
