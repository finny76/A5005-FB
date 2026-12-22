// What the editor's waveform view needs from a wave's 16-bit words: the lowest and highest word in each column of the picture, and the
// rising zero crossing nearest to a point (where the sampler's own "auto zero" puts a start or a loop point).  Plain functions, so
// tests/wave_peaks_test.cpp can run them without a sampler.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace aseries::wavepeaks {

struct Col { int16_t lo = 0, hi = 0; };

// `bins` columns over the words [from, to): column c covers [from + c*(to-from)/bins, from + (c+1)*(to-from)/bins), at least one word.
// With fewer words than columns every column holds one word (the picture then draws lines between words).
inline std::vector<Col> columns(const std::vector<int16_t>& x, size_t from, size_t to, int bins)
{
    std::vector<Col> out;
    if (bins <= 0 || x.empty()) return out;
    to = std::min(to, x.size());
    if (from >= to) return out;
    out.resize(size_t(bins));
    const double span = double(to - from);
    for (int c = 0; c < bins; c++) {
        size_t a = from + size_t(span * double(c) / double(bins));
        size_t b = from + size_t(span * double(c + 1) / double(bins));
        if (a >= to) a = to - 1;
        if (b <= a) b = a + 1;
        if (b > to) b = to;
        int16_t lo = x[a], hi = x[a];
        for (size_t i = a + 1; i < b; i++) { lo = std::min(lo, x[i]); hi = std::max(hi, x[i]); }
        out[size_t(c)] = {lo, hi};
    }
    return out;
}

inline bool rising(const std::vector<int16_t>& x, size_t i) { return i > 0 && i < x.size() && x[i - 1] < 0 && x[i] >= 0; }

// the rising zero crossing nearest to i within `range` words (i itself when there is none)
inline size_t snap_zero(const std::vector<int16_t>& x, size_t i, size_t range)
{
    for (size_t d = 0; d <= range; d++) {
        if (i >= d && rising(x, i - d)) return i - d;
        if (rising(x, i + d)) return i + d;
    }
    return i;
}

}  // namespace aseries::wavepeaks
