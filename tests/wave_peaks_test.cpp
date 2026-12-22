// The waveform view's column and zero-crossing functions (plugin/source/WavePeaks.h).
#include <cmath>
#include <cstdio>

#include "WavePeaks.h"

using namespace aseries::wavepeaks;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main()
{
    std::vector<int16_t> x(1000);
    for (size_t i = 0; i < x.size(); i++) x[i] = int16_t(std::lround(20000.0 * std::sin(double(i) * 2 * 3.14159265358979 / 100.0)));
    // 10 columns over 1000 words: each column is a tenth, one full period of 100 words fits in each, so lo/hi are the amplitude
    auto c = columns(x, 0, 1000, 10);
    CHECK(c.size() == 10);
    for (auto& k : c) CHECK(k.hi >= 19900 && k.lo <= -19900);
    // more columns than words: one word each
    std::vector<int16_t> y = {5, -3, 9};
    auto d = columns(y, 0, 3, 8);
    CHECK(d.size() == 8);
    CHECK(d[0].lo == 5 && d[0].hi == 5);
    CHECK(d[7].lo == 9 && d[7].hi == 9);
    // a window
    auto w = columns(x, 25, 26, 4);
    CHECK(w.size() == 4 && w[0].lo == x[25]);
    // empty and out of range
    CHECK(columns({}, 0, 10, 4).empty());
    CHECK(columns(x, 2000, 3000, 4).empty());
    // zero crossings: sin rises through zero at multiples of 100 (index 0 has no predecessor); 103 snaps to 100, 97 to 100
    CHECK(snap_zero(x, 103, 20) == 100);
    CHECK(snap_zero(x, 97, 20) == 100);
    CHECK(snap_zero(x, 150, 10) == 150);   // none within range
    CHECK(rising(x, 100) && !rising(x, 150));
    std::printf(fails ? "wave_peaks: %d failure(s)\n" : "wave_peaks: ok\n", fails);
    return fails ? 1 : 0;
}
