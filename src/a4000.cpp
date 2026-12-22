#include "a4000.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>

#include "aieb1.hpp"
#include "eeprom24.hpp"
#include "fdc765.hpp"
#include "cd_image.hpp"
#include <bit>
#include "rs7000lcd/state_io.hpp"
#include "state.h"
#include "wave_ram_codec.hpp"
#include "mb89352.hpp"
#include "mame/cpu/sh7042.h"
#include "mame/sound/swp30.h"
#include "compat/membus.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <io.h>
#elif !defined(__wasi__)
#  include <unistd.h>
#endif
namespace a4000 {

namespace {

// Addresses in the firmware (OS "A4000/5000 ms C" V1.50), docs/FINDINGS.md
constexpr uint32_t kFlashSize   = 0x200000;   // 2 x 28F800B5
constexpr uint32_t kDramBase    = 0x01000000, kDramSize = 0x800000;   // 8 MB
constexpr uint32_t kSramBase    = 0x00400000, kSramSize = 0x8000;     // 32 KB (W24258S), probed at 0x400000
constexpr uint32_t kIramBase    = 0xFFFFF000, kIramSize = 0x1000;     // SH7043A on-chip RAM
constexpr uint32_t kConsolePutc = 0x001705F0;   // one character -> the SIO transmit task; r4 = the character
constexpr uint32_t kConsoleFlag = 0x01728E14;
// The floppy driver sleeps one kernel tick (dly_tsk(1), 10 ms) after every byte it writes to or reads from the FDC (0x18C1DE, 0x18C2DE,
// ...) and 1.2 s before using the drive (0x18C42E): reading a 1.44 MB disk took about a minute, nearly all of it in those sleeps.  The
// emulated FDC answers at once, so with Options::fast_floppy these calls return straight away (docs/FINDINGS.md section 18).
constexpr uint32_t kDlyTsk = 0x000412C0;
constexpr uint32_t kFdcSleepReturns[] = {0x0018C200, 0x0018C2FA, 0x0018C28C, 0x0018C2D4, 0x0018C42E};
constexpr uint32_t kConsoleGetc = 0x00170658;   // the DBUG+ monitor's getchar (r0 = character or -1); fed from Board::monitor_input()   // word, set by main() when the console probes pass

// The kernel's 26 service stubs (OS V1.50): entry address, function code (r0).  Each loads the code and jumps through VBR + 0xFC.
struct SvcStub { uint32_t addr; int code; };
constexpr SvcStub kSvcStubs[] = {
    {0x40F10, -287},
    {0x40F28, -263},
    {0x40F5C, -275},
    {0x40F74, -257},
    {0x40F8C, -260},
    {0x40FC0, -278},
    {0x40FD8, -289},
    {0x4100C, -266},
    {0x41040, -294},
    {0x41074, -288},
    {0x41100, -277},
    {0x41134, -285},
    {0x4114C, -284},
    {0x41180, -291},
    {0x411B4, -282},
    {0x411CC, -274},
    {0x411E4, -279},
    {0x411FC, -270},
    {0x41214, -283},
    {0x4122C, -258},
    {0x41244, -262},
    {0x41278, -267},
    {0x41290, -276},
    {0x412A8, -280},
    {0x412C0, -271},
    {0x412D8, -272}
};

#if defined(_WIN32)
bool path_to_wide(const std::string &path, std::wstring &out)
{
    if (path.empty() || path.size() > size_t(std::numeric_limits<int>::max())) return false;
    auto convert = [&](UINT cp, DWORD flags) -> bool {
        const int need = MultiByteToWideChar(cp, flags, path.data(), int(path.size()), nullptr, 0);
        if (need <= 0) return false;
        out.assign(size_t(need), L'\0');
        return MultiByteToWideChar(cp, flags, path.data(), int(path.size()), out.data(), need) == need;
    };
    // Prefer UTF-8 (JUCE / modern callers); fall back to CP_ACP for narrow Windows CLI paths.
    return convert(CP_UTF8, MB_ERR_INVALID_CHARS) || convert(CP_ACP, 0);
}
#endif

FILE *open_eeprom_read(const std::string &path)
{
    if (path.empty() || path.find('\0') != std::string::npos) return nullptr;
#if defined(_WIN32)
    std::wstring wpath;
    if (!path_to_wide(path, wpath)) return nullptr;
    return _wfopen(wpath.c_str(), L"rb");
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

}  // namespace

bool write_atomic_file(const std::string &path, const uint8_t *data, size_t size)
{
    if (path.empty() || path.find('\0') != std::string::npos || !data || size == 0) return false;
    static std::atomic<uint64_t> temp_seq{0};
    const uint64_t seq = temp_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    // Include the counter's address so separate plugin DSOs in one host process never collide.
    const uintptr_t dso_tag = reinterpret_cast<uintptr_t>(&temp_seq);
#if defined(_WIN32)
    std::wstring wpath;
    if (!path_to_wide(path, wpath)) return false;
    const DWORD attr = GetFileAttributesW(wpath.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    const std::wstring wtmp = wpath + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"."
        + std::to_wstring(dso_tag) + L"." + std::to_wstring(seq);
    FILE *f = _wfopen(wtmp.c_str(), L"wb");
    if (!f) return false;
    bool ok = std::fwrite(data, 1, size, f) == size && std::fflush(f) == 0;
    if (ok) {
        const int fd = _fileno(f);
        if (fd >= 0 && _commit(fd) != 0 && errno != EINVAL) ok = false;
    }
    if (std::fclose(f) != 0) ok = false;
    if (!ok) {
        DeleteFileW(wtmp.c_str());
        return false;
    }
    bool moved = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (MoveFileExW(wtmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            moved = true;
            break;
        }
        const DWORD err = GetLastError();
        if (attempt == 7 || (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION)) break;
        Sleep(DWORD(5 * (attempt + 1) + (seq & 7u)));
    }
    if (!moved) {
        DeleteFileW(wtmp.c_str());
        return false;
    }
    return true;
#else
    std::string tmp = path + ".tmp.";
#if !defined(__wasi__)
    tmp += std::to_string(static_cast<unsigned long>(::getpid())) + ".";
#endif
    tmp += std::to_string(dso_tag) + "." + std::to_string(seq);
    FILE *f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(data, 1, size, f) == size && std::fflush(f) == 0;
#if !defined(__wasi__)
    if (ok) {
        const int fd = fileno(f);
        if (fd >= 0) {
            int r = 0;
            do { r = ::fsync(fd); } while (r != 0 && errno == EINTR);
            if (r != 0 && errno != EINVAL && errno != EROFS && errno != ENOTSUP && errno != EOPNOTSUPP) ok = false;
        }
    }
#endif
    if (std::fclose(f) != 0) ok = false;
    if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
#endif
}

bool write_eeprom_file(const std::string &path, const uint8_t *data, size_t size)
{
    return write_atomic_file(path, data, size);
}

// ---- the .pgm decoder --------------------------------------------------------------------------------------------------

bool decode_pgm(const std::vector<uint8_t> &d, std::vector<uint8_t> &image, uint32_t &load, std::string &err)
{
    // "A4000/5000 ms C": the master's OS (A4000 and A5000); "A5000      sl C": the A5000's slave processor (0475slv1.pgm), same format
    if (d.size() < 0x282 || (std::memcmp(d.data(), "A4000/5000", 10) != 0 && std::memcmp(d.data(), "A5000", 5) != 0)) { err = "not an A4000/5000 update file"; return false; }
    auto u32 = [&](size_t o) { return uint32_t(d[o]) << 24 | uint32_t(d[o + 1]) << 16 | uint32_t(d[o + 2]) << 8 | d[o + 3]; };
    load = u32(0x78);
    const uint32_t end = u32(0x7C);
    if (end <= load || end - load > 0x800000) { err = "bad load / end address"; return false; }
    const uint8_t *dict = d.data() + 0x80;                  // 256 x 2 bytes
    image.clear();
    image.reserve(end - load);
    size_t p = 0x280;
    while (p + 2 <= d.size()) {
        const size_t len = size_t(d[p]) << 8 | d[p + 1];
        p += 2;
        if (!len) break;
        if (p + len > d.size()) { err = "truncated block"; return false; }
        const uint8_t *b = d.data() + p;
        size_t q = 0;
        while (q < len) {
            const uint8_t ctl = b[q++];
            for (int k = 0; k < 8 && q < len; k++) {
                if ((ctl >> k) & 1) { const uint8_t i = b[q++]; image.push_back(dict[2 * i]); image.push_back(dict[2 * i + 1]); }
                else if (q + 2 <= len) { image.push_back(b[q]); image.push_back(b[q + 1]); q += 2; }
                else { q = len; }
            }
        }
        p += len;
    }
    if (image.size() != end - load) { err = "decoded size differs from end - load"; return false; }
    return true;
}

// The boot block (flash 0x00000-0x3FFFF) is not dumped: the application's vector table is copied to address 0, except that the reset PC
// points at a jump to the application at 0x400, as a boot block's own entry would, so that address 0 reads 00 00 04 00: the master
// firmware's separator counter (0x14F5E2, used by DISK-Import) runs strchr from address 1 when a path has no '\' left and stops only on
// a zero byte there.
static bool boot_standin(std::vector<uint8_t> &f, const std::vector<uint8_t> &image, uint32_t load)
{
    if (load >= f.size() || image.size() > f.size() - load || image.size() < 0x400) return false;
    std::memcpy(f.data() + load, image.data(), image.size());
    std::memcpy(f.data(), f.data() + load, 0x400);
    static const uint8_t tramp[12] = {0xD0, 0x01, 0x40, 0x2B, 0x00, 0x09, 0x00, 0x09, 0, 0, 0, 0};   // mov.l @(4,pc),r0; jmp @r0; nop; nop; .long entry
    std::memcpy(f.data() + 0x400, tramp, sizeof tramp);
    std::memcpy(f.data() + 0x408, f.data(), 4);
    const uint8_t pc0[4] = {0x00, 0x00, 0x04, 0x00};
    std::memcpy(f.data(), pc0, 4);
    return true;
}

// ---- the board ---------------------------------------------------------------------------------------------------------

struct Board::Impl {
    Board *self = nullptr;
    Options opt;

    machine_config cfg;
    running_machine machine;
    required_device<sh7043a_device> cpu_finder;
    sh7043a_device *cpu = nullptr;
    mem_bus bus;

    std::vector<uint8_t> flash, sram, dram, iram;
    uint8_t scsi_regs[256] = {};          // 0x900000 window: a plain read/write byte file (the firmware's probe reads back what it wrote)
    // 0xD80000: the SWP30B (docs/FINDINGS.md section 13).  Byte offset / 2 = the chip's register index (64 channels x 64 slots).
    swp30_device swp;
    std::vector<uint8_t> wave_ram;        // sample memory (SIMMs), from chip word 0
    std::vector<u16> sintab;
    uint64_t swp_frames = 0;              // frames rendered since reset
    const bool melo_log = std::getenv("A4K_MELO_LOG") != nullptr;   // (docs/FINDINGS.md 30: which outputs a setting reaches)
    Aieb1 *aieb1 = nullptr;               // the I/O expansion board, if fitted
    bool aux_out = false;                 // set_aux_out: AsgnOut L&R and the board's outputs kept apart (audio_take's aux)
    std::vector<int16_t> aux_audio;       // those, kAuxChannels a frame, for the frames in `audio` from aux_head on
    size_t aux_head = 0;
    double aux_dc_x[Board::kAuxChannels] = {}, aux_dc_y[Board::kAuxChannels] = {};
    Aieb1::Inputs aieb1_in;               // what reaches the board; the A5000's slave part filled by slave_sample()
    std::vector<int16_t> audio;           // interleaved L R, oldest first from audio_head
    // Board::set_output_mutes: SPFMUTE (IC51 1Q: bit 8 of latch 0xF, 1 = mute) ramps the PCM1716s' soft mute (1024 frames from 0 dB
    // to -inf and back [datasheet: soft mute, timing not given; the AKM DACs' 1024/fs assumed]); RES (Board::reset) cuts the outputs at
    // once through the shunt transistors (TR11 / TR12) and mutes the DACs, released as the machine starts (the shunts in ~1 ms).
    bool mutes = true;
    double mute_dac = 0, mute_shunt = 0;  // gains, 0 = muted (power-on: RES)
    double dc_x[2] = {}, dc_y[2] = {};    // DC blocker state
    size_t audio_head = 0;
    void swp_catch_up() { swp_catch_up_to(cpu->total_cycles()); }
    // Both SWP30Bs run in step from one frame counter, brought up to the time of whichever CPU touches its chip.  A5000: the slave chip's
    // MELO serial outputs are wired to the master chip's MELI inputs (as the MU2000's two SWP30s), so its voices reach the master's mixer.
    void swp_catch_up_to(uint64_t now);
    void swp_catch_up_core(uint64_t now)
    {
        const uint64_t due = now / opt.cpu_hz * Board::kSampleRate + now % opt.cpu_hz * Board::kSampleRate / opt.cpu_hz;
        while (swp_frames < due) {
            s32 l = 0, r = 0;
            ad_in_frame();
            slave_sample();
            swp.run_sample(l, r);         // DAC scale +-0x20000; RS7007's output level: DAC >> 2
            spf_frame();
            swp_frames++;
            if (melo_log) {               // A4K_MELO_LOG: the master chip's 16 serial outputs, peaks every 0.5 s
                static s64 pk[20];
                for (int i = 0; i < 16; i++) pk[i] = std::max<s64>(pk[i], std::abs(s64(swp.melo(i))));
                pk[16] = std::max<s64>(pk[16], std::abs(s64(l) - 312)); pk[17] = std::max<s64>(pk[17], std::abs(s64(r) - 312));
                pk[18] = std::max<s64>(pk[18], std::abs(s64(swp.dac(2)))); pk[19] = std::max<s64>(pk[19], std::abs(s64(swp.dac(3))));
                if (swp_frames % 22050 == 0) {
                    std::fprintf(stderr, "melo %.1fs", swp_frames / 44100.0);
                    for (int i = 0; i < 20; i++) std::fprintf(stderr, " %lld", (long long)pk[i]);
                    std::fprintf(stderr, "\n");
                    std::fill(pk, pk + 20, 0);
                }
            }
            // the outputs are AC-coupled: a one-pole high-pass at about 5 Hz removes the chip's constant offset (+312 at rest)
            double x[2] = {double(l >> 2), double(r >> 2)};
            // ASSIGNABLE OUT L/R (the main board's second jack pair): the chip's second DAC pair, at the main pair's level
            // (docs/FINDINGS.md 30).  Mixed into the main output unless set_aux_out keeps it apart.
            double asgn[2] = {double(swp.dac(2) >> 2), double(swp.dac(3) >> 2)};
            if (mutes) {                  // SPFMUTE / RES (set_output_mutes): both PCM1716s, both jack pairs; ahead of the AC coupling as on the board
                const bool spf = (led_latch[0xF] & 0x0100) != 0;
                mute_dac = spf ? std::max(0.0, mute_dac - 1.0 / 1024) : std::min(1.0, mute_dac + 1.0 / 1024);
                mute_shunt += (1.0 - mute_shunt) * 0.0444;     // (RES released: tau ~0.5 ms)
                if (mute_shunt > 0.99999) mute_shunt = 1;
                const double g = mute_dac * mute_shunt;
                x[0] *= g; x[1] *= g; asgn[0] *= g; asgn[1] *= g;
            }
            if (!aux_out) { x[0] += asgn[0]; x[1] += asgn[1]; }          // (its offset goes with the main pair's, below)
            int16_t o[Board::kAuxChannels] = {};
            if (aieb1) {                  // the AIEB1: MELO 8..15 (and the A5000 slave's outputs; src/aieb1.hpp)
                for (int i = 0; i < 16; i++) aieb1_in.melo[i] = swp.melo_out(i);
                aieb1_in.slave = slave != nullptr;
                aieb1->sample(aieb1_in, o);
                if (aieb1->monitor) { x[0] += o[0] + o[2] + o[4]; x[1] += o[1] + o[3] + o[5]; }
            }
            if (aux_out && opt.sound) {   // (in step with `audio`; AC-coupled as the main pair)
                double v[Board::kAuxChannels];
                for (int c = 0; c < Aieb1::kChannels; c++) v[c] = o[c];
                v[8] = asgn[0]; v[9] = asgn[1];
                for (int c = 0; c < Board::kAuxChannels; c++) {
                    aux_dc_y[c] = v[c] - aux_dc_x[c] + 0.99929 * aux_dc_y[c];
                    if (std::fabs(aux_dc_y[c]) < 1e-30) aux_dc_y[c] = 0.0;
                    aux_dc_x[c] = v[c];
                    aux_audio.push_back(int16_t(std::clamp(std::lround(aux_dc_y[c]), -32768L, 32767L)));
                }
            }
            for (int c = 0; c < 2 && opt.sound; c++) {
                dc_y[c] = x[c] - dc_x[c] + 0.99929 * dc_y[c];
                if (std::fabs(dc_y[c]) < 1e-30) dc_y[c] = 0.0;
                dc_x[c] = x[c];
                audio.push_back(int16_t(std::clamp(std::lround(dc_y[c]), -32768L, 32767L)));
            }
        }
        if (audio.size() - audio_head > 2 * Board::kSampleRate) {     // nobody is listening: keep 1 s
            const size_t drop = audio.size() - 2 * Board::kSampleRate - audio_head;
            audio_head += drop;
            if (aux_out) aux_head = std::min(aux_head + drop / 2 * Board::kAuxChannels, aux_audio.size());
        }
        if (audio_head > 1 << 16) {
            audio.erase(audio.begin(), audio.begin() + long(audio_head)); audio_head = 0;
            if (aux_head) { aux_audio.erase(aux_audio.begin(), aux_audio.begin() + long(std::min(aux_head, aux_audio.size()))); aux_head = 0; }
        }
    }
    Fdc765 fdc;                           // 0xE00000 floppy controller (src/fdc765.hpp)
    // a floppy swap from the host (Board::insert_disk): the new image, waiting until the firmware has seen the drive empty
    std::vector<uint8_t> fd_pending;
    bool fd_pending_on = false, fd_pending_wp = false, fd_pending_dirty = false;
    uint64_t fd_eject_at = 0;             // when the last floppy came out (cycles; 0: long ago)
    uint64_t disk_key_at = 0;             // a DISK key press to make (or let go) at this cycle
    bool disk_key_down = false;
    void fd_inserted();
    void fd_step();
    int fdc_dma_dir = 1;                  // direction of the last FDC transfer (1 = to memory)
    // the enabled DMAC channel (CHCR DE, external request RS = 0) that reads (to_mem) or writes the FDC data register; -1 if none
    int fdc_dma_channel(int to_mem, uint32_t port = 0x00E00003)
    {
        for (int ch = 0; ch < 4; ch++) {
            const uint32_t base = 0xFFFF86C0 + 16 * ch;
            const uint32_t chcr = cpu->internal_r32(base + 12);
            if (!(chcr & 1) || (chcr & 2) || ((chcr >> 8) & 15) != 0) continue;
            if ((to_mem ? cpu->internal_r32(base) : cpu->internal_r32(base + 4)) == port) return ch;
        }
        return -1;
    }
    // external-request DMA between a device data port and memory, done at once: moves up to n bytes, updates SAR / DAR / TCR, sets TE and
    // raises DEI at the end of the count.  -1: no enabled channel for that port yet.
    int fdc_dma(uint8_t *buf, int n, bool to_mem, uint32_t port = 0x00E00003)
    {
        if (port == 0x00E00003) fdc_dma_dir = to_mem;
        const int ch = fdc_dma_channel(to_mem, port);
        if (ch < 0) return -1;
        const uint32_t base = 0xFFFF86C0 + 16 * ch;
        uint32_t sar = cpu->internal_r32(base), dar = cpu->internal_r32(base + 4), tcr = cpu->internal_r32(base + 8) & 0xFFFFFF;
        const uint32_t chcr = cpu->internal_r32(base + 12);
        if (tcr == 0) tcr = 0x1000000;                     // 0 means 2^24 transfers
        const int unit = 1 << ((chcr >> 3) & 3);           // TS: byte / word / long (byte expected for the FDC)
        const int dm = (chcr >> 14) & 3, sm = (chcr >> 12) & 3;
        int moved = 0;
        while (moved < n && tcr) {
            for (int b = 0; b < unit && moved < n; b++, moved++) {
                if (to_mem) bus.write_byte(dar + b, buf[moved]);
                else buf[moved] = bus.read_byte(sar + b);
            }
            if (to_mem) { if (dm == 1) dar += unit; else if (dm == 2) dar -= unit; }
            else { if (sm == 1) sar += unit; else if (sm == 2) sar -= unit; }
            --tcr;
        }
        cpu->internal_w32(base, sar); cpu->internal_w32(base + 4, dar); cpu->internal_w32(base + 8, tcr & 0xFFFFFF);
        if (port != 0x00880000) disk_bytes += uint64_t(moved);   // (the FDC and the SPC: not the audio input, which runs all the time)
        if (tcr == 0) {
            cpu->internal_w32(base + 12, chcr | 2);         // TE
            if (chcr & 4) { cpu->raise_internal_interrupt(72 + 4 * ch); irq_raised++; }   // DEI0-3
        }
        if ((port == 0x00E00003 ? dbg_fdc : dbg_scsi)) fprintf(stderr, "%s dma ch%d chcr=%08x sar=%08x dar=%08x %s %d bytes, left %u\n", port == 0x00E00003 ? "fdc" : "spc", ch, chcr, sar, dar, to_mem ? "to memory" : "from memory", moved, tcr);
        return moved;
    }
    // A4K_PROF=from_ms,to_ms: sample the PC every 64 instructions in that window, printed by 256-byte page at exit
    std::vector<uint32_t> trace_pcs;      // A4K_TRACEPC=hex,hex,...: print registers when these addresses execute
    uint64_t fdc_sleeps_skipped = 0;
    uint64_t disk_bytes = 0;              // bytes the FDC and the SPC moved by DMA (Board::disk_bytes: a disk is being read or written)
    bool prof_on = false; double prof_from = 0, prof_to = 0; uint64_t prof_tick = 0, prof_last = 0; uint32_t prof_last_pc = 0; std::map<uint32_t, uint64_t> prof;
    std::vector<std::pair<uint64_t, char>> monitor_in;   // queued keystrokes for the DBUG+ monitor (console on: DIP bit 3), with release cycle
    bool monitor_active = false; uint32_t monitor_ret = 0;
    // bytes for the SCI receivers: [0] MIDI IN (A) = SCI1, or SCI0 when only that one receives (debug monitor); [1] the A5000's MIDI IN B = SCI0
    std::string serial_in[2]; size_t serial_pos[2] = {}; uint64_t serial_next[2] = {};
    unsigned midi_in_speed = 1;           // MIDI IN byte rate in multiples of 31,250 baud (the editor's bulk transfers)
    std::string midi_out; int tx_bit = -1; u8 tx_acc = 0;   // MIDI OUT bytes (SCI1 transmit) not taken yet
    sh_sci_device *serial_target(int port)
    {
        auto *s1 = cpu->sci(1), *s0 = cpu->sci(0);
        if (port == 1) return s0 && s0->rx_enabled() ? s0 : nullptr;
        if (s1 && s1->rx_enabled()) return s1;
        return s0 && s0->rx_enabled() ? s0 : nullptr;
    }
    Mb89352 spc;                          // 0x800000 SCSI controller
    void spc_write(int n, u8 v)
    {
        if (dbg_scsi) fprintf(stderr, "spc w%X <- %02x pc=%x t=%.3f\n", unsigned(n), v, cpu->pc(), cpu->total_cycles() / 28000.0);
        spc.write(n, v, cpu->total_cycles(), opt.cpu_hz / 4000);   // selection time-out after 250 us (the SPC's own is set by TCH/TCM/TCL)
        irq1_update();
    }
    bool fdc_line = false;
    // IRQ1 is the wired OR of the board's interrupt sources; port F shows each one active low (handler 0x44EC6): bit 4 FDC, bit 7 SCSI
    bool irq1_line = false;
    void irq1_update()
    {
        fdc_line = fdc.irq();
        const bool any = fdc_line || spc.irq();
        if (any != irq1_line) { irq1_line = any; cpu->execute_set_input(1, any ? 1 : 0); irq_raised++; }
    }
    void fdc_irq() { irq1_update(); }   // FDC INT -> IRQ1 (IPRA level 4, vector 65 -> 0x44F4A)
    uint8_t key_rows[3] = {0, 0, 0};      // pressed keys (1 = pressed), rows selected as in the 0xA00000 device
    uint8_t enc_lo = 0, enc_hi = 0;       // encoder event latches (0xA00001 / 0xA00003)
    uint16_t led_latch[16] = {};
    const bool dbg_fdc = std::getenv("A4K_FDC") != nullptr, dbg_pnl = std::getenv("A4K_PNL") != nullptr, dbg_slave = std::getenv("A4K_DBG") != nullptr, dbg_scsi = std::getenv("A4K_SCSI") != nullptr, dbg_swp = std::getenv("A4K_SWP") != nullptr;   // stderr traces
    uint64_t overrun = 0;
    rs7000lcd::Sed1335 lcd;               // 0xE80001 data, 0xE80003 command / status (byte accesses on the low lane)
    Eeprom24 eeprom;                      // on port E: PE11 = SCL, PE12 = SDA (the routines at 0x19222C..0x19234C)
    uint16_t pe_scl = 0x0800, pe_sda = 0x1000;
    bool pe_sda_master = true;
    bool started = false;
    unsigned logged_pages = 0;
    std::vector<uint8_t> hook_filter;     // per-CPU PC hook filter while nothing traces every instruction
    void update_hook_filter();
    bool slave_traces = false;            // (the slave's A4K_STRACEPC list is not empty)
    size_t jump_limit = 0;                // debug: record branch targets once the console has printed `jump_after` characters
    size_t jump_after = 0;
    uint32_t last_pc = 0;
    std::vector<std::pair<uint32_t, uint32_t>> jump_ignore;   // address ranges left out of the jump trace
    bool dpm_on = false;
    // A5000: the dual-port memory at 0x400000 (CY7C136 pair, 2 K x 16 = 4 KB, mirrored through the window) and its two mailbox interrupts:
    // the master writing 0xFFE / 0xFFF pulls the slave's IRQ0 until the slave reads it, the slave writing 0xFFC / 0xFFD pulls the
    // master's IRQ0 until the master reads it.
    static constexpr uint32_t kDpmSize = 0x1000;
    std::vector<uint8_t> dpm_mem = std::vector<uint8_t>(kDpmSize, 0);
    bool master_int = false, slave_int = false;
    uint64_t slave_due = 0; uint16_t slave_cmd = 0;   // the HLE stand-in for the slave when its firmware is not loaded
    struct Slave;
    std::unique_ptr<Slave> slave;         // A5000 with 0475slv1 loaded: the second SH7043 (IC75) and its SWP30B (IC506)
    void slave_sample();
    // 0x880000: the SPF gate array (IC11, D65636GF "SPF").  On the board:
    //   * PCM1800 A/D converter -> Master SWP30B MELI 0/1 (24-bit signed, 16-bit << 8): feeds PLAY-ADInput (StereoOut, AsgnOut,
    //     Ef1-Ef3, and via MELO 2..7 -> Slave MELI 2..7 -> Ef4-Ef6 on A5000) as well as the REC input bus (m26/m27 -> MELO 0/1,
    //     optionally through Ef1-Ef3 for REC-EFFECT, or StOut for internal resampling).
    //   * Master SWP30B MELO 0/1 -> SPF (top 16 bits, >> 8): decimated by 1 << ((reg[1] >> 8) & 7) into the SPF FIFO (0x880000,
    //     read by both DMAC ch0 and 4-word PIO reads in the DEI0 ISR at 0x172A0A, status 0x880006 bit 1 = FIFO empty, bit 8 = frame
    //     clock) and returned to Master SWP30B MELI 8/9 when REC MONITOR is unmuted (reg[2] bit 4 == 0).
    u16 spf_reg[4] = {};
    bool dbg_spf = std::getenv("A4K_SPF") != nullptr;
    uint64_t spf_words = 0;
    static constexpr unsigned kSpfFifoCap = 128;   // power of 2; 64 stereo frames
    u16 spf_fifo[kSpfFifoCap] = {};       // 16-bit words (L, R, ...) waiting for DMAC ch0 or CPU reads of 0x880000
    unsigned spf_head = 0, spf_len = 0;
    unsigned spf_div_cnt = 0;             // decimation counter for reg[1] bits 8..10 (44.1k / 22k / 11k / 5k)
    std::deque<int16_t> ain;              // the A/D converter's frames waiting (L R ...), oldest first
    bool ain_primed = false;              // a short lead is queued before the first frame goes in (see audio_input)
    int16_t ain_last[2] = {};             // the last pair: an empty queue lets it die away instead of a click
    void ad_in_frame()
    {
        int16_t s[2];                     // (the converter runs all the time: a frame is used up whether anything records it or not)
        if (ain.size() >= 2) { s[0] = ain[0]; s[1] = ain[1]; ain.pop_front(); ain.pop_front(); ain_last[0] = s[0]; ain_last[1] = s[1]; }
        else {
            ain_primed = false;
            for (int c = 0; c < 2; c++) s[c] = ain_last[c] = int16_t(ain_last[c] * 7 / 8);
        }
        swp.set_meli(0, int32_t(s[0]) << 8);
        swp.set_meli(1, int32_t(s[1]) << 8);
    }
    void spf_frame()
    {
        auto clamp16 = [](int32_t v) -> int16_t { return int16_t(std::clamp<int32_t>(v, -32768, 32767)); };
        const int16_t s[2] = {clamp16(swp.melo_out(0) >> 8), clamp16(swp.melo_out(1) >> 8)};
        const bool mon_on = (spf_reg[2] & 0x0010) == 0;   // reg[2] bit 4: 0 = REC MONITOR pass-through to MELI 8/9, 1 = muted
        swp.set_meli(8, mon_on ? (int32_t(s[0]) << 8) : 0);
        swp.set_meli(9, mon_on ? (int32_t(s[1]) << 8) : 0);
        if (!(spf_reg[2] & 8)) return;    // DMA / FIFO capture off
        const unsigned div = 1u << ((spf_reg[1] >> 8) & 7);
        if ((spf_div_cnt++ % div) == 0) {
            while (spf_len > kSpfFifoCap - 2) { spf_head = (spf_head + 2) & (kSpfFifoCap - 1); spf_len -= 2; }   // keep L/R pair alignment
            spf_fifo[(spf_head + spf_len) & (kSpfFifoCap - 1)] = u16(s[0]);
            spf_fifo[(spf_head + spf_len + 1) & (kSpfFifoCap - 1)] = u16(s[1]);
            spf_len += 2;
        }
        if (spf_len) {
            uint8_t buf[kSpfFifoCap * 2];
            for (unsigned i = 0; i < spf_len; i++) {
                const u16 w = spf_fifo[(spf_head + i) & (kSpfFifoCap - 1)];
                buf[2 * i] = uint8_t(w >> 8);
                buf[2 * i + 1] = uint8_t(w);
            }
            const int moved = fdc_dma(buf, int(spf_len * 2), true, 0x00880000);
            if (moved > 0) {
                const unsigned popped = unsigned(moved / 2);
                spf_head = (spf_head + popped) & (kSpfFifoCap - 1);
                spf_len -= popped;
                spf_words += popped;
            }
        }
    }
    // Cycle at which active SPF DMA (DMAC ch0) reaches TCR == 0, or 0 if inactive; keeps idle_skip from overshooting DEI0.
    uint64_t spf_dma_due(uint64_t now)
    {
        if (!(spf_reg[2] & 8)) return 0;
        const int ch = fdc_dma_channel(true, 0x00880000);
        if (ch < 0) return 0;
        uint32_t tcr = cpu->internal_r32(0xFFFF86C8 + 16 * ch) & 0xFFFFFF;
        if (tcr == 0) tcr = 0x1000000;
        uint64_t frames_left = 1;
        if (spf_len < tcr) {
            const uint64_t pairs = (tcr - spf_len + 1) / 2;
            const uint64_t div = 1ull << ((spf_reg[1] >> 8) & 7);
            const uint64_t rem = spf_div_cnt % div;
            const uint64_t first = rem == 0 ? 1 : (div - rem + 1);
            frames_left = first + (pairs - 1) * div;
        }
        const uint64_t target_f = swp_frames + frames_left;
        const uint64_t q = target_f / Board::kSampleRate, r = target_f % Board::kSampleRate;
        const uint64_t cyc = q * opt.cpu_hz + (r * opt.cpu_hz + Board::kSampleRate - 1) / Board::kSampleRate;
        return std::max(cyc, now + 1);
    }
    void spf_write(int r, u16 v)
    {
        if (r == 2 && ((spf_reg[2] ^ v) & 0x0018)) {
            swp_catch_up();
            if ((spf_reg[2] ^ v) & 8) { spf_head = spf_len = 0; spf_div_cnt = 0; }
        }
        if (r == 1 && ((spf_reg[1] ^ v) & 0x0700)) {
            swp_catch_up();
            spf_div_cnt = 0;
        }
        spf_reg[r] = v;
    }
    u16 spf_read(offs_t a)
    {
        const int r = int(a >> 1) & 3;
        if (r == 0) {
            swp_catch_up();
            if (!spf_len) return 0;
            const u16 v = spf_fifo[spf_head];
            spf_head = (spf_head + 1) & (kSpfFifoCap - 1);
            spf_len--;
            spf_words++;
            return v;
        }
        if (r == 3) {
            swp_catch_up();
            const uint64_t now = cpu->total_cycles();
            const uint64_t half_frames = (now / opt.cpu_hz) * (2 * Board::kSampleRate) + (now % opt.cpu_hz) * (2 * Board::kSampleRate) / opt.cpu_hz;
            const bool frame = (half_frames & 1) != 0;
            return u16((frame ? 0x0100 : 0) | (spf_len == 0 ? 0x0002 : 0));
        }
        return spf_reg[r];
    }
    void set_master_int(bool on) { if (on != master_int) { master_int = on; cpu->execute_set_input(0, on ? 1 : 0); irq_raised++; } }
    uint64_t irq_raised = 0;              // interrupt lines changed outside the CPU's slice (the idle skip waits for the next slice then)
    void set_slave_int(bool on);
    // one access to the DPM from either side (byte offset, size); raises / clears the mailbox interrupts
    void dpm_mailbox(bool from_slave, uint32_t o, int n, bool write)
    {
        for (int i = 0; i < n; i++) {
            const uint32_t b = (o + uint32_t(i)) & (kDpmSize - 1);
            if (b == 0xFFE || b == 0xFFF) { if (!from_slave && write) set_slave_int(true); else if (from_slave && !write) set_slave_int(false); }
            if (b == 0xFFC || b == 0xFFD) { if (from_slave && write) set_master_int(true); else if (!from_slave && !write) set_master_int(false); }
        }
    }
    u32 dpm_read(bool from_slave, uint32_t a, int n, uint32_t pc, uint64_t t)
    {
        const uint32_t o = a & (kDpmSize - 1);
        u32 v = 0;
        for (int i = 0; i < n; i++) v = v << 8 | dpm_mem[(o + uint32_t(i)) & (kDpmSize - 1)];
        dpm_mailbox(from_slave, o, n, false);
        dpm_note(from_slave, a, n, false, v, pc, t);
        return v;
    }
    void dpm_write(bool from_slave, uint32_t a, int n, u32 v, uint32_t pc, uint64_t t)
    {
        const uint32_t o = a & (kDpmSize - 1);
        for (int i = 0; i < n; i++) dpm_mem[(o + uint32_t(i)) & (kDpmSize - 1)] = u8(v >> (8 * (n - 1 - i)));
        dpm_note(from_slave, a, n, true, v, pc, t);
        if (!slave && !from_slave && n == 2 && o == 0xFFE) {   // HLE: answer the master's doorbell; negative values are the master's acks
            if (int16_t(v) >= 0 || int16_t(v) < -16) { slave_cmd = u16(v); slave_due = cpu->total_cycles() + 4000; }
            return;
        }
        dpm_mailbox(from_slave, o, n, true);
    }
    void dpm_note(bool from_slave, uint32_t a, int n, bool wr, u32 v, uint32_t pc, uint64_t t)
    {
        if (dpm_on && dpm.size() < 200000) {
            DpmAccess x; x.cycles = t; x.pc = pc; x.addr = a; x.value = v; x.size = n; x.write = wr; x.slave = from_slave;
            dpm.push_back(x);
        }
    }
    std::vector<DpmAccess> dpm;
    bool svc_on = false;
    std::vector<ServiceCall> svc;
    std::deque<uint32_t> jumps;            // the most recent `jump_limit` branch targets
    uint64_t flash_hash = 0;               // cached FNV-1a of flash (updated by constructor and load_app)
    bool fast_mode = false;                // last set_fast() setting

    explicit Impl(Board *b, const Options &o, bool alloc_wave_ram = true) : self(b), opt(o)
    {
        flash.assign(kFlashSize, 0xFF);
        flash_hash = fnv1a_64(flash.data(), flash.size());
        sram.assign(kSramSize, 0);
        dram.assign(kDramSize, 0);
        iram.assign(kIramSize, 0);

        cpu = &cfg.make<sh7043a_device>(cpu_finder, opt.cpu_hz);
        cpu->device_add_mconfig(cfg);
        machine.set_clock_hz(opt.cpu_hz);
        for (auto &d : cfg.m_devices) d->set_machine(&machine);

        if (!opt.eeprom_path.empty()) {
            if (FILE *f = open_eeprom_read(opt.eeprom_path)) {
                const size_t n = std::fread(eeprom.data().data(), 1, eeprom.data().size(), f);
                (void)n;
                std::fclose(f);
            }
        }
        // FDC sector data: the DMAC channel with external request whose source (read) or destination (write) is the FDC data register
        fdc.dma = [this](uint8_t *buf, int n, bool to_mem) -> int { return fdc_dma(buf, n, to_mem); };
        spc.dma = [this](uint8_t *buf, int n, bool to_mem) -> int { return fdc_dma(buf, n, to_mem, 0x00800021); };
        spc.trace = dbg_scsi;
        fdc.dma_left = [this]() -> long { const int ch = fdc_dma_channel(fdc_dma_dir); return ch < 0 ? 0 : long(cpu->internal_r32(0xFFFF86C8 + 16 * ch) & 0xFFFFFF); };
        // port E: the master's levels go to the EEPROM; the line reads back as the wired AND of master and EEPROM
        cpu->read_porte().set([this]() -> u16 {
            const bool sda = pe_sda_master && eeprom.sda_out();
            // bit 2 is polled low before every LCD command (0x127190): read as ready.  The rest are unknown inputs: high.
            return u16(0xFFFF & ~pe_sda & ~0x0004 ) | (sda ? pe_sda : 0);
        });
        // Port F (0xFFFF83B3) = the interrupt source lines behind IRQ1, active low; the IRQ1 handler 0x44EC6 dispatches on them: bit 4 -> FDC (0x18C45A)
        // MIDI OUT: SCI1's transmit line, one call per bit (start, 8 data bits LSB first, stop): the bytes are put back together here
        cpu->write_sci_tx<1>().set([this](int st) {
            if (tx_bit < 0) { if (!st) { tx_bit = 0; tx_acc = 0; } return; }
            tx_acc |= u8((st & 1) << tx_bit);
            if (++tx_bit == 8) { if (midi_out.size() < (1u << 22)) midi_out.push_back(char(tx_acc)); tx_bit = -1; }
        });
        cpu->read_portf().set([this]() -> u16 { return u16(0xFFFF & ~(fdc.irq() ? 0x0010 : 0) & ~(spc.irq() ? 0x0080 : 0)); });
        cpu->write_porte().set([this](offs_t, u16 data, u16 ddr) {
            const bool scl = (ddr & pe_scl) ? (data & pe_scl) != 0 : true;
            pe_sda_master = (ddr & pe_sda) ? (data & pe_sda) != 0 : true;
            eeprom.master(scl, pe_sda_master);
        });

        // SWP30B wave memory: 4 MB on the board plus SIMM pairs (2 x 4/8/16/32 MB); with 128 MB of SIMMs the on-board 4 MB is unused.
        // The firmware keeps it as one block that ends at the top of the 25-bit word space (its free list starts at word 0x1F00000
        // with no SIMMs and at 0x0F00000 with 64 MB of SIMMs), so it is modelled flat and top-aligned; the SMI (0x980000) is not.
        {
            const unsigned simm = opt.sample_ram_mb >= 128 ? 128 : opt.sample_ram_mb >= 64 ? 64 : opt.sample_ram_mb >= 32 ? 32
                                : opt.sample_ram_mb >= 16 ? 16 : opt.sample_ram_mb >= 8 ? 8 : 0;
            const unsigned total = simm == 128 ? 128 : simm + 4;
            swp.set_wave_rom(nullptr, 0);
            if (alloc_wave_ram) {
                wave_ram.assign(size_t(total) << 20, 0);
                swp.set_sample_ram_at(wave_ram.data(), u32(0x2000000 - (wave_ram.size() >> 2)), wave_ram.size());
            }
            swp.set_a4000_wave_port(true);
        }
        sintab.resize(0x8000);            // quarter-wave sine for the LFOs: RS7007's stand-in (the chip's own table is not dumped)
        for (size_t i = 0; i < sintab.size(); i++)
            sintab[i] = u16(std::min(65535.0, std::round(0x8000 + std::sin((double(i) + 0.5) / 0x8000 * 3.14159265358979323846 / 2.0) * 0x7FFF)));
        swp.set_sintab(sintab.data(), sintab.size());

        build_bus();
        cpu->set_program_bus(&bus);
        // MIDI IN lines idle high
        cpu->sci_rx_w<0>(1);
        cpu->sci_rx_w<1>(1);

        // Only configure process-wide JIT env var on primary board construction (never during staged load_state()).
        if (alloc_wave_ram && !opt.jit) {
#if defined(_WIN32)
            _putenv_s("SMU2000_SH2_JIT", "0");
#else
            setenv("SMU2000_SH2_JIT", "0", 1);
#endif
        }
        // the addresses pc_hook acts on (with no tracing on): the rest of the instructions skip the call
        hook_filter.assign(0x400000 >> 7, 0);
        for (uint32_t a : {kDlyTsk, kConsoleGetc, kConsolePutc, 0x0004317Eu, 0x00042F4Au}) hook_filter[a >> 7] |= uint8_t(1u << ((a >> 4) & 7));
        cpu->set_pc_hook(&Impl::pc_hook_thunk, this, hook_filter.data());
    }

    ~Impl();

    static void pc_hook_thunk(void *ctx, unsigned pc) { static_cast<Impl *>(ctx)->pc_hook(pc); }
    static void slave_hook_thunk(void *ctx, unsigned pc) { static_cast<Impl *>(ctx)->slave_hook(pc); }

    void pc_hook(unsigned pc)
    {
        // the kernel's idle loop reached (its branch, after the poll has run with interrupts on): stop the slice here, so that
        // run_cycles skips the wait instead of running it (see in_idle)
        if (pc == 0x0004317E && opt.idle_skip && idle_loop != 0 && in_idle()) { cpu->abort_timeslice(); return; }
        for (uint32_t t : trace_pcs)
            if (pc == t) {
                auto *c = cpu;
                std::fprintf(stderr, "pc %08X  r0=%08X r1=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X pr=%08X t=%.3f ms\n", pc, c->gpr(0), c->gpr(1), c->gpr(4), c->gpr(5), c->gpr(6), c->gpr(7), c->gpr(8), c->pr(), c->total_cycles() * 1000.0 / opt.cpu_hz);
            }
        if (prof_on) {   // A4K_PROF_CYC: weighted by machine cycles (bus waits count) instead of by instructions
            static const bool by_cycles = std::getenv("A4K_PROF_CYC") != nullptr, fine = std::getenv("A4K_PROF_FINE") != nullptr;
            const uint64_t now = cpu->total_cycles();
            if (by_cycles) {
                const double ms = now * 1000.0 / opt.cpu_hz;
                if (ms >= prof_from && ms < prof_to && prof_last) prof[prof_last_pc & (fine ? ~0x1u : ~0xFFu)] += now - prof_last;
                prof_last = now; prof_last_pc = pc;
            } else if ((++prof_tick & 63) == 0) {
                const double ms = now * 1000.0 / opt.cpu_hz;
                if (ms >= prof_from && ms < prof_to) prof[pc & (fine ? ~0x1u : ~0xFFu)]++;
            }
        }
        if (pc == kDlyTsk && opt.fast_floppy && !cpu->in_delay_slot()) {
            const uint32_t ret = cpu->pr();
            for (uint32_t r : kFdcSleepReturns)
                if (ret == r) { cpu->set_gpr(0, 0); cpu->set_pc(ret); fdc_sleeps_skipped++; return; }
        }
        if (pc == kConsoleGetc && monitor_active && !cpu->in_delay_slot()) {
            // first entry from gets(): remember where getchar returns to; re-entries come from our own dly_tsk detour below
            if (cpu->pr() != kConsoleGetc) monitor_ret = cpu->pr();
            const uint64_t now = cpu->total_cycles();
            if (!monitor_in.empty() && monitor_in.front().first <= now) {
                cpu->set_gpr(0, u8(monitor_in.front().second)); monitor_in.erase(monitor_in.begin());
                cpu->set_pc(monitor_ret);
            } else {   // nothing due: sleep 10 ticks in the kernel (dly_tsk stub 0x412C0), then come back here
                cpu->set_gpr(4, 10); cpu->set_pr(kConsoleGetc); cpu->set_pc(0x000412C0);
            }
            return;
        }
        if (pc == kConsolePutc) {
            console_char();
            // with the firmware's console on (DIP bit 3) the real path queues the character for the SIO task and waits; return at once instead
            if (opt.console_hle && !cpu->in_delay_slot()) { cpu->set_gpr(0, 0); cpu->set_pc(cpu->pr()); }
        }
        if (svc_on && pc >= 0x40F10 && pc <= 0x412D8 && svc.size() < 200000) {
            for (const auto &st : kSvcStubs)
                if (st.addr == pc) {
                    ServiceCall c;
                    c.cycles = cpu->total_cycles(); c.code = st.code;
                    c.r4 = cpu->gpr(4); c.r5 = cpu->gpr(5); c.r6 = cpu->gpr(6); c.r7 = cpu->gpr(7); c.pr = cpu->pr();
                    svc.push_back(c);
                    break;
                }
        }
        if (jump_limit && self->console_.size() >= jump_after) {
            bool skip = false;
            for (const auto &r : jump_ignore) if (pc >= r.first && pc <= r.second) { skip = true; break; }
            if (!skip && pc != last_pc + 2 && (jumps.empty() || jumps.back() != pc)) {
                jumps.push_back(pc);
                if (jumps.size() > jump_limit) jumps.pop_front();
            }
            last_pc = pc;
        }
    }

    void slave_hook(unsigned pc);
    void console_char()
    {
        // the firmware's own gate: nothing is sent unless main() set the console flag
        if (!opt.console_ignore_gate && bus.read_word(kConsoleFlag) == 0) return;
        const char c = char(cpu->gpr(4) & 0xFF);
        if (c == '\r') return;
        self->console_.push_back(c);
        if (opt.console_to_stdout) { std::fputc(c, stdout); if (c == '\n') std::fflush(stdout); }
    }

    void note_unmapped(uint32_t a, bool write)
    {
        auto &u = self->unmapped_[a & ~0xFFu];
        if (!u.reads && !u.writes) {
            u.pc = cpu->pc(); u.first_addr = a; u.first_write = write;
        }
        (write ? u.writes : u.reads)++;
    }

    void build_bus()
    {
        // The hot read-only region has to start at 0 and the first writable region is the hot RAM: flash, then DRAM first.
        bus.add_region(0x000000, kFlashSize - 1, flash.data(), false);
        uint32_t wa = 0, wn = 0;   // A4K_WATCH=addr,len (hex): log every CPU write into that DRAM range (the 256-byte page around it goes through a device)
        if (const char *e = std::getenv("A4K_WATCH")) std::sscanf(e, "%x,%x", &wa, &wn);
        if (wn && wa >= kDramBase && wa + wn <= kDramBase + kDramSize) {
            const uint32_t lo = wa & ~0xFFu, hi = ((wa + wn + 0xFF) & ~0xFFu) - 1;
            bus.add_region(kDramBase, lo - 1, dram.data(), true);
            mem_bus::device d;
            d.start = lo; d.end = hi;
            auto hit = [this, wa, wn](offs_t a, int n, uint32_t v) {
                if (a + n > wa && a < wa + wn)
                    std::fprintf(stderr, "watch W%d %08X <- %0*X pc=%08X pr=%08X t=%.3f ms\n", n * 8, unsigned(a), n * 2, v, cpu->pc(), cpu->pr(), cpu->total_cycles() * 1000.0 / opt.cpu_hz);
            };
            d.r8  = [this](offs_t a) -> u8 { return dram[a - kDramBase]; };
            d.r16 = [this](offs_t a) -> u16 { const u8 *p = &dram[a - kDramBase]; return u16(p[0] << 8 | p[1]); };
            d.r32 = [this](offs_t a) -> u32 { const u8 *p = &dram[a - kDramBase]; return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; };
            d.w8  = [this, hit](offs_t a, u8 v) { hit(a, 1, v); dram[a - kDramBase] = v; };
            d.w16 = [this, hit](offs_t a, u16 v) { hit(a, 2, v); u8 *p = &dram[a - kDramBase]; p[0] = u8(v >> 8); p[1] = u8(v); };
            d.w32 = [this, hit](offs_t a, u32 v) { hit(a, 4, v); u8 *p = &dram[a - kDramBase]; p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v); };
            bus.add_device(d);
            bus.add_region(hi + 1, kDramBase + kDramSize - 1, dram.data() + (hi + 1 - kDramBase), true);
        } else
            bus.add_region(kDramBase, kDramBase + kDramSize - 1, dram.data(), true);
        if (opt.a5000) {   // 0x400000: the dual-port memory shared with the slave (the boot probe at 0x4054C reads it back: "init DPM", model = A5000)
            mem_bus::device d;
            d.start = kSramBase; d.end = kSramBase + kSramSize - 1;
            d.r8  = [this](offs_t a) { return u8(dpm_read(false, a, 1, cpu->pc(), cpu->total_cycles())); };
            d.r16 = [this](offs_t a) { return u16(dpm_read(false, a, 2, cpu->pc(), cpu->total_cycles())); };
            d.r32 = [this](offs_t a) { return dpm_read(false, a, 4, cpu->pc(), cpu->total_cycles()); };
            d.w8  = [this](offs_t a, u8 v)  { dpm_write(false, a, 1, v, cpu->pc(), cpu->total_cycles()); };
            d.w16 = [this](offs_t a, u16 v) { dpm_write(false, a, 2, v, cpu->pc(), cpu->total_cycles()); };
            d.w32 = [this](offs_t a, u32 v) { dpm_write(false, a, 4, v, cpu->pc(), cpu->total_cycles()); };
            bus.add_device(d);
        }
        bus.add_region(kIramBase, kIramBase + kIramSize - 1, iram.data(), true);

        {   // SH7043A on-chip registers
            mem_bus::device d;
            d.start = 0xFFFF8000; d.end = 0xFFFF9FFF;
            d.r8  = [this](offs_t a) { return cpu->internal_r8(a); };
            d.r16 = [this](offs_t a) { return cpu->internal_r16(a); };
            d.r32 = [this](offs_t a) { return cpu->internal_r32(a); };
            d.w8  = [this](offs_t a, u8 v)  { cpu->internal_w8(a, v); };
            d.w16 = [this](offs_t a, u16 v) { cpu->internal_w16(a, v); };
            d.w32 = [this](offs_t a, u32 v) { cpu->internal_w32(a, v); };
            bus.add_device(d);
        }
        {   // 0x800000: MB89352 SCSI controller, register n at 0x800001 + 2n (src/mb89352.hpp).  The boot probe at 0x4063A is its BDID register
            // (write the id n, read back 1 << n) - the flag at 0x01728E1A says "SCSI present".
            mem_bus::device d;
            d.start = 0x800000; d.end = 0x80002F;   // 0x800021: the DMA data port (DACK cycles reach DREG)
            d.r8  = [this](offs_t a) -> u8 { const u8 v = (a & 1) ? spc.read(a >= 0x800020 ? 10 : int((a >> 1) & 15)) : u8(0xFF); if (dbg_scsi && (a & 1)) fprintf(stderr, "spc r%X -> %02x pc=%x t=%.3f\n", unsigned((a >> 1) & 15), v, cpu->pc(), cpu->total_cycles() / 28000.0); irq1_update(); return v; };
            d.r16 = [this](offs_t a) -> u16 { return u16(0xFF00 | spc.read(int((a >> 1) & 15))); };
            d.w8  = [this](offs_t a, u8 v) { if (a & 1) spc_write(a >= 0x800020 ? 10 : int((a >> 1) & 15), v); };
            d.w16 = [this](offs_t a, u16 v) { spc_write(int((a >> 1) & 15), u8(v)); };
            bus.add_device(d);
        }
        {
            mem_bus::device d;
            d.start = 0x880000; d.end = 0x88000F;
            d.r16 = [this](offs_t a) { return spf_read(a); };
            d.r8  = [this](offs_t a) { const u16 v = spf_read(a); return u8((a & 1) ? v : v >> 8); };
            d.w16 = [this](offs_t a, u16 v) { spf_write(int((a >> 1) & 3), v); if (dbg_spf) fprintf(stderr, "spf w%X %04x pc=%x\n", unsigned(a & 0xF), v, cpu->pc()); };
            d.w8  = [this](offs_t a, u8 v) { const int r = int((a >> 1) & 3); const u16 cur = spf_reg[r]; spf_write(r, (a & 1) ? u16((cur & 0xFF00) | v) : u16((cur & 0xFF) | v << 8)); };
            bus.add_device(d);
        }
        {   // 0x900000: SCSI controller window (MB87034 [?]); a byte register file for now
            mem_bus::device d;
            d.start = 0x900000; d.end = 0x9000FF;
            d.r8 = [this](offs_t a) { const u8 v = scsi_regs[a & 0xFF]; if (dbg_scsi) fprintf(stderr, "scsi R %02x -> %02x pc=%x t=%.3f\n", unsigned(a & 0xFF), v, cpu->pc(), cpu->total_cycles() / 28000.0); return v; };
            d.w8 = [this](offs_t a, u8 v) { if (dbg_scsi) fprintf(stderr, "scsi W %02x <- %02x pc=%x t=%.3f\n", unsigned(a & 0xFF), v, cpu->pc(), cpu->total_cycles() / 28000.0); scsi_regs[a & 0xFF] = v; };
            bus.add_device(d);
        }
        {   // 0xC80000 / 0xD00000: IDE (ATAPI CD-ROM) interface, registers at 2-byte steps: 0xC80000 + 2n = command block (n = 1 error, 4 / 5 byte count,
            // 6 drive / head, 7 status / command), 0xD0000C = alternate status.  No drive is attached: an empty bus reads 0xFF.
            for (uint32_t base : {0xC80000u, 0xD00000u}) {
                mem_bus::device d;
                d.start = base; d.end = base + 0xFFFF;
                d.r8  = [this](offs_t a) -> u8 { if (dbg_scsi) fprintf(stderr, "spc R8 %06x pc=%x t=%.3f\n", unsigned(a), cpu->pc(), cpu->total_cycles() / 28000.0); return 0xFF; };
                d.r16 = [this](offs_t a) -> u16 { if (dbg_scsi) fprintf(stderr, "spc R16 %06x pc=%x t=%.3f\n", unsigned(a), cpu->pc(), cpu->total_cycles() / 28000.0); return 0xFFFF; };
                d.w8  = [this](offs_t a, u8 v) { if (dbg_scsi) fprintf(stderr, "spc W8 %06x <- %02x pc=%x t=%.3f\n", unsigned(a), v, cpu->pc(), cpu->total_cycles() / 28000.0); };
                d.w16 = [this](offs_t a, u16 v) { if (dbg_scsi) fprintf(stderr, "spc W16 %06x <- %04x pc=%x t=%.3f\n", unsigned(a), v, cpu->pc(), cpu->total_cycles() / 28000.0); };
                bus.add_device(d);
            }
        }
        {   // 0xD80000: the SWP30B, 16-bit registers (8 KB window, mirrored)
            mem_bus::device d;
            d.start = 0xD80000; d.end = 0xD8FFFF;
            d.r16 = [this](offs_t a) -> u16 {
                swp_catch_up();
                const u16 v = swp.read16(offs_t((a & 0x1FFF) >> 1));
                if (dbg_swp) fprintf(stderr, "swp R16 %06x -> %04x pc=%x t=%.1f\n", unsigned(a), v, cpu->pc(), cpu->total_cycles() / 28000.0);
                return v;
            };
            d.r8  = [this](offs_t a) -> u8 { swp_catch_up(); const u16 v = swp.read16(offs_t((a & 0x1FFF) >> 1)); return u8((a & 1) ? v : v >> 8); };
            d.w16 = [this](offs_t a, u16 v) {
                if (dbg_swp) fprintf(stderr, "swp W16 %06x <- %04x pc=%x t=%.1f\n", unsigned(a), v, cpu->pc(), cpu->total_cycles() / 28000.0);
                swp_catch_up();
                swp.write16(offs_t((a & 0x1FFF) >> 1), v);
            };
            d.w8  = [this](offs_t a, u8 v) { if (dbg_swp) fprintf(stderr, "swp W8 %06x <- %02x pc=%x\n", unsigned(a), v, cpu->pc()); };
            bus.add_device(d);
        }
        {   // 0xE00000: floppy controller (uPD765 family [?]): 0xE00001 main status (bit 7 RQM, 6 DIO, 4 busy), 0xE00003 data, 0xE00005 input register (bit 0: probed by 0x18C40C, 0 = continue the FDC init)
            mem_bus::device d;
            d.start = 0xE00000; d.end = 0xE0000F;
            d.r8 = [this](offs_t a) -> u8 { switch (a & 0xF) { case 1: return fdc.msr(); case 3: { const u8 r = fdc.read(); if (dbg_fdc) fprintf(stderr, "fdc R %02x pc=%x t=%.1f\n", r, cpu->pc(), cpu->total_cycles() / 28000.0); fdc_irq(); return r; } case 5: { static const bool t5 = std::getenv("A4K_FDC5") != nullptr; const u8 r5 = u8((fdc.irq() ? 0x40 : 0) | (fdc.motor_on() ? 0x01 : 0)); if (t5) fprintf(stderr, "fdc5 R %02x pc=%x t=%.1f\n", r5, cpu->pc(), cpu->total_cycles() / 28000.0); return r5; } /* bit 0: motor running, read by motor_on() at 0x18C40C */ default: return 0; } };
            d.w8 = [this](offs_t a, u8 v) { if ((a & 0xF) == 1) { fdc.control_w(v); if (dbg_fdc) fprintf(stderr, "fdc CTL %02x pc=%x t=%.1f\n", v, cpu->pc(), cpu->total_cycles() / 28000.0); } if ((a & 0xF) == 3) { if (dbg_fdc) fprintf(stderr, "fdc W %02x pc=%x t=%.1f\n", v, cpu->pc(), cpu->total_cycles() / 28000.0); fdc.write(v); fdc_irq(); } };
            bus.add_device(d);
        }
        {   // 0xA00000: front-panel inputs [V from 0x128400..0x128640]
            //   0xA00000 key rows, active low: the row is chosen by port E bit 4 (row 0) / bit 5 (row 1) driven low, else row 2 (0x1283xx)
            //   0xA00001 / 0xA00003 encoder events: per encoder two bits (changed, direction); 0xA00001 = encoders 1-4 (bit 2n, 2n+1), 0xA00003 = encoder 5.
            //   The firmware clears the latches by writing 0 to 0xA00001.
            mem_bus::device d;
            d.start = 0xA00000; d.end = 0xA0000F;
            d.r8 = [this](offs_t a) -> u8 {
                switch (a & 0xF) {
                case 0: { const u16 pe = cpu->internal_r16(0xFFFF83B0); const int row = !(pe & 0x10) ? 0 : !(pe & 0x20) ? 1 : 2; return u8(~key_rows[row]); }
                case 1: return enc_lo;
                case 3: return enc_hi;
                default: return 0xFF;
                }
            };
            d.w8 = [this](offs_t a, u8) { if ((a & 0xF) == 1) { enc_lo = 0; enc_hi = 0; } };
            bus.add_device(d);
        }
        // 0xA80000 (3), 0xB80000 / 0xF00000 / 0x600000 (word writes): output latches, traced (0xB80000: the key LEDs).  0xF00000 is
        // IC51 (SN74HC273, clock HDCNTR, /CLR = RES), its D8..D15: 1Q SPFMUTE (bit 8, the output mute: set_output_mutes), 2Q DIRCCK,
        // 3Q DIRCLD, 4Q DITCNTR, 5Q DITCLD, 6Q DITCIN, 7Q GAINSEL, 8Q /DEND (bit 15) - the digital I/O's serial control lines.
        {
            for (uint32_t base : {0xA80000u, 0xB80000u, 0xF00000u, 0x600000u}) {
                mem_bus::device d;
                d.start = base; d.end = base + 0xF;
                d.r8 = [](offs_t) -> u8 { return 0xFF; };
                d.w8 = [this](offs_t a, u8 v) { if (dbg_pnl) fprintf(stderr, "pnl W %06x <- %02x pc=%x\n", a, v, cpu->pc()); };
                d.w16 = [this](offs_t a, u16 v) {
                    if (((a >> 20) & 15) == 0xF && ((v ^ led_latch[0xF]) & 0x0100) && mutes) swp_catch_up();   // (SPFMUTE from this frame on)
                    led_latch[(a >> 20) & 15] = v; if (dbg_pnl) fprintf(stderr, "pnl W16 %06x <- %04x pc=%x t=%.3fms\n", a, v, cpu->pc(), cpu->total_cycles() * 1000.0 / opt.cpu_hz); };
                bus.add_device(d);
            }
        }
        {   // 0xF80003: mode / jumper byte read by 0x170870
            mem_bus::device d;
            d.start = 0xF80000; d.end = 0xF8000F;
            d.r8 = [this](offs_t a) { return u8((a & 0xF) == 3 ? opt.dip : 0); };
            d.w8 = [](offs_t, u8) {};
            bus.add_device(d);
        }
        {   // SED1335 LCD: A0 = address bit 1.  A0 = 0 (..01): status read / data write; A0 = 1 (..03): data read / command write
            mem_bus::device d;
            d.start = 0xE80000; d.end = 0xE8000F;
            d.r8 = [this](offs_t a) -> u8 { return (a & 3) == 1 ? lcd.read_status() : (a & 3) == 3 ? lcd.read_data() : 0; };
            d.w8 = [this](offs_t a, u8 v) { if ((a & 3) == 1) lcd.write_data(v); else if ((a & 3) == 3) lcd.write_command(v); };
            bus.add_device(d);
        }
        {   // everything else: counted by 256-byte page, reads give 0
            mem_bus::device d;
            d.start = 0; d.end = 0xFFFFFFFF;
            d.r8  = [this](offs_t a) { note_unmapped(a, false); return u8(0); };
            d.r16 = [this](offs_t a) { note_unmapped(a, false); return u16(0); };
            d.r32 = [this](offs_t a) { note_unmapped(a, false); return u32(0); };
            d.w8  = [this](offs_t a, u8)  { note_unmapped(a, true); };
            d.w16 = [this](offs_t a, u16) { note_unmapped(a, true); };
            d.w32 = [this](offs_t a, u32) { note_unmapped(a, true); };
            bus.add_device(d);
        }
    }

    void start();

    void reset()
    {
        start();
        overrun = 0;
        spc.reset();
        swp.reset();
        swp_frames = cpu->total_cycles() / opt.cpu_hz * Board::kSampleRate + cpu->total_cycles() % opt.cpu_hz * Board::kSampleRate / opt.cpu_hz;
        audio.clear(); audio_head = 0;
        aux_audio.clear(); aux_head = 0;
        dc_x[0] = dc_x[1] = dc_y[0] = dc_y[1] = 0;
        std::fill(std::begin(aux_dc_x), std::end(aux_dc_x), 0.0);
        std::fill(std::begin(aux_dc_y), std::end(aux_dc_y), 0.0);
        std::fill(std::begin(spf_reg), std::end(spf_reg), u16(0));
        spf_head = spf_len = 0; spf_div_cnt = 0;
        led_latch[0xF] = 0;               // (IC51 cleared by RES)
        mute_dac = mute_shunt = 0;        // RES: the outputs cut, the DACs muted
        for (auto &d : cfg.m_devices) d->device_reset();
        std::fill(dpm_mem.begin(), dpm_mem.end(), 0);
        master_int = slave_int = false; slave_due = 0;
        slave_reset();
    }
    void slave_reset();
    void slave_run_until(uint64_t t);

    static constexpr uint64_t kLockstep = 1024;   // cycles (37 us): the slice each CPU runs before the other one catches up

    // The kernel's idle loop (OS V1.50, 0x43176): with interrupts on (LDC R0,SR) it reads the dispatch-request byte at 0x0151A0F0 until an
    // interrupt handler sets it - nothing else runs.  While the CPU sits there with that byte 0 and the interrupt mask 0, the cycles up to
    // the next event (a timer, the SPC, MIDI in, the slave, a CPU event) change nothing but the cycle count, so they are skipped instead of
    // run.  The firmware is checked for that code first; elsewhere the loop is run as before.
    int idle_loop = -1;                   // -1 not checked yet, 0 not this firmware, 1 the loop above
    bool dbg_idle = std::getenv("A4K_IDLE_LOG") != nullptr; uint64_t idle_why[5] = {};
    uint64_t idle_skipped = 0, idle_skips = 0, idle_primes = 0, slices = 0, tmr_events = 0, ev_events = 0;   // (for the log)
    bool in_idle()
    {
        const uint32_t pc = cpu->pc();
        if (pc < 0x00043178 || pc > 0x0004317E || cpu->in_delay_slot() || ((cpu->sr() >> 4) & 0xF)) return false;
        if (idle_loop < 0)
            idle_loop = bus.read_word(0x00043176) == 0x400E && bus.read_word(0x00043178) == 0xDC06 && bus.read_word(0x0004317A) == 0x84C8 &&
                        bus.read_word(0x0004317C) == 0x8800 && bus.read_word(0x0004317E) == 0x89FB && bus.read_dword(0x00043194) == 0x0151A0E8;
        return idle_loop == 1 && dram[0x0151A0F0 - kDramBase] == 0;
    }

    void run_cycles(uint64_t n)
    {
        update_hook_filter();
        if (overrun >= n) { overrun -= n; return; }
        n -= overrun;
        overrun = 0;
        int idle = 0;
        bool idle_ok = false;             // the last slice ran and ended in the idle loop: no interrupt was waiting to be taken
        while (n) {
            const uint64_t now = cpu->total_cycles();
            machine.set_cycles(now);
            const uint64_t tmr = machine.next_timer_cycles();
            if (tmr <= now) { tmr_events++; machine.run_timers(now); machine.set_cycles(now); idle_ok = false; continue; }
            if (slave_due && now >= slave_due) {
                slave_due = 0;
                u16 reply = slave_cmd;
                if (slave_cmd == 0x080D) {      // "read versions": the master then reads 4 bytes at 0x710 and 0x714 (printed as SLV:V%.1s.%.3s); the values are placeholders
                    static const char v1[4] = {' ', '1', ' ', ' '}, v2[4] = {'0', '0', '0', ' '};
                    std::memcpy(&dpm_mem[0x710], v1, 4); std::memcpy(&dpm_mem[0x714], v2, 4);
                    reply = 0x080E;
                }
                else if (slave_cmd == 0x8042) reply = 0xFFFB;    // -5 = flag 16 mask 4 (what 0x13065E waits for after 0x8042)
                else reply = 0xFFF8;            // other commands: "done" (-8 = event flag 16 mask 0x10, which 0x13065E waits for after 0x100B)
                dpm_mem[0xFFC] = u8(reply >> 8); dpm_mem[0xFFD] = u8(reply);
                set_master_int(true); if (dbg_slave) fprintf(stderr, "slave fire cmd=%04x now=%llu pc=%08x\n", slave_cmd, (unsigned long long)now, cpu->pc());
                idle_ok = false;
                continue;
            }
            if (spc.next_event(now) && now >= spc.next_event(now)) { spc.tick(now); irq1_update(); idle_ok = false; if (!spc.next_event(now) || spc.next_event(now) > now) continue; }
            for (int port = 0; port < 2; port++)   // one byte per 10 bit times at 31,250 baud
                if (serial_pos[port] < serial_in[port].size() && now >= serial_next[port]) {
                    auto *sci = serial_target(port);
                    if (sci && sci->rx_can_accept()) {
                        idle_ok = false;
                        sci->receive_byte(u8(serial_in[port][serial_pos[port]++]));
                        if (serial_pos[port] == serial_in[port].size()) { serial_in[port].clear(); serial_pos[port] = 0; }
                    }
                    serial_next[port] = now + opt.cpu_hz / (3125 * midi_in_speed);
                }
            const uint64_t ev = cpu->event_cycles();
            if (ev && now >= ev) {
                idle_ok = false; ev_events++;
                cpu->event_tick();
                if (cpu->event_cycles() == ev && ++idle > 2) break;
                continue;
            }
            idle = 0;
            uint64_t chunk = n;
            if (slave && chunk > kLockstep) chunk = kLockstep;   // the two CPUs take turns in short slices
            if (slave_due && slave_due - now < chunk) chunk = slave_due - now;
            if (spc.next_event(now) && spc.next_event(now) > now && spc.next_event(now) - now < chunk) chunk = spc.next_event(now) - now;
            for (int port = 0; port < 2; port++)
                if (serial_pos[port] < serial_in[port].size() && serial_next[port] > now && serial_next[port] - now < chunk) chunk = serial_next[port] - now;
            if (ev && ev - now < chunk) chunk = ev - now;
            if (tmr != ~uint64_t(0) && tmr - now < chunk) chunk = tmr - now;
            if (const uint64_t sd = spf_dma_due(now); sd && sd - now < chunk) chunk = sd - now;
            const uint64_t irq_before = irq_raised;
            int done;
            if (opt.idle_skip && in_idle()) {
                if (idle_ok) { cpu->skip_cycles(chunk); idle_skipped += chunk; idle_skips++; done = int(chunk); }
                else { if (chunk > 64) chunk = 64; idle_primes++; done = cpu->run_cycles(int(chunk)); }   // (a waiting interrupt is taken in here)
            } else { slices++; done = cpu->run_cycles(int(chunk)); }
            idle_ok = opt.idle_skip && done > 0 && in_idle();
            if (dbg_idle && !idle_ok) {
                const uint32_t pc = cpu->pc();
                if (pc >= 0x43176 && pc <= 0x43180) idle_why[((cpu->sr() >> 4) & 0xF) ? 1 : dram[0x0151A0F0 - kDramBase] ? 2 : cpu->in_delay_slot() ? 3 : 4]++;
                else idle_why[0]++;
            }
            if (done <= 0) {
                if (cpu->event_cycles() == ev) break;
                continue;
            }
            lcd.tick(uint64_t(done) * 1000000000ull / opt.cpu_hz);
            if (slave) slave_run_until(cpu->total_cycles());
            swp_catch_up();
            if (irq_raised != irq_before) idle_ok = false;   // (an interrupt raised by the slave, a DMA end in the catch-up ...: taken first)
            if (uint64_t(done) >= n) { overrun += uint64_t(done) - n; n = 0; }
            else n -= uint64_t(done);
        }
    }
};

// ---- the A5000's slave processor ---------------------------------------------------------------------------------------
// A second SH7043 (IC75) with its own flash (IC61/62, 0475slv1.pgm at 0x40000), DRAM (IC65/66) and SWP30B (IC506).  Its map, from the
// slave firmware V1.50 (docs/FINDINGS.md section 16):
//   0x000000 flash            0x400000 DPM (shared with the master)       0x900011 + 2n  16550-type UART (debug board; probed at 0x404EE)
//   0x980000 SMI [?]          0xD80000 SWP30B                              0xF80003 DIP byte, 0xF80007 LED latch (12..15: LED2 on / off [?])
//   0x1000000 DRAM
struct Board::Impl::Slave {
    Impl &m;
    machine_config cfg;
    running_machine machine;
    required_device<sh7043a_device> cpu_finder;
    sh7043a_device *cpu = nullptr;
    mem_bus bus;
    std::vector<uint8_t> flash, dram, iram;
    swp30_device swp;
    uint8_t uart[8] = {};
    std::string tty;                      // what the slave printed on its debug UART
    uint8_t led = 0;
    std::map<uint32_t, Board::Unmapped> unmapped;
    std::vector<uint32_t> trace_pcs;      // A4K_STRACEPC=hex,...
    bool tty_stderr = std::getenv("A4K_SLAVE_TTY") != nullptr;
    uint64_t flash_hash = 0;

    explicit Slave(Impl &mm) : m(mm)
    {
        flash.assign(kFlashSize, 0xFF);
        flash_hash = fnv1a_64(flash.data(), flash.size());
        dram.assign(kDramSize, 0);
        iram.assign(kIramSize, 0);
        cpu = &cfg.make<sh7043a_device>(cpu_finder, m.opt.cpu_hz);
        cpu->device_add_mconfig(cfg);
        machine.set_clock_hz(m.opt.cpu_hz);
        for (auto &d : cfg.m_devices) d->set_machine(&machine);
        // the same sample memory as the master's chip (one SIMM bank on the wave bus [?])
        swp.set_wave_rom(nullptr, 0);
        if (!m.wave_ram.empty())
            swp.set_sample_ram_at(m.wave_ram.data(), u32(0x2000000 - (m.wave_ram.size() >> 2)), m.wave_ram.size());
        swp.set_a4000_wave_port(true);
        swp.set_sintab(m.sintab.data(), m.sintab.size());
        build_bus();
        cpu->set_program_bus(&bus);
        cpu->sci_rx_w<0>(1);
        cpu->sci_rx_w<1>(1);
        cpu->set_pc_hook(&Impl::slave_hook_thunk, &m, nullptr);
        if (const char *e = std::getenv("A4K_STRACEPC"))
            for (const char *q = e; *q;) { char *end; const unsigned long v = std::strtoul(q, &end, 16); if (end == q) break; trace_pcs.push_back(uint32_t(v)); q = *end ? end + 1 : end; }
    }

    void note_unmapped(uint32_t a, bool write)
    {
        auto &u = unmapped[a & ~0xFFu];
        if (!u.reads && !u.writes) { u.pc = cpu->pc(); u.first_addr = a; u.first_write = write; }
        (write ? u.writes : u.reads)++;
    }

    // 16550 registers at 0x900011 + 2n: 0 RBR / THR, 1 IER, 2 IIR, 3 LCR, 4 MCR, 5 LSR.  Without Options::slave_uart nothing answers (the
    // board has no debug UART fitted) and the probe at 0x404EE fails.
    // Transmission is immediate; the transmitter-empty interrupt (IER bit 1, IIR 0x02) is pending after each byte and when it gets enabled,
    // and reading IIR takes it.  The slave's print task (0x434C0) writes a byte, enables the interrupt and sleeps until IRQ3 (vector 67).
    bool thre = true;
    void uart_irq() { cpu->execute_set_input(3, ((uart[1] & 2) && thre) ? 1 : 0); }
    u8 uart_r(uint32_t a)
    {
        if (!m.opt.slave_uart || !(a & 1)) return 0xFF;
        const int n = int((a - 0x900011) >> 1) & 7;
        switch (n) {
        case 0: return (uart[3] & 0x80) ? uart[0] : 0;
        case 1: return (uart[3] & 0x80) ? uart[6] : uart[1];
        case 2: { const bool t = (uart[1] & 2) && thre; if (t) { thre = false; uart_irq(); } return t ? 0x02 : 0x01; }
        case 5: return 0x60;
        default: return uart[n];
        }
    }
    void uart_w(uint32_t a, u8 v)
    {
        if (!m.opt.slave_uart || !(a & 1)) return;
        const int n = int((a - 0x900011) >> 1) & 7;
        if (uart[3] & 0x80) { if (n == 0) uart[0] = v; else if (n == 1) uart[6] = v; else uart[n] = v; return; }   // DLAB: the divisor
        if (n == 0) {
            if (v != '\r') { tty.push_back(char(v)); if (tty_stderr) { std::fputc(v, stderr); } }
            thre = true; uart_irq();
            return;
        }
        if (n == 1) { if ((v & 2) && !(uart[1] & 2)) thre = true; uart[1] = v; uart_irq(); return; }
        uart[n] = v;
    }

    void build_bus()
    {
        bus.add_region(0x000000, kFlashSize - 1, flash.data(), false);
        bus.add_region(kDramBase, kDramBase + kDramSize - 1, dram.data(), true);
        {
            mem_bus::device d;
            d.start = kSramBase; d.end = kSramBase + kSramSize - 1;
            d.r8  = [this](offs_t a) { return u8(m.dpm_read(true, a, 1, cpu->pc(), cpu->total_cycles())); };
            d.r16 = [this](offs_t a) { return u16(m.dpm_read(true, a, 2, cpu->pc(), cpu->total_cycles())); };
            d.r32 = [this](offs_t a) { return m.dpm_read(true, a, 4, cpu->pc(), cpu->total_cycles()); };
            d.w8  = [this](offs_t a, u8 v)  { m.dpm_write(true, a, 1, v, cpu->pc(), cpu->total_cycles()); };
            d.w16 = [this](offs_t a, u16 v) { m.dpm_write(true, a, 2, v, cpu->pc(), cpu->total_cycles()); };
            d.w32 = [this](offs_t a, u32 v) { m.dpm_write(true, a, 4, v, cpu->pc(), cpu->total_cycles()); };
            bus.add_device(d);
        }
        bus.add_region(kIramBase, kIramBase + kIramSize - 1, iram.data(), true);
        {
            mem_bus::device d;
            d.start = 0xFFFF8000; d.end = 0xFFFF9FFF;
            d.r8  = [this](offs_t a) { return cpu->internal_r8(a); };
            d.r16 = [this](offs_t a) { return cpu->internal_r16(a); };
            d.r32 = [this](offs_t a) { return cpu->internal_r32(a); };
            d.w8  = [this](offs_t a, u8 v)  { cpu->internal_w8(a, v); };
            d.w16 = [this](offs_t a, u16 v) { cpu->internal_w16(a, v); };
            d.w32 = [this](offs_t a, u32 v) { cpu->internal_w32(a, v); };
            bus.add_device(d);
        }
        {
            mem_bus::device d;
            d.start = 0x900000; d.end = 0x9000FF;
            d.r8 = [this](offs_t a) { return uart_r(a); };
            d.w8 = [this](offs_t a, u8 v) { uart_w(a, v); };
            bus.add_device(d);
        }
        {   // 0x980000: SMI [?] - writes kept, reads give them back
            mem_bus::device d;
            d.start = 0x980000; d.end = 0x98FFFF;
            d.r8  = [this](offs_t a) { note_unmapped(a, false); return u8(0); };
            d.r16 = [this](offs_t a) { note_unmapped(a, false); return u16(0); };
            d.w8  = [this](offs_t a, u8)  { note_unmapped(a, true); };
            d.w16 = [this](offs_t a, u16) { note_unmapped(a, true); };
            bus.add_device(d);
        }
        {
            mem_bus::device d;
            d.start = 0xD80000; d.end = 0xD8FFFF;
            d.r16 = [this](offs_t a) -> u16 { m.swp_catch_up_to(cpu->total_cycles()); return swp.read16(offs_t((a & 0x1FFF) >> 1)); };
            d.r8  = [this](offs_t a) -> u8 { m.swp_catch_up_to(cpu->total_cycles()); const u16 v = swp.read16(offs_t((a & 0x1FFF) >> 1)); return u8((a & 1) ? v : v >> 8); };
            d.w16 = [this](offs_t a, u16 v) { m.swp_catch_up_to(cpu->total_cycles()); swp.write16(offs_t((a & 0x1FFF) >> 1), v); };
            d.w8  = [](offs_t, u8) {};
            bus.add_device(d);
        }
        {
            mem_bus::device d;
            d.start = 0xF80000; d.end = 0xF8000F;
            d.r8 = [this](offs_t a) { return u8((a & 0xF) == 3 ? m.opt.slave_dip : 0xFF); };
            d.w8 = [this](offs_t a, u8 v) { if ((a & 0xF) == 7) { led = v; if (m.dbg_slave) fprintf(stderr, "slave led %02x t=%.3f\n", v, cpu->total_cycles() * 1000.0 / m.opt.cpu_hz); } };
            bus.add_device(d);
        }
        {
            mem_bus::device d;
            d.start = 0; d.end = 0xFFFFFFFF;
            d.r8  = [this](offs_t a) { note_unmapped(a, false); return u8(0); };
            d.r16 = [this](offs_t a) { note_unmapped(a, false); return u16(0); };
            d.r32 = [this](offs_t a) { note_unmapped(a, false); return u32(0); };
            d.w8  = [this](offs_t a, u8)  { note_unmapped(a, true); };
            d.w16 = [this](offs_t a, u16) { note_unmapped(a, true); };
            d.w32 = [this](offs_t a, u32) { note_unmapped(a, true); };
            bus.add_device(d);
        }
    }

    // the slave's kernel idle loop (slave firmware V1.50, 0x42F42; the master's in Impl::in_idle): skipped the same way
    int idle_loop = -1;
    uint64_t idle_skipped = 0;
    bool in_idle()
    {
        const uint32_t pc = cpu->pc();
        if (pc < 0x00042F44 || pc > 0x00042F4A || cpu->in_delay_slot() || ((cpu->sr() >> 4) & 0xF)) return false;
        if (idle_loop < 0)
            idle_loop = bus.read_word(0x00042F42) == 0x400E && bus.read_word(0x00042F44) == 0xDC06 && bus.read_word(0x00042F46) == 0x84C8 &&
                        bus.read_word(0x00042F48) == 0x8800 && bus.read_word(0x00042F4A) == 0x89FB && bus.read_dword(0x00042F60) == 0x0151A0E8;
        return idle_loop == 1 && bus.read_byte(0x0151A0F0) == 0;
    }

    void run_until(uint64_t target)
    {
        int idle = 0;
        bool idle_ok = false;             // the last slice ran and ended in the idle loop (see Impl::run_cycles)
        while (cpu->total_cycles() < target) {
            const uint64_t now = cpu->total_cycles();
            machine.set_cycles(now);
            const uint64_t tmr = machine.next_timer_cycles();
            if (tmr <= now) { machine.run_timers(now); machine.set_cycles(now); idle_ok = false; continue; }
            const uint64_t ev = cpu->event_cycles();
            if (ev && now >= ev) {
                idle_ok = false;
                cpu->event_tick();
                if (cpu->event_cycles() == ev && ++idle > 2) break;
                continue;
            }
            idle = 0;
            uint64_t chunk = target - now;
            if (ev && ev - now < chunk) chunk = ev - now;
            if (tmr != ~uint64_t(0) && tmr - now < chunk) chunk = tmr - now;
            int done;
            if (m.opt.idle_skip && in_idle()) {
                if (idle_ok) { cpu->skip_cycles(chunk); idle_skipped += chunk; done = int(chunk); }
                else { if (chunk > 64) chunk = 64; done = cpu->run_cycles(int(chunk)); }
            } else done = cpu->run_cycles(int(chunk));
            idle_ok = m.opt.idle_skip && done > 0 && in_idle();
            if (done <= 0) { if (cpu->event_cycles() == ev) break; continue; }
        }
    }
};

void Board::Impl::start()
{
    if (started) return;
    started = true;
    for (auto &d : cfg.m_devices) d->device_start();
    if (slave) for (auto &d : slave->cfg.m_devices) d->device_start();
}
void Board::Impl::slave_reset()
{
    if (!slave) return;
    slave->swp.reset();
    for (auto &d : slave->cfg.m_devices) d->device_reset();
    slave->cpu->execute_set_input(0, 0);
    slave->tty.clear();
}
void Board::Impl::update_hook_filter()
{
    const bool every = !trace_pcs.empty() || prof_on || svc_on || jump_limit || slave_traces;
    const uint8_t *f = every || hook_filter.empty() ? nullptr : hook_filter.data();
    if (cpu) cpu->set_pc_hook_filter(f);
    if (slave && slave->cpu) slave->cpu->set_pc_hook_filter(f);
}
void Board::Impl::slave_run_until(uint64_t t)
{
    slave->run_until(t);
}
void Board::Impl::set_slave_int(bool on)
{
    if (on == slave_int) return;
    slave_int = on;
    if (slave) slave->cpu->execute_set_input(0, on ? 1 : 0);
}
void Board::Impl::slave_sample()
{
    if (!slave) return;
    static const bool off = std::getenv("A4K_NO_MELI") != nullptr;   // debug: leave the slave's voices out
    // Master MELO 2..7 carry Ef4-Ef6 sends (voices and PLAY-ADInput) to the slave's MELI 2..7.
    for (int i = 2; i < 8; i++) slave->swp.set_meli(i, off ? 0 : swp.melo(i));
    s32 l = 0, r = 0;
    slave->swp.run_sample(l, r);   // the slave's own DAC pair (the A5000's extra outputs [?]) is not used yet
    static const bool lvl = std::getenv("A4K_SLAVE_LEVEL") != nullptr;
    if (lvl) {
        static s64 pk[20]; static uint64_t cnt;
        pk[16] = std::max<s64>(pk[16], std::abs(l)); pk[17] = std::max<s64>(pk[17], std::abs(r));
        pk[18] = std::max<s64>(pk[18], std::abs(slave->swp.dac(2))); pk[19] = std::max<s64>(pk[19], std::abs(slave->swp.dac(3)));
        for (int i = 0; i < 16; i++) pk[i] = std::max<s64>(pk[i], std::abs(slave->swp.melo(i)));
        if (++cnt % 22050 == 0) {
            std::fprintf(stderr, "slave %.1fs dac %lld %lld dac2 %lld %lld melo", cnt / 44100.0, (long long)pk[16], (long long)pk[17], (long long)pk[18], (long long)pk[19]);
            for (int i = 0; i < 16; i++) std::fprintf(stderr, " %lld", (long long)pk[i]);
            std::fprintf(stderr, "  voices %d/%d\n", slave->swp.sounding_voices(), swp.sounding_voices());
            std::fill(pk, pk + 20, 0);
        }
    }
    // Slave MELO 2..7 (Ef1-Ef3 sends) and 10..15 (StereoOut, AsgnOut L&R, AsgnOut 1&2) -> Master MELI.
    // Master MELI 0/1 (PCM1800 A/D) and 8/9 (SPF REC MONITOR) are driven by ad_in_frame() and spf_frame().
    for (int i = 2; i < 8; i++) swp.set_meli(i, off ? 0 : slave->swp.melo(i));
    for (int i = 10; i < 16; i++) swp.set_meli(i, off ? 0 : slave->swp.melo(i));
    for (int i = 0; i < 16; i++) aieb1_in.slave_melo[i] = slave->swp.melo_out(i);   // (the AIEB1's, as they leave: src/aieb1.hpp)
    for (int i = 0; i < 4; i++) aieb1_in.slave_dac[i] = slave->swp.dac(i);
}
void Board::Impl::swp_catch_up_to(uint64_t now) { swp_catch_up_core(now); }
void Board::Impl::slave_hook(unsigned pc)
{
    // the slave's idle loop (the same kernel, at 0x42F42): stop the slice there, so that run_until skips the wait
    if (pc == 0x00042F4A && opt.idle_skip && slave->idle_loop != 0 && slave->in_idle()) { slave->cpu->abort_timeslice(); return; }
    for (uint32_t t : slave->trace_pcs)
        if (pc == t) {
            auto *c = slave->cpu;
            std::fprintf(stderr, "slave pc %08X  r0=%08X r1=%08X r4=%08X r5=%08X r6=%08X r7=%08X pr=%08X t=%.3f ms\n", pc, c->gpr(0), c->gpr(1), c->gpr(4), c->gpr(5), c->gpr(6), c->gpr(7), c->pr(), c->total_cycles() * 1000.0 / opt.cpu_hz);
        }
}
Board::Impl::~Impl() = default;

Board::Board(const Options &o) : p_(new Impl(this, o))
{
    if (const char *e = std::getenv("A4K_TRACEPC"))
        for (const char *q = e; *q;) { char *end; const unsigned long v = std::strtoul(q, &end, 16); if (end == q) break; p_->trace_pcs.push_back(uint32_t(v)); q = *end ? end + 1 : end; }
    if (std::getenv("A4K_NO_IDLE_SKIP")) p_->opt.idle_skip = false;   // (to compare)
    if (const char *e = std::getenv("A4K_PROF")) { p_->prof_on = std::sscanf(e, "%lf,%lf", &p_->prof_from, &p_->prof_to) == 2; }
}
Board::~Board()
{

    if (p_ && std::getenv("A4K_IDLE_LOG"))
        std::fprintf(stderr, "idle loop: %.1f s of %.1f s skipped; skips %llu primes %llu slices %llu timer events %llu cpu events %llu\n", double(p_->idle_skipped) / p_->opt.cpu_hz, double(p_->cpu->total_cycles()) / p_->opt.cpu_hz,
                     (unsigned long long)p_->idle_skips, (unsigned long long)p_->idle_primes, (unsigned long long)p_->slices, (unsigned long long)p_->tmr_events, (unsigned long long)p_->ev_events);
    if (p_ && p_->slave && std::getenv("A4K_IDLE_LOG"))
        std::fprintf(stderr, "slave idle loop: %.1f s skipped\n", double(p_->slave->idle_skipped) / p_->opt.cpu_hz);
    if (p_ && std::getenv("A4K_IDLE_LOG")) std::fprintf(stderr, "disk: %llu bytes (FDC DMA) + %llu (SCSI); audio input words %llu\n", (unsigned long long)p_->disk_bytes, (unsigned long long)p_->spc.data_bytes, (unsigned long long)p_->spf_words);
    if (p_ && std::getenv("A4K_IDLE_LOG"))
        std::fprintf(stderr, "not idle after a slice: elsewhere %llu, mask %llu, flag %llu, delay slot %llu, other %llu\n", (unsigned long long)p_->idle_why[0],
                     (unsigned long long)p_->idle_why[1], (unsigned long long)p_->idle_why[2], (unsigned long long)p_->idle_why[3], (unsigned long long)p_->idle_why[4]);
    if (const char *e = std::getenv("A4K_MEGDUMP")) {   // the chips' MEG programs, mixer routes and registers (tools/meg_dis.py reads them)
        p_->swp.dump_meg((std::string(e) + ".master").c_str());
        if (p_->slave) p_->slave->swp.dump_meg((std::string(e) + ".slave").c_str());
    }
    if (p_ && p_->prof_on && !p_->prof.empty()) {
        std::vector<std::pair<uint64_t, uint32_t>> v;
        uint64_t total = 0;
        for (const auto &e : p_->prof) { v.emplace_back(e.second, e.first); total += e.second; }
        std::sort(v.rbegin(), v.rend());
        std::fprintf(stderr, "PC profile %.0f-%.0f ms (%llu samples):\n", p_->prof_from, p_->prof_to, (unsigned long long)total);
        for (size_t i = 0; i < v.size() && i < 25; i++) std::fprintf(stderr, "  %08X  %5.1f%%\n", v[i].second, 100.0 * v[i].first / total);
    }
}

bool Board::load_app(const std::vector<uint8_t> &image, uint32_t load)
{
    if (!boot_standin(p_->flash, image, load)) return false;
    p_->flash_hash = fnv1a_64(p_->flash.data(), p_->flash.size());
    return true;
}
bool Board::load_slave(const std::vector<uint8_t> &image, uint32_t load)
{
    if (!p_->opt.a5000 || p_->started) return false;
    if (!p_->slave) {
        p_->slave = std::make_unique<Impl::Slave>(*p_);
        p_->slave_traces = !p_->slave->trace_pcs.empty();
        p_->update_hook_filter();
    }
    if (!boot_standin(p_->slave->flash, image, load)) return false;
    p_->slave->flash_hash = fnv1a_64(p_->slave->flash.data(), p_->slave->flash.size());
    return true;
}
bool Board::has_slave() const { return p_->slave != nullptr; }
const std::string &Board::slave_console() const { static const std::string none; return p_->slave ? p_->slave->tty : none; }
uint32_t Board::slave_pc() const { return p_->slave ? p_->slave->cpu->pc() : 0; }
uint64_t Board::slave_cycles() const { return p_->slave ? p_->slave->cpu->total_cycles() : 0; }
uint8_t Board::slave_leds() const { return p_->slave ? p_->slave->led : 0; }
const std::map<uint32_t, Board::Unmapped> *Board::slave_unmapped() const { return p_->slave ? &p_->slave->unmapped : nullptr; }

void Board::set_key(int row, int bit, bool down) { if (row < 0 || row > 2 || bit < 0 || bit > 7) return; if (down) p_->key_rows[row] |= u8(1u << bit); else p_->key_rows[row] &= u8(~(1u << bit)); }
void Board::encoder(int index, int delta)
{
    if (index < 0 || index > 4 || !delta) return;
    u8 &r = index < 4 ? p_->enc_lo : p_->enc_hi;
    const int sh = (index & 3) * 2;
    r = u8((r & ~(3u << sh)) | (1u << sh) | ((delta > 0 ? 1u : 0u) << (sh + 1)));   // direction bit meaning (1 = up) is a guess
}
void Board::trace_dpm(bool on) { p_->dpm_on = on; }
const std::vector<DpmAccess> &Board::dpm_log() const { return p_->dpm; }
void Board::trace_services(bool on) { p_->svc_on = on; }
const std::vector<ServiceCall> &Board::services() const { return p_->svc; }
void Board::trace_jumps(size_t limit, size_t after_chars) { p_->jump_limit = limit; p_->jump_after = after_chars; p_->jumps.clear(); }
void Board::trace_jumps_ignore(uint32_t lo, uint32_t hi) { p_->jump_ignore.emplace_back(lo, hi); }
std::vector<uint32_t> Board::jumps() const { return std::vector<uint32_t>(p_->jumps.begin(), p_->jumps.end()); }
const rs7000lcd::Sed1335 &Board::lcd() const { return p_->lcd; }
rs7000lcd::Frame Board::lcd_frame() const { return p_->lcd.render(); }
std::vector<uint8_t> &Board::eeprom_data() { return p_->eeprom.data(); }
const std::vector<uint8_t> &Board::eeprom_data() const { return p_->eeprom.data(); }
bool Board::eeprom_dirty() const { return p_->eeprom.dirty(); }
void Board::eeprom_clean() { p_->eeprom.clear_dirty(); }
bool Board::eeprom_busy() const { return p_->eeprom.busy(); }
uint64_t Board::eeprom_writes() const { return p_->eeprom.write_count(); }
// A floppy from the host.  Swapping one disk for another at once fooled the firmware: its poll (every 1.5 s while a floppy is mounted:
// 0x14D36A -> 0x1501A4 -> 0x18C756) saw the change latch with a disk in ("changed", 0xA900), re-read the disk's ID and kept the old disk's
// volume list, so DISK went on showing (and loading from) the old floppy.  A real swap leaves the drive empty for a moment: the poll sees
// that (0xA905: "no disk"), drops the volume list and stops polling.  So a swap now does the same: the old disk out, the new one in once
// the poll has found the drive empty (three ST3 reads in one check) or after 1.6 s of machine time, whichever comes first.  And since the
// firmware does not poll an empty drive, a floppy put in while the sampler is in DISK mode is followed by a press of DISK, as one would do
// on the sampler, which makes the page read the new floppy (docs/FINDINGS.md 33).
bool Board::insert_disk(std::vector<uint8_t> image, bool write_protect)
{
    if (!Fdc765::known_size(image.size())) return false;
    Impl &d = *p_;
    const uint64_t now = d.cpu->total_cycles();
    const bool swap = d.fdc.has_disk() || d.fd_pending_on || (d.fd_eject_at && now - d.fd_eject_at < uint64_t(1.6 * d.opt.cpu_hz) && d.fdc.empty_polls() < 3);
    if (swap) {
        if (d.fdc.has_disk()) { d.fdc.eject(); d.irq1_update(); d.fd_eject_at = now; }
        if (!d.fd_eject_at) d.fd_eject_at = now;
        d.fd_pending = std::move(image);
        d.fd_pending_wp = write_protect;
        d.fd_pending_dirty = false;
        d.fd_pending_on = true;
        return true;
    }
    const bool ok = d.fdc.insert(std::move(image), write_protect);
    d.irq1_update();
    d.fd_inserted();
    return ok;
}
void Board::Impl::fd_inserted()
{
    if (!(~led_latch[0xB] & (1u << 12))) return;    // the DISK key's LED: the sampler is in DISK mode
    disk_key_at = cpu->total_cycles() + uint64_t(0.1 * opt.cpu_hz);
}
void Board::Impl::fd_step()
{
    const uint64_t now = cpu->total_cycles();
    if (fd_pending_on && (fdc.empty_polls() >= 3 || now - fd_eject_at >= uint64_t(1.6 * opt.cpu_hz))) {
        fd_pending_on = false;
        fdc.insert(std::move(fd_pending), fd_pending_wp, fd_pending_dirty);
        fd_pending.clear();
        fd_pending_dirty = false;
        fd_eject_at = 0;
        irq1_update();
        fd_inserted();
    }
    if (disk_key_at && now >= disk_key_at) {           // DISK down for 150 ms (the panel task reads the keys every ~6 ms)
        if (!disk_key_down) { self->set_key(1, 4, true); disk_key_down = true; disk_key_at = now + uint64_t(0.15 * opt.cpu_hz); }
        else { self->set_key(1, 4, false); disk_key_down = false; disk_key_at = 0; }
    }
}
bool Board::attach_scsi(int id, std::vector<uint8_t> image, bool cdrom)
{
    if (id < 0 || id > 6) return false;
    p_->spc.target[id] = std::make_shared<ScsiDisk>(std::move(image), cdrom, "EMULATED", cdrom ? "CD-ROM" : "HARD DISK");
    p_->spc.target[id]->trace = p_->dbg_scsi;
    return true;
}
bool Board::attach_scsi_host(int id, uint64_t size, std::function<void(uint64_t, uint8_t *, size_t)> reader, bool cdrom,
                             std::function<void(uint64_t, const uint8_t *, size_t)> writer)
{
    if (id < 0 || id > 7 || id == 6 || size < 2048) return false;   // id 6 is the A4000 itself
    auto st = std::make_shared<HostStore>(size, std::move(reader), std::move(writer));
    p_->spc.target[id] = std::make_shared<ScsiDisk>(st, cdrom, "EMULATED", cdrom ? "CD-ROM" : "HARD DISK");
    if (p_->dbg_scsi) p_->spc.target[id]->trace = true;
    return true;
}
bool Board::attach_scsi_cd(int id, std::shared_ptr<CdImage> cd)
{
    if (id < 0 || id > 7 || id == 6 || !cd || cd->leadout == 0) return false;
    p_->spc.target[id] = std::make_shared<ScsiDisk>(std::make_shared<CdStore>(std::move(cd)), true, "EMULATED", "CD-ROM");
    if (p_->dbg_scsi) p_->spc.target[id]->trace = true;
    return true;
}
const std::map<uint64_t, std::vector<uint8_t>> *Board::scsi_overlay(int id) const
{
    if (id < 0 || id > 7 || !p_->spc.target[id]) return nullptr;
    auto *h = dynamic_cast<HostStore *>(&p_->spc.target[id]->store());
    return h ? &h->overlay() : nullptr;
}
void Board::detach_scsi(int id) { if (id >= 0 && id < 8) p_->spc.target[id].reset(); }
const std::vector<uint8_t> *Board::scsi_image(int id) const { return id >= 0 && id < 8 && p_->spc.target[id] ? p_->spc.target[id]->image() : nullptr; }
void Board::scsi_clean(int id) { if (id >= 0 && id < 8 && p_->spc.target[id]) p_->spc.target[id]->clean(); }
bool Board::scsi_dirty(int id) const { return id >= 0 && id < 8 && p_->spc.target[id] && p_->spc.target[id]->dirty(); }
void Board::eject_disk()
{
    p_->fd_pending_on = false;
    p_->fd_pending.clear();
    if (p_->fdc.has_disk()) p_->fd_eject_at = p_->cpu->total_cycles();
    p_->fdc.eject();
    p_->irq1_update();
}
std::string Board::take_midi_out() { std::string s; s.swap(p_->midi_out); return s; }
void Board::clear_host_inputs()
{
    p_->ain.clear();
    p_->ain_primed = false;
    p_->ain_last[0] = p_->ain_last[1] = 0;
    for (int k = 0; k < 2; ++k) {
        p_->serial_in[k].clear();
        p_->serial_pos[k] = 0;
        p_->serial_next[k] = 0;
    }
    p_->midi_out.clear();
}
void Board::serial_input(const std::string &bytes, int port) { p_->serial_in[port == 1 ? 1 : 0] += bytes; }
size_t Board::serial_pending(int port) const { const int k = port == 1 ? 1 : 0; return p_->serial_in[k].size() - p_->serial_pos[k]; }
void Board::set_midi_in_speed(unsigned factor) { p_->midi_in_speed = factor ? factor : 1; }
void Board::set_midi_speed(unsigned factor)
{
    p_->midi_in_speed = factor ? factor : 1;
    if (auto *s = p_->cpu->sci(1)) s->set_speed(p_->midi_in_speed);
}
void Board::monitor_input(const std::string &keys, double at_ms)
{
    const uint64_t at = uint64_t(at_ms * p_->opt.cpu_hz / 1000.0);
    for (char c : keys) p_->monitor_in.emplace_back(at, c);
    p_->monitor_active = true;
}
const std::vector<uint8_t> &Board::disk_image() const { return p_->fd_pending_on ? p_->fd_pending : p_->fdc.image(); }
bool Board::disk_dirty() const { return p_->fd_pending_on ? p_->fd_pending_dirty : p_->fdc.dirty(); }
void Board::disk_clean() { if (p_->fd_pending_on) p_->fd_pending_dirty = false; else p_->fdc.clear_dirty(); }
uint8_t Board::fdc_control() const { return p_->fdc.control(); }
uint16_t Board::latch(int index) const { return p_->led_latch[index & 15]; }

bool Board::save_eeprom() const
{
    if (p_->opt.eeprom_path.empty()) return false;
    const auto &data = p_->eeprom.data();
    const bool ok = write_eeprom_file(p_->opt.eeprom_path, data.data(), data.size());
    if (ok) p_->eeprom.clear_dirty();
    return ok;
}
void Board::reset() { p_->reset(); }
size_t Board::audio_available() const { return (p_->audio.size() - p_->audio_head) / 2; }
size_t Board::audio_take(int16_t *out, size_t frames, int16_t *aux)
{
    const size_t n = std::min(frames, audio_available());
    std::memcpy(out, p_->audio.data() + p_->audio_head, n * 4);
    p_->audio_head += n * 2;
    if (p_->audio_head == p_->audio.size()) { p_->audio.clear(); p_->audio_head = 0; }
    if (p_->aux_out) {                    // (AsgnOut L&R and the board's outputs for the same frames)
        const size_t avail_aux = p_->aux_head < p_->aux_audio.size() ? p_->aux_audio.size() - p_->aux_head : 0;
        const size_t want = n * kAuxChannels, have = std::min(want, avail_aux);
        if (aux) {
            if (have) std::memcpy(aux, p_->aux_audio.data() + p_->aux_head, have * 2);
            std::fill(aux + have, aux + want, int16_t(0));
        }
        p_->aux_head += have;
        if (p_->aux_head >= p_->aux_audio.size()) { p_->aux_audio.clear(); p_->aux_head = 0; }
    } else if (aux)
        std::fill(aux, aux + n * kAuxChannels, int16_t(0));
    return n;
}
int Board::sounding_voices() const { return p_->swp.sounding_voices() + (p_->slave ? p_->slave->swp.sounding_voices() : 0); }
int Board::slave_sounding_voices() const { return p_->slave ? p_->slave->swp.sounding_voices() : 0; }
uint64_t Board::audio_frames() const { return p_->swp_frames; }
void Board::set_aieb1(Aieb1 *board) { p_->aieb1 = board; }
void Board::audio_input(const int16_t *lr, size_t frames)
{
    // A lead of a few frames goes in first when the queue ran dry, so the machine (which renders a little ahead of the host's block) finds
    // a frame for each one it renders: 16 frames, 0.36 ms.
    if (!p_->ain_primed) { p_->ain.insert(p_->ain.end(), size_t(2 * kInputLead), int16_t(0)); p_->ain_primed = true; }
    p_->ain.insert(p_->ain.end(), lr, lr + 2 * frames);
    if (p_->ain.size() > size_t(2 * kInputMax)) p_->ain.erase(p_->ain.begin(), p_->ain.begin() + long(p_->ain.size() - size_t(2 * kInputLead)));   // (the machine is not running: do not build up a delay)
}
size_t Board::audio_input_queued() const { return p_->ain.size() / 2; }
void Board::set_output_mutes(bool on)
{
    if (on == p_->mutes) return;
    p_->swp_catch_up();
    p_->mutes = on;
    if (!on) p_->mute_dac = p_->mute_shunt = 1;
}
void Board::set_aux_out(bool on)
{
    if (on == p_->aux_out) return;
    p_->aux_out = on;                     // (the aux frames line up with the frames queued from now on: those before have zeros)
    p_->aux_audio.assign(on ? audio_available() * kAuxChannels : 0, 0);
    p_->aux_head = 0;
}
void Board::run_cycles(uint64_t n)
{
    if (!p_->fd_pending_on && !p_->disk_key_at) { p_->run_cycles(n); return; }
    const uint64_t step = p_->opt.cpu_hz / 1000;      // a floppy swap under way: looked at every 1 ms
    while (n) {
        const uint64_t k = std::min(n, step);
        p_->run_cycles(k);
        n -= k;
        p_->fd_step();
    }
}
uint64_t Board::cycles() const { return p_->cpu->total_cycles(); }
void Board::set_fast(bool on)
{
    p_->fast_mode = on;
    p_->swp.set_a4000_meg_off(on);
    if (p_->slave) p_->slave->swp.set_a4000_meg_off(on);
}
uint64_t Board::disk_bytes() const { return p_->disk_bytes + p_->spc.data_bytes; }
uint32_t Board::pc() const { return p_->cpu->pc(); }
uint32_t Board::reg(int n) const { return p_->cpu->gpr(n); }
uint32_t Board::read32(uint32_t a) { return p_->bus.read_dword(a); }
uint8_t Board::read8(uint32_t a) { return p_->bus.read_byte(a); }
void Board::write8(uint32_t a, uint8_t v) { p_->bus.write_byte(a, v); }
uint8_t Board::onchip8(uint32_t a) { return p_->cpu->internal_r8(a); }
uint8_t Board::slave_onchip8(uint32_t a) { return p_->slave ? p_->slave->cpu->internal_r8(a) : 0; }
bool Board::aux_out() const { return p_->aux_out; }
bool Board::output_mutes() const { return p_->mutes; }
bool Board::fast() const { return p_->fast_mode; }
unsigned Board::midi_speed() const { return p_->midi_in_speed; }

namespace {

constexpr char kBoardStateMagic[8] = {'A', '4', 'K', 'S', 'T', 'A', 'T', '\0'};
constexpr uint32_t kBoardStateVersion = 1;
constexpr uint8_t kSwpBackendSmu2000 = 1;
constexpr uint32_t kChipStateVersion = 18;
constexpr size_t kBoardStateHeaderSize = 64;
constexpr uint8_t kAbiFlags = uint8_t((sizeof(void *) == 8 ? 4u : 0u) |
                                      (std::endian::native == std::endian::big ? 8u : 0u));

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

template <typename Fn>
bool sync_smu_block(rs7000lcd::StateIO &s, const char *tag, uint32_t ver, uint64_t max_bytes, Fn &&fn)
{
    s.tag(tag);
    std::vector<uint8_t> blob;
    if (s.writing()) {
        state_io w(blob);
        w.set_version(ver);
        fn(w);
        if (!w.ok()) { s.fail(std::string(tag) + ": " + w.error()); return false; }
    }
    s.vec(blob, max_bytes);
    if (!s.ok()) return false;
    if (s.reading()) {
        state_io r(blob.data(), blob.size());
        r.set_version(ver);
        fn(r);
        if (!r.ok()) { s.fail(std::string(tag) + ": " + r.error()); return false; }
        if (r.position() != blob.size()) { s.fail(std::string(tag) + ": trailing bytes in chip block"); return false; }
    }
    return true;
}

template <size_t N>
bool valid_dc_array(const double (&a)[N], double max_abs)
{
    for (size_t i = 0; i < N; ++i)
        if (!std::isfinite(a[i]) || std::fabs(a[i]) > max_abs || (a[i] != 0.0 && !std::isnormal(a[i])))
            return false;
    return true;
}

bool valid_unit_gain(double v)
{
    return std::isfinite(v) && v >= 0.0 && v <= 1.0 && (v == 0.0 || std::isnormal(v));
}

uint64_t expected_swp_frames(uint64_t cycles, uint32_t cpu_hz)
{
    return cycles / cpu_hz * Board::kSampleRate + cycles % cpu_hz * Board::kSampleRate / cpu_hz;
}

bool wave_ram_bytes_to_simm_mb(uint64_t wave_ram_bytes, unsigned &simm_mb)
{
    switch (wave_ram_bytes) {
    case 4ull << 20:   simm_mb = 0;   return true;
    case 12ull << 20:  simm_mb = 8;   return true;
    case 20ull << 20:  simm_mb = 16;  return true;
    case 36ull << 20:  simm_mb = 32;  return true;
    case 68ull << 20:  simm_mb = 64;  return true;
    case 128ull << 20: simm_mb = 128; return true;
    default:           return false;
    }
}

}  // namespace

bool inspect_state_header(const uint8_t *data, size_t size, StateInfo &out, std::string *err, bool verify_payload)
{
    out = StateInfo{};
    auto fail = [&](const std::string &why) { if (err) *err = why; return false; };
    if (!data || size < kBoardStateHeaderSize) return fail("saved state is too short");
    if (std::memcmp(data, kBoardStateMagic, 8) != 0) return fail("not a saved A-Series board state");

    const uint32_t ver = get_le32(data + 8);
    if (ver != kBoardStateVersion) return fail("unsupported board state version (" + std::to_string(ver) + ")");
    const uint32_t cpu_hz = get_le32(data + 12);
    const uint64_t payload_bytes = get_le64(data + 16);
    const uint64_t payload_hash = get_le64(data + 24);
    const uint64_t master_flash_hash = get_le64(data + 32);
    const uint64_t slave_flash_hash = get_le64(data + 40);
    const uint64_t wave_ram_bytes = get_le64(data + 48);
    const uint8_t flags = data[56];
    const uint8_t dip = data[57];
    const uint8_t slave_dip = data[58];
    const uint8_t swp_backend = data[59];
    const uint32_t chip_ver = get_le32(data + 60);

    if (verify_payload) {
        if (payload_bytes != uint64_t(size - kBoardStateHeaderSize)) return fail("saved state length mismatch");
        if (fnv1a_64(data + kBoardStateHeaderSize, size_t(payload_bytes)) != payload_hash) return fail("saved state checksum mismatch");
    }
    if (payload_bytes == 0) return fail("saved state has empty payload");
    if ((flags & 0xFCu) != kAbiFlags) return fail("saved on an incompatible host ABI");
    if (swp_backend != kSwpBackendSmu2000) return fail("saved with a different SWP30 core (" + std::to_string(swp_backend) + ")");
    if (chip_ver != kChipStateVersion) return fail("unsupported chip state version (" + std::to_string(chip_ver) + ")");
    if (cpu_hz == 0) return fail("invalid CPU clock in saved state");

    const bool want_a5000 = (flags & 1u) != 0;
    const bool want_slave = (flags & 2u) != 0;
    if (!want_a5000 && want_slave) return fail("invalid machine flags in saved state");
    if (want_slave ? (slave_flash_hash == 0) : (slave_flash_hash != 0))
        return fail("invalid slave firmware hash in saved state");

    unsigned simm_mb = 0;
    if (!wave_ram_bytes_to_simm_mb(wave_ram_bytes, simm_mb))
        return fail("invalid sample memory size in saved state");

    out.cpu_hz = cpu_hz;
    out.dip = dip;
    out.slave_dip = slave_dip;
    out.a5000 = want_a5000;
    out.has_slave = want_slave;
    out.sample_ram_mb = simm_mb;
    out.wave_ram_bytes = wave_ram_bytes;
    out.master_flash_hash = master_flash_hash;
    out.slave_flash_hash = slave_flash_hash;
    return true;
}

bool Board::save_state(std::vector<uint8_t> &out)
{
    if (!p_) return false;
    Impl &d = *p_;
    d.start();
    if (d.slave) d.slave_run_until(d.cpu->total_cycles());
    d.swp_catch_up();

    out.clear();
    out.reserve(kBoardStateHeaderSize + d.dram.size() + (d.slave ? d.slave->dram.size() : 0) + (1u << 20));
    out.resize(kBoardStateHeaderSize, 0);

    rs7000lcd::StateIO s(out);
    s.tag("master");
    if (!sync_smu_block(s, "mmach", kChipStateVersion, 1u << 20, [&](state_io &io) { d.machine.state_sync(io); })) return false;
    if (!sync_smu_block(s, "mcpu", kChipStateVersion, 1u << 20, [&](state_io &io) { d.cpu->state(io); })) return false;
    s.fixed(d.sram, "SRAM");
    s.fixed(d.dram, "DRAM");
    s.fixed(d.iram, "IRAM");
    if (!sync_smu_block(s, "mswp", kChipStateVersion, 4u << 20, [&](state_io &io) { d.swp.state(io); })) return false;

    s.tag("board");
    s.v(d.scsi_regs);
    s.v(d.swp_frames);
    s.v(d.overrun);
    s.v(d.mutes); s.v(d.mute_dac); s.v(d.mute_shunt);
    s.v(d.dc_x); s.v(d.dc_y);
    s.v(d.aux_out); s.v(d.aux_dc_x); s.v(d.aux_dc_y);
    {
        const size_t h = std::min(d.audio_head, d.audio.size());
        std::vector<int16_t> q(d.audio.data() + h, d.audio.data() + d.audio.size());
        s.vec(q, uint64_t(2 * kSampleRate));
    }
    {
        const size_t h = std::min(d.aux_head, d.aux_audio.size());
        std::vector<int16_t> q;
        if (d.aux_out) q.assign(d.aux_audio.data() + h, d.aux_audio.data() + d.aux_audio.size());
        s.vec(q, uint64_t(kSampleRate) * kAuxChannels);
    }
    s.v(d.fd_eject_at); s.v(d.disk_key_at); s.v(d.disk_key_down); s.v(d.fdc_dma_dir);
    s.v(d.disk_bytes);
    s.v(d.monitor_active); s.v(d.monitor_ret);
    {
        uint64_t mn = d.monitor_in.size();
        s.v(mn);
        for (const auto &entry : d.monitor_in) {
            uint64_t at = entry.first;
            uint8_t ch = uint8_t(entry.second);
            s.v(at); s.v(ch);
        }
    }
    for (int k = 0; k < 2; ++k) {
        std::string tail = d.serial_pos[k] < d.serial_in[k].size() ? d.serial_in[k].substr(d.serial_pos[k]) : std::string();
        s.str(tail, 4u << 20);
        s.v(d.serial_next[k]);
    }
    s.v(d.midi_in_speed);
    s.str(d.midi_out, 4u << 20);
    s.v(d.tx_bit); s.v(d.tx_acc);
    s.v(d.fdc_line); s.v(d.irq1_line);
    s.v(d.key_rows); s.v(d.enc_lo); s.v(d.enc_hi); s.v(d.led_latch);
    s.v(d.pe_sda_master);
    s.fixed(d.dpm_mem, "DPM");
    s.v(d.master_int); s.v(d.slave_int); s.v(d.slave_due); s.v(d.slave_cmd);
    s.v(d.spf_reg); s.v(d.spf_words); s.v(d.spf_fifo); s.v(d.spf_head); s.v(d.spf_len); s.v(d.spf_div_cnt);
    s.deq(d.ain, uint64_t(2 * kInputMax) + 256);
    s.v(d.ain_primed); s.v(d.ain_last);

    s.tag("periph");
    d.lcd.state(s);
    d.eeprom.state(s);
    d.fdc.state(s);
    {
        const bool fd_has = d.fdc.has_disk();
        const uint64_t fd_hash = fd_has ? fnv1a_64(d.fdc.image().data(), d.fdc.image().size()) : 0;
        bool has_v = fd_has;
        uint64_t hash_v = fd_hash;
        s.v(has_v); s.v(hash_v);
    }
    d.spc.state(s);

    if (d.slave) {
        s.tag("slave");
        if (!sync_smu_block(s, "smach", kChipStateVersion, 1u << 20, [&](state_io &io) { d.slave->machine.state_sync(io); })) return false;
        if (!sync_smu_block(s, "scpu", kChipStateVersion, 1u << 20, [&](state_io &io) { d.slave->cpu->state(io); })) return false;
        s.fixed(d.slave->dram, "Slave DRAM");
        s.fixed(d.slave->iram, "Slave IRAM");
        if (!sync_smu_block(s, "sswp", kChipStateVersion, 4u << 20, [&](state_io &io) { d.slave->swp.state(io); })) return false;
        s.v(d.slave->uart); s.v(d.slave->thre); s.v(d.slave->led);
    }

    encode_wave_ram(d.wave_ram.data(), d.wave_ram.size(), s);
    s.tag("end");
    if (!s.ok()) return false;

    const uint64_t payload_bytes = uint64_t(out.size() - kBoardStateHeaderSize);
    const uint64_t payload_hash = fnv1a_64(out.data() + kBoardStateHeaderSize, size_t(payload_bytes));
    const uint64_t slave_flash_hash = d.slave ? d.slave->flash_hash : 0;
    const uint8_t flags = uint8_t((d.opt.a5000 ? 1u : 0u) | (d.slave ? 2u : 0u) | kAbiFlags);

    uint8_t *hdr = out.data();
    std::memcpy(hdr + 0, kBoardStateMagic, 8);
    put_le32(hdr + 8, kBoardStateVersion);
    put_le32(hdr + 12, d.opt.cpu_hz);
    put_le64(hdr + 16, payload_bytes);
    put_le64(hdr + 24, payload_hash);
    put_le64(hdr + 32, d.flash_hash);
    put_le64(hdr + 40, slave_flash_hash);
    put_le64(hdr + 48, uint64_t(d.wave_ram.size()));
    hdr[56] = flags;
    hdr[57] = d.opt.dip;
    hdr[58] = d.opt.slave_dip;
    hdr[59] = kSwpBackendSmu2000;
    put_le32(hdr + 60, kChipStateVersion);
    return true;
}

bool Board::load_state(const uint8_t *data, size_t size, std::string *err)
{
    auto fail = [&](const std::string &why) { if (err) *err = why; return false; };
    if (!p_) return fail("board is not initialised");

    // Phase 1: validate header, integrity checksum, ABI, and machine configuration (zero allocations/mutations).
    StateInfo info;
    if (!inspect_state_header(data, size, info, err, /*verify_payload=*/true)) return false;

    const uint64_t payload_bytes = uint64_t(size - kBoardStateHeaderSize);
    const uint32_t chip_ver = kChipStateVersion;
    Impl &cur = *p_;
    if (info.cpu_hz != cur.opt.cpu_hz) return fail("saved with a different CPU clock");
    if (info.a5000 != cur.opt.a5000 || info.has_slave != (cur.slave != nullptr))
        return fail("saved for a different machine model (A4000 vs A5000)");
    if (info.dip != cur.opt.dip || (info.a5000 && info.slave_dip != cur.opt.slave_dip))
        return fail("saved with different DIP switch settings");
    if (info.master_flash_hash != cur.flash_hash)
        return fail("saved with a different master firmware");
    const uint64_t cur_slave_hash = cur.slave ? cur.slave->flash_hash : 0;
    if (info.slave_flash_hash != cur_slave_hash)
        return fail("saved with a different slave firmware");
    if (info.wave_ram_bytes != uint64_t(cur.wave_ram.size()))
        return fail("saved with a different sample memory size");

    // Phase 2: deserialize and validate into an isolated staged Impl (0-byte wave_ram; live *p_ untouched on error).
    Options staged_opt = cur.opt;
    staged_opt.eeprom_path.clear();  // avoid re-reading EEPROM from disk while staging
    auto staged_ptr = std::make_unique<Impl>(this, staged_opt, /*alloc_wave_ram=*/false);
    Impl &d = *staged_ptr;
    d.opt.eeprom_path = cur.opt.eeprom_path;
    d.flash = cur.flash;
    d.flash_hash = cur.flash_hash;
    if (cur.slave) {
        d.slave = std::make_unique<Impl::Slave>(d);
        d.slave->flash = cur.slave->flash;
        d.slave->flash_hash = cur.slave->flash_hash;
    }
    d.start();

    rs7000lcd::StateIO s(data + kBoardStateHeaderSize, size_t(payload_bytes));
    s.tag("master");
    if (!sync_smu_block(s, "mmach", chip_ver, 1u << 20, [&](state_io &io) { d.machine.state_sync(io); })) return fail(s.error());
    if (!sync_smu_block(s, "mcpu", chip_ver, 1u << 20, [&](state_io &io) { d.cpu->state(io); })) return fail(s.error());
    s.fixed(d.sram, "SRAM");
    s.fixed(d.dram, "DRAM");
    s.fixed(d.iram, "IRAM");
    if (!sync_smu_block(s, "mswp", chip_ver, 4u << 20, [&](state_io &io) { d.swp.state(io); })) return fail(s.error());

    s.tag("board");
    s.v(d.scsi_regs);
    s.v(d.swp_frames);
    s.v(d.overrun);
    s.v(d.mutes); s.v(d.mute_dac); s.v(d.mute_shunt);
    s.v(d.dc_x); s.v(d.dc_y);
    s.v(d.aux_out); s.v(d.aux_dc_x); s.v(d.aux_dc_y);
    if (!s.ok()) return fail(s.error());
    if (d.overrun > 65536u) return fail("invalid CPU cycle overrun");
    if (d.swp_frames != expected_swp_frames(d.cpu->total_cycles(), d.opt.cpu_hz))
        return fail("SWP30 frame count disagrees with CPU cycle counter");
    if (!valid_unit_gain(d.mute_dac) || !valid_unit_gain(d.mute_shunt) ||
        !valid_dc_array(d.dc_x, 262144.0) || !valid_dc_array(d.dc_y, 524288.0) ||
        !valid_dc_array(d.aux_dc_x, 65536.0) || !valid_dc_array(d.aux_dc_y, 131072.0))
        return fail("invalid audio filter or mute state");

    {
        std::vector<int16_t> q;
        s.vec(q, uint64_t(2 * kSampleRate));
        if (!s.ok() || (q.size() & 1u)) return fail(s.ok() ? "unaligned audio queue" : s.error());
        d.audio = std::move(q);
        d.audio_head = 0;
    }
    {
        std::vector<int16_t> q;
        s.vec(q, uint64_t(kSampleRate) * kAuxChannels);
        const size_t want_aux = d.aux_out ? (d.audio.size() / 2) * kAuxChannels : 0;
        if (!s.ok() || q.size() != want_aux) return fail(s.ok() ? "unaligned aux audio queue" : s.error());
        d.aux_audio = std::move(q);
        d.aux_head = 0;
    }
    s.v(d.fd_eject_at); s.v(d.disk_key_at); s.v(d.disk_key_down); s.v(d.fdc_dma_dir);
    s.v(d.disk_bytes);
    s.v(d.monitor_active); s.v(d.monitor_ret);
    {
        uint64_t mn = 0;
        s.v(mn);
        if (!s.ok() || mn > 65536u) return fail("invalid monitor input queue");
        d.monitor_in.clear();
        d.monitor_in.reserve(size_t(mn));
        for (uint64_t i = 0; i < mn && s.ok(); ++i) {
            uint64_t at = 0;
            uint8_t ch = 0;
            s.v(at); s.v(ch);
            d.monitor_in.emplace_back(at, char(ch));
        }
    }
    for (int k = 0; k < 2; ++k) {
        std::string tail;
        s.str(tail, 4u << 20);
        s.v(d.serial_next[k]);
        if (!s.ok()) return fail(s.error());
        d.serial_in[k] = std::move(tail);
        d.serial_pos[k] = 0;
    }
    s.v(d.midi_in_speed);
    if (!s.ok() || d.midi_in_speed == 0) return fail("invalid MIDI speed");
    s.str(d.midi_out, 4u << 20);
    s.v(d.tx_bit); s.v(d.tx_acc);
    if (!s.ok() || d.tx_bit < -1 || d.tx_bit > 7) return fail("invalid MIDI TX bit state");
    s.v(d.fdc_line); s.v(d.irq1_line);
    s.v(d.key_rows); s.v(d.enc_lo); s.v(d.enc_hi); s.v(d.led_latch);
    s.v(d.pe_sda_master);
    s.fixed(d.dpm_mem, "DPM");
    s.v(d.master_int); s.v(d.slave_int); s.v(d.slave_due); s.v(d.slave_cmd);
    s.v(d.spf_reg); s.v(d.spf_words); s.v(d.spf_fifo); s.v(d.spf_head); s.v(d.spf_len); s.v(d.spf_div_cnt);
    if (!s.ok() || d.spf_head >= Impl::kSpfFifoCap || d.spf_len > Impl::kSpfFifoCap) return fail("invalid SPF FIFO state");
    s.deq(d.ain, uint64_t(2 * kInputMax) + 256);
    if (!s.ok() || (d.ain.size() & 1u)) return fail(s.ok() ? "unaligned audio input queue" : s.error());
    s.v(d.ain_primed); s.v(d.ain_last);
    if (!s.ok()) return fail(s.error());

    s.tag("periph");
    d.lcd.state(s);
    d.eeprom.state(s);
    d.fdc.state(s);
    bool saved_fd_has = false;
    uint64_t saved_fd_hash = 0;
    s.v(saved_fd_has); s.v(saved_fd_hash);
    Mb89352::StagedTargets staged_scsi;
    if (!d.spc.load_staged(s, staged_scsi)) return fail(s.error());
    if (!s.ok()) return fail(s.error());

    if (d.slave) {
        s.tag("slave");
        if (!sync_smu_block(s, "smach", chip_ver, 1u << 20, [&](state_io &io) { d.slave->machine.state_sync(io); })) return fail(s.error());
        if (!sync_smu_block(s, "scpu", chip_ver, 1u << 20, [&](state_io &io) { d.slave->cpu->state(io); })) return fail(s.error());
        s.fixed(d.slave->dram, "Slave DRAM");
        s.fixed(d.slave->iram, "Slave IRAM");
        if (!sync_smu_block(s, "sswp", chip_ver, 4u << 20, [&](state_io &io) { d.slave->swp.state(io); })) return fail(s.error());
        s.v(d.slave->uart); s.v(d.slave->thre); s.v(d.slave->led);
        if (!s.ok()) return fail(s.error());
        const uint64_t mc = d.cpu->total_cycles(), sc = d.slave->cpu->total_cycles();
        const uint64_t diff = sc >= mc ? (sc - mc) : (mc - sc);
        if (diff > 65536u) return fail("slave CPU cycle counter out of lockstep with master");
        d.slave->idle_loop = -1;
    }

    // Dry-run validate the entire wave_ram stream + end marker + exact EOF before mutating wave_ram or *p_.
    const size_t wr_off = s.position();
    if (!decode_wave_ram(nullptr, cur.wave_ram.size(), s)) return fail(s.error());
    s.tag("end");
    if (!s.ok()) return fail(s.error());
    if (s.position() != size_t(payload_bytes)) return fail("saved state has trailing bytes");

    // Phase 3: infallible commit — reconcile host floppy & SCSI media, swap wave_ram, preserve pointers, re-sync IRQs.
    {
        const uint64_t now = d.cpu->total_cycles();
        const bool host_pending = cur.fd_pending_on;
        const bool host_has = !host_pending && cur.fdc.has_disk();
        const uint64_t host_hash = host_has ? fnv1a_64(cur.fdc.image().data(), cur.fdc.image().size()) : 0;
        const bool recent_eject = d.fd_eject_at != 0 && now >= d.fd_eject_at &&
                                  now - d.fd_eject_at < uint64_t(1.6 * d.opt.cpu_hz) && d.fdc.empty_polls() < 3;
        if (!host_pending && host_has == saved_fd_has && (!saved_fd_has || host_hash == saved_fd_hash)) {
            // Exact same floppy (or both empty): adopt media verbatim so immediate re-save is byte-identical.
            d.fdc.adopt_media_from(cur.fdc);
        } else if (!host_pending && !host_has) {
            // Host ejected the floppy that was mounted at save time: signal media removal.
            d.fdc.eject();
            d.fd_eject_at = now;
        } else {
            // Host has a different/modified floppy or an active swap pending: preserve dirty flag, DSKCHG, and V1.50 unmount window.
            std::vector<uint8_t> img;
            bool wp = false, dirty = false;
            if (host_pending) {
                img = std::move(cur.fd_pending);
                wp = cur.fd_pending_wp;
                dirty = cur.fd_pending_dirty;
                cur.fd_pending_on = false;
                cur.fd_pending.clear();
                cur.fd_pending_wp = false;
                cur.fd_pending_dirty = false;
            } else {
                cur.fdc.take_media(img, wp, dirty);
            }
            if (saved_fd_has || recent_eject) {
                if (saved_fd_has) {
                    d.fdc.eject();
                    d.fd_eject_at = now;
                }
                d.fd_pending = std::move(img);
                d.fd_pending_wp = wp;
                d.fd_pending_dirty = dirty;
                d.fd_pending_on = true;
            } else {
                d.fdc.insert(std::move(img), wp, dirty);
                d.fd_inserted();
            }
        }
    }
    for (int i = 0; i < 8; ++i) d.spc.target[i] = std::move(cur.spc.target[i]);
    d.spc.commit_targets(staged_scsi);

    d.wave_ram.swap(cur.wave_ram);
    const u32 wr_base = u32(0x2000000 - (d.wave_ram.size() >> 2));
    d.swp.set_sample_ram_at(d.wave_ram.data(), wr_base, d.wave_ram.size());
    if (d.slave) d.slave->swp.set_sample_ram_at(d.wave_ram.data(), wr_base, d.wave_ram.size());
    {
        rs7000lcd::StateIO wr_s(data + kBoardStateHeaderSize + wr_off, size_t(payload_bytes) - wr_off);
        decode_wave_ram(d.wave_ram.data(), d.wave_ram.size(), wr_s);
    }

    // Preserve host-owned pointers and debug trace hooks.
    d.aieb1 = cur.aieb1;
    d.trace_pcs = std::move(cur.trace_pcs);
    d.prof_on = cur.prof_on; d.prof_from = cur.prof_from; d.prof_to = cur.prof_to;
    d.svc_on = cur.svc_on; d.dpm_on = cur.dpm_on;
    d.jump_limit = cur.jump_limit; d.jump_after = cur.jump_after; d.jump_ignore = std::move(cur.jump_ignore);
    if (d.slave && cur.slave) {
        d.slave->trace_pcs = std::move(cur.slave->trace_pcs);
        d.slave_traces = !d.slave->trace_pcs.empty();
    }

    d.fast_mode = false;
    d.idle_loop = -1;
    d.irq_raised = 0;
    d.fdc_line = d.fdc.irq();
    d.irq1_line = d.fdc_line || d.spc.irq();
    d.cpu->execute_set_input(0, d.master_int ? 1 : 0);
    d.cpu->execute_set_input(1, d.irq1_line ? 1 : 0);
    if (d.slave) {
        d.slave->cpu->execute_set_input(0, d.slave_int ? 1 : 0);
        d.slave->uart_irq();
    }
    d.update_hook_filter();
    p_ = std::move(staged_ptr);
    return true;
}

}  // namespace a4000
