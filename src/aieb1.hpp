// AIEB1: the A3000 / A4000 / A5000's optional I/O expansion board (docs/FINDINGS.md section 30), as RS7007's AIEB2.
//
// What the board does: the SWP30B's serial outputs go to the board's DACs = ASSIGNABLE OUT 1-6 and to a digital transmitter =
// DIGITAL OUT (coaxial) and OPTICAL OUT; a digital receiver takes DIGITAL IN / OPTICAL IN into the main board's SPF gate array.
// MASTER VOLUME does not act on these outputs.
//
// Measured on the real firmware (A4000 V1.50, a sample's Output 1 set over SysEx, AUDITION held, the master chip's 16 MELO outputs
// logged with A4K_MELO_LOG):
//   * AsgnOut 1&2 / 3&4 / 5&6 = MELO 8+9 / 10+11 / 12+13 (the pan picks the side: AS1, AS3, AS5 left, AS2, AS4, AS6 right);
//     DIG&OPT = MELO 14/15.  StereoOut stays on the DAC pair (it does not reach the digital output).  AsgnOut L&R reaches no output of
//     the A4000 (the A5000's own pair [?]).
//   * Level: MELO >> 6 gives the main output's level (MELO peak 258040 for a note that peaks at 17063 on the DAC, whose 16-bit output
//     is DAC >> 2: 4031 against 4266).  AsgnOut 1&2 is the exception: its voices go into the MEG (inputs m24/m25) and come back out
//     of it (m24/m25 -> MELO 8/9) 4 times as loud (1032160), so AS1/AS2 are MELO >> 8, the same level as the other outputs.
//   * The firmware has no presence test for the board: it routes these outputs whether or not one is fitted, and offers DIG&OPT as a
//     sampling source always (its lock flag is bit 0 of the SPF's register 2).  So the board is only what is done with MELO 8..15.
// Not modelled: the digital inputs (DIR -> SPF; recording from DIG&OPT gives silence, as the A/D input does).
// A5000 (measured the same way, a program of "sine wave" played from MIDI: its notes take turns on the two chips): the slave chip's
// MELO pairs go to the master's MELI inputs, which the master sends into its MEG with its own buses (StereoOut, AsgnOut L&R, AsgnOut
// 1&2), so those reach the outputs above from either chip.  The slave's AsgnOut 3&4, 5&6 and DIG&OPT do not go that way: the slave's
// MEG puts them out on its second DAC pair (m32/m33), on its MELO 8/9, and on its first DAC pair, which the master does not take.
// Those are this board's: AS3/AS4 += slave DAC 2/3, AS5/AS6 += slave MELO 8/9, DIGITAL += slave DAC 0/1, each 4 times as loud as
// the master's direct outputs (through the MEG, as AsgnOut 1&2): DAC >> 4, MELO >> 8 [V: the levels measured; the wiring is
// inferred: where else those outputs go on the real A5000 is not known].
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace a4000 {

class Aieb1 {
public:
    static constexpr int kChannels = 8;                   // AS1..AS6, DIGITAL L, DIGITAL R
    static const char *const kChannelNames[kChannels];

    ~Aieb1();

    // What reaches the board each sample period: the master SWP30B's 16 MELO outputs (27-bit core scale) and, on an A5000, the slave
    // chip's MELO outputs and its two DAC pairs (18-bit DAC scale).
    struct Inputs {
        int32_t melo[16] = {};
        bool slave = false;
        int32_t slave_melo[16] = {};
        int32_t slave_dac[4] = {};
    };
    // Fills `out` with AS1..AS6, DIGITAL L/R as 16-bit samples, records them if a WAV is open.
    void sample(const Inputs &in, int16_t out[kChannels]);
    void sample(const int32_t melo[16], int16_t out[kChannels]);   // (the A4000: master only)
    static int16_t clamp16(int32_t v) { return int16_t(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
    static int16_t to16(int32_t melo) { return clamp16(melo >> 6); }   // a direct output at the main output's level (header comment)
    // Monitor: also add AS1..AS6 to the main stereo output (odd outputs left, even right) so they can be heard through the one
    // audio device.  Off by default (on the sampler they are separate jacks).
    bool monitor = false;
    // 8-channel 16-bit 44.1 kHz WAV of AS1..AS6, DIGITAL L, DIGITAL R, written as the run goes.
    bool open_wav(const std::string &path, std::string *err);
    void close_wav();

    struct Stats {
        uint64_t frames = 0;
        int peak[kChannels] = {};
    };
    const Stats &stats() const { return stats_; }

private:
    void flush_wav_header();
    std::FILE *wav_ = nullptr;
    uint64_t wav_frames_ = 0;
    std::vector<int16_t> wav_buf_;
    Stats stats_;
};

}  // namespace a4000
