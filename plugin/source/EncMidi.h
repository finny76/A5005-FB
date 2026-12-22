// MIDI learn for the five panel encoders.
//
// Right-click an encoder: it listens (a ring around it).  The first MIDI controller (channel + CC number) that sends a relative
// -1 / +1 message is the one; it is assigned once both directions have come from it, which is how the relative encoding is told
// (the three common ones overlap in a single direction).  Another encoder that had the same channel + CC is unassigned.  Later
// every message of that controller turns the encoder by its signed count.
//
//   mode 0: two's complement   +1 = 0x01, -1 = 0x7F   (the "relative" of most controllers)
//   mode 1: offset binary      +1 = 0x41, -1 = 0x3F   (64 is the centre)
//   mode 2: sign + magnitude   +1 = 0x01, -1 = 0x41   (bit 6 is the sign)
//
// process() is called by the audio thread only; the rest from the message thread.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace aseries {

class EncMidi {
public:
    static constexpr int kEnc = 5;

    // a message the learner can start from: +1 or -1 in one of the three encodings
    static bool is_unit(int v) { return v == 0x01 || v == 0x7F || v == 0x3F || v == 0x41; }

    // the signed count of a controller value in a mode (a fast turn sends 2, 3 ...)
    static int decode(int mode, int v)
    {
        v &= 0x7F;
        if (mode == 1) return v - 64;
        if (mode == 2) return v < 64 ? v : -(v - 64);
        return v < 64 ? v : v - 128;
    }

    // the mode in which a and b are +1 and -1 (either order); -1: they are not such a pair
    static int pair_mode(int a, int b)
    {
        auto is = [&](int x, int y) { return (a == x && b == y) || (a == y && b == x); };
        if (is(0x01, 0x7F)) return 0;
        if (is(0x41, 0x3F)) return 1;
        if (is(0x01, 0x41)) return 2;
        return -1;
    }

    // ---- message thread
    int learning() const { return learn_.load(); }
    // right-click: listen on encoder i, or stop listening if it already does
    void toggle_learn(int i) { learn_ = learn_.load() == i ? -1 : i; }
    void cancel() { learn_ = -1; }
    void clear(int i)
    {
        if (i >= 0 && i < kEnc) { map_[i] = 0; dirty_ = true; }
        if (learn_.load() == i) learn_ = -1;
    }
    bool bound(int i) const { return map_[i].load() != 0; }
    bool take_dirty() { return dirty_.exchange(false); }

    // "ch:cc:mode" for each encoder, ';' between (empty: not assigned)
    std::string save() const
    {
        std::string s;
        for (int i = 0; i < kEnc; i++) {
            const uint32_t m = map_[i].load();
            if (i) s += ';';
            if (m) s += std::to_string(((m >> 8) & 0xFF) + 1) + ':' + std::to_string(m & 0xFF) + ':' + std::to_string((m >> 16) & 0xFF);
        }
        return s;
    }
    void load(const std::string& s)
    {
        size_t p = 0;
        for (int i = 0; i < kEnc; i++) {
            const size_t e = s.find(';', p);
            const std::string f = s.substr(p, e == std::string::npos ? std::string::npos : e - p);
            int ch = 0, cc = 0, mode = 0;
            map_[i] = std::sscanf(f.c_str(), "%d:%d:%d", &ch, &cc, &mode) == 3 && ch >= 1 && ch <= 16 && cc >= 0 && cc <= 127 && mode >= 0 && mode <= 2
                          ? pack(ch - 1, cc, mode) : 0;
            if (e == std::string::npos) { for (int j = i + 1; j < kEnc; j++) map_[j] = 0; break; }
            p = e + 1;
        }
    }

    // ---- audio thread: a controller message (ch 0..15).  true: it is the learner's or an encoder's, not for the sampler.
    // delta[i] is increased by the count for encoder i.
    bool process(int ch, int cc, int v, int (&delta)[kEnc])
    {
        const int t = learn_.load();
        if (t != seen_) { seen_ = t; cand_ = -1; }
        if (t >= 0) {
            if (cand_ < 0) {
                if (is_unit(v)) { cand_ = ch << 8 | cc; first_ = v; return true; }
            } else if (cand_ == (ch << 8 | cc)) {
                if (const int mode = pair_mode(first_, v); mode >= 0 && first_ != v) {
                    for (int i = 0; i < kEnc; i++)
                        if (i != t && (map_[i].load() & 0xFFFF) == uint32_t(cand_)) map_[i] = 0;   // its channel and CC were another's
                    map_[t] = pack(ch, cc, mode);
                    dirty_ = true;
                    learn_ = -1;
                    seen_ = -1;
                    cand_ = -1;
                    return true;
                }
                if (is_unit(v)) first_ = v;                // (not a pair yet: this one is the new start)
                return true;
            }
        }
        bool used = false;
        for (int i = 0; i < kEnc; i++) {
            const uint32_t m = map_[i].load();
            if (m && (m & 0xFFFF) == uint32_t(ch << 8 | cc)) { delta[i] += decode(int(m >> 16) & 0xFF, v); used = true; }
        }
        return used;
    }

private:
    static uint32_t pack(int ch, int cc, int mode) { return 0x01000000u | uint32_t(mode) << 16 | uint32_t(ch) << 8 | uint32_t(cc); }
    std::atomic<uint32_t> map_[kEnc] = {};
    std::atomic<int> learn_{-1};
    std::atomic<bool> dirty_{false};
    int seen_ = -1, cand_ = -1, first_ = 0;                // (audio thread)
};

}  // namespace aseries
