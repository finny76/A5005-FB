// SED1335 (a.k.a. SED1330/1335 family) LCD controller core.
//
// Standalone, dependency-free C++17 model of the controller on the Yamaha
// RS7000 (IC54, 32 KB display RAM, 4 MHz oscillator).  It is host-clocked:
// the caller feeds bus accesses and advances time with tick(); nothing here
// needs MAME.
//
// Written from the controller's command set and from what the RS7000 OS
// actually does with it (see README.md).  MAME's sed1330 device was
// used only as a behaviour cross-check.
//
// Bus view (A0 = MA[1] on the RS7000):
//   A0 = 0 : read  -> status register,  write -> display data (parameter)
//   A0 = 1 : read  -> display data,     write -> command
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rs7000lcd { class StateIO; }
namespace rs7000lcd {

enum Command : uint8_t {
    CMD_SYSTEM_SET = 0x40,
    CMD_SLEEP_IN   = 0x53,
    CMD_DISP_OFF   = 0x58,
    CMD_DISP_ON    = 0x59,
    CMD_SCROLL     = 0x44,
    CMD_CSRFORM    = 0x5D,
    CMD_CGRAM_ADR  = 0x5C,
    CMD_CSRDIR_R   = 0x4C,
    CMD_CSRDIR_L   = 0x4D,
    CMD_CSRDIR_U   = 0x4E,
    CMD_CSRDIR_D   = 0x4F,
    CMD_HDOT_SCR   = 0x5A,
    CMD_OVLAY      = 0x5B,
    CMD_CSRW       = 0x46,
    CMD_CSRR       = 0x47,
    CMD_MWRITE     = 0x42,
    CMD_MREAD      = 0x43,
};

// Layer composition operators (OVLAY MX1:MX0).
enum Mx : uint8_t { MX_OR = 0, MX_XOR = 1, MX_AND = 2, MX_POR = 3 };

struct Sed1335Config {
    static constexpr size_t kVramSize = 0x8000;    // IC54: VA0..VA14, VA15 unused
    double fosc_hz = 4.0e6;                        // RS7000 resonator
    // Status bit 6 stays set for this long after every data/command access.
    // 0 = never busy (the OS only polls for it to clear).
    uint64_t busy_ns = 0;
};

// One rendered controller frame: 1 byte per pixel (0 = off, 1 = on).
struct Frame {
    int width = 0;     // C/R * FX pixels (the controller's full output width)
    int height = 0;    // L/F lines
    std::vector<uint8_t> px;
    uint8_t at(int x, int y) const { return px[size_t(y) * width + x]; }
};

class Sed1335 {
public:
    void state(rs7000lcd::StateIO& s);         // save / restore (state_io.hpp)
    explicit Sed1335(const Sed1335Config& cfg = {});

    void reset();

    // ---- host bus ------------------------------------------------------
    uint8_t read_status();            // A0 = 0, read
    void    write_data(uint8_t v);    // A0 = 0, write
    uint8_t read_data();              // A0 = 1, read
    void    write_command(uint8_t v); // A0 = 1, write

    // Advance emulated time (drives flashing and the busy flag).
    void tick(uint64_t ns);

    // ---- display -------------------------------------------------------
    Frame render() const;                       // whole frame
    void  render_into(Frame& f) const;          // reuse the buffer

    // ---- introspection (tests, debugger) ------------------------------
    struct State {
        // SYSTEM SET
        bool     initialised = false;
        bool     sleeping = false;
        bool     iv = false, ws = false;
        uint8_t  m0 = 0, m1 = 0, m2 = 0;
        bool     wf = false;
        int      fx = 8, fy = 8;
        int      cr = 0;           // C/R + 1  (bytes per line shown)
        int      tcr = 0;          // TC/R + 1
        int      lf = 0;           // L/F + 1
        uint16_t ap = 0;
        // SCROLL
        uint16_t sad1 = 0, sad2 = 0, sad3 = 0, sad4 = 0;
        int      sl1 = 0, sl2 = 0;  // lines (SL + 1)
        // others
        uint16_t sag = 0;
        int      hdot = 0;
        Mx       mx = MX_OR;
        bool     dm1 = false, dm2 = false, ov = false;
        bool     display_on = false;
        uint8_t  fc = 0;            // cursor attribute
        uint8_t  fp1 = 0, fp2 = 0, fp3 = 0;
        int      crx = 1, cry = 1;
        bool     cm = false;        // true = block cursor
        uint16_t csr = 0;
        uint8_t  csrdir = CMD_CSRDIR_R;
    };
    const State& state() const { return st_; }

    uint8_t  vram_peek(uint16_t addr) const { return vram_[addr & (Sed1335Config::kVramSize - 1)]; }
    void     vram_poke(uint16_t addr, uint8_t v) { vram_[addr & (Sed1335Config::kVramSize - 1)] = v; }
    std::vector<uint8_t>&       vram()       { return vram_; }
    const std::vector<uint8_t>& vram() const { return vram_; }

    // Frame period in ns from TC/R, L/F and fOSC: (TC/R+1)(L/F+1)*9 / fOSC.
    double frame_period_ns() const;
    uint64_t frame_count() const { return frames_; }

    // Things the model knows it does not do (e.g. internal CG ROM mode).
    const std::vector<std::string>& warnings() const { return warnings_; }

private:
    void exec_command(uint8_t c);
    void param(uint8_t v);
    void step_csr(int dir_sign_for_read_write);
    void note_access();
    void warn(const std::string& s);

    // per-pixel layer helpers
    void draw_text_line(const State& s, int y, uint16_t sad, int row_in_block,
                        uint8_t* out, int width, bool with_cursor) const;
    void draw_gfx_line(const State& s, uint16_t line_addr, uint8_t* out, int width) const;
    bool flash_on(uint8_t mode, bool is_cursor) const;

    Sed1335Config cfg_;
    State st_;
    std::vector<uint8_t> vram_;

    // command interpreter
    uint8_t  cmd_ = 0;
    int      pcount_ = 0;
    std::array<uint8_t, 8> sysset_{};
    uint8_t  csr_read_phase_ = 0;
    uint8_t  disp_param_ = 0;

    // time
    uint64_t now_ns_ = 0;
    uint64_t busy_until_ns_ = 0;
    uint64_t frames_ = 0;
    double   frame_acc_ns_ = 0;

    std::vector<std::string> warnings_;
};

}  // namespace rs7000lcd
