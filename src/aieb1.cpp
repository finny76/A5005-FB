#include "aieb1.hpp"

#include <algorithm>
#include <cstdlib>

namespace a4000 {

const char *const Aieb1::kChannelNames[kChannels] = {"AS1", "AS2", "AS3", "AS4", "AS5", "AS6", "DIGITAL-L", "DIGITAL-R"};

Aieb1::~Aieb1() { close_wav(); }

void Aieb1::sample(const int32_t melo[16], int16_t out[kChannels])
{
    Inputs in;
    for (int i = 0; i < 16; ++i) in.melo[i] = melo[i];
    sample(in, out);
}

void Aieb1::sample(const Inputs &in, int16_t out[kChannels])
{
    int32_t v[kChannels];
    v[0] = in.melo[8] >> 8;                                    // AsgnOut 1&2 (through the MEG, 4x: see the header)
    v[1] = in.melo[9] >> 8;
    for (int i = 2; i < 6; ++i) v[i] = in.melo[8 + i] >> 6;    // AsgnOut 3&4, 5&6
    v[6] = in.melo[14] >> 6;                                   // DIG&OPT
    v[7] = in.melo[15] >> 6;
    if (in.slave) {                                            // the A5000's slave chip (header comment)
        v[2] += in.slave_dac[2] >> 4;
        v[3] += in.slave_dac[3] >> 4;
        v[4] += in.slave_melo[8] >> 8;
        v[5] += in.slave_melo[9] >> 8;
        v[6] += in.slave_dac[0] >> 4;
        v[7] += in.slave_dac[1] >> 4;
    }
    for (int i = 0; i < kChannels; ++i) out[i] = clamp16(v[i]);
    for (int i = 0; i < kChannels; ++i) stats_.peak[i] = std::max(stats_.peak[i], std::abs(int(out[i])));
    ++stats_.frames;
    if (wav_) {
        wav_buf_.insert(wav_buf_.end(), out, out + kChannels);
        if (wav_buf_.size() >= size_t(kChannels) * 4410) {      // write every 0.1 s
            for (int16_t s : wav_buf_) { const uint8_t b[2] = {uint8_t(s), uint8_t(uint16_t(s) >> 8)}; std::fwrite(b, 1, 2, wav_); }
            wav_frames_ += wav_buf_.size() / kChannels;
            wav_buf_.clear();
        }
    }
}

static void put16(std::FILE *f, uint16_t v) { const uint8_t b[2] = {uint8_t(v), uint8_t(v >> 8)}; std::fwrite(b, 1, 2, f); }
static void put32(std::FILE *f, uint32_t v) { put16(f, uint16_t(v)); put16(f, uint16_t(v >> 16)); }

bool Aieb1::open_wav(const std::string &path, std::string *err)
{
    close_wav();
    wav_ = std::fopen(path.c_str(), "wb");
    if (!wav_) { if (err) *err = "cannot create " + path; return false; }
    wav_frames_ = 0;
    flush_wav_header();
    return true;
}

// WAVE_FORMAT_EXTENSIBLE, 8 channels, 16-bit PCM, no speaker mask (the channels are AS1..AS6, DIGITAL L/R).
void Aieb1::flush_wav_header()
{
    const uint32_t data = uint32_t(std::min<uint64_t>(wav_frames_ * kChannels * 2, 0xFFFFFFFFu - 80));
    std::fseek(wav_, 0, SEEK_SET);
    std::fwrite("RIFF", 1, 4, wav_); put32(wav_, 4 + 8 + 40 + 8 + data);
    std::fwrite("WAVE", 1, 4, wav_);
    std::fwrite("fmt ", 1, 4, wav_); put32(wav_, 40);
    put16(wav_, 0xFFFE); put16(wav_, kChannels); put32(wav_, 44100); put32(wav_, 44100 * kChannels * 2);
    put16(wav_, kChannels * 2); put16(wav_, 16);
    put16(wav_, 22); put16(wav_, 16); put32(wav_, 0);           // cbSize, valid bits, channel mask (none)
    static const uint8_t pcm_guid[16] = {0x01, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71};
    std::fwrite(pcm_guid, 1, 16, wav_);
    std::fwrite("data", 1, 4, wav_); put32(wav_, data);
    std::fseek(wav_, 0, SEEK_END);
}

void Aieb1::close_wav()
{
    if (!wav_) return;
    for (int16_t s : wav_buf_) put16(wav_, uint16_t(s));
    wav_frames_ += wav_buf_.size() / kChannels;
    wav_buf_.clear();
    flush_wav_header();
    std::fclose(wav_);
    wav_ = nullptr;
}

}  // namespace a4000
