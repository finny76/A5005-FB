// aieb1_test: the AIEB1 board's outputs from the SWP30B's serial outputs, and its 8-channel WAV (as RS7007's AIEB2 test).
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "aieb1.hpp"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

int main()
{
    a4000::Aieb1 b;
    // AS1..AS6 = MELO 8..13, DIGITAL = MELO 14/15, 16-bit = MELO >> 6 (clamped); AS1/AS2 (through the MEG, 4x) MELO >> 8
    int32_t m[16] = {};
    for (int i = 0; i < 16; ++i) m[i] = (i + 1) << 12;
    m[14] = 1 << 26; m[15] = -(1 << 26);
    int16_t o[a4000::Aieb1::kChannels];
    b.sample(m, o);
    bool ok = true;
    for (int i = 0; i < 6; ++i) ok = ok && o[i] == int16_t(((9 + i) << 12) >> (i < 2 ? 8 : 6));
    CHECK(ok && o[6] == 32767 && o[7] == -32768);
    CHECK(b.stats().frames == 1 && b.stats().peak[6] == 32767 && b.stats().peak[7] == 32768);
    {   // the A5000's slave: AS3/AS4 += its DAC 2/3 >> 4, AS5/AS6 += its MELO 8/9 >> 8, DIGITAL += its DAC 0/1 >> 4
        a4000::Aieb1 c;
        a4000::Aieb1::Inputs in;
        in.slave = true;
        in.melo[10] = 4000 << 6; in.slave_dac[2] = 64508; in.slave_dac[3] = -64508;
        in.slave_melo[8] = 1032160; in.slave_dac[0] = 16000; in.slave_dac[1] = 1 << 20;
        c.sample(in, o);
        CHECK(o[2] == 4000 + 4031 && o[3] == -4032 && o[4] == 4031 && o[5] == 0 && o[6] == 1000 && o[7] == 32767);
    }
    // WAV: 8 channels, frames as given
    const std::string path = (std::filesystem::temp_directory_path() / "aseries_aieb1_test.wav").string();
    std::string err;
    CHECK(b.open_wav(path, &err));
    for (int f = 0; f < 5000; ++f) { m[10] = f << 6; b.sample(m, o); }
    b.close_wav();
    std::vector<unsigned char> w;
    {   // closed again before the remove below (Windows cannot delete an open file)
        std::ifstream in(path, std::ios::binary);
        w.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    auto u16 = [&](size_t i) { return unsigned(w[i] | (w[i + 1] << 8)); };
    auto u32 = [&](size_t i) { return u16(i) | (u16(i + 2) << 16); };
    CHECK(w.size() == 68 + 5000u * 16 && u16(22) == 8 && u32(24) == 44100 && u32(64) == 5000u * 16 && u16(20) == 0xFFFE);
    CHECK(w.size() > 68 + 4999 * 16 && int16_t(u16(68 + 4999 * 16 + 4)) == 4999);   // AS3 of the last frame
    std::filesystem::remove(path);
    if (fails) return 1;
    std::printf("aieb1: ok\n");
    return 0;
}
