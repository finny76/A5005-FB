// board_state_test: unit tests for sparse wave_ram codec, peripheral state(), swp30 A4000 state(),
// subnormal decay hygiene, synthetic A4000/A5000 Board::save_state() / load_state() determinism
// (with active audio, MEG/reverb, AIEB1, SPF FIFO, SCI, media ownership, and varied block sizes),
// and Phase-1 / Phase-2 failure-atomic corruption rejection.
//
// With no arguments (ctest): runs all offline tests without needing firmware.
// With firmware arguments:   board_state_test <0475mst1.pgm> [0475slv1.pgm]
// boots the firmware, saves halfway, restores into a fresh Board, continues both runs with identical
// MIDI + audio input, and verifies 0 differing audio samples and byte-for-byte identical re-saves.
#include "a4000.hpp"
#include "aieb1.hpp"
#include "eeprom24.hpp"
#include "fdc765.hpp"
#include "mb89352.hpp"
#include "mame/cpu/sh.h"
#include "mame/sound/swp30.h"
#include "rs7000lcd/sed1335.hpp"
#include "rs7000lcd/state_io.hpp"
#include "scsi_disk.hpp"
#include "state.h"
#include "wave_ram_codec.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_fails = 0;

void check(bool cond, const char *what, const std::string &detail = {})
{
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
        ++g_fails;
    }
}

void put_be16(std::vector<uint8_t> &buf, size_t off, uint16_t v)
{
    buf[off] = uint8_t(v >> 8);
    buf[off + 1] = uint8_t(v);
}

void put_be32(std::vector<uint8_t> &buf, size_t off, uint32_t v)
{
    buf[off] = uint8_t(v >> 24);
    buf[off + 1] = uint8_t(v >> 16);
    buf[off + 2] = uint8_t(v >> 8);
    buf[off + 3] = uint8_t(v);
}

void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}

void put_le64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i));
}

uint32_t get_le32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

uint64_t get_le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

template <typename T>
void put_pod(uint8_t *p, const T &v)
{
    std::memcpy(p, &v, sizeof(T));
}

// Re-signs header payload_bytes and FNV-1a checksum so corruption tests can target Phase-2 validators.
void resign_state(std::vector<uint8_t> &blob)
{
    const uint64_t payload_bytes = uint64_t(blob.size() - 64);
    put_le64(blob.data() + 16, payload_bytes);
    put_le64(blob.data() + 24, a4000::fnv1a_64(blob.data() + 64, size_t(payload_bytes)));
}

// Finds an 8-byte null-padded tag inside `buf` starting at `from`; returns SIZE_MAX if absent.
size_t find_tag(const std::vector<uint8_t> &buf, const char *name, size_t from = 0)
{
    uint8_t k[8] = {};
    for (size_t i = 0; i < 8 && name[i]; ++i) k[i] = uint8_t(name[i]);
    for (size_t i = from; i + 8 <= buf.size(); ++i)
        if (std::memcmp(buf.data() + i, k, 8) == 0) return i;
    return SIZE_MAX;
}

// Encodes one 64-bit SWP30B MEG instruction word (matching swp30_device::meg_state::decode_program).
uint64_t make_meg_op(uint8_t sm, uint8_t sr, bool m2_from_m, uint8_t m1t, uint8_t mmode, uint8_t asel,
                     bool set_flag, uint8_t memop, uint8_t dm, uint8_t dm_src, uint8_t dr,
                     bool t_write, bool memw)
{
    uint64_t op = 0;
    op |= uint64_t(sm & 0x3Fu) << 0x04;
    op |= uint64_t(sr & 0x7Fu) << 0x0B;
    if (m2_from_m) op |= uint64_t(1) << 0x12;
    op |= uint64_t(m1t & 0x03u) << 0x14;
    op |= uint64_t(mmode & 0x03u) << 0x16;
    op |= uint64_t(asel & 0x03u) << 0x18;
    if (set_flag) op |= uint64_t(1) << 0x20;
    op |= uint64_t(memop & 0x03u) << 0x24;
    op |= uint64_t(dm & 0x3Fu) << 0x27;
    op |= uint64_t(dm_src & 0x07u) << 0x2D;
    op |= uint64_t(dr & 0x7Fu) << 0x30;
    if (t_write) op |= uint64_t(1) << 0x3B;
    if (memw) op |= uint64_t(1) << 0x3D;
    return op;
}

void write_meg_op(swp30_device &swp, u16 pc, uint64_t op)
{
    swp.write16(0x40F, pc);
    swp.write16(0x44E, u16(op >> 48));
    swp.write16(0x44F, u16(op >> 32));
    swp.write16(0x48E, u16(op >> 16));
    swp.write16(0x48F, u16(op));
}

void test_wave_ram_codec()
{
    // 1. All-zero 128 MiB: 0 non-zero pages, tiny encoded stream, full-buffer zero check.
    {
        const size_t sz = 128u << 20;
        std::vector<uint8_t> src(sz, 0);
        std::vector<uint8_t> enc;
        rs7000lcd::StateIO w(enc);
        a4000::encode_wave_ram(src.data(), src.size(), w);
        check(w.ok(), "wave_ram zero 128 MiB encode ok");
        check(enc.size() <= 32, "wave_ram zero 128 MiB encodes to <= 32 bytes");

        // Dry-run validation mode (dst == nullptr)
        {
            rs7000lcd::StateIO rd(enc.data(), enc.size());
            check(a4000::decode_wave_ram(nullptr, sz, rd) && rd.ok() && rd.position() == enc.size(),
                  "wave_ram zero 128 MiB dry-run ok");
        }

        std::vector<uint8_t> dst(sz, 0xA5);
        rs7000lcd::StateIO r(enc.data(), enc.size());
        check(a4000::decode_wave_ram(dst.data(), dst.size(), r) && r.ok(), "wave_ram zero 128 MiB decode ok");
        check(r.position() == enc.size(), "wave_ram zero 128 MiB exact EOF");
        check(std::memcmp(dst.data(), src.data(), sz) == 0, "wave_ram zero 128 MiB full-buffer bit-exact");
    }

    // 2. Sparse multi-page: smooth sine + extreme int16 wrap boundaries + random noise + trailing odd byte.
    {
        const size_t sz = a4000::kWaveRamPageBytes * 10 + 7;  // odd trailing size
        std::vector<uint8_t> src(sz, 0);

        // Page 0: smooth 16-bit sine wave (most high bytes of delta2+zigzag should be 0x00)
        for (size_t i = 0; i < a4000::kWaveRamPageBytes / 2; ++i) {
            const int16_t s = int16_t(std::lround(28000.0 * std::sin(2.0 * 3.14159265358979323846 * 220.0 * double(i) / 44100.0)));
            const uint16_t u = uint16_t(s);
            src[2 * i] = uint8_t(u & 0xFFu);
            src[2 * i + 1] = uint8_t(u >> 8);
        }
        // Page 3: extreme wrap boundaries (-32768, +32767, 0, -1, +1)
        const uint16_t extremes[8] = {0x8000, 0x7FFF, 0x0000, 0xFFFF, 0x0001, 0x8000, 0x8000, 0x7FFF};
        for (size_t i = 0; i < a4000::kWaveRamPageBytes / 2; ++i) {
            const uint16_t u = extremes[i & 7];
            const size_t o = 3 * a4000::kWaveRamPageBytes + 2 * i;
            src[o] = uint8_t(u & 0xFFu);
            src[o + 1] = uint8_t(u >> 8);
        }
        // Page 7: deterministic pseudo-random noise
        uint32_t rng = 0x12345678u;
        for (size_t i = 0; i < a4000::kWaveRamPageBytes; ++i) {
            rng = rng * 1664525u + 1013904223u;
            src[7 * a4000::kWaveRamPageBytes + i] = uint8_t(rng >> 24);
        }
        // Trailing partial odd page (page 10, 7 bytes)
        for (size_t i = 0; i < 7; ++i) src[10 * a4000::kWaveRamPageBytes + i] = uint8_t(0xC0 + i);

        std::vector<uint8_t> enc;
        rs7000lcd::StateIO w(enc);
        a4000::encode_wave_ram(src.data(), src.size(), w);
        check(w.ok(), "wave_ram sparse encode ok");
        check(enc.size() < 4 * a4000::kWaveRamPageBytes + 128, "wave_ram sparse omits zero pages");

        // Verify delta2+zigzag+split actually concentrates sine high bytes near 0x00
        const size_t page0_hi_off = 8 + 8 + 4 + 1 + 4 + 4;  // tag + total + page_bytes + mode + count + page_idx
        size_t zero_hi = 0;
        for (size_t i = 0; i < a4000::kWaveRamPageBytes / 2; ++i)
            if (enc[page0_hi_off + i] == 0) ++zero_hi;
        check(zero_hi > (a4000::kWaveRamPageBytes / 2) * 95 / 100, "delta2+zigzag+split zeroes >95% of sine hi-bytes");

        std::vector<uint8_t> dst(sz, 0x5A);
        rs7000lcd::StateIO r(enc.data(), enc.size());
        check(a4000::decode_wave_ram(dst.data(), dst.size(), r) && r.ok(), "wave_ram sparse decode ok");
        check(r.position() == enc.size(), "wave_ram sparse exact EOF");
        check(dst == src, "wave_ram sparse round-trip bit-exact (including odd trailing page)");

        // Dry-run mode on sparse stream
        {
            rs7000lcd::StateIO rd(enc.data(), enc.size());
            check(a4000::decode_wave_ram(nullptr, sz, rd) && rd.ok() && rd.position() == enc.size(),
                  "wave_ram sparse dry-run ok");
        }
        // Corrupt mode
        {
            std::vector<uint8_t> bad = enc;
            bad[8 + 8 + 4] = 99;
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            check(!a4000::decode_wave_ram(dst.data(), dst.size(), rb), "wave_ram rejects unknown mode");
        }
        // Corrupt non-monotonic page index (duplicate page 0)
        {
            std::vector<uint8_t> bad = enc;
            const size_t page1_idx_off = page0_hi_off + a4000::kWaveRamPageBytes;
            put_le32(bad.data() + page1_idx_off, 0);
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            check(!a4000::decode_wave_ram(dst.data(), dst.size(), rb), "wave_ram rejects non-monotonic page index");
        }
        // Out-of-range page index
        {
            std::vector<uint8_t> bad = enc;
            put_le32(bad.data() + page0_hi_off - 4, 999);
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            check(!a4000::decode_wave_ram(dst.data(), dst.size(), rb), "wave_ram rejects out-of-range page index");
        }
        // Wrong expected size
        {
            std::vector<uint8_t> wrong(sz + 16, 0);
            rs7000lcd::StateIO rb(enc.data(), enc.size());
            check(!a4000::decode_wave_ram(wrong.data(), wrong.size(), rb), "wave_ram rejects size mismatch");
        }
        // Truncated stream (both live and dry-run)
        {
            rs7000lcd::StateIO rb(enc.data(), enc.size() - 10);
            check(!a4000::decode_wave_ram(dst.data(), dst.size(), rb), "wave_ram rejects truncated stream");
            rs7000lcd::StateIO rd(enc.data(), enc.size() - 10);
            check(!a4000::decode_wave_ram(nullptr, sz, rd), "wave_ram dry-run rejects truncated stream");
        }
    }
}

void test_peripherals()
{
    // 1. SED1335 LCD controller (round-trip + staged validation & safety)
    {
        rs7000lcd::Sed1335 a, b;
        a.write_command(rs7000lcd::CMD_SYSTEM_SET);
        const uint8_t sys_params[] = {0x30, 0x87, 0x07, 39, 43, 79, 40, 0};
        for (uint8_t p : sys_params) a.write_data(p);
        a.write_command(rs7000lcd::CMD_SCROLL);
        const uint8_t scr_params[] = {0x00, 0x00, 79, 0x00, 0x10, 79};
        for (uint8_t p : scr_params) a.write_data(p);
        a.write_command(rs7000lcd::CMD_OVLAY);
        a.write_data(0x0C);
        a.write_command(rs7000lcd::CMD_DISP_ON);
        a.write_data(0x14);
        a.write_command(rs7000lcd::CMD_CSRW);
        a.write_data(0x00); a.write_data(0x10);
        a.write_command(rs7000lcd::CMD_MWRITE);
        for (int i = 0; i < 64; ++i) a.write_data(uint8_t(0xA5 ^ i));
        a.tick(12345678);

        std::vector<uint8_t> st;
        { rs7000lcd::StateIO w(st); a.state(w); check(w.ok(), "Sed1335 save ok"); }
        { rs7000lcd::StateIO r(st.data(), st.size()); b.state(r); check(r.ok() && r.position() == st.size(), "Sed1335 load ok"); }

        // Negative validation tests on Sed1335 (must reject and leave live `b` untouched)
        // Layout after tag("sed1335") (8): 8 single-byte flags (initialised..wf) => fx @ 16;
        // fx(4), fy(4), cr(4), tcr(4), lf(4), ap(2), sad1..4(8), sl1(4), sl2(4), sag(2) => hdot @ 56;
        // frame_acc_ns_ is the trailing 8-byte double at st.size() - 8.
        const size_t fx_off = 16;
        const size_t hdot_off = 56;
        const size_t frame_acc_off = st.size() - 8;
        check(get_le32(st.data() + fx_off) == 8u, "Sed1335 located fx field for negative tests");
        const auto px_before = b.render().px;
        const uint64_t fc_before = b.frame_count();
        {
            auto bad = st;
            put_le32(bad.data() + fx_off, 9);  // fx > 8 -> shift UB in draw_gfx_line
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Sed1335 rejects fx = 9");
        }
        {
            auto bad = st;
            put_le32(bad.data() + hdot_off, 9);  // hdot > 7 -> OOB in render_into
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Sed1335 rejects hdot = 9");
        }
        {
            auto bad = st;
            put_le32(bad.data() + fx_off, 4);
            put_le32(bad.data() + hdot_off, 5);  // hdot > fx -> OOB in render_into
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Sed1335 rejects hdot > fx");
        }
        {
            auto bad = st;
            const double huge = 1e300;
            put_pod(bad.data() + frame_acc_off, huge);
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Sed1335 rejects frame_acc_ns = 1e300");
        }
        {
            auto bad = st;
            bad[8] = 2;  // invalid bool byte for initialised
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Sed1335 rejects invalid bool byte");
        }
        check(b.render().px == px_before && b.frame_count() == fc_before,
              "Sed1335 failed loads leave live instance untouched");

        // Continue writing and ticking both identically
        for (int i = 0; i < 16; ++i) { a.write_data(uint8_t(0x3C + i)); b.write_data(uint8_t(0x3C + i)); }
        a.tick(5000000); b.tick(5000000);
        check(a.render().px == b.render().px && a.frame_count() == b.frame_count(), "Sed1335 restored frame & timing match");
    }

    // 2. Eeprom24 mid-transaction I2C resume + staged validation
    {
        auto send_bit = [](a4000::Eeprom24 &e, bool bit) {
            e.master(false, bit);
            e.master(true, bit);
            e.master(false, bit);
        };
        auto send_byte = [&](a4000::Eeprom24 &e, uint8_t b) {
            for (int i = 7; i >= 0; --i) send_bit(e, ((b >> i) & 1) != 0);
            send_bit(e, true);  // ack clock
        };
        a4000::Eeprom24 a, b;
        a.master(true, true); a.master(true, false); a.master(false, false);
        send_byte(a, 0xA0);  // write device
        send_byte(a, 0x01);  // addr hi
        send_byte(a, 0x20);  // addr lo (0x120)
        send_byte(a, 0x55);  // first data byte
        for (int i = 7; i >= 4; --i) send_bit(a, ((0xAB >> i) & 1) != 0);

        std::vector<uint8_t> st;
        { rs7000lcd::StateIO w(st); a.state(w); check(w.ok(), "Eeprom24 save ok"); }
        { rs7000lcd::StateIO r(st.data(), st.size()); b.state(r); check(r.ok() && r.position() == st.size(), "Eeprom24 load ok"); }

        // Negative checks on Eeprom24: invalid bool and OOB bit index
        // Layout: tag("eeprom")(8) + fixed_len(8) + mem(4096) + st(1) + bit(4) + shift(1) + txbyte(1) + addr(4) + pscl(1)...
        const size_t eep_st_off = 8 + 8 + 4096;
        const size_t eep_bit_off = eep_st_off + 1;
        const size_t eep_pscl_off = eep_bit_off + 4 + 1 + 1 + 4;
        {
            auto bad = st;
            bad[eep_pscl_off] = 2;  // invalid bool byte for pscl_
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Eeprom24 rejects invalid bool byte");
        }
        {
            auto bad = st;
            put_le32(bad.data() + eep_bit_off, 10u);  // bit_ > 9
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Eeprom24 rejects bit_ = 10");
        }

        // Finish remaining 4 bits + ack + STOP on both
        for (a4000::Eeprom24 *e : {&a, &b}) {
            for (int i = 3; i >= 0; --i) send_bit(*e, ((0xAB >> i) & 1) != 0);
            send_bit(*e, true);
            e->master(false, false); e->master(true, false); e->master(true, true);
        }
        check(a.data()[0x120] == 0x55 && a.data()[0x121] == 0xAB, "Eeprom24 reference write ok");
        check(a.data() == b.data(), "Eeprom24 mid-byte resume bit-exact");
    }

    // 3. Fdc765 controller state (without overwriting host disk + off-by-one rejection)
    {
        std::vector<uint8_t> img(1474560, 0x11);
        img[0] = 0xEB;
        a4000::Fdc765 a, b;
        check(a.insert(img, false), "Fdc765 insert a");
        check(b.insert(img, false), "Fdc765 insert b");
        a.control_w(0xD1);
        a.write(0x0F); a.write(0x00); a.write(12);
        a.write(0x08);
        (void)a.read(); (void)a.read();
        a.write(0x0A); a.write(0x00);
        const uint8_t first = a.read();
        (void)first;

        std::vector<uint8_t> st;
        { rs7000lcd::StateIO w(st); a.state(w); check(w.ok(), "Fdc765 save ok"); }
        { rs7000lcd::StateIO r(st.data(), st.size()); b.state(r); check(r.ok() && r.position() == st.size(), "Fdc765 load ok"); }

        // Negative tests: off-by-one Params (got == need == 9) and Result (rpos == nres == 10)
        // Layout: tag("fdc")(8) + st(1) + cmd(1) + ctl(1) + pcn(1) + ctl_written(1) + need(4) + got(4) + nres(4) + rpos(4)
        {
            auto bad = st;
            bad[8] = 1;  // Params
            put_le32(bad.data() + 13, 9);  // need = 9
            put_le32(bad.data() + 17, 9);  // got = 9 (would write par_[9] OOB!)
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Fdc765 rejects Params with got == 9");
        }
        {
            auto bad = st;
            bad[8] = 2;  // Result
            put_le32(bad.data() + 21, 10);  // nres = 10
            put_le32(bad.data() + 25, 10);  // rpos = 10 (would read res_[10] OOB!)
            rs7000lcd::StateIO rb(bad.data(), bad.size());
            b.state(rb);
            check(!rb.ok(), "Fdc765 rejects Result with rpos == 10");
        }

        std::vector<uint8_t> ra, rb_out;
        for (int i = 0; i < 6; ++i) { ra.push_back(a.read()); rb_out.push_back(b.read()); }
        check(ra == rb_out && a.msr() == b.msr() && a.control() == b.control(), "Fdc765 mid-result resume matches");
        check(b.image().size() == 1474560 && b.image()[0] == 0xEB, "Fdc765 host disk untouched");
    }

    // 4. Mb89352 + ScsiDisk (matching target, missing target, mismatched-size target, newly-attached target reset)
    {
        auto make_spc = [](size_t disk_bytes) {
            a4000::Mb89352 spc;
            if (disk_bytes) spc.target[0] = std::make_shared<a4000::ScsiDisk>(std::vector<uint8_t>(disk_bytes, 0), false);
            return spc;
        };
        a4000::Mb89352 a = make_spc(65536);
        a.write(0x0, 7, 0, 1000);         // BDID = 7
        a.write(0xB, 0x81, 0, 1000);      // TEMP = initiator 7 | target 0
        a.write(0x2, 0x20, 0, 1000);      // SELECT target 0 -> Command phase
        a.write(0x8, 2, 0, 1000);         // PCTL = Command
        a.write(0xE, 6, 0, 1000);         // TC = 6
        a.write(0x2, 0x84, 0, 1000);      // PIO transfer
        const uint8_t inq_cdb[] = {0x12, 0x00, 0x00, 0x00, 36, 0x00};
        for (uint8_t by : inq_cdb) a.write(0xA, by, 0, 1000);
        a.write(0x8, 1, 0, 1000);         // PCTL = DataIn
        a.write(0xE, 36, 0, 1000);        // TC = 36
        a.write(0x2, 0x84, 0, 1000);      // PIO transfer
        for (int i = 0; i < 8; ++i) (void)a.read(0xA);

        std::vector<uint8_t> st;
        { rs7000lcd::StateIO w(st); a.state(w); check(w.ok(), "Mb89352 save ok"); }

        // Matching target: remaining 28 INQUIRY bytes match identically
        a4000::Mb89352 b = make_spc(65536);
        { rs7000lcd::StateIO r(st.data(), st.size()); b.state(r); check(r.ok() && r.position() == st.size(), "Mb89352 load matching ok"); }
        std::vector<uint8_t> ia, ib;
        for (int i = 0; i < 28; ++i) { ia.push_back(a.read(0xA)); ib.push_back(b.read(0xA)); }
        check(ia == ib && ia.size() == 28 && ia[0] == 'E', "Mb89352 mid-INQUIRY resume bit-exact");

        // Missing target: loads cleanly and disconnects instead of null-dereferencing
        a4000::Mb89352 c = make_spc(0);
        { rs7000lcd::StateIO r(st.data(), st.size()); c.state(r); check(r.ok() && r.position() == st.size(), "Mb89352 load missing target ok"); }
        check((c.read(0x6) & 0x80) == 0, "Mb89352 disconnected when target absent");
        (void)c.read(0xA);
        c.tick(5000);

        // Mismatched disk size: resets target (UNIT ATTENTION) and disconnects cleanly
        a4000::Mb89352 d = make_spc(131072);
        { rs7000lcd::StateIO r(st.data(), st.size()); d.state(r); check(r.ok() && r.position() == st.size(), "Mb89352 load mismatched target ok"); }
        check((d.read(0x6) & 0x80) == 0, "Mb89352 disconnected when target size changed");
        d.target[0]->command({0x00, 0, 0, 0, 0, 0});  // TUR -> UNIT ATTENTION
        check(d.target[0]->status() == 0x02, "ScsiDisk raises UNIT ATTENTION after size mismatch");

        // Newly-attached target absent from saved mask (target 2): protocol state cleared & UNIT ATTENTION raised
        a4000::Mb89352 e = make_spc(65536);
        e.target[2] = std::make_shared<a4000::ScsiDisk>(std::vector<uint8_t>(65536, 0), false);
        e.target[2]->command({0x00, 0, 0, 0, 0, 0});  // clear initial UNIT ATTENTION
        e.target[2]->command({0x00, 0, 0, 0, 0, 0});
        check(e.target[2]->status() == 0x00, "ScsiDisk newly-attached baseline ready before load");
        { rs7000lcd::StateIO r(st.data(), st.size()); e.state(r); check(r.ok() && r.position() == st.size(), "Mb89352 load with new target 2 ok"); }
        e.target[2]->command({0x00, 0, 0, 0, 0, 0});  // must raise UNIT ATTENTION after reset
        check(e.target[2]->status() == 0x02, "ScsiDisk absent from saved mask gets clear_protocol_state");
    }

    // 5. swp30_device v18 A4000 DSP state — real sounding voices, MEG reverb + cross-sample flag_src,
    //    volramp, route_off, const_ramps, clear_bits, sy52 fade + queued write, meg_off transient clear,
    //    and negative validation / failure atomicity!
    {
        auto init_swp = [](swp30_device &swp, std::vector<uint8_t> &wram, std::vector<u16> &sintab) {
            wram.assign(1u << 20, 0);
            for (size_t i = 0; i < 4096; ++i) {
                const int16_t v = int16_t(std::lround(26000.0 * std::sin(2.0 * 3.14159265358979323846 * double(i) / 48.0)));
                wram[2 * i] = uint8_t(uint16_t(v) & 0xFFu);
                wram[2 * i + 1] = uint8_t(uint16_t(v) >> 8);
            }
            sintab.resize(0x8000);
            for (size_t i = 0; i < sintab.size(); ++i)
                sintab[i] = u16(std::min(65535.0, std::round(0x8000 + std::sin((double(i) + 0.5) / 0x8000 * 3.14159265358979323846 / 2.0) * 0x7FFF)));
            swp.set_wave_rom(nullptr, 0);
            swp.set_sample_ram_at(wram.data(), u32(0x2000000 - (wram.size() >> 2)), wram.size());
            swp.set_a4000_wave_port(true);
            swp.set_sintab(sintab.data(), sintab.size());
            swp.reset();
        };

        std::vector<uint8_t> wa, wb;
        std::vector<u16> sa, sb;
        swp30_device swpa, swpb;
        init_swp(swpa, wa, sa);
        init_swp(swpb, wb, sb);

        // Configure 2 real sounding voices (ch 0 stays sustained; ch 1 triggers volramp + route_off)
        const u32 base = u32(0x2000000 - (wa.size() >> 2));
        auto setup_voice = [&](int ch, u16 pitch, u16 route0) {
            const u16 c = u16(ch << 6);
            swpa.write16(u16(c | 0x01), 0x0000);  // level_1: dry 0 dB
            swpa.write16(u16(c | 0x03), 0x00FF);  // level_2: muted
            swpa.write16(u16(c | 0x06), 0xFF00);  // attack: instant
            swpa.write16(u16(c | 0x07), 0x0000);  // decay1: full sustain
            swpa.write16(u16(c | 0x08), 0x0000);  // decay2: full sustain
            swpa.write16(u16(c | 0x09), 0x0000);  // release_glo: 0 dB
            swpa.write16(u16(c | 0x11), pitch);
            swpa.write16(u16(c | 0x12), 0x0000);  // start_h
            swpa.write16(u16(c | 0x13), 0x0000);  // start_l
            swpa.write16(u16(c | 0x14), 0x0000);  // loop_h
            swpa.write16(u16(c | 0x15), 0x0400);  // loop_l (1024 samples)
            swpa.write16(u16(c | 0x16), u16(base >> 16));
            swpa.write16(u16(c | 0x17), u16(base & 0xFFFF));
            swpa.write16(u16(c | 0x24), 0x2000);  // iir1 a0: 1.0 unity gain (3.13 fixed-point)
            swpa.write16(u16(c | 0x32), 0x0000);  // vol[0]: 0 dB
            swpa.write16(u16(c | 0x33), 0x0000);  // vol[1]: 0 dB
            swpa.write16(u16(c | 0x34), 0x0000);  // vol[2]: 0 dB
            swpa.write16(u16(c | 0x35), route0);  // route[0]: mode 4 attenuated
            swpa.write16(u16(c | 0x36), 0x0000);
            swpa.write16(u16(c | 0x37), 0x0000);
        };
        // ch 0 -> out 0 (MELO 0/1), out 4 (MELO 8/9), out 8 (MEG m[0x20/0x21])
        setup_voice(0, 0x0000, 0x0111);
        // ch 1 -> out 1 (MELO 2/3), out 8 (MEG m[0x20/0x21])
        setup_voice(1, 0x0200, 0x0102);

        // Configure MEG region 0 (base 0, size 4096 words) + enable region 0 (active low: bit 0 = 0)
        swpa.write16(0x60E, 0x0200);  // meg_map[0]: base 0, size 4096
        swpa.write16(0x64E, 0x0004);  // meg_map[1]: base 4096, size 1024 (separate region for clear_bits test)
        swpa.write16(0x80E, 0x00FE);  // enable region 0 only
        swpa.write16(0x030, 0x0000);  // meg_offset[0] (pc 0..2): write offset 0
        swpa.write16(0x031, 0x0010);  // meg_offset[1] (pc 3..5): read 16 samples delayed

        // MEG constants (idx = chan*6 + sel: ch0 slots 0x21,0x23,0x25,0x27,0x29,0x2B = idx 0..5; ch1 0x65 = idx 8)
        swpa.write16(0x021, 0x4000);  // const[0] = +0.5  (t[0] + DAC L)
        swpa.write16(0x023, 0x6000);  // const[1] = +0.75 (DAC R when flag_src == 0)
        swpa.write16(0x025, 0x5000);  // const[2] = +0.625 (DAC 2; zeroed outside hold -> active const_ramp!)
        swpa.write16(0x065, 0x6000);  // const[8] = +0.75 (delayed reverb -> DAC 3)
        // const[0x17E]: 0x17E = 382 = 63*6 + 4 -> ch 63 (0xFC0), sel 4 (0x29) => addr 0xFE9
        swpa.write16(0xFE9, 0x4000);  // const[0x17E] = +0.5 (sets cross-sample m_meg_flag_hist[0x17E])

        // MEG program:
        // pc 0x000: p = m[0x20] * const[0], t[0] = const[0], memw = 1 (reverb write), m[0x30] = p (DAC L)
        write_meg_op(swpa, 0x000, make_meg_op(0x20, 0, true, 0, 2, 3, false, 0, 0x30, 6, 0, true, true));
        // pc 0x001: p = m[0x21] * (flag_hist[0x17E] ? t[0] : const[1]), m[0x31] = p (DAC R, exercises cross-sample flag_src!)
        write_meg_op(swpa, 0x001, make_meg_op(0x21, 0, true, 2, 2, 3, false, 0, 0x31, 6, 0, false, false));
        // pc 0x002: memop = 1 (write reverb RAM at offset[0]), p = m[0x20] * const[2], m[0x32] = p (DAC 2)
        write_meg_op(swpa, 0x002, make_meg_op(0x20, 0, true, 0, 2, 3, false, 1, 0x32, 6, 0, false, false));
        // pc 0x003: memop = 2 (read reverb RAM at offset[1] = 16 samples delayed)
        write_meg_op(swpa, 0x003, make_meg_op(0, 0, false, 0, 0, 3, false, 2, 0, 0, 0, false, false));
        // pc 0x005: m[0x10] = m_ram_read (dm_src = 4; lands in m[0x10] at pc 0x008)
        write_meg_op(swpa, 0x005, make_meg_op(0, 0, false, 0, 0, 3, false, 0, 0x10, 4, 0, false, false));
        // pc 0x008: p = m[0x10] * const[8], m[0x33] = p (delayed reverb -> DAC 3!)
        write_meg_op(swpa, 0x008, make_meg_op(0x10, 0, true, 0, 2, 3, false, 0, 0x33, 6, 0, false, false));
        // pc 0x17E: p = m[0x20] * const[0x17E], set_flag = 1 (latches m_meg_flag_hist[0x17E] for next sample's pc 0x001!)
        write_meg_op(swpa, 0x17E, make_meg_op(0x20, 0, true, 0, 2, 3, true, 0, 0, 0, 0, false, false));

        // Key-on ch 0 and ch 1
        swpa.write16(0x1CF, 0x0003);
        swpa.write16(0x20E, 0x0001);

        int peak_dac0 = 0, peak_dac1 = 0, peak_dac2 = 0, peak_dac3 = 0, peak_melo0 = 0;
        for (int i = 0; i < 80; ++i) {
            s32 l = 0, r = 0;
            swpa.run_sample(l, r);
            peak_dac0 = std::max(peak_dac0, std::abs(l));
            peak_dac1 = std::max(peak_dac1, std::abs(r));
            peak_dac2 = std::max(peak_dac2, std::abs(swpa.dac(2)));
            peak_dac3 = std::max(peak_dac3, std::abs(swpa.dac(3)));
            peak_melo0 = std::max(peak_melo0, std::abs(swpa.melo_out(0)));
        }
        check(swpa.sounding_voices() == 2, "swp30 v18 2 voices sounding before save");
        check(peak_dac0 > 1000 && peak_dac1 > 1000 && peak_dac2 > 1000 && peak_dac3 > 1000 && peak_melo0 > 1000,
              "swp30 v18 real audio + reverb active before save");

        // Trigger ALL A4000 v18 dynamic mechanisms before saving:
        swpa.write16(0x072, 0x6060);  // ch 1 vol[0] down -> active m_a4000_volramp
        swpa.write16(0x075, 0x0000);  // ch 1 route[0] clear -> active 8-sample m_a4000_route_off
        swpa.write16(0x025, 0x0000);  // const[2] -> 0 outside hold -> active 64-sample m_a4000_const_ramps!
        swpa.write16(0x80F, 0x0002);  // clear region 1 -> active m_a4000_clear_bits
        swpa.write16(0xA4E, 0x007F);  // sy52 hold -> starts 128-sample m_a4000_open fade-out
        swpa.write16(0x023, 0x1234);  // const[1] write during fade-out -> queued in m_a4000_q!
        // Run 4 samples so route_off (8 samples), volramp, const_ramps (64 samples), clear_bits, fade-out (128 samples),
        // and m_a4000_q are ALL simultaneously active at the save point!
        for (int i = 0; i < 4; ++i) { s32 l = 0, r = 0; swpa.run_sample(l, r); }

        std::vector<u8> blob;
        { state_io w(blob); w.set_version(18); swpa.state(w); check(w.ok(), "swp30 v18 save ok"); }
        { state_io r(blob.data(), blob.size()); r.set_version(18); swpb.state(r); check(r.ok() && r.position() == blob.size(), "swp30 v18 load ok"); }

        // Release sy52 hold and clear region 1 on both, run 600 samples across flush + fade-in
        swpa.write16(0xA4E, 0x0000);
        swpb.write16(0xA4E, 0x0000);
        swpa.write16(0x80E, 0x00FC);
        swpb.write16(0x80E, 0x00FC);
        bool match = true;
        int post_peak = 0, post_rev_peak = 0, post_melo_peak = 0;
        for (int i = 0; i < 600; ++i) {
            s32 la = 0, ra = 0, lb = 0, rb = 0;
            swpa.run_sample(la, ra);
            swpb.run_sample(lb, rb);
            post_peak = std::max(post_peak, std::max(std::abs(la), std::abs(ra)));
            post_rev_peak = std::max(post_rev_peak, std::abs(swpa.dac(3)));
            post_melo_peak = std::max(post_melo_peak, std::abs(swpa.melo_out(0)));
            if (la != lb || ra != rb || swpa.dac(2) != swpb.dac(2) || swpa.dac(3) != swpb.dac(3)) { match = false; break; }
            for (int m = 0; m < 16; ++m)
                if (swpa.melo_out(m) != swpb.melo_out(m)) { match = false; break; }
            if (!match) break;
        }
        check(match, "swp30 v18 mid-fade + ramps + reverb + flag_src + queued-effect resume bit-exact");
        check(post_peak > 1000 && post_rev_peak > 1000 && post_melo_peak > 1000,
              "swp30 v18 post-resume audio and reverb non-silent");
        check(swpa.read16(0x023) == 0x1234 && swpb.read16(0x023) == 0x1234,
              "swp30 v18 queued effect write flushed identically on both chips");

        // Transient host flag m_a4000_meg_off must NOT stay latched across save/load
        {
            swpa.set_a4000_meg_off(true);
            std::vector<u8> b_fast;
            { state_io w(b_fast); w.set_version(18); swpa.state(w); check(w.ok(), "swp30 save with meg_off ok"); }
            swpa.set_a4000_meg_off(false);
            swp30_device swpc;
            std::vector<uint8_t> wc; std::vector<u16> sc;
            init_swp(swpc, wc, sc);
            { state_io r(b_fast.data(), b_fast.size()); r.set_version(18); swpc.state(r); check(r.ok(), "swp30 load from meg_off save ok"); }
            int pk = 0;
            for (int i = 0; i < 64; ++i) { s32 l = 0, r = 0; swpc.run_sample(l, r); pk = std::max(pk, std::abs(l)); }
            check(pk > 1000, "swp30 load clears transient m_a4000_meg_off (audio not stuck muted)");
        }

        // Negative validation tests on standalone swp30_device::state()
        // 1. Corrupt reverb RAM size (must not resize/OOM)
        const size_t rev_n_off = 8 + (8 + 4 + 8 + 4) + 4;
        {
            std::vector<u8> bad = blob;
            put_le32(bad.data() + rev_n_off, 0x7FFFFFFFu);
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects corrupt reverb RAM size");
        }
        // Locate v18 tail inside `blob` by walking backwards from end!
        // Tail of v18 (when rn == 1): const_ramp entry is 12 bytes (int idx, s16 from, pad, int left) -> wait: serialized field-by-field:
        // idx(4) + from(2) + left(4) = 10 bytes per entry!
        const size_t cr_entry_off = blob.size() - 10;  // 1 active const ramp (idx = 2)
        check(get_le32(blob.data() + cr_entry_off) == 2u, "swp30 located active const_ramp entry for negative tests");
        // 2. const_ramps left == 0 (would invert MEG constant sign!)
        {
            std::vector<u8> bad = blob;
            put_le32(bad.data() + cr_entry_off + 6, 0u);  // left = 0
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects const_ramps left == 0");
        }
        // 3. const_ramps OOB idx == 0x180
        {
            std::vector<u8> bad = blob;
            put_le32(bad.data() + cr_entry_off, 0x180u);
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects const_ramps idx == 0x180");
        }
        // Locate m_a4000_open and m_a4000_dc backwards from cr_entry_off:
        // Before cr (4 + 10): route_off (0x80*3*8 = 3072) + volramp (16) + voltarget (0x80*3*2 = 768)
        // + q (4 + 1*4 = 8) + a4000_n (8) + melo_late (64) + dc (20*4 = 80) + open (4)
        const size_t dc_off = cr_entry_off - 4 - 3072 - 16 - 768 - 8 - 8 - 64 - 80;
        const size_t open_off = dc_off - 4;
        // 4. NaN, extreme finite (1e38f), and subnormal (1e-42f) in m_a4000_dc[0]
        {
            auto bad = blob;
            const float nanv = std::numeric_limits<float>::quiet_NaN();
            put_pod(bad.data() + dc_off, nanv);
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects NaN m_a4000_dc");
        }
        {
            auto bad = blob;
            const float big = 1e38f;
            put_pod(bad.data() + dc_off, big);
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects extreme finite m_a4000_dc = 1e38f");
        }
        {
            auto bad = blob;
            const float sub = 1e-42f;
            put_pod(bad.data() + dc_off, sub);
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects subnormal m_a4000_dc");
        }
        {
            auto bad = blob;
            const float bad_open = 1.5f;
            put_pod(bad.data() + open_off, bad_open);
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects m_a4000_open > 1.0f");
        }
        // 5. Thorough pre-v18 POD/index/bool/level/DPCM validation checks on swp30_device::state()
        const size_t meg_tag = find_tag(blob, "meg", rev_n_off);
        check(meg_tag != SIZE_MAX, "swp30 located meg tag");
        // Verify exact block offsets after reverb RAM:
        // m_streaming[64] (52 B each = 3328), m_filter[64] (96 B = 6144), m_iir1[64] (28 B = 1792),
        // m_envelope[64] (16 B = 1024), m_lfo[64] (16 B = 1024), m_mixer[128] (12 B = 1536),
        // m_melo[16] (64), m_meli[16] (64), m_adc[4] (16) -> total 14992 bytes before "meg" tag!
        const size_t stream_off = rev_n_off + 4 + 0x40000 * 2;
        const size_t env_off = stream_off + 64 * 52 + 64 * 96 + 64 * 28;
        const size_t lfo_off = env_off + 64 * 16;
        check(stream_off + 14992 == meg_tag, "swp30 pre-meg layout size verified");
        // 5a. Invalid streaming_block bool byte (m_first = 2 at +44)
        {
            auto bad = blob;
            bad[stream_off + 44] = 2;
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects invalid streaming_block bool byte");
        }
        // 5b. Invalid streaming_block active non-reverse 8c DPCM wrap (m_address = 3<<30, m_pos = 0, m_dpcm_pos = 10, m_done = 0)
        {
            auto bad = blob;
            put_le32(bad.data() + stream_off + 4, 0u);          // m_loop = 0 (forward)
            put_le32(bad.data() + stream_off + 8, 3u << 30);    // format 3 (8c DPCM)
            put_le32(bad.data() + stream_off + 20, 0u);         // m_pos = 0
            put_le32(bad.data() + stream_off + 36, 10u);        // m_dpcm_pos = 10 > m_pos + 4
            bad[stream_off + 46] = 0;                           // m_done = false
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects streaming_block 8c DPCM wraparound");
        }
        // 5c. Invalid envelope_block mode (9) and m_envelope_level (-0x10000 and +0x10000)
        {
            auto bad = blob;
            bad[env_off + 12] = 9;
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects invalid envelope_block m_envelope_mode");
        }
        {
            auto bad = blob;
            const s32 neg_lvl = -0x10000;
            put_pod(bad.data() + env_off + 8, neg_lvl);
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects negative m_envelope_level (-0x10000)");
        }
        {
            auto bad = blob;
            const s32 hi_lvl = 0x10000;
            put_pod(bad.data() + env_off + 8, hi_lvl);
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects out-of-range m_envelope_level (+0x10000)");
        }
        // 5d. Invalid lfo_block m_type (5) and m_pitch_mode bool (2)
        {
            auto bad = blob;
            bad[lfo_off + 10] = 5;
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects invalid lfo_block m_type");
        }
        {
            auto bad = blob;
            bad[lfo_off + 13] = 2;
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects invalid lfo_block m_pitch_mode bool");
        }
        // 5e. Locate exact end of meg_state backwards from open_off!
        // Back from open_off: meg_hold(1) + clear_end(8) + clear_bits(2) + meg_off(1) + revram_enable_fw(2)
        // + flag_hist(384) + filter2_cur(256) + filter_cur(256) + map_dirty(1) + prg_dirty(48)
        // + regions.quiet(32) + skip_mask(4) + peg(64*4+64*2+64*2+64*1 = 576? wait: u16+u16+s32+u8 = 9*64 = 576)
        // + rec_ctrl(2) + rec_pos(4) + ram_index2(4) + ix2_act(3) + ix2_value(12) + flag_z(1) + flag_n(1)
        // + internal_adr(2) + keyon_mask(8) + revram_enable(2) + wave_access(2) + revram_data(4) + revram_adr(4)
        // + wave_val(4) + wave_size(4) + wave_adr(4) + sample_counter(4) + meg_program_changed(1)
        const size_t v18_start = open_off - 1 - 8 - 1 - 1 - 2 - 384;
        const size_t meg_end = v18_start - (256 + 256 + 1 + 48 + 32 + 4 + (128 + 128 + 256 + 64) + 2 + 4 + 4 + 3 + 12 + 1 + 1 + 2 + 8 + 2 + 2 + 4 + 4 + 4 + 4 + 4 + 4 + 1);
        const size_t ix2_act_off = meg_end + 1 + 4 + 4 * 5 + 2 * 2 + 8 + 2 + 2 + 12;
        check(get_le32(blob.data() + meg_end - 16) == 84u, "swp30 verified exact meg_state tail offset via m_sample_counter == 84");
        {
            auto bad = blob;
            put_le32(bad.data() + meg_end - 36, 5u);  // m_delay_3 = 5 >= 3
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects meg_state m_delay_3 >= 3");
        }
        {
            auto bad = blob;
            // m_mw_reg[0]: back from m_delay_3 (-36): pad(2)+memr_act(3)+memw_act(3)+t_val(4)+memr_val(12)+memw_val(12)+idx_act(3)+pad(1)+idx_val(12)+rw_reg(3)+pad(1)+rw_val(12)+pad(1)+mw_reg(3)
            // Compute cleanly from m_delay_3: rw_reg is at m_delay_3 - 56, mw_reg is at m_delay_3 - 72
            // Better: verify m_program_address at meg_end - 12 (0x180) AND m_mw_reg via scanning or exact offset:
            put_le32(bad.data() + meg_end - 12, 0x01800180u);  // m_program_address = 0x180, m_pc = 0x180
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects meg_state m_pc / m_program_address >= 0x180");
        }
        {
            auto bad = blob;
            bad[ix2_act_off] = 2;  // m_meg_ix2_act[0] > 1
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects m_meg_ix2_act > 1");
        }
        {
            auto bad = blob;
            bad[open_off - 1] = 2;  // m_a4000_meg_hold invalid bool byte
            state_io r(bad.data(), bad.size()); r.set_version(18);
            swpb.state(r);
            check(!r.ok(), "swp30 rejects invalid bool byte in m_a4000_meg_hold");
        }
    }
}

// Test 7: Subnormal decay hygiene in swp30 m_a4000_dc (float) and Board dc_y / aux_dc_y (double).
void test_subnormal_decay()
{
    // 1. swp30_device m_a4000_dc: drive non-zero signal, silence voice, run 420,000 samples (> 405,946 FLT_MIN threshold),
    //    then save and reload. Because swp30_device::state() rejects any subnormal float, r.ok() proves clean flush-to-zero!
    {
        std::vector<uint8_t> wram(1u << 16, 0);
        for (size_t i = 0; i < 1024; ++i) {
            const int16_t v = 24000;  // DC offset so m_a4000_dc builds rapidly!
            wram[2 * i] = uint8_t(uint16_t(v) & 0xFFu);
            wram[2 * i + 1] = uint8_t(uint16_t(v) >> 8);
        }
        std::vector<u16> sintab(0x8000, 0x8000);
        swp30_device swp, check_swp;
        auto setup = [&](swp30_device &s) {
            s.set_wave_rom(nullptr, 0);
            s.set_sample_ram_at(wram.data(), u32(0x2000000 - (wram.size() >> 2)), wram.size());
            s.set_a4000_wave_port(true);
            s.set_sintab(sintab.data(), sintab.size());
            s.reset();
        };
        setup(swp); setup(check_swp);

        const u32 base = u32(0x2000000 - (wram.size() >> 2));
        swp.write16(0x001, 0x0000); swp.write16(0x003, 0x00FF);
        swp.write16(0x006, 0xFF00); swp.write16(0x007, 0x0000);
        swp.write16(0x008, 0x0000); swp.write16(0x009, 0x0000);
        swp.write16(0x011, 0x0000); swp.write16(0x012, 0x0000); swp.write16(0x013, 0x0000);
        swp.write16(0x014, 0x0000); swp.write16(0x015, 0x0200);
        swp.write16(0x016, u16(base >> 16)); swp.write16(0x017, u16(base & 0xFFFF));
        swp.write16(0x024, 0x2000);  // iir1 a0: 1.0 unity gain
        swp.write16(0x032, 0x0000); swp.write16(0x035, 0x0101);  // out 0 (MELO 0/1) + out 8 (MEG)
        swp.write16(0x021, 0x7FFF);
        write_meg_op(swp, 0x000, make_meg_op(0x20, 0, true, 0, 2, 3, false, 0, 0x30, 6, 0, false, false));
        swp.write16(0x1CF, 0x0001); swp.write16(0x20E, 0x0001);
        for (int i = 0; i < 2000; ++i) { s32 l = 0, r = 0; swp.run_sample(l, r); }
        // Silence voice and run 420,000 samples (past 405,946-sample FLT_MIN crossing)
        swp.write16(0x035, 0x0000);
        for (int i = 0; i < 420000; ++i) { s32 l = 0, r = 0; swp.run_sample(l, r); }

        std::vector<u8> blob;
        { state_io w(blob); w.set_version(18); swp.state(w); check(w.ok(), "subnormal decay swp30 save ok"); }
        { state_io r(blob.data(), blob.size()); r.set_version(18); check_swp.state(r);
          check(r.ok(), "subnormal decay swp30 m_a4000_dc flushed cleanly (no stuck subnormals)"); }
    }

    // 2. Board dc_y / aux_dc_y double-precision FTZ: inject normal 1e-29 state, run 4000 silent samples
    //    (0.99929^4000 * 1e-29 < 1e-30), save again, and verify exact flush to 0.0!
    {
        a4000::Options opt;
        opt.a5000 = false;
        opt.sample_ram_mb = 0;
        opt.console_to_stdout = false;
        opt.idle_skip = false;
        std::vector<uint8_t> nop_app(0x800, 0);
        put_be32(nop_app, 0x000, 0x00040400u);
        put_be32(nop_app, 0x004, 0x01001000u);
        put_be16(nop_app, 0x400, 0xAFFE);  // bra -4 (tight idle loop)
        put_be16(nop_app, 0x402, 0x0009);  // nop

        a4000::Board b(opt);
        b.load_app(nop_app);
        b.set_aux_out(true);
        b.reset();
        b.run_cycles(opt.cpu_hz / 100);
        std::vector<uint8_t> snap;
        check(b.save_state(snap), "subnormal board baseline save ok");

        const size_t board_tag = find_tag(snap, "board", 64);
        check(board_tag != SIZE_MAX, "subnormal board tag found");
        // board layout: tag(8) + scsi_regs(256) + swp_frames(8) + overrun(8) + mutes(1) + mute_dac(8) + mute_shunt(8)
        //             + dc_x(16) + dc_y(16) + aux_out(1) + aux_dc_x(80 = 10*8) + aux_dc_y(80 = 10*8)
        const size_t dc_y_off = board_tag + 8 + 256 + 8 + 8 + 1 + 8 + 8 + 16;
        const size_t aux_dc_y_off = dc_y_off + 16 + 1 + a4000::Board::kAuxChannels * sizeof(double);
        const double seed = 1e-29;
        const double neg_seed = -1e-29;
        put_pod(snap.data() + dc_y_off, seed);
        put_pod(snap.data() + aux_dc_y_off, neg_seed);
        put_pod(snap.data() + aux_dc_y_off + 9 * sizeof(double), seed);
        resign_state(snap);

        std::string err;
        const bool ok_seed = b.load_state(snap.data(), snap.size(), &err);
        check(ok_seed, "subnormal board seed 1e-29 load ok", ok_seed ? "" : err);
        b.run_cycles(opt.cpu_hz / 10);  // ~4410 silent frames -> crosses < 1e-30 threshold
        std::vector<uint8_t> after;
        check(b.save_state(after), "subnormal board post-decay save ok");
        const size_t board_tag2 = find_tag(after, "board", 64);
        const size_t dc_y_off2 = board_tag2 + 8 + 256 + 8 + 8 + 1 + 8 + 8 + 16;
        const size_t aux_dc_y_off2 = dc_y_off2 + 16 + 1 + a4000::Board::kAuxChannels * sizeof(double);
        double dy = 1.0, ady0 = 1.0, ady9 = 1.0;
        std::memcpy(&dy, after.data() + dc_y_off2, sizeof(double));
        std::memcpy(&ady0, after.data() + aux_dc_y_off2, sizeof(double));
        std::memcpy(&ady9, after.data() + aux_dc_y_off2 + 9 * sizeof(double), sizeof(double));
        check(dy == 0.0 && ady0 == 0.0 && ady9 == 0.0, "Board dc_y and aux_dc_y[0,9] flush cleanly to exact 0.0");
    }
}

// Table-driven synthetic SH-2 application (loaded at 0x40000, entry 0x40400):
// 1. Executes a list of 16-bit writes (SWP30B wave RAM upload + sounding voice + MEG + SPF FIFO)
// 2. Executes a list of 8-bit writes (SH-2 SCI1 setup: SMR/BRR/SCR)
// 3. Loops incrementing DRAM (0x01000000), writing DPM (0x00400104 on slave), and feeding SCI1 TX (MIDI OUT)
//    plus draining SCI1 RX (advancing serial_pos) so every active Board subsystem is live!
std::vector<uint8_t> make_synthetic_app(bool is_slave, bool a5000, size_t wave_ram_bytes, bool keyon_voice = true)
{
    std::vector<uint8_t> img(0x2000, 0);
    put_be32(img, 0x000, 0x00040400u);
    put_be32(img, 0x004, 0x01001000u);

    std::vector<std::pair<uint32_t, uint16_t>> w16;
    std::vector<std::pair<uint32_t, uint8_t>> w8;
    auto swp_w = [&](uint16_t reg, uint16_t val) { w16.emplace_back(0x00D80000u + uint32_t(reg) * 2u, val); };

    const uint32_t wr_base = uint32_t(0x2000000u - (wave_ram_bytes >> 2));
    // Master uploads a 128-sample (64-dword) 16-bit sine wave into wave_ram via the SWP30B 0x4000 wave port!
    if (!is_slave) {
        swp_w(0x08E, uint16_t(wr_base >> 16));
        swp_w(0x08F, uint16_t(wr_base & 0xFFFFu));
        swp_w(0x10E, 0x4000);
        for (size_t i = 0; i < 64; ++i) {
            const int16_t s0 = int16_t(std::lround(22000.0 * std::sin(2.0 * 3.14159265358979323846 * double(2 * i) / 64.0)));
            const int16_t s1 = int16_t(std::lround(22000.0 * std::sin(2.0 * 3.14159265358979323846 * double(2 * i + 1) / 64.0)));
            swp_w(0x14E, uint16_t(s1));
            swp_w(0x14F, uint16_t(s0));
        }
        swp_w(0x10E, 0x0000);
    }

    // Configure voice ch 0 on this chip (master uses base; slave uses same wave_ram at higher pitch!)
    swp_w(0x001, 0x0000);  // level_1: 0 dB dry
    swp_w(0x003, 0x00FF);  // level_2: muted
    swp_w(0x006, 0xFF00);  // attack: instant
    swp_w(0x007, 0x0000);
    swp_w(0x008, 0x0000);
    swp_w(0x009, 0x0000);
    swp_w(0x011, is_slave ? 0x0300 : 0x0000);
    swp_w(0x012, 0x0000); swp_w(0x013, 0x0000);
    swp_w(0x014, 0x0000); swp_w(0x015, 0x0080);  // 128-sample loop
    swp_w(0x016, uint16_t(wr_base >> 16));
    swp_w(0x017, uint16_t(wr_base & 0xFFFFu));
    swp_w(0x024, 0x2000);  // iir1 a0: 1.0 unity gain (3.13 fixed-point)
    swp_w(0x032, 0x0000); swp_w(0x033, 0x0000); swp_w(0x034, 0x0000);
    // Route ch 0:
    //   master: out 0 (MELO 0/1: SPF FIFO), out 4 (MELO 8/9: AIEB1), out 8 (MEG m[0x20/0x21]) -> 0x0111
    //   slave:  out 1 (MELO 2/3 -> master MELI 2/3!), out 4 (MELO 8/9: AIEB1), out 8 (slave MEG) -> 0x0112
    swp_w(0x035, is_slave ? 0x0112 : 0x0111); swp_w(0x036, 0x0000); swp_w(0x037, 0x0000);

    // On A5000 master: route MELI 2 (mix 0x52 = ch 0x12, Sel |= 0x40 -> slots 0x38..0x3D) into MEG m[0x20/0x21]
    // so slave audio couples through slave MELO 2/3 -> master MELI 2/3 -> master MEG -> master DAC 0..3!
    if (!is_slave && a5000) {
        const uint16_t mc = uint16_t(0x12 << 6);  // mix = 0x40 | 0x12 = 0x52 -> m_meli[2] (wired from slave MELO 2!)
        swp_w(uint16_t(mc | 0x38), 0x0000);
        swp_w(uint16_t(mc | 0x39), 0x0000);
        swp_w(uint16_t(mc | 0x3A), 0x0000);
        swp_w(uint16_t(mc | 0x3B), 0x0100);  // route[0] bit 8 -> out 8 (MEG m[0x20/0x21])
        swp_w(uint16_t(mc | 0x3C), 0x0000);
        swp_w(uint16_t(mc | 0x3D), 0x0000);
    }

    // Minimal MEG pass-through + reverb to DAC 0..3 (m[0x30..0x33])
    swp_w(0x60E, 0x0200);
    swp_w(0x80E, 0x00FE);
    swp_w(0x030, 0x0000);
    swp_w(0x031, 0x0008);
    swp_w(0x021, 0x4000);
    swp_w(0x023, 0x4800);
    swp_w(0x025, 0x5000);
    swp_w(0x027, 0x5800);
    auto emit_meg = [&](uint16_t pc, uint64_t op) {
        swp_w(0x40F, pc);
        swp_w(0x44E, uint16_t(op >> 48));
        swp_w(0x44F, uint16_t(op >> 32));
        swp_w(0x48E, uint16_t(op >> 16));
        swp_w(0x48F, uint16_t(op));
    };
    emit_meg(0x000, make_meg_op(0x20, 0, true, 0, 2, 3, false, 0, 0x30, 6, 0, false, true));   // DAC L + memw
    emit_meg(0x001, make_meg_op(0x21, 0, true, 0, 2, 3, false, 0, 0x31, 6, 0, false, false));  // DAC R
    emit_meg(0x002, make_meg_op(0x20, 0, true, 0, 2, 3, false, 1, 0x32, 6, 0, false, false));  // DAC 2 + revram write
    emit_meg(0x003, make_meg_op(0x21, 0, true, 0, 2, 3, false, 2, 0x33, 6, 0, false, false));  // DAC 3 + revram read

    // Key-on ch 0 (optional so A5000 isolation test can silence master voice and verify slave MELO -> master MELI!)
    if (keyon_voice) {
        swp_w(0x1CF, 0x0001);
        swp_w(0x20E, 0x0001);
    }

    if (!is_slave) {
        // Enable SPF FIFO capture (0x00880004 bit 3 = 0x0008) & keep SPFMUTE (0x00F00000 bit 8) clear
        w16.emplace_back(0x00880004u, 0x0008);
        w16.emplace_back(0x00F00000u, 0x0000);
        // Configure SH-2 DMAC ch 0 (SAR=0x01002000, DAR=0x00E00003 FDC data, TCR=512, CHCR=0x1001) for FDC write tests
        w16.emplace_back(0xFFFF86C0u, 0x0100);
        w16.emplace_back(0xFFFF86C2u, 0x2000);
        w16.emplace_back(0xFFFF86C4u, 0x00E0);
        w16.emplace_back(0xFFFF86C6u, 0x0003);
        w16.emplace_back(0xFFFF86C8u, 0x0000);
        w16.emplace_back(0xFFFF86CAu, 0x0200);
        w16.emplace_back(0xFFFF86CCu, 0x0000);
        w16.emplace_back(0xFFFF86CEu, 0x1001);
        // Enable SH-2 SCI1 (0xFFFF81B0..B4): SMR=0, BRR=8 (fast MIDI), SCR=0x30 (TE|RE), send first byte
        w8.emplace_back(0xFFFF81B2u, 0x00);
        w8.emplace_back(0xFFFF81B0u, 0x00);
        w8.emplace_back(0xFFFF81B1u, 0x08);
        w8.emplace_back(0xFFFF81B2u, 0x30);
        w8.emplace_back(0xFFFF81B3u, 0x90);
        w8.emplace_back(0xFFFF81B4u, 0x00);
    }

    // Place w16 table at offset 0x0500 (addr 0x00040500) and w8 table right after it
    size_t tp = 0x0500;
    const uint32_t w16_addr = 0x00040500u;
    for (const auto &kv : w16) {
        put_be32(img, tp, kv.first); tp += 4;
        put_be32(img, tp, kv.second); tp += 4;
    }
    put_be32(img, tp, 0); tp += 4;
    const uint32_t w8_addr = uint32_t(0x00040000u + tp);
    for (const auto &kv : w8) {
        put_be32(img, tp, kv.first); tp += 4;
        put_be32(img, tp, kv.second); tp += 4;
    }
    put_be32(img, tp, 0); tp += 4;
    check(tp <= img.size(), "synthetic app tables fit in image");

    // SH-2 program at 0x400 (0x00040400):
    // Literal pool at 0x480:
    //   0x480: w16_addr
    //   0x484: w8_addr
    //   0x488: 0x01000000 (DRAM counter)
    //   0x48C: is_slave ? 0x00400104 (DPM) : 0x00000000 (skip)
    //   0x490: 0xFFFF81B0 (SCI1 base)
    size_t p = 0x400;
    auto emit16 = [&](uint16_t op) { put_be16(img, p, op); p += 2; };
    auto emit_movl_lit = [&](int reg, size_t lit_off) {
        const size_t pc_base = (p + 4) & ~size_t(3);
        const size_t disp = (lit_off - pc_base) / 4;
        emit16(uint16_t(0xD000u | (unsigned(reg) << 8) | disp));
    };

    // Execute w16 table:
    emit_movl_lit(4, 0x480);  // r4 = w16_addr
    const size_t l16 = p;
    emit16(0x6146);           // mov.l @r4+, r1 (addr)
    emit16(0x2118);           // tst r1, r1
    emit16(0x8902);           // bt done16 (skip 2 insns + delay? no, bt has no delay slot: skips 4 bytes -> +4+4=8)
    emit16(0x6246);           // mov.l @r4+, r2 (val)
    emit16(0x2121);           // mov.w r2, @r1
    // bra l16: disp = (l16 - (p + 4)) / 2
    {
        const int disp = int(l16) - int(p + 4);
        emit16(uint16_t(0xA000u | (uint16_t(disp / 2) & 0x0FFFu)));
        emit16(0x0009);       // nop
    }
    // done16: fix bt displacement! Let's verify: bt is at l16+4, target is p!
    put_be16(img, l16 + 4, uint16_t(0x8900u | (((p - (l16 + 4 + 4)) / 2) & 0xFFu)));

    // Execute w8 table:
    emit_movl_lit(4, 0x484);  // r4 = w8_addr
    const size_t l8 = p;
    emit16(0x6146);           // mov.l @r4+, r1 (addr)
    emit16(0x2118);           // tst r1, r1
    emit16(0x8900);           // bt done8 (patched below)
    emit16(0x6246);           // mov.l @r4+, r2 (val)
    emit16(0x2120);           // mov.b r2, @r1
    {
        const int disp = int(l8) - int(p + 4);
        emit16(uint16_t(0xA000u | (uint16_t(disp / 2) & 0x0FFFu)));
        emit16(0x0009);       // nop
    }
    put_be16(img, l8 + 4, uint16_t(0x8900u | (((p - (l8 + 4 + 4)) / 2) & 0xFFu)));

    // Main loop: increment DRAM counter, write DPM (slave), and keep SCI1 TX/RX active (master)
    emit_movl_lit(1, 0x488);  // r1 = 0x01000000
    emit_movl_lit(2, 0x48C);  // r2 = DPM (slave) or 0x01000010 (master)
    emit_movl_lit(3, 0x490);  // r3 = SCI1 base (0xFFFF81B0)
    emit16(0xE000);           // mov #0, r0
    const size_t main_loop = p;
    emit16(0x7001);           // add #1, r0
    emit16(0x2102);           // mov.l r0, @r1
    emit16(0x2201);           // mov.w r0, @r2
    if (!is_slave) {
        // Check SCI1 SSR (@(4, r3)): if bit 7 (TDRE) set, send r0 to TDR (@(3, r3)) and clear SSR!
        emit16(0x6503);       // mov r0, r5 (save r0)
        emit16(0x8434);       // mov.b @(4, r3), r0  (SSR)
        emit16(0xC880);       // tst #0x80, r0       (TDRE?)
        emit16(0x8903);       // bt skip_tx (3 insns = 6 bytes)
        emit16(0x6053);       // mov r5, r0
        emit16(0x8033);       // mov.b r0, @(3, r3)  (TDR)
        emit16(0xE000);       // mov #0, r0
        emit16(0x8034);       // mov.b r0, @(4, r3)  (clear TDRE/RDRF)
        emit16(0x6053);       // mov r5, r0 (restore r0)
    }
    {
        const int disp = int(main_loop) - int(p + 4);
        emit16(uint16_t(0xA000u | (uint16_t(disp / 2) & 0x0FFFu)));
        emit16(0x0009);       // nop
    }
    check(p <= 0x480, "synthetic app code fits before literal pool");

    put_be32(img, 0x480, w16_addr);
    put_be32(img, 0x484, w8_addr);
    put_be32(img, 0x488, 0x01000000u);
    put_be32(img, 0x48C, is_slave ? 0x00400104u : 0x01000010u);
    put_be32(img, 0x490, 0xFFFF81B0u);
    return img;
}

void test_synthetic_board(bool a5000)
{
    const char *label = a5000 ? "synthetic A5000" : "synthetic A4000";
    a4000::Options opt;
    opt.a5000 = a5000;
    opt.sample_ram_mb = 8;  // 8 + 4 = 12 MiB wave_ram
    opt.console_to_stdout = false;
    opt.idle_skip = false;
    const size_t wave_ram_bytes = 12u << 20;

    const auto mapp = make_synthetic_app(false, a5000, wave_ram_bytes);
    const auto sapp = make_synthetic_app(true, a5000, wave_ram_bytes);

    a4000::Aieb1 aieb_a, aieb_b;
    aieb_a.monitor = true;
    aieb_b.monitor = true;
    const std::vector<uint8_t> disk1(1474560, 0x11);
    std::vector<uint8_t> disk2(1474560, 0x99);
    disk2[0] = 0x99;

    auto make_board = [&](a4000::Aieb1 *aieb) {
        auto b = std::make_unique<a4000::Board>(opt);
        check(b->load_app(mapp), "synthetic load_app");
        if (a5000) check(b->load_slave(sapp), "synthetic load_slave");
        b->set_aux_out(true);
        b->set_aieb1(aieb);
        b->reset();
        b->insert_disk(disk1, false);
        b->attach_scsi(0, std::vector<uint8_t>(65536, 0), false);
        return b;
    };

    auto a = make_board(&aieb_a);
    // Step disk1 to cylinder 1 via FDC SEEK so DSKCHG (ST3 bit 3) clears to 0 before saving!
    auto fdc_st3 = [](a4000::Board &bd) -> uint8_t {
        bd.write8(0x00E00003u, 0x04);
        bd.write8(0x00E00003u, 0x00);
        return bd.read8(0x00E00003u);
    };
    a->write8(0x00E00003u, 0x0F); a->write8(0x00E00003u, 0x00); a->write8(0x00E00003u, 0x01);  // SEEK cyl 1
    a->write8(0x00E00003u, 0x08); (void)a->read8(0x00E00003u); (void)a->read8(0x00E00003u);   // sense int
    check((fdc_st3(*a) & 0x08u) == 0u, label, "FDC DSKCHG cleared after SEEK before save");

    // Exercise inputs, MIDI IN/OUT with custom speed, keys, encoders, EEPROM, DRAM, wave_ram, SPF FIFO, AIEB1
    a->eeprom_data()[0x10] = 0x77;
    a->set_key(0, 3, true);
    a->encoder(2, 1);
    a->set_midi_speed(4);
    a->serial_input(std::string("\x90\x3C\x64\x80\x3C\x00\xB0\x07\x7F", 9), 1);
    std::vector<int16_t> ain(512 * 2);
    for (size_t i = 0; i < 512; ++i) {
        ain[2 * i] = int16_t(i * 17);
        ain[2 * i + 1] = int16_t(-int(i) * 13);
    }
    a->audio_input(ain.data(), 512);
    // Run 40 ms so mute_dac finishes opening, audio + reverb + aux + AIEB1 + SPF FIFO + SCI1 TX/RX are all active!
    a->run_cycles(opt.cpu_hz / 25);
    check(a->sounding_voices() >= (a5000 ? 2 : 1), label, "voice(s) sounding before save");

    // Drain only PART of buffered audio so audio_head > 0 at save time!
    std::vector<int16_t> drop(100 * 2), drop_aux(100 * a4000::Board::kAuxChannels);
    (void)a->audio_take(drop.data(), 100, drop_aux.data());

    // Save while set_fast(true) is temporarily enabled: load must clear transient fast() while keeping byte-identical re-save!
    a->set_fast(true);
    std::vector<uint8_t> snap;
    check(a->save_state(snap), label, "save_state failed");
    a->set_fast(false);

    // Matching floppy (`disk1`): immediate re-save is byte-for-byte identical and DSKCHG stays 0
    auto b = make_board(&aieb_b);
    std::string err;
    const bool loaded = b->load_state(snap.data(), snap.size(), &err);
    check(loaded, label, loaded ? "" : "load_state failed: " + err);
    check(!b->fast() && b->aux_out() && b->output_mutes() && b->midi_speed() == 4,
          label, "getters report expected restored flags & cleared fast()");
    check(b->disk_image().size() == 1474560 && b->disk_image()[0] == 0x11 && (fdc_st3(*b) & 0x08u) == 0u,
          label, "matching host floppy adopted cleanly with DSKCHG == 0");

    // Immediate re-save right after load must be byte-for-byte identical
    std::vector<uint8_t> snap_imm;
    check(b->save_state(snap_imm) && snap_imm == snap, label, "immediate re-save differs");

    // Floppy media-change, dirty writeback preservation, and V1.50 swap reconciliation:
    auto fdc_read_id_st0 = [](a4000::Board &bd) -> uint8_t {
        bd.write8(0x00E00003u, 0x0A);  // READ ID
        bd.write8(0x00E00003u, 0x00);
        const uint8_t st0 = bd.read8(0x00E00003u);
        for (int i = 0; i < 6; ++i) (void)bd.read8(0x00E00003u);
        return st0;
    };
    // (a) Host has pending swap to `disk2` -> FDC drive starts empty (READ ID Not Ready, DSKCHG == 1),
    //     while Board::disk_image() already exposes `disk2`, and FDC mounts `disk2` after 3 empty ST3 polls!
    {
        a4000::Aieb1 aieb_swap;
        auto sw = make_board(&aieb_swap);
        sw->insert_disk(disk2, false);  // queues disk2 in fd_pending on sw
        check(sw->load_state(snap.data(), snap.size(), &err), label, "load_state with pending floppy swap ok");
        check((fdc_read_id_st0(*sw) & 0x48u) == 0x48u, label, "floppy swap starts with FDC empty (Not Ready) for V1.50 unmount");
        check(sw->disk_image().size() == 1474560 && sw->disk_image()[0] == 0x99,
              label, "Board::disk_image() remains visible during pending swap window");
        const uint8_t st_e1 = fdc_st3(*sw), st_e2 = fdc_st3(*sw), st_e3 = fdc_st3(*sw);
        check((st_e1 & 0x08u) != 0 && (st_e2 & 0x08u) != 0 && (st_e3 & 0x08u) != 0,
              label, "FDC reports DSKCHG == 1 during empty-drive unmount polls");
        sw->run_cycles(opt.cpu_hz / 200);  // fd_step() mounts pending disk2 once empty_polls >= 3
        check((fdc_read_id_st0(*sw) & 0x48u) == 0u, label, "FDC reports ready once pending disk2 mounts");
        check(sw->disk_image().size() == 1474560 && sw->disk_image()[0] == 0x99,
              label, "pending host floppy disk2 mounted after V1.50 unmount polls");
        check((fdc_st3(*sw) & 0x08u) != 0, label, "mounted disk2 keeps DSKCHG == 1 until firmware steps it");
    }
    // (b) Dirty host floppy (modified after save_state() via FDC DMA write) -> load_state() MUST preserve
    //     disk_dirty() == true and modified sector bytes both immediately AND after 3-poll remount!
    {
        a4000::Aieb1 aieb_dirty;
        auto dr = make_board(&aieb_dirty);
        dr->run_cycles(opt.cpu_hz / 200);  // run setup table so DMAC ch 0 is configured
        for (uint32_t i = 0; i < 512; ++i) dr->write8(0x01002000u + i, 0xAB);
        const uint8_t wr_cmd[] = {0x45, 0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0x1B, 0xFF};
        for (uint8_t by : wr_cmd) dr->write8(0x00E00003u, by);
        for (int i = 0; i < 7; ++i) (void)dr->read8(0x00E00003u);
        check(dr->disk_dirty() && dr->disk_image()[0] == 0xAB, label, "FDC DMA write marked host floppy dirty");
        check(dr->load_state(snap.data(), snap.size(), &err), label, "load_state with dirty modified floppy ok");
        check(dr->disk_dirty() && dr->disk_image().size() == 1474560 && dr->disk_image()[0] == 0xAB,
              label, "load_state preserves disk_dirty() and modified bytes immediately during pending swap");
        (void)fdc_st3(*dr); (void)fdc_st3(*dr); (void)fdc_st3(*dr);
        dr->run_cycles(opt.cpu_hz / 200);
        check(dr->disk_dirty() && dr->disk_image()[0] == 0xAB && (fdc_read_id_st0(*dr) & 0x48u) == 0u,
              label, "disk_dirty() and modified bytes survive 3-poll remount intact");
    }
    // (c) Snapshot saved within < 1.6 s recent_eject window (!saved_fd_has) -> load onto board with disk2
    //     keeps FDC empty until 3 empty ST3 polls elapse, preserving V1.50 unmount window!
    {
        a4000::Aieb1 aieb_r1, aieb_r2;
        auto r1 = make_board(&aieb_r1);
        r1->run_cycles(opt.cpu_hz / 50);
        r1->eject_disk();  // sets fd_eject_at = now, empty_polls = 0
        std::vector<uint8_t> ej_snap;
        check(r1->save_state(ej_snap), label, "save_state during recent_eject window ok");
        auto r2 = make_board(&aieb_r2);
        r2->run_cycles(opt.cpu_hz / 50);
        check(r2->load_state(ej_snap.data(), ej_snap.size(), &err), label, "load_state into recent_eject window ok");
        check((fdc_read_id_st0(*r2) & 0x48u) == 0x48u, label, "recent_eject keeps FDC empty for V1.50 unmount window");
        (void)fdc_st3(*r2); (void)fdc_st3(*r2); (void)fdc_st3(*r2);
        r2->run_cycles(opt.cpu_hz / 200);
        check((fdc_read_id_st0(*r2) & 0x48u) == 0u && r2->disk_image()[0] == 0x11,
              label, "recent_eject mounts host floppy once 3 empty ST3 polls complete");
    }
    // (d) Host ejected floppy while snapshot had disk1 -> load leaves drive empty with DSKCHG == 1
    {
        a4000::Aieb1 aieb_ej;
        auto ej = make_board(&aieb_ej);
        ej->eject_disk();
        check(ej->load_state(snap.data(), snap.size(), &err), label, "load_state with ejected host floppy ok");
        check(ej->disk_image().empty() && (fdc_st3(*ej) & 0x08u) != 0,
              label, "ejected host floppy stays empty with DSKCHG == 1");
    }

    // Second restored board to verify Test 8 (block-size invariance including 0-cycle empty and 1-sample blocks)
    a4000::Aieb1 aieb_c;
    aieb_c.monitor = true;
    auto c = make_board(&aieb_c);
    const bool loaded_c = c->load_state(snap.data(), snap.size(), &err);
    check(loaded_c, label, loaded_c ? "" : "varied-chunk load_state failed: " + err);

    // Continue `a` and `b` with identical chunking (for byte-exact post-continue re-save `sa == sb`),
    // and `c` with 0-cycle empty blocks + 1-sample (635 cyc) + 7/64/480-sample + prime chunks summing identically (Test 8).
    a->audio_input(ain.data(), 256);
    b->audio_input(ain.data(), 256);
    c->audio_input(ain.data(), 256);
    const uint64_t total_step = opt.cpu_hz / 25;  // 40 ms
    a->run_cycles(total_step);
    b->run_cycles(total_step);
    const uint64_t chunks[] = {0, 635, 0, 4445, 1777, 40640, 0, 635, 304800, 8191, 65537};
    uint64_t rem = total_step;
    size_t ci = 0;
    while (rem > 0) {
        const uint64_t want = chunks[ci % (sizeof(chunks) / sizeof(chunks[0]))];
        const uint64_t step = want == 0 ? 0 : std::min(rem, want);
        c->run_cycles(step);
        rem -= step;
        ++ci;
    }

    const size_t avail_a = a->audio_available(), avail_b = b->audio_available(), avail_c = c->audio_available();
    check(avail_a == avail_b && avail_a == avail_c && avail_a > 0, label, "audio_available mismatch");
    std::vector<int16_t> pa(avail_a * 2), pb(avail_b * 2), pc(avail_c * 2);
    std::vector<int16_t> xa(avail_a * a4000::Board::kAuxChannels), xb(avail_b * a4000::Board::kAuxChannels),
                         xc(avail_c * a4000::Board::kAuxChannels);
    a->audio_take(pa.data(), avail_a, xa.data());
    b->audio_take(pb.data(), avail_b, xb.data());
    c->audio_take(pc.data(), avail_c, xc.data());
    int peak = 0, aux_peak = 0;
    for (int16_t v : pa) peak = std::max(peak, std::abs(int(v)));
    for (int16_t v : xa) aux_peak = std::max(aux_peak, std::abs(int(v)));
    check(peak > 1000, label, "stereo audio non-silent (peak=" + std::to_string(peak) + ")");
    check(aux_peak > 1000, label, "aux/AIEB1 audio non-silent (aux_peak=" + std::to_string(aux_peak) + ")");
    check(pa == pb && pa == pc, label, "stereo audio differs after resume (same & varied block sizes)");
    check(xa == xb && xa == xc, label, "aux/AIEB1 audio differs after resume (same & varied block sizes)");
    check(a->cycles() == b->cycles() && a->pc() == b->pc() && a->reg(0) == b->reg(0), label, "CPU state differs");
    check(a->cycles() == c->cycles() && a->pc() == c->pc() && a->reg(0) == c->reg(0), label, "varied-chunk CPU state differs");
    check(a->read32(0x01000000u) == b->read32(0x01000000u) && a->read32(0x01000000u) == c->read32(0x01000000u) &&
          a->read32(0x01000000u) > 0, label, "DRAM counter differs");
    const std::string ma = a->take_midi_out(), mb = b->take_midi_out(), mc = c->take_midi_out();
    check(!ma.empty() && ma == mb && ma == mc, label, "SCI1 MIDI OUT stream non-empty and identical");
    if (a5000) {
        check(a->slave_cycles() == b->slave_cycles() && a->slave_pc() == b->slave_pc(), label, "slave CPU differs");
        check(a->slave_cycles() == c->slave_cycles() && a->slave_pc() == c->slave_pc(), label, "varied-chunk slave CPU differs");
        check(a->read8(0x00400105u) == b->read8(0x00400105u) && a->read8(0x00400105u) == c->read8(0x00400105u), label, "DPM differs");
    }

    std::vector<uint8_t> sa, sb;
    check(a->save_state(sa) && b->save_state(sb) && sa == sb, label, "post-continue re-save differs");

    // Test 8 mid-fade check: save at 5 ms (midway through the 23.2 ms mute_dac ramp), restore, and run
    // across the remaining fade in 1 coarse chunk vs {0, 1-sample, 7-sample, 64-sample, 480-sample} chunks!
    {
        a4000::Aieb1 aieb_f1, aieb_f2;
        auto f1 = make_board(&aieb_f1), f2 = make_board(&aieb_f2);
        f1->run_cycles(opt.cpu_hz / 200);  // 5 ms: ~220 frames into 1024-frame mute_dac fade-in!
        std::vector<uint8_t> fsnap;
        check(f1->save_state(fsnap), label, "mid-fade save_state ok");
        check(f2->load_state(fsnap.data(), fsnap.size(), &err), label, "mid-fade load_state ok");
        const uint64_t rem_fade = opt.cpu_hz / 33;  // ~30 ms across the rest of the ramp
        f1->run_cycles(rem_fade);
        const uint64_t fchunks[] = {0, 635, 4445, 0, 40640, 635, 304800};
        uint64_t r2 = rem_fade;
        size_t fi = 0;
        while (r2 > 0) {
            const uint64_t w = fchunks[fi % (sizeof(fchunks) / sizeof(fchunks[0]))];
            const uint64_t s = w == 0 ? 0 : std::min(r2, w);
            f2->run_cycles(s);
            r2 -= s;
            ++fi;
        }
        const size_t nf = f1->audio_available();
        check(nf == f2->audio_available() && nf > 0, label, "mid-fade varied-block frame count matches");
        std::vector<int16_t> p1(nf * 2), p2(nf * 2), x1(nf * a4000::Board::kAuxChannels), x2(nf * a4000::Board::kAuxChannels);
        f1->audio_take(p1.data(), nf, x1.data());
        f2->audio_take(p2.data(), nf, x2.data());
        int fpk = 0;
        for (int16_t v : p1) fpk = std::max(fpk, std::abs(int(v)));
        check(fpk > 1000 && p1 == p2 && x1 == x2, label, "Test 8 mid-fade block-size invariance (0, 1, 7, 64, 480 samples) bit-exact");
    }

    // Dedicated A5000 slave MELO 2/3 -> master MELI 2/3 -> master DAC isolation test (master voice silent, no AIEB1, no A/D)
    if (a5000) {
        const auto m_silent = make_synthetic_app(false, true, wave_ram_bytes, /*keyon_voice=*/false);
        auto make_iso = [&]() {
            auto bd = std::make_unique<a4000::Board>(opt);
            bd->load_app(m_silent);
            bd->load_slave(sapp);
            bd->set_aux_out(true);
            bd->reset();
            return bd;
        };
        auto ia = make_iso(), ib = make_iso();
        ia->run_cycles(opt.cpu_hz / 25);  // 40 ms: slave sounds -> master MELI 2 -> master MEG -> master DAC
        std::vector<uint8_t> isnap;
        check(ia->save_state(isnap), "A5000 slave->master MELO->MELI save_state ok");
        check(ib->load_state(isnap.data(), isnap.size(), &err), "A5000 slave->master MELO->MELI load_state ok");
        ia->run_cycles(opt.cpu_hz / 25);
        ib->run_cycles(opt.cpu_hz / 25);
        const size_t ni = ia->audio_available();
        check(ni == ib->audio_available() && ni > 0, "A5000 slave->master audio_available match");
        std::vector<int16_t> pia(ni * 2), pib(ni * 2);
        ia->audio_take(pia.data(), ni);
        ib->audio_take(pib.data(), ni);
        int spk = 0;
        for (int16_t v : pia) spk = std::max(spk, std::abs(int(v)));
        check(spk > 1000 && pia == pib, "A5000 isolated slave MELO->master MELI->DAC audio non-silent and 0-LSB bit-exact");
    }
}

void test_header_and_corruption_rejection()
{
    a4000::Options opt;
    opt.a5000 = false;
    opt.sample_ram_mb = 0;  // 4 MiB wave_ram
    opt.console_to_stdout = false;
    opt.idle_skip = false;
    const auto app = make_synthetic_app(false, false, 4u << 20);

    a4000::Board a(opt);
    a.load_app(app);
    a.set_aux_out(true);
    a.reset();
    a.run_cycles(opt.cpu_hz / 25);  // 40 ms: active sounding voice + SCI1 + SPF FIFO
    std::vector<uint8_t> good;
    check(a.save_state(good), "corruption baseline save ok");

    // Two identical live running boards (`target` and `ref`): EVERY failed Phase-1 AND Phase-2 load on `target`
    // must leave `target` 100% untouched and bit-exact with `ref`!
    a4000::Board target(opt), ref(opt);
    for (a4000::Board *bd : {&target, &ref}) {
        bd->load_app(app);
        bd->set_aux_out(true);
        bd->reset();
        bd->run_cycles(opt.cpu_hz / 20);  // distinct cycle count from `good`
        bd->write8(0x01000040u, 0xCC);
    }
    const uint64_t cyc_before = target.cycles();
    const uint32_t pc_before = target.pc();
    std::string err;

    // --- Phase-1 rejections ---
    check(!target.load_state(nullptr, 0, &err), "rejects null buffer");
    check(!target.load_state(good.data(), 16, &err), "rejects short buffer");
    { auto bad = good; bad[0] = 'X'; check(!target.load_state(bad.data(), bad.size(), &err), "rejects bad magic"); }
    { auto bad = good; put_le32(bad.data() + 8, 99); check(!target.load_state(bad.data(), bad.size(), &err), "rejects unsupported version"); }
    { auto bad = good; bad[good.size() / 2] ^= 0x01; check(!target.load_state(bad.data(), bad.size(), &err), "rejects 1-bit payload corruption"); }
    {
        check(!target.load_state(good.data(), good.size() - 1, &err), "rejects truncated payload");
        auto bad = good; bad.push_back(0x00);
        check(!target.load_state(bad.data(), bad.size(), &err), "rejects un-resigned trailing bytes");
    }
    { auto bad = good; bad[59] = 2; check(!target.load_state(bad.data(), bad.size(), &err), "rejects different SWP30 backend"); }
    { auto bad = good; put_le32(bad.data() + 12, opt.cpu_hz + 1); check(!target.load_state(bad.data(), bad.size(), &err), "rejects different cpu_hz"); }
    { auto bad = good; bad[56] ^= 4; check(!target.load_state(bad.data(), bad.size(), &err), "rejects pointer-width ABI mismatch"); }
    { auto bad = good; bad[56] ^= 8; check(!target.load_state(bad.data(), bad.size(), &err), "rejects endianness ABI mismatch"); }
    { auto bad = good; bad[57] ^= 1; check(!target.load_state(bad.data(), bad.size(), &err), "rejects master DIP mismatch"); }
    {
        auto other_app = app; other_app[0x500] ^= 0xFF;
        a4000::Board b(opt); b.load_app(other_app); b.reset();
        check(!b.load_state(good.data(), good.size(), &err), "rejects different master firmware");
    }
    {
        a4000::Options o5 = opt; o5.a5000 = true;
        a4000::Board b(o5); b.load_app(app); b.reset();
        check(!b.load_state(good.data(), good.size(), &err), "rejects A4000 state on A5000 board");
    }
    {
        a4000::Options o32 = opt; o32.sample_ram_mb = 32;
        a4000::Board b(o32); b.load_app(app); b.reset();
        check(!b.load_state(good.data(), good.size(), &err), "rejects SIMM size mismatch");
    }

    // --- Phase-2 re-signed structural/numerical rejections on LIVE `target` board ---
    // Helper to locate length-prefixed s-mu2000 sub-blob (tag(8) + u64 len + payload)
    auto find_subblob = [&](const std::vector<uint8_t> &blob, const char *tag) -> std::pair<size_t, size_t> {
        const size_t t = find_tag(blob, tag, 64);
        if (t == SIZE_MAX) return {SIZE_MAX, 0};
        return {t + 16, size_t(get_le64(blob.data() + t + 8))};
    };
    const auto mmach = find_subblob(good, "mmach");
    const auto mcpu = find_subblob(good, "mcpu");
    const auto mswp = find_subblob(good, "mswp");
    const size_t board_tag = find_tag(good, "board", 64);
    const size_t sed_tag = find_tag(good, "sed1335", 64);
    const size_t eep_tag = find_tag(good, "eeprom", 64);
    const size_t fdc_tag = find_tag(good, "fdc", 64);
    const size_t wr_tag = find_tag(good, "waveram", 64);
    check(mmach.first != SIZE_MAX && mcpu.first != SIZE_MAX && mswp.first != SIZE_MAX &&
          board_tag != SIZE_MAX && sed_tag != SIZE_MAX && eep_tag != SIZE_MAX &&
          fdc_tag != SIZE_MAX && wr_tag != SIZE_MAX,
          "located all Phase-2 section tags");

    // 1. mmach: timer-count mismatch & trailing byte inside sub-blob
    {
        auto bad = good;
        // inside mmach: tag("mach")(8) + seed(4) + cyc(8) + ntimers(4)
        put_le32(bad.data() + mmach.first + 20, 99);
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects mmach timer-count mismatch");
    }
    {
        auto bad = good;
        const size_t len_off = mmach.first - 8;
        put_le64(bad.data() + len_off, uint64_t(mmach.second + 1));
        bad.insert(bad.begin() + std::ptrdiff_t(mmach.first + mmach.second), 0x00);
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects trailing byte in mmach sub-blob");
    }

    // 2. mcpu: sh_common pending_irq, sh2 m_internal_irq_vector, sh_adc (COUNTED, stale next_event),
    //    sh_mtu (counter_cycle == 0, clock_divider == 13, phase >= 1<<div, stale event_time), sh_sci (tx_state == 99, active CLK_TX+ST_IDLE, EXTERNAL_RATE)
    {
        const size_t shcore_t = find_tag(good, "shcore", mcpu.first);
        check(shcore_t != SIZE_MAX && shcore_t < mcpu.first + mcpu.second, "located shcore tag in mcpu");
        const size_t pending_irq_off = shcore_t + 8 + offsetof(sh_common_execution::internal_sh2_state, pending_irq);
        {
            auto bad = good;
            put_le32(bad.data() + pending_irq_off, 0x00010000u);  // bit 16+ out of 16-bit IRQ range
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh pending_irq out of range");
        }
        // sh2 fields right after sh_common_execution::state():
        // tag("shcore")(8) + sizeof(internal_sh2_state) + m_pcfsel(4) + m_total_cycles(8) + m_cycles_this_run(4)
        // then m_test_irq(4) + m_internal_irq_vector(4)
        const size_t sh2_vec_off = shcore_t + 8 + sizeof(sh_common_execution::internal_sh2_state) + 4 + 8 + 4 + 4;
        {
            auto bad = good;
            put_le32(bad.data() + sh2_vec_off, 500u);  // >= 256 -> OOB write in sh_intc::m_pending
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh2 m_internal_irq_vector >= 256");
        }
    }
    {
        const size_t adc_t = find_tag(good, "adc", mcpu.first);
        check(adc_t != SIZE_MAX && adc_t < mcpu.first + mcpu.second, "located adc tag in mcpu");
        // adc layout: tag(8) + m_addr(16) + m_buf(4) + adcsr(1) + adcr(1) + trigger(4) + start_mode(4)
        //           + start_ch(4) + end_ch(4) + start_cnt(4) + suspend(1) + apc(1) + mode(4) + ch(4) + cnt(4) + pow(1) + adtrg(1) + next_event(8)
        {
            auto bad = good;
            put_le32(bad.data() + adc_t + 34, 64u);  // COUNTED
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_adc COUNTED mode");
        }
        {
            auto bad = good;
            put_le64(bad.data() + adc_t + 66, 1u);  // stale m_next_event = 1 (far behind total_cycles ~ 1.12M)
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_adc stale m_next_event lag");
        }
    }
    {
        const size_t mtu_t = find_tag(good, "mtuch", mcpu.first);
        check(mtu_t != SIZE_MAX && mtu_t < mcpu.first + mcpu.second, "located mtuch tag in mcpu");
        // mtuch layout: tag(8) + tgr_clearing(4) + tcr..tsr(5) + clock_type(4) + clock_divider(4) + tcnt(2)
        //             + tgr(8) + last_clock_update(8) + event_time(8) + phase(4) + counter_cycle(4) + inc(1) + act(1)
        const size_t div_off = mtu_t + 8 + 4 + 5 + 4;
        const size_t ev_off = div_off + 4 + 2 + 8 + 8;
        const size_t phase_off = ev_off + 8;
        const size_t cyc_off = phase_off + 4;
        const size_t inc_off = cyc_off + 4;
        {
            auto bad = good;
            put_le32(bad.data() + div_off, 13u);  // > hardware max 12
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_mtu clock_divider == 13");
        }
        {
            auto bad = good;
            put_le32(bad.data() + div_off, 0u);
            put_le32(bad.data() + phase_off, 1u);  // phase >= (1u << 0)
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_mtu phase >= 1<<clock_divider");
        }
        {
            auto bad = good;
            put_le64(bad.data() + ev_off, 1u);     // stale event_time = 1 far behind total_cycles ~ 1.12M
            bad[inc_off + 1] = 1;                  // m_channel_active = true
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_mtu stale m_event_time lag");
        }
        {
            auto bad = good;
            put_le32(bad.data() + cyc_off, 0u);  // m_counter_cycle == 0
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_mtu counter_cycle == 0");
        }
        {
            auto bad = good;
            bad[inc_off] = 0;  // m_counter_incrementing == false
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_mtu decrementing counter");
        }
    }
    {
        const size_t sci_t = find_tag(good, "sci", mcpu.first);
        check(sci_t != SIZE_MAX && sci_t < mcpu.first + mcpu.second, "located sci tag in mcpu");
        // sci layout: tag(8) + tx_state(4) + rx_state(4) + tx_bit(4) + rx_bit(4) + clock_state(4)
        //           + tx_parity(4) + rx_parity(4) + tx_cc(4) + rx_cc(4) + clock_mode(4)
        {
            auto bad = good;
            put_le32(bad.data() + sci_t + 8, 99u);  // m_tx_state == 99
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_sci invalid tx_state");
        }
        {
            auto bad = good;
            put_le32(bad.data() + sci_t + 8, 0u);       // m_tx_state = ST_IDLE
            put_le32(bad.data() + sci_t + 8 + 16, 1u);  // m_clock_state = CLK_TX (would abort in tx_async_step!)
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_sci active CLK_TX with ST_IDLE");
        }
        {
            auto bad = good;
            put_le32(bad.data() + sci_t + 8 + 36, 3u);  // m_clock_mode = EXTERNAL_RATE_ASYNC (is_never on Board!)
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sh_sci EXTERNAL_RATE_ASYNC without ext clock");
        }
    }

    // 3. mswp: NaN/extreme m_a4000_dc[0] and negative/overflow m_envelope_level on live board
    {
        const size_t mswp_dc_off = mswp.first + mswp.second - (4 + 3072 + 16 + 768 + 4 + 8 + 64 + 80);
        const size_t mswp_env_off = mswp.first + 8 + (8 + 4 + 8 + 4) + 4 + 4 + 0x40000 * 2 + 64 * (52 + 96 + 28);
        {
            auto bad = good;
            const s32 neg_lvl = -0x10000;
            put_pod(bad.data() + mswp_env_off + 8, neg_lvl);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects mswp negative m_envelope_level");
        }
        {
            auto bad = good;
            const s32 hi_lvl = 0x10000;
            put_pod(bad.data() + mswp_env_off + 8, hi_lvl);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects mswp m_envelope_level > 0x3fff");
        }
        {
            auto bad = good;
            const float nanv = std::numeric_limits<float>::quiet_NaN();
            put_pod(bad.data() + mswp_dc_off, nanv);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects mswp NaN m_a4000_dc");
        }
        {
            auto bad = good;
            const float big = 1e38f;
            put_pod(bad.data() + mswp_dc_off, big);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects mswp extreme m_a4000_dc = 1e38f");
        }
    }

    // 4. board: swp_frames skew, huge overrun, extreme finite dc_x/dc_y, NaN/subnormal dc_y,
    //    invalid bool byte in mutes, aux_audio vs audio frame-count mismatch, spf_len == 256
    {
        const size_t swp_frames_off = board_tag + 8 + 256;
        const size_t overrun_off = swp_frames_off + 8;
        const size_t mutes_off = overrun_off + 8;
        const size_t dc_x_off = mutes_off + 1 + 8 + 8;
        const size_t dc_y_off = dc_x_off + 16;
        const size_t audio_len_off = dc_y_off + 16 + 1 + a4000::Board::kAuxChannels * sizeof(double) * 2;
        {
            auto bad = good;
            put_le64(bad.data() + swp_frames_off, 0);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects swp_frames cycle skew");
        }
        {
            auto bad = good;
            put_le64(bad.data() + overrun_off, UINT64_MAX);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects huge CPU cycle overrun");
        }
        {
            // Truncate aux_audio vector to 0 while aux_out == true and audio.size() > 0!
            auto bad = good;
            const uint64_t audio_n = get_le64(bad.data() + audio_len_off);
            const size_t aux_len_off = audio_len_off + 8 + size_t(audio_n) * sizeof(int16_t);
            const uint64_t aux_n = get_le64(bad.data() + aux_len_off);
            check(audio_n > 0 && aux_n == (audio_n / 2) * a4000::Board::kAuxChannels, "located audio & aux_audio queues");
            put_le64(bad.data() + aux_len_off, 0u);
            bad.erase(bad.begin() + std::ptrdiff_t(aux_len_off + 8),
                      bad.begin() + std::ptrdiff_t(aux_len_off + 8 + size_t(aux_n) * sizeof(int16_t)));
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects aux_audio frame-count mismatch");
        }
        {
            auto bad = good;
            const double hi = 1.5e308, lo = -1.5e308;
            put_pod(bad.data() + dc_x_off, hi);
            put_pod(bad.data() + dc_y_off, lo);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects extreme finite dc_x/dc_y overflow");
        }
        {
            auto bad = good;
            const double nanv = std::numeric_limits<double>::quiet_NaN();
            put_pod(bad.data() + dc_y_off, nanv);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects NaN dc_y");
        }
        {
            auto bad = good;
            const double sub = 1e-320;
            put_pod(bad.data() + dc_y_off, sub);
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects subnormal dc_y");
        }
        {
            auto bad = good;
            bad[mutes_off] = 2;  // invalid bool byte
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects invalid bool in board.mutes");
        }
        {
            // spf_len sits right before spf_div_cnt(4) + ain_len(8) + ain_data + ain_primed(1) + ain_last(4) + tag("periph")
            const size_t periph_tag = find_tag(good, "periph", board_tag);
            // Good baseline has 0 queued ain frames -> ain_len(8) + ain_primed(1) + ain_last(4) = 13 bytes before periph_tag
            const size_t spf_len_off = periph_tag - 13 - 4 - 4;
            auto bad = good;
            put_le32(bad.data() + spf_len_off, 256u);  // > kSpfFifoCap (128)
            resign_state(bad);
            check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects spf_len == 256");
        }
    }

    // 5. periph (sed1335 fx = 9, hdot = 9, frame_acc_ns = 1e300; fdc got = 9; eeprom invalid bool)
    {
        auto bad = good;
        put_le32(bad.data() + sed_tag + 16, 9u);  // fx = 9
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sed1335 fx = 9 on live board");
    }
    {
        auto bad = good;
        put_le32(bad.data() + sed_tag + 56, 9u);  // hdot = 9
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sed1335 hdot = 9 on live board");
    }
    {
        auto bad = good;
        const double huge = 1e300;
        put_pod(bad.data() + eep_tag - 8, huge);  // Sed1335 frame_acc_ns_ = 1e300 right before eeprom tag
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects sed1335 frame_acc_ns = 1e300 on live board");
    }
    {
        auto bad = good;
        bad[fdc_tag + 8] = 1;  // Params
        put_le32(bad.data() + fdc_tag + 13, 9u);  // need = 9
        put_le32(bad.data() + fdc_tag + 17, 9u);  // got = 9
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects fdc got == 9 on live board");
    }
    {
        auto bad = good;
        bad[eep_tag + 8 + 8 + 4096 + 1 + 4 + 1 + 1 + 4] = 2;  // invalid bool byte for pscl_
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects eeprom invalid bool on live board");
    }

    // 6. waveram truncated page & end trailing byte (re-signed)
    {
        auto bad = good;
        bad.resize(wr_tag + 40);
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects truncated wave_ram on live board");
    }
    {
        auto bad = good;
        bad.push_back(0x00);
        resign_state(bad);
        check(!target.load_state(bad.data(), bad.size(), &err), "Phase-2 rejects re-signed trailing byte on live board");
    }

    // Verify 100% failure atomicity: `target` is still completely untouched and matches `ref` bit-for-bit!
    check(target.cycles() == cyc_before && target.pc() == pc_before && target.read8(0x01000040u) == 0xCC,
          "ALL Phase-1 and Phase-2 failed loads leave live board state untouched");

    target.run_cycles(opt.cpu_hz / 25);
    ref.run_cycles(opt.cpu_hz / 25);
    const size_t n_t = target.audio_available(), n_r = ref.audio_available();
    check(n_t == n_r && n_t > 0, "post-failure live board renders exact frame count");
    std::vector<int16_t> pt(n_t * 2), pr(n_r * 2);
    target.audio_take(pt.data(), n_t);
    ref.audio_take(pr.data(), n_r);
    int pk = 0;
    for (int16_t v : pt) pk = std::max(pk, std::abs(int(v)));
    check(pt == pr && pk > 1000, "post-failure live board audio matches reference bit-for-bit and stays non-silent");
    check(target.lcd_frame().px == ref.lcd_frame().px, "post-failure live board LCD matches reference");
    std::vector<uint8_t> st_t, st_r;
    check(target.save_state(st_t) && ref.save_state(st_r) && st_t == st_r,
          "post-failure live board re-save matches reference byte-for-byte");
}

std::vector<uint8_t> slurp(const std::string &path)
{
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

int run_firmware_determinism(const std::string &master_path, const std::string &slave_path)
{
    using clk = std::chrono::steady_clock;
    const bool is_a5000 = !slave_path.empty();
    std::vector<uint8_t> mraw = slurp(master_path), mimg;
    uint32_t mload = 0x40000;
    std::string err;
    if (mraw.empty()) { std::fprintf(stderr, "cannot read %s\n", master_path.c_str()); return 1; }
    if (!a4000::decode_pgm(mraw, mimg, mload, err)) { mimg = mraw; mload = 0x40000; }

    std::vector<uint8_t> simg;
    uint32_t sload = 0x40000;
    if (is_a5000) {
        std::vector<uint8_t> sraw = slurp(slave_path);
        if (sraw.empty()) { std::fprintf(stderr, "cannot read %s\n", slave_path.c_str()); return 1; }
        if (!a4000::decode_pgm(sraw, simg, sload, err)) { simg = sraw; sload = 0x40000; }
    }

    a4000::Options opt;
    opt.a5000 = is_a5000;
    opt.sample_ram_mb = 128;
    opt.console_to_stdout = false;
    opt.dip = 0x04;

    auto make_board = [&]() {
        auto b = std::make_unique<a4000::Board>(opt);
        check(b->load_app(mimg, mload), "fw load_app");
        if (is_a5000) check(b->load_slave(simg, sload), "fw load_slave");
        b->set_aux_out(true);
        b->reset();
        return b;
    };

    auto a = make_board();
    // Boot ~12.5 s of machine time
    a->run_cycles(uint64_t(12.5 * opt.cpu_hz));
    // Press AUDITION (row 1, bit 0) briefly and feed MIDI + audio input before saving
    a->set_key(1, 0, true);
    a->serial_input(std::string("\x90\x3C\x64", 3), 0);
    std::vector<int16_t> sine(441 * 2);
    for (size_t i = 0; i < 441; ++i) {
        const int16_t v = int16_t(std::lround(12000.0 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * double(i) / 44100.0)));
        sine[2 * i] = v; sine[2 * i + 1] = v;
    }
    for (int k = 0; k < 20; ++k) {
        if (k == 10) a->set_key(1, 0, false);
        a->audio_input(sine.data(), 441);
        a->run_cycles(opt.cpu_hz / 100);
    }

    std::vector<uint8_t> snap;
    auto t0 = clk::now();
    check(a->save_state(snap), "fw save_state");
    const double save_ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
    std::printf("[%s] saved at %.2f s: %zu bytes in %.1f ms\n",
                is_a5000 ? "A5000" : "A4000", double(a->cycles()) / opt.cpu_hz, snap.size(), save_ms);

    auto b = make_board();
    t0 = clk::now();
    const bool loaded = b->load_state(snap.data(), snap.size(), &err);
    const double load_ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
    check(loaded, "fw load_state", loaded ? "" : err);
    if (!loaded) return 1;
    std::printf("[%s] loaded in %.1f ms\n", is_a5000 ? "A5000" : "A4000", load_ms);

    // Drain any pre-save buffered audio identically
    auto drain = [](a4000::Board &bd, std::vector<int16_t> &st, std::vector<int16_t> &ax) {
        const size_t n = bd.audio_available();
        if (!n) return;
        const size_t old_st = st.size(), old_ax = ax.size();
        st.resize(old_st + n * 2);
        ax.resize(old_ax + n * a4000::Board::kAuxChannels);
        bd.audio_take(st.data() + old_st, n, ax.data() + old_ax);
    };

    std::vector<int16_t> pa, pb, xa, xb;
    drain(*a, pa, xa); drain(*b, pb, xb);
    check(pa == pb && xa == xb, "fw pre-save buffered audio matches");
    pa.clear(); pb.clear(); xa.clear(); xb.clear();

    // Run both forward for 3 seconds in 10 ms slices with identical MIDI + audio input
    for (int step = 0; step < 300; ++step) {
        if (step == 10) {
            a->serial_input(std::string("\x90\x40\x70", 3), 0);
            b->serial_input(std::string("\x90\x40\x70", 3), 0);
        }
        if (step == 100) {
            a->serial_input(std::string("\x80\x40\x00", 3), 0);
            b->serial_input(std::string("\x80\x40\x00", 3), 0);
        }
        a->audio_input(sine.data(), 441);
        b->audio_input(sine.data(), 441);
        a->run_cycles(opt.cpu_hz / 100);
        b->run_cycles(opt.cpu_hz / 100);
        drain(*a, pa, xa);
        drain(*b, pb, xb);
    }

    int peak = 0;
    for (int16_t v : pa) peak = std::max(peak, std::abs(int(v)));
    size_t first_diff = pa.size();
    for (size_t i = 0; i < pa.size() && i < pb.size(); ++i)
        if (pa[i] != pb[i]) { first_diff = i; break; }
    check(pa.size() == pb.size() && first_diff == pa.size(), "fw stereo audio sample-for-sample identical",
          first_diff == pa.size() ? "" : "first diff at sample " + std::to_string(first_diff));
    check(xa == xb, "fw aux audio sample-for-sample identical");
    check(a->cycles() == b->cycles() && a->pc() == b->pc(), "fw master cycles & PC match");
    if (is_a5000) check(a->slave_cycles() == b->slave_cycles() && a->slave_pc() == b->slave_pc(), "fw slave cycles & PC match");
    check(a->lcd_frame().px == b->lcd_frame().px, "fw LCD frame identical");
    check(a->eeprom_data() == b->eeprom_data(), "fw EEPROM identical");

    std::vector<uint8_t> sa, sb;
    check(a->save_state(sa) && b->save_state(sb), "fw post-continue save_state ok");
    if (sa != sb) {
        size_t d = 0;
        while (d < sa.size() && d < sb.size() && sa[d] == sb[d]) ++d;
        std::string tag = "?";
        static const char *const tags[] = {"master", "mmach", "mcpu", "mswp", "board", "periph", "sed1335",
                                           "eeprom", "fdc", "spc", "slave", "smach", "scpu", "sswp", "waveram", "end"};
        size_t best = 0;
        for (const char *tg : tags) {
            char k[8] = {};
            for (size_t i = 0; i < 8 && tg[i]; ++i) k[i] = tg[i];
            for (size_t i = 0; i + 8 <= d; ++i)
                if (std::memcmp(sa.data() + i, k, 8) == 0 && i >= best) { best = i; tag = tg; }
        }
        check(false, "fw post-continue re-save identical",
              "first diff at byte " + std::to_string(d) + " (+" + std::to_string(d - best) + " after tag \"" + tag + "\")");
    } else {
        std::printf("[%s] BIT-EXACT PASS: %zu frames (peak %d), sa == sb (%zu bytes)\n",
                    is_a5000 ? "A5000" : "A4000", pa.size() / 2, peak, sa.size());
    }
    return g_fails ? 1 : 0;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc >= 2) return run_firmware_determinism(argv[1], argc >= 3 ? argv[2] : "");

    test_wave_ram_codec();
    test_peripherals();
    test_subnormal_decay();
    test_synthetic_board(false);
    test_synthetic_board(true);
    test_header_and_corruption_rejection();

    if (g_fails) {
        std::fprintf(stderr, "board_state_test: %d failure(s)\n", g_fails);
        return 1;
    }
    std::printf("board_state_test: all offline tests passed\n");
    return 0;
}
