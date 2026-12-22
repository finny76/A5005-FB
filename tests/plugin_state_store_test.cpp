// Unit tests for a4000::inspect_state_header(), a4000::write_atomic_file(), and plugin/source/StateStore.h
// (threshold policy, filename validation, bounded reads, and process-wide ActiveStateClaims).
#undef NDEBUG

#include "AudioTransition.h"
#include "DacModel.h"
#include "StateStore.h"
#include "a4000.hpp"
#include "wave_ram_codec.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_fails = 0;
void check(bool cond, const char *what, const std::string &detail = {})
{
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s%s%s\n", what, detail.empty() ? "" : " -- ", detail.c_str());
        ++g_fails;
    }
}

void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}

void put_le64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i));
}

void resign(std::vector<uint8_t> &blob)
{
    const uint64_t payload = uint64_t(blob.size() - 64);
    put_le64(blob.data() + 16, payload);
    put_le64(blob.data() + 24, a4000::fnv1a_64(blob.data() + 64, size_t(payload)));
}

struct TempDir {
    fs::path path;
    TempDir()
    {
        static std::atomic<uint64_t> seq{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("aseries_state_store_test_" + std::to_string(stamp) + "_" + std::to_string(++seq));
        std::error_code ec;
        fs::remove_all(path, ec);
        assert(fs::create_directories(path, ec));
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::vector<uint8_t> make_synthetic_image()
{
    std::vector<uint8_t> img(0x800, 0);
    // Reset PC = 0x00040400, Reset SP = 0x01001000
    img[0] = 0x00; img[1] = 0x04; img[2] = 0x04; img[3] = 0x00;
    img[4] = 0x01; img[5] = 0x00; img[6] = 0x10; img[7] = 0x00;
    // SH-2 self-loop: bra -2; nop
    img[0x400] = 0xAF; img[0x401] = 0xFE;
    img[0x402] = 0x00; img[0x403] = 0x09;
    return img;
}

std::vector<uint8_t> make_board_snapshot(bool a5000, bool with_slave, unsigned sample_ram_mb)
{
    a4000::Options o;
    o.console_to_stdout = false;
    o.a5000 = a5000;
    o.sample_ram_mb = sample_ram_mb;
    a4000::Board b(o);
    const auto img = make_synthetic_image();
    assert(b.load_app(img));
    if (a5000 && with_slave) assert(b.load_slave(img));
    b.reset();
    b.run_cycles(2000);
    std::vector<uint8_t> raw;
    assert(b.save_state(raw));
    return raw;
}

void test_inspect_state_header()
{
    // All 6 valid wave_ram sizes across A4000 and A5000.
    const unsigned simms[6] = {0, 8, 16, 32, 64, 128};
    const uint64_t expected_bytes[6] = {4ull << 20, 12ull << 20, 20ull << 20, 36ull << 20, 68ull << 20, 128ull << 20};
    for (int i = 0; i < 6; ++i) {
        const bool a5 = (i % 2) == 1;
        auto snap = make_board_snapshot(a5, a5, simms[i]);
        a4000::StateInfo info;
        std::string err;
        check(a4000::inspect_state_header(snap.data(), snap.size(), info, &err, true),
              "inspect_state_header accepts valid snapshot", err);
        check(info.a5000 == a5, "inspect_state_header a5000 matches");
        check(info.has_slave == a5, "inspect_state_header has_slave matches");
        check(info.sample_ram_mb == simms[i], "inspect_state_header sample_ram_mb matches");
        check(info.wave_ram_bytes == expected_bytes[i], "inspect_state_header wave_ram_bytes matches");
        check(info.cpu_hz == 28000000u && info.dip == 0x0Cu && info.slave_dip == 0x00u,
              "inspect_state_header clock and DIP fields match");
        check(info.master_flash_hash != 0, "inspect_state_header master_flash_hash non-zero");
        check(a5 ? (info.slave_flash_hash != 0) : (info.slave_flash_hash == 0),
              "inspect_state_header slave_flash_hash matches slave presence");
    }

    // Rejections on mutated headers and payloads.
    const auto base = make_board_snapshot(true, true, 0);
    a4000::StateInfo info;
    std::string err;

    // Too short / null
    check(!a4000::inspect_state_header(nullptr, 64, info, &err), "rejects null pointer");
    check(!a4000::inspect_state_header(base.data(), 63, info, &err), "rejects truncated header");

    // Bad magic
    {
        auto bad = base;
        bad[0] = 'X';
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects bad magic");
    }
    // Unsupported version
    {
        auto bad = base;
        put_le32(bad.data() + 8, 99);
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects unsupported version");
    }
    // Zero CPU Hz
    {
        auto bad = base;
        put_le32(bad.data() + 12, 0);
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects zero cpu_hz");
    }
    // Bad ABI flags
    {
        auto bad = base;
        bad[56] ^= 0x80u;
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects incompatible ABI flags");
    }
    // Bad SWP backend / chip version
    {
        auto bad = base;
        bad[59] = 9;
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects unknown SWP backend");
        bad = base;
        put_le32(bad.data() + 60, 17);
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects unsupported chip version");
    }
    // Impossible flags: !a5000 && has_slave
    {
        auto bad = base;
        bad[56] = uint8_t((bad[56] & ~1u) | 2u);
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects !a5000 with has_slave");
    }
    // Mismatched slave_flash_hash (slave set -> 0; slave clear -> non-zero)
    {
        auto bad = base;
        put_le64(bad.data() + 40, 0);
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects has_slave with zero slave_flash_hash");
        auto a4 = make_board_snapshot(false, false, 0);
        put_le64(a4.data() + 40, 0x12345678ull);
        check(!a4000::inspect_state_header(a4.data(), a4.size(), info, &err), "rejects !has_slave with non-zero slave_flash_hash");
    }
    // Invalid wave_ram_bytes (unaligned / unsupported size)
    {
        auto bad = base;
        put_le64(bad.data() + 48, 8ull << 20);
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects invalid 8 MiB wave_ram_bytes");
        put_le64(bad.data() + 48, (4ull << 20) + 1);
        check(!a4000::inspect_state_header(bad.data(), bad.size(), info, &err), "rejects unaligned wave_ram_bytes");
    }
    // Truncated payload & flipped payload byte (FNV-1a mismatch)
    {
        check(!a4000::inspect_state_header(base.data(), base.size() - 1, info, &err, true), "rejects truncated payload");
        check(a4000::inspect_state_header(base.data(), 64, info, &err, false), "verify_payload=false accepts 64-byte header");
        auto flipped = base;
        flipped[64] ^= 0x01u;
        check(!a4000::inspect_state_header(flipped.data(), flipped.size(), info, &err, true), "rejects flipped payload checksum");
    }
    // Empty payload (payload_bytes == 0 even if resigned)
    {
        std::vector<uint8_t> empty_p(base.begin(), base.begin() + 64);
        resign(empty_p);
        check(!a4000::inspect_state_header(empty_p.data(), empty_p.size(), info, &err, true), "rejects empty payload");
    }
}

void test_threshold_policy()
{
    using namespace aseries;
    check(normalize_state_threshold(-1) == kStateThresholdNever, "normalize -1");
    check(normalize_state_threshold(0) == kStateThresholdAlways, "normalize 0");
    check(normalize_state_threshold(4) == 4, "normalize 4");
    check(normalize_state_threshold(36) == 36, "normalize 36");
    check(normalize_state_threshold(68) == 68, "normalize 68");
    check(normalize_state_threshold(128) == 128, "normalize 128");
    check(normalize_state_threshold(16) == kStateThresholdNever, "normalize unknown falls back to Never");
    check(normalize_state_threshold(-99) == kStateThresholdNever, "normalize negative falls back to Never");

    check(!should_offload_state(kStateThresholdNever, 200ull << 20, true), "Never never offloads");
    check(should_offload_state(kStateThresholdAlways, 1, true), "Always offloads 1 byte when dir exists");
    check(!should_offload_state(kStateThresholdAlways, 1, false), "Always stays inline when dir missing");
    check(!should_offload_state(kStateThresholdAlways, 0, true), "0-byte payload never offloads");

    for (int mb : {4, 36, 68, 128}) {
        const size_t limit = size_t(mb) << 20;
        check(!should_offload_state(mb, limit, true), "exact threshold boundary stays inline");
        check(should_offload_state(mb, limit + 1, true), "threshold + 1 offloads when dir exists");
        check(!should_offload_state(mb, limit + 1, false), "threshold + 1 stays inline when dir missing");
    }
}

void test_filename_validation()
{
    using namespace aseries;
    check(is_safe_state_filename("aseries-state-0123456789abcdef.asst"), "valid generated filename");
    check(is_safe_state_filename("a.asst"), "minimal valid filename");
    check(!is_safe_state_filename(".asst"), "empty stem rejected");
    check(!is_safe_state_filename(""), "empty string rejected");
    check(!is_safe_state_filename("state.bin"), "wrong extension rejected");
    check(!is_safe_state_filename("../escape.asst"), "parent traversal rejected");
    check(!is_safe_state_filename("a..b.asst"), "double dot rejected");
    check(!is_safe_state_filename("sub/file.asst"), "slash rejected");
    check(!is_safe_state_filename("sub\\file.asst"), "backslash rejected");
    check(!is_safe_state_filename("C:file.asst"), "colon rejected");
    check(!is_safe_state_filename("bad<name>.asst"), "angle brackets rejected");
    check(!is_safe_state_filename("bad|name.asst"), "pipe rejected");
    check(!is_safe_state_filename("bad?.asst"), "question mark rejected");
    check(!is_safe_state_filename("bad*.asst"), "wildcard rejected");
    check(!is_safe_state_filename("bad\".asst"), "quote rejected");
    check(!is_safe_state_filename("trailing .asst"), "trailing space before .asst rejected");
    check(!is_safe_state_filename("CON.asst"), "Windows CON device stem rejected");
    check(!is_safe_state_filename("nul.asst"), "Windows nul device stem rejected");
    check(!is_safe_state_filename("prn.extra.asst"), "Windows prn multi-dot device stem rejected");
    check(!is_safe_state_filename("AUX.asst"), "Windows AUX device stem rejected");
    check(!is_safe_state_filename("COM1.asst"), "Windows COM1 device stem rejected");
    check(!is_safe_state_filename("lpt9.asst"), "Windows lpt9 device stem rejected");
    check(is_safe_state_filename("COM0.asst"), "COM0 is not a reserved device");
    check(is_safe_state_filename("CONSOLE.asst"), "CONSOLE is not a reserved device");
    check(!is_safe_state_filename(std::string("\xFF\xFE.asst")), "invalid UTF-8 rejected");
    check(!is_safe_state_filename(std::string("bad\x01.asst")), "control char rejected");
    check(!is_safe_state_filename(std::string(130, 'a') + ".asst"), "overlong filename rejected");
    check(state_u8path(std::string("\xFF\xFE")).empty(), "state_u8path rejects invalid UTF-8 without throwing");

    std::set<std::string> names;
    for (int i = 0; i < 64; ++i) {
        const std::string n = make_state_filename();
        check(is_safe_state_filename(n), "make_state_filename produces safe name");
        names.insert(n);
    }
    check(names.size() == 64, "make_state_filename produces unique names");
}

void test_atomic_write_and_bounded_read()
{
    using namespace aseries;
    TempDir tmp;

    // UTF-8 subdirectory (existing) + atomic write & overwrite + bounded read
    const fs::path sub = tmp.path / state_u8path("projekt_\xC3\xA4\xC3\xB6\xC3\xBC");
    std::error_code ec;
    assert(fs::create_directories(sub, ec));
    const fs::path f = sub / state_u8path("aseries-state-test.asst");

    const std::vector<uint8_t> d1 = {0x1F, 0x8B, 0x08, 0x00, 0x11, 0x22, 0x33};
    check(a4000::write_atomic_file(state_path_to_utf8(f), d1.data(), d1.size()), "write_atomic_file UTF-8 path succeeds");

    std::vector<uint8_t> got;
    std::string err;
    check(read_state_file_bounded(f, 1024, got, &err) && got == d1, "read_state_file_bounded reads exact bytes");

    // Overwrite atomically and verify no leftover .tmp files
    const std::vector<uint8_t> d2 = {0xAA, 0xBB, 0xCC, 0xDD};
    check(a4000::write_atomic_file(state_path_to_utf8(f), d2.data(), d2.size()), "write_atomic_file overwrite succeeds");
    check(read_state_file_bounded(f, 1024, got, &err) && got == d2, "overwritten bytes match");
    int file_count = 0;
    for (const auto &entry : fs::directory_iterator(sub, ec)) { (void)entry; ++file_count; }
    check(file_count == 1, "no temporary files left behind");

    // Missing parent directory: MUST fail and MUST NOT create the missing directory
    const fs::path missing_dir = tmp.path / "does_not_exist";
    const fs::path missing_file = missing_dir / "aseries-state-0001.asst";
    check(!a4000::write_atomic_file(state_path_to_utf8(missing_file), d1.data(), d1.size()),
          "write_atomic_file fails on missing parent dir");
    check(!fs::exists(missing_dir, ec), "write_atomic_file does not create missing parent dir");

    // Non-regular path (directory) rejected by bounded reader
    check(!read_state_file_bounded(sub, 1024, got, &err), "read_state_file_bounded rejects directory");

    // Oversized file rejected before allocation
    check(!read_state_file_bounded(f, d2.size() - 1, got, &err), "read_state_file_bounded rejects oversized file");
    check(got.empty(), "rejected read leaves output empty");
}

void test_active_state_claims()
{
    using namespace aseries;
    TempDir tmp;
    ActiveStateClaims claims;
    const int owner_a = 1, owner_b = 2;
    const fs::path p1 = tmp.path / "aseries-state-aaa.asst";
    const fs::path p1_unnorm = tmp.path / "." / "aseries-state-aaa.asst";
    const fs::path p2 = tmp.path / "aseries-state-bbb.asst";

    check(claims.claim(&owner_a, p1), "initial claim succeeds");
    check(claims.claim(&owner_a, p1), "same-owner re-claim is idempotent");
    check(claims.claim(&owner_a, p1_unnorm), "same-owner re-claim with unnormalized path is idempotent");
    check(!claims.claim(&owner_b, p1), "cross-owner collision rejected");
    check(!claims.claim(&owner_b, p1_unnorm), "cross-owner collision rejected on unnormalized path");

    // Moving owner_a to p2 releases p1 for owner_b
    check(claims.claim(&owner_a, p2), "owner_a moving to p2 succeeds");
    check(claims.claim(&owner_b, p1), "owner_b can now claim released p1");

    claims.release(&owner_a);
    check(claims.claim(&owner_b, p2), "owner_b can claim p2 after owner_a released");
    claims.release(&owner_b);

#if defined(_WIN32) || defined(__APPLE__)
    const fs::path p_upper = tmp.path / "ASERIES-STATE-AAA.ASST";
    check(claims.claim(&owner_a, p1), "case-insensitive claim A");
    check(!claims.claim(&owner_b, p_upper), "case-insensitive cross-owner collision rejected");
    claims.release(&owner_a);
#endif

    // Concurrent contention: exactly 1 of N threads wins a fresh path claim.
    constexpr int kThreads = 8;
    std::atomic<int> winners{0};
    int owners[kThreads] = {};
    const fs::path race_path = tmp.path / "aseries-state-race.asst";
    std::vector<std::thread> ts;
    for (int i = 0; i < kThreads; ++i) {
        ts.emplace_back([&, i] {
            if (claims.claim(&owners[i], race_path)) winners.fetch_add(1, std::memory_order_relaxed);
        });
    }
    for (auto &t : ts) t.join();
    check(winners.load() == 1, "concurrent claim allows exactly one winner");
    for (int i = 0; i < kThreads; ++i) claims.release(&owners[i]);
}

// Compute max spectral sidelobe (dBFS) for bins > 500 Hz away from f0 using a 4096-pt Blackman-Harris window (hop 512).
double max_switch_click_dbfs(const std::vector<float> &sig, double fs, double f0)
{
    constexpr int W = 4096;
    constexpr double kPi = 3.14159265358979323846;
    std::vector<double> win(W);
    double wsum = 0.0;
    for (int i = 0; i < W; ++i) {
        const double p = 2.0 * kPi * double(i) / double(W - 1);
        win[size_t(i)] = 0.35875 - 0.48829 * std::cos(p) + 0.14128 * std::cos(2.0 * p) - 0.01168 * std::cos(3.0 * p);
        wsum += win[size_t(i)];
    }
    const double scale = wsum * 0.5;
    // Radix-2 Cooley-Tukey FFT on W = 4096
    auto fft_mag = [&](const std::vector<double> &in, std::vector<double> &mag) {
        std::vector<double> re(W), im(W, 0.0);
        for (int i = 0; i < W; ++i) {
            int j = 0;
            for (int b = 0; b < 12; ++b) j = (j << 1) | ((i >> b) & 1);
            re[size_t(j)] = in[size_t(i)];
        }
        for (int len = 2; len <= W; len <<= 1) {
            const double ang = -2.0 * kPi / double(len);
            const double wlen_r = std::cos(ang), wlen_i = std::sin(ang);
            for (int i = 0; i < W; i += len) {
                double wr = 1.0, wi = 0.0;
                for (int k = 0; k < len / 2; ++k) {
                    const int u = i + k, v = i + k + len / 2;
                    const double vr = re[size_t(v)] * wr - im[size_t(v)] * wi;
                    const double vi = re[size_t(v)] * wi + im[size_t(v)] * wr;
                    re[size_t(v)] = re[size_t(u)] - vr;
                    im[size_t(v)] = im[size_t(u)] - vi;
                    re[size_t(u)] += vr;
                    im[size_t(u)] += vi;
                    const double nwr = wr * wlen_r - wi * wlen_i;
                    wi = wr * wlen_i + wi * wlen_r;
                    wr = nwr;
                }
            }
        }
        mag.resize(W / 2 + 1);
        for (int k = 0; k <= W / 2; ++k)
            mag[size_t(k)] = std::hypot(re[size_t(k)], im[size_t(k)]) / scale;
    };

    double worst_db = -200.0;
    std::vector<double> frame(W), mag;
    for (size_t st = 0; st + W <= sig.size(); st += 512) {
        for (int i = 0; i < W; ++i) frame[size_t(i)] = double(sig[st + size_t(i)]) * win[size_t(i)];
        fft_mag(frame, mag);
        double peak = 0.0;
        for (int k = 0; k <= W / 2; ++k) {
            const double freq = double(k) * fs / double(W);
            if (std::fabs(freq - f0) > 500.0) peak = std::max(peak, mag[size_t(k)]);
        }
        worst_db = std::max(worst_db, 20.0 * std::log10(peak + 1e-20));
    }
    return worst_db;
}

void test_audio_transition_dsp()
{
    using namespace aseries;
    static_assert(AudioFader<12>::kLatencySamples == 0, "AudioFader must be zero-latency");
    constexpr double kPi = 3.14159265358979323846;
    const double amp6 = std::pow(10.0, -6.0 / 20.0);
    const double amp18 = std::pow(10.0, -18.0 / 20.0);

    // 1. Switch-click spectral floor (<= -80 dBFS > 500 Hz from 100 Hz) across 8 phases & 44.1 / 48 / 96 / 192 kHz:
    //    (a) 15 ms Quintic fade-out, (b) fade-in from silence, (c) full stop/resume 180-deg phase-inverted cycle,
    //    (d) mid-fade-in -> fade-out reversals (1/4, 1/2, 3/4), (e) mid-fade-out -> fade-in reversals (1/4, 1/2, 3/4),
    //    (f) reset 60-tap DacModel + AudioFader sounding resume at BOTH -6 dBFS and -18 dBFS,
    //    (g) mid-silent-contention resume from steady DC hold (verifies resuming mid-tail produces zero click),
    //    (h) idle-to-hold expiry (set_hold() directly from idle without write_silent_block()) & fade-out during hold,
    //    (i) reset_muted() / enter_bypass() + reset DacModel sounding un-bypass / re-prepare.
    for (double fs : {44100.0, 48000.0, 96000.0, 192000.0}) {
        const size_t N = size_t(std::max(16384.0, fs * 0.30));
        const size_t cut = N / 2;
        const size_t gap = size_t(std::lround(fs * 0.025));
        const int rlen = AudioFader<12>::ramp_samples(fs);
        const int hold_n = int(std::lround(fs * 0.060));
        double worst_out = -200.0, worst_in = -200.0, worst_cycle = -200.0;
        double worst_rev_io = -200.0, worst_rev_oi = -200.0;
        double worst_dac6 = -200.0, worst_dac18 = -200.0, worst_dc_resume = -200.0;
        double worst_idle_hold = -200.0, worst_reprep = -200.0;
        float max_hold_fade_out = 0.0f;

        dacmodel::Resampler dac;
        dac.prepare(dacmodel::pcm1716_aseries(), double(a4000::Board::kSampleRate), fs, 12);

        for (int ph_idx = 0; ph_idx < 8; ++ph_idx) {
            const double ph = 2.0 * kPi * double(ph_idx) / 8.0;
            std::vector<float> sine(N);
            for (size_t i = 0; i < N; ++i)
                sine[i] = float(amp6 * std::sin(2.0 * kPi * 100.0 * double(i) / fs + ph));

            // (a) Running 15 ms fade-out at `cut`
            {
                AudioFader<12> f;
                std::vector<float> buf = sine;
                float *ch[12] = {};
                ch[0] = buf.data();
                f.apply_running_block(ch, int(cut), fs, false, false, true);
                ch[0] = buf.data() + cut;
                f.apply_running_block(ch, int(N - cut), fs, true, false, true);
                check(f.is_muted(), "AudioFader reaches exact silence after running fade-out");
                worst_out = std::max(worst_out, max_switch_click_dbfs(buf, fs, 100.0));
            }
            // (b) Sounding fade-in from silence at `cut`
            {
                AudioFader<12> f;
                std::vector<float> buf(N, 0.0f);
                float *ch[12] = {};
                ch[0] = buf.data();
                f.write_silent_block(ch, int(cut), fs);
                std::copy(sine.begin() + long(cut), sine.end(), buf.begin() + long(cut));
                ch[0] = buf.data() + cut;
                f.apply_running_block(ch, int(N - cut), fs, false, true, true);
                worst_in = std::max(worst_in, max_switch_click_dbfs(buf, fs, 100.0));
            }
            // (c) Full live stop/resume cycle with 180-deg phase inversion on restored engine
            {
                AudioFader<12> f;
                std::vector<float> buf = sine;
                for (size_t i = cut + gap; i < N; ++i) buf[i] = -sine[i];
                float *ch[12] = {};
                ch[0] = buf.data();
                f.apply_running_block(ch, int(cut), fs, false, false, true);
                ch[0] = buf.data() + cut;
                f.apply_running_block(ch, int(gap), fs, true, false, true);
                ch[0] = buf.data() + cut + gap;
                f.apply_running_block(ch, int(N - cut - gap), fs, false, true, true);
                worst_cycle = std::max(worst_cycle, max_switch_click_dbfs(buf, fs, 100.0));
            }
            // (d) & (e) Mid-fade reversals at 1/4, 1/2, 3/4 of 15 ms
            for (double frac : {0.25, 0.50, 0.75}) {
                const int kr = std::max(1, int(std::lround(double(rlen) * frac)));
                // Mid-fade-in -> fade-out
                {
                    AudioFader<12> f;
                    std::vector<float> buf(N, 0.0f);
                    float *ch[12] = {};
                    ch[0] = buf.data();
                    f.write_silent_block(ch, int(cut), fs);
                    std::copy(sine.begin() + long(cut), sine.end(), buf.begin() + long(cut));
                    ch[0] = buf.data() + cut;
                    f.apply_running_block(ch, kr, fs, false, true, true);
                    ch[0] = buf.data() + cut + size_t(kr);
                    f.apply_running_block(ch, int(N - cut - size_t(kr)), fs, true, false, true);
                    worst_rev_io = std::max(worst_rev_io, max_switch_click_dbfs(buf, fs, 100.0));
                }
                // Mid-fade-out -> fade-in
                {
                    AudioFader<12> f;
                    std::vector<float> buf = sine;
                    float *ch[12] = {};
                    ch[0] = buf.data();
                    f.apply_running_block(ch, int(cut), fs, false, false, true);
                    ch[0] = buf.data() + cut;
                    f.apply_running_block(ch, kr, fs, true, false, true);
                    ch[0] = buf.data() + cut + size_t(kr);
                    f.apply_running_block(ch, int(N - cut - size_t(kr)), fs, false, false, true);
                    worst_rev_oi = std::max(worst_rev_oi, max_switch_click_dbfs(buf, fs, 100.0));
                }
            }
            // (f) Reset 60-tap DacModel + AudioFader sounding resume at -6 dBFS and -18 dBFS
            for (int lvl = 0; lvl < 2; ++lvl) {
                const double a = lvl == 0 ? amp6 : amp18;
                const size_t n_run = N - cut;
                const size_t n_in = size_t(std::ceil(double(n_run) * 44100.0 / fs)) + 128;
                std::vector<float> in0(n_in), zero_in(n_in, 0.0f);
                for (size_t i = 0; i < n_in; ++i)
                    in0[i] = float(a * std::sin(2.0 * kPi * 100.0 * double(i) / 44100.0 + ph));
                const float *din[12] = {};
                din[0] = in0.data();
                for (int c = 1; c < 12; ++c) din[c] = zero_in.data();

                std::vector<float> buf(N, 0.0f);
                float *dout[12] = {};
                dout[0] = buf.data() + cut;
                dac.reset();
                dac.process(din, int(n_in), dout, int(n_run));

                // Pre-DAC energy check on first 2 board frames (exact match to Processor::processBlock)
                const bool pre_sounding = std::fabs(in0[0]) > AudioFader<12>::kSignalThresh
                                       || std::fabs(in0[1]) > AudioFader<12>::kSignalThresh;
                AudioFader<12> f;
                float *ch[12] = {};
                ch[0] = buf.data();
                f.write_silent_block(ch, int(cut), fs);
                ch[0] = buf.data() + cut;
                f.apply_running_block(ch, int(n_run), fs, false, true, pre_sounding);
                const double db = max_switch_click_dbfs(buf, fs, 100.0);
                if (lvl == 0) worst_dac6 = std::max(worst_dac6, db);
                else worst_dac18 = std::max(worst_dac18, db);
            }
            // (g) Mid-silent-contention resume from steady DC hold (verifies resuming mid-tail produces zero click)
            {
                AudioFader<12> f;
                std::vector<float> buf(N, float(amp6));
                float *ch[12] = {};
                ch[0] = buf.data();
                f.apply_running_block(ch, int(cut), fs, false, false, true);
                const int contend = 128;
                std::fill(buf.begin() + long(cut), buf.begin() + long(cut + size_t(contend)), 0.0f);
                ch[0] = buf.data() + cut;
                f.write_silent_block(ch, contend, fs);
                std::copy(sine.begin() + long(cut + size_t(contend)), sine.end(), buf.begin() + long(cut + size_t(contend)));
                ch[0] = buf.data() + cut + size_t(contend);
                f.apply_running_block(ch, int(N - cut - size_t(contend)), fs, false, false, true);
                worst_dc_resume = std::max(worst_dc_resume, max_switch_click_dbfs(buf, fs, 100.0));
            }
            // (h) Idle-to-hold expiry: set_hold() called directly on idle fader (run_.val == 1.0, NO write_silent_block)
            {
                AudioFader<12> f;
                f.reset();
                check(f.is_quiet_for_pause(fs), "freshly reset idle fader reports quiet_for_pause");
                f.set_hold(hold_n);
                std::vector<float> buf = sine;
                float *ch[12] = {};
                ch[0] = buf.data();
                f.apply_running_block(ch, int(N), fs, false, false, true);
                check(buf[size_t(hold_n - 1)] == 0.0f && std::fabs(buf[size_t(hold_n)]) < 1e-4f,
                      "idle-to-hold expiry fades in cleanly from 0 instead of hard-cutting");
                worst_idle_hold = std::max(worst_idle_hold, max_switch_click_dbfs(buf, fs, 100.0));

                // Same sequence with want_fade_out = true during and after hold must remain exact 0.0f throughout
                AudioFader<12> f2;
                f2.reset();
                f2.set_hold(hold_n);
                std::vector<float> buf2 = sine;
                ch[0] = buf2.data();
                f2.apply_running_block(ch, int(N), fs, true, false, true);
                for (float v : buf2) max_hold_fade_out = std::max(max_hold_fade_out, std::fabs(v));
            }
            // (i) Sounding re-prepare / un-bypass (reset_muted + reset DacModel on same engine generation)
            {
                const size_t n_run = N - cut;
                const size_t n_in = size_t(std::ceil(double(n_run) * 44100.0 / fs)) + 128;
                std::vector<float> in0(n_in), zero_in(n_in, 0.0f);
                for (size_t i = 0; i < n_in; ++i)
                    in0[i] = float(amp6 * std::sin(2.0 * kPi * 100.0 * double(i) / 44100.0 + ph));
                const float *din[12] = {};
                din[0] = in0.data();
                for (int c = 1; c < 12; ++c) din[c] = zero_in.data();

                std::vector<float> buf(N, 0.0f);
                float *dout[12] = {};
                dout[0] = buf.data() + cut;
                dac.reset();
                dac.process(din, int(n_in), dout, int(n_run));

                AudioFader<12> f;
                f.reset_muted();   // matches prepareToPlay() / releaseResources() / enter_bypass()
                const bool pre_sounding = std::fabs(in0[0]) > AudioFader<12>::kSignalThresh
                                       || std::fabs(in0[1]) > AudioFader<12>::kSignalThresh;
                float *ch[12] = {};
                ch[0] = buf.data() + cut;
                // engine_transition == false (same Engine generation after prepareToPlay / un-bypass!)
                f.apply_running_block(ch, int(n_run), fs, false, false, pre_sounding);
                worst_reprep = std::max(worst_reprep, max_switch_click_dbfs(buf, fs, 100.0));
            }
        }
        std::printf("  [dsp fs=%6.0f] out=%.1f in=%.1f cycle=%.1f rev_io=%.1f rev_oi=%.1f dac-6=%.1f dac-18=%.1f dc_resume=%.1f idle_hold=%.1f reprep=%.1f dBFS\n",
                    fs, worst_out, worst_in, worst_cycle, worst_rev_io, worst_rev_oi, worst_dac6, worst_dac18, worst_dc_resume, worst_idle_hold, worst_reprep);
        check(worst_out <= -80.0, "AudioFader running fade-out <= -80 dBFS", std::to_string(worst_out));
        check(worst_in <= -80.0, "AudioFader sounding fade-in <= -80 dBFS", std::to_string(worst_in));
        check(worst_cycle <= -80.0, "AudioFader stop/resume 180-deg switch <= -80 dBFS", std::to_string(worst_cycle));
        check(worst_rev_io <= -80.0, "AudioFader mid-fade-in reversal <= -80 dBFS", std::to_string(worst_rev_io));
        check(worst_rev_oi <= -80.0, "AudioFader mid-fade-out reversal <= -80 dBFS", std::to_string(worst_rev_oi));
        check(worst_dac6 <= -80.0, "DacModel reset + AudioFader (-6 dBFS) <= -80 dBFS", std::to_string(worst_dac6));
        check(worst_dac18 <= -80.0, "DacModel reset + AudioFader (-18 dBFS) <= -80 dBFS", std::to_string(worst_dac18));
        check(worst_dc_resume <= -80.0, "AudioFader mid-contention DC resume <= -80 dBFS", std::to_string(worst_dc_resume));
        check(worst_idle_hold <= -80.0, "AudioFader idle-to-hold release <= -80 dBFS", std::to_string(worst_idle_hold));
        check(max_hold_fade_out == 0.0f, "AudioFader fade-out during/after hold remains exact 0.0f");
        check(worst_reprep <= -80.0, "AudioFader re-prepare / un-bypass through DacModel <= -80 dBFS", std::to_string(worst_reprep));
    }

    // 2. Block-size invariance (n = 1, 7, 64, 480, 512, 4096, mixed random + 0-length) & exact 15 ms fade / 60 ms hold timing across all 4 rates.
    for (double fs : {44100.0, 48000.0, 96000.0, 192000.0}) {
        const int hold_n = int(std::lround(fs * 0.060));
        const int fade_n = AudioFader<12>::ramp_samples(fs);
        const int total = hold_n + fade_n + 512;
        std::vector<float> src(size_t(total), 0.0f);
        for (int i = 0; i < total; ++i)
            src[size_t(i)] = float(amp6 * std::sin(2.0 * kPi * 100.0 * double(i) / fs + 0.3));

        auto run_case = [&](const std::vector<int> &blocks, int mode) {
            AudioFader<12> f;
            std::vector<float> out = src;
            float *ch[12] = {};
            if (mode == 0) {
                // 60 ms per-sample hold directly from idle (NO prior write_silent_block) -> 15 ms Quintic fade-in
                f.reset();
                f.set_hold(hold_n);
            } else if (mode == 1) {
                // 15 ms running fade-out
            } else if (mode == 2) {
                // Sounding fade-in from mute
                f.reset_muted();
            } else if (mode == 3) {
                // Mid-fade-in reversal to fade-out at fade_n / 2
                f.reset_muted();
            } else {
                // write_silent_block tail decay
                float seed[1] = {0.5f};
                ch[0] = seed;
                f.apply_running_block(ch, 1, fs, false, false, true);
                std::fill(out.begin(), out.end(), 0.0f);
            }
            int pos = 0;
            size_t bi = 0;
            while (pos < total) {
                const int req = blocks[bi % blocks.size()];
                ++bi;
                if (req == 0) {
                    ch[0] = out.data() + pos;
                    if (mode == 4) f.write_silent_block(ch, 0, fs);
                    else f.apply_running_block(ch, 0, fs, mode == 1, false, true);
                    continue;
                }
                int k = std::min(req, total - pos);
                if (mode == 3 && pos < fade_n / 2 && pos + k > fade_n / 2)
                    k = fade_n / 2 - pos;   // split cleanly at reversal sample so all block sizes reverse at identical sample
                ch[0] = out.data() + pos;
                if (mode == 4) {
                    f.write_silent_block(ch, k, fs);
                } else {
                    const bool wfo = (mode == 1) || (mode == 3 && pos >= fade_n / 2);
                    f.apply_running_block(ch, k, fs, wfo, (mode == 2 && pos == 0), true);
                }
                pos += k;
            }
            return out;
        };

        for (int mode = 0; mode < 5; ++mode) {
            const auto ref = run_case({total}, mode);
            if (mode == 0) {
                // Verify exact 60 ms hold duration (last zero at hold_n - 1, first non-zero at hold_n)
                bool hold_exact = (ref[size_t(hold_n - 1)] == 0.0f) && (std::fabs(ref[size_t(hold_n)]) > 0.0f);
                check(hold_exact, "60 ms post-load hold duration accurate to 1 sample");
            } else if (mode == 1) {
                // Verify exact 15 ms fade-out duration (exact 0.0f at fade_n - 1)
                check(ref[size_t(fade_n - 1)] == 0.0f && std::fabs(ref[size_t(fade_n - 2)]) > 0.0f,
                      "15 ms fade-out duration accurate to 1 sample");
            } else if (mode == 2) {
                // Verify exact 15 ms fade-in duration (reaches exact unity at fade_n - 1)
                check(std::fabs(ref[size_t(fade_n - 1)] - src[size_t(fade_n - 1)]) < 1e-6f
                      && std::fabs(ref[size_t(fade_n / 2)]) < std::fabs(src[size_t(fade_n / 2)]) * 0.6f,
                      "15 ms fade-in duration accurate to 1 sample");
            }
            const std::vector<std::vector<int>> splits = {
                {1}, {7}, {64}, {480}, {512}, {4096}, {0, 1, 13, 0, 127, 513, 3, 256}
            };
            for (const auto &sp : splits) {
                const auto got = run_case(sp, mode);
                float max_err = 0.0f;
                for (int i = 0; i < total; ++i)
                    max_err = std::max(max_err, std::fabs(got[size_t(i)] - ref[size_t(i)]));
                check(max_err < 1e-6f, "AudioFader block-size invariant across fixed, mixed, and 0-length blocks");
            }
        }
    }

    // 2b. Subnormal/denormal hygiene, musical signals (20 Hz, 10 kHz, broadband noise), and DacModel worst-case peak bound.
    {
        const double fs = 48000.0;
        AudioFader<12> f;
        std::vector<float> sub(2048, 1e-40f);
        float *ch[12] = {};
        ch[0] = sub.data();
        f.apply_running_block(ch, 1024, fs, true, false, true);
        ch[0] = sub.data() + 1024;
        f.apply_running_block(ch, 1024, fs, true, false, false);
        bool clean_sub = true;
        for (int i = 1024; i < 2048; ++i)
            if (!std::isfinite(sub[size_t(i)]) || sub[size_t(i)] != 0.0f) clean_sub = false;
        check(clean_sub, "AudioFader produces exact 0.0f (no subnormal tail) after fading out subnormal input");

        // 20 Hz, 10 kHz, and pseudo-random broadband noise fade cleanly with finite bounded output
        uint32_t rng = 0x12345678u;
        for (int sig_kind = 0; sig_kind < 3; ++sig_kind) {
            std::vector<float> buf(4096);
            for (int i = 0; i < 4096; ++i) {
                if (sig_kind == 0) buf[size_t(i)] = float(amp6 * std::sin(2.0 * kPi * 20.0 * double(i) / fs));
                else if (sig_kind == 1) buf[size_t(i)] = float(amp6 * std::sin(2.0 * kPi * 10000.0 * double(i) / fs));
                else { rng = rng * 1664525u + 1013904223u; buf[size_t(i)] = float(amp6 * (double(int32_t(rng)) / 2147483648.0)); }
            }
            AudioFader<12> mf;
            mf.reset_muted();
            ch[0] = buf.data();
            mf.apply_running_block(ch, 2048, fs, false, true, true);
            ch[0] = buf.data() + 2048;
            mf.apply_running_block(ch, 2048, fs, true, false, true);
            float pk = 0.0f;
            bool fin = true;
            for (float v : buf) { if (!std::isfinite(v)) fin = false; pk = std::max(pk, std::fabs(v)); }
            check(fin && pk <= float(amp6) * 1.02f && buf.back() == 0.0f,
                  "musical signal (20 Hz / 10 kHz / noise) fades cleanly with bounded finite output");
        }

        // DacModel + AudioFader worst-case peak on full-scale bipolar square wave stays within stated +1.83 dBFS (<= 1.35) bound
        dacmodel::Resampler dac;
        dac.prepare(dacmodel::pcm1716_aseries(), 44100.0, fs, 12);
        std::vector<float> sq(1024), z(1024, 0.0f);
        for (int i = 0; i < 1024; ++i) sq[size_t(i)] = ((i / 16) & 1) ? 1.0f : -1.0f;
        const float *din[12] = {};
        din[0] = sq.data();
        for (int c = 1; c < 12; ++c) din[c] = z.data();
        std::vector<float> out(1024, 0.0f);
        float *dout[12] = {};
        dout[0] = out.data();
        dac.process(din, 1024, dout, 1024);
        AudioFader<12> df;
        df.apply_running_block(dout, 1024, fs, false, false, true);
        float sq_pk = 0.0f;
        for (float v : out) sq_pk = std::max(sq_pk, std::fabs(v));
        check(std::isfinite(sq_pk) && sq_pk > 1.0f && sq_pk <= 1.35f,
              "DacModel + AudioFader bipolar square-wave overshoot matches documented bound", std::to_string(sq_pk));
    }

    // 3. 12-channel aux isolation, channel-swap symmetry, and single-channel NaN/Inf sanitization.
    {
        const double fs = 48000.0;
        const int n = 1024;
        std::array<std::vector<float>, 12> bufs;
        for (auto &b : bufs) b.assign(size_t(n), 0.0f);
        float *ch[12] = {};
        for (int c = 0; c < 12; ++c) ch[c] = bufs[size_t(c)].data();

        AudioFader<12> f;
        std::array<float, 12> seed{};
        seed[1] = 0.5f;
        seed[2] = std::numeric_limits<float>::quiet_NaN();
        seed[3] = std::numeric_limits<float>::infinity();
        seed[10] = 0.4f;
        float *sch[12] = {};
        for (int c = 0; c < 12; ++c) sch[c] = &seed[size_t(c)];
        f.apply_running_block(sch, 1, fs, false, false, true);

        f.write_silent_block(ch, n, fs);
        float silent_aux_peak = 0.0f;
        bool all_finite = true;
        for (int c = 0; c < 12; ++c) {
            for (float v : bufs[size_t(c)]) {
                if (!std::isfinite(v)) all_finite = false;
                if (c != 1 && c != 10) silent_aux_peak = std::max(silent_aux_peak, std::fabs(v));
            }
        }
        check(all_finite, "AudioFader sanitizes single-channel NaN/Inf without propagating across tail");
        check(silent_aux_peak == 0.0f, "write_silent_block causes zero bleed into silent aux channels");
        check(bufs[10][0] > 0.35f && bufs[10][n - 1] == 0.0f, "active aux channel fades out cleanly");

        // Sounding resume on AsgnOut L only (ch 10) fades in cleanly from ~0 while Main stays 0
        for (auto &b : bufs) std::fill(b.begin(), b.end(), 0.0f);
        std::fill(bufs[10].begin(), bufs[10].end(), 0.5f);
        bufs[11][0] = std::numeric_limits<float>::quiet_NaN();
        f.apply_running_block(ch, n, fs, false, true, true);
        check(std::fabs(bufs[10][0]) < 1e-5f && bufs[10][n - 1] == 0.5f, "active aux channel fades in cleanly from 0");
        check(std::isfinite(bufs[11][0]) && bufs[11][0] == 0.0f, "AudioFader sanitizes NaN in running block");

        // Channel-swap symmetry: identical input on ch 0 vs ch 11 yields bit-identical output
        AudioFader<12> fa, fb;
        std::vector<float> xa(size_t(n), 0.5f), xb(size_t(n), 0.5f);
        float *cha[12] = {}, *chb[12] = {};
        float za[1] = {0.0f}, zb[1] = {0.0f};
        cha[0] = za; chb[11] = zb;
        fa.write_silent_block(cha, 1, fs);
        fb.write_silent_block(chb, 1, fs);
        cha[0] = xa.data(); chb[11] = xb.data();
        fa.apply_running_block(cha, n, fs, false, true, true);
        fb.apply_running_block(chb, n, fs, false, true, true);
        check(xa == xb, "AudioFader is channel-swap symmetric across all 12 channels");
    }

    // 4. Idle-at-rest recall + Bar-1 percussive transient through DacModel + AudioFader: 100% untouched.
    {
        const double fs = 48000.0;
        const int n = 512;
        const int n_in = 512;
        std::vector<float> in0(size_t(n_in), 0.0f), zero_in(size_t(n_in), 0.0f);
        // 48 frames of silence (> 1 ms MIDI UART latency), then a sharp -6 dBFS percussive burst
        for (int i = 48; i < 64; ++i) in0[size_t(i)] = float(amp6);
        const float *din[12] = {};
        din[0] = in0.data();
        for (int c = 1; c < 12; ++c) din[c] = zero_in.data();

        dacmodel::Resampler dac_ref, dac_faded;
        dac_ref.prepare(dacmodel::pcm1716_aseries(), 44100.0, fs, 12);
        dac_faded.prepare(dacmodel::pcm1716_aseries(), 44100.0, fs, 12);
        std::vector<float> ref(size_t(n), 0.0f), faded(size_t(n), 0.0f);
        float *ro[12] = {}, *fo[12] = {};
        ro[0] = ref.data();
        fo[0] = faded.data();
        dac_ref.process(din, n_in, ro, n);
        dac_faded.process(din, n_in, fo, n);

        const bool pre_sounding = std::fabs(in0[0]) > AudioFader<12>::kSignalThresh
                               || std::fabs(in0[1]) > AudioFader<12>::kSignalThresh;
        check(!pre_sounding, "idle-at-rest Bar-1 MIDI note has silent pre-DAC frame 0..1");
        AudioFader<12> f;
        float z[1] = {0.0f};
        float *zch[12] = {};
        zch[0] = z;
        f.write_silent_block(zch, 1, fs);
        f.apply_running_block(fo, n, fs, false, true, pre_sounding);
        check(faded == ref, "idle-at-rest recall through DacModel leaves first-note attack transient 100% untouched");
    }

    // 5. Idle silence detector (is_quiet_for_pause): silent instance reports quiet after 2 ms; 20 Hz -60 dBFS sine stays active at n=1.
    {
        const double fs = 48000.0;
        AudioFader<12> f;
        const int n_idle = AudioFader<12>::idle_samples(fs);
        std::vector<float> zeros(size_t(n_idle), 0.0f);
        float *ch[12] = {};
        ch[0] = zeros.data();
        f.apply_running_block(ch, n_idle, fs, false, false, false);
        check(f.is_quiet_for_pause(fs), "idle 0.0f instance reports quiet after 2 ms (zero save stall)");

        const double amp60 = std::pow(10.0, -60.0 / 20.0);
        bool ever_false_quiet = false;
        // Prime 5 ms of 20 Hz -60 dBFS sine, then step 1 sample at a time through multiple zero crossings
        for (int i = 0; i < 4800; ++i) {
            float s = float(amp60 * std::sin(2.0 * kPi * 20.0 * double(i) / fs));
            ch[0] = &s;
            f.apply_running_block(ch, 1, fs, false, false, true);
            if (i >= 48 && f.is_quiet_for_pause(fs)) ever_false_quiet = true;
        }
        check(!ever_false_quiet, "20 Hz -60 dBFS sine never false-triggers idle quiet even at n=1");
    }

    // 6. RtMidiRing lock-free FIFO & Board::clear_host_inputs()
    {
        RtMidiRing ring;
        const uint8_t m1[3] = {0x90, 60, 100};
        const uint8_t m2[3] = {0x80, 60, 0};
        const uint8_t big[17] = {};
        check(!ring.push(big, sizeof(big)), "RtMidiRing rejects oversized >16 byte message");
        check(ring.push(m1, 3) && ring.push(m2, 3), "RtMidiRing pushes Note-On and Note-Off");
        RtMidiRing::Msg out;
        check(ring.pop(out) && out.len == 3 && out.data[0] == 0x90 && out.data[1] == 60, "RtMidiRing preserves FIFO Note-On");
        check(ring.pop(out) && out.len == 3 && out.data[0] == 0x80 && out.data[1] == 60, "RtMidiRing preserves FIFO Note-Off");
        check(!ring.pop(out), "RtMidiRing empty after draining");

        a4000::Options o;
        o.console_to_stdout = false;
        o.sample_ram_mb = 0;
        a4000::Board b(o);
        assert(b.load_app(make_synthetic_image()));
        b.reset();
        const int16_t lr[4] = {1000, -1000, 2000, -2000};
        b.audio_input(lr, 2);
        b.serial_input("abc", 0);
        check(b.audio_input_queued() == size_t(a4000::Board::kInputLead) + 2 && b.serial_pending(0) == 3,
              "Board queues host audio (with initial lead) and serial input");
        b.clear_host_inputs();
        check(b.audio_input_queued() == 0 && b.serial_pending(0) == 0, "Board::clear_host_inputs flushes ain and serial_in");
    }
}

}  // namespace

int main()
{
    test_inspect_state_header();
    test_threshold_policy();
    test_filename_validation();
    test_atomic_write_and_bounded_read();
    test_active_state_claims();
    test_audio_transition_dsp();
    if (g_fails) {
        std::fprintf(stderr, "plugin_state_store_test: %d FAILED\n", g_fails);
        return 1;
    }
    std::printf("plugin_state_store_test: ok\n");
    return 0;
}
