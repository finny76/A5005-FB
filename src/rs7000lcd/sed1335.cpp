#include "rs7000lcd/sed1335.hpp"

#include <algorithm>
#include <cstdio>

namespace rs7000lcd {

namespace {
constexpr size_t kMask = Sed1335Config::kVramSize - 1;
}

Sed1335::Sed1335(const Sed1335Config& cfg) : cfg_(cfg), vram_(Sed1335Config::kVramSize, 0) { reset(); }

void Sed1335::reset() {
    st_ = State{};
    std::fill(vram_.begin(), vram_.end(), uint8_t(0));  // power-on RAM contents are undefined on real HW
    cmd_ = 0;
    pcount_ = 0;
    sysset_.fill(0);
    csr_read_phase_ = 0;
    disp_param_ = 0;
    now_ns_ = busy_until_ns_ = 0;
    frames_ = 0;
    frame_acc_ns_ = 0;
    warnings_.clear();
}

void Sed1335::warn(const std::string& s) {
    if (std::find(warnings_.begin(), warnings_.end(), s) == warnings_.end()) warnings_.push_back(s);
}

double Sed1335::frame_period_ns() const {
    if (!st_.initialised || st_.tcr <= 0 || st_.lf <= 0) return 0.0;
    return double(st_.tcr) * double(st_.lf) * 9.0 / cfg_.fosc_hz * 1e9;
}

void Sed1335::tick(uint64_t ns) {
    now_ns_ += ns;
    const double period = frame_period_ns();
    if (period <= 0.0 || st_.sleeping) return;
    frame_acc_ns_ += double(ns);
    while (frame_acc_ns_ >= period) {
        frame_acc_ns_ -= period;
        ++frames_;
    }
}

void Sed1335::note_access() { busy_until_ns_ = now_ns_ + cfg_.busy_ns; }

// ---------------------------------------------------------------- bus ---

uint8_t Sed1335::read_status() { return (now_ns_ < busy_until_ns_) ? 0x40 : 0x00; }

void Sed1335::step_csr(int) {
    switch (st_.csrdir) {
        case CMD_CSRDIR_R: st_.csr = uint16_t(st_.csr + 1); break;
        case CMD_CSRDIR_L: st_.csr = uint16_t(st_.csr - 1); break;
        case CMD_CSRDIR_U: st_.csr = uint16_t(st_.csr - st_.ap); break;
        case CMD_CSRDIR_D: st_.csr = uint16_t(st_.csr + st_.ap); break;
    }
}

uint8_t Sed1335::read_data() {
    note_access();
    switch (cmd_) {
        case CMD_MREAD: {
            uint8_t v = vram_[st_.csr & kMask];
            step_csr(0);
            return v;
        }
        case CMD_CSRR: {
            uint8_t v = (csr_read_phase_ == 0) ? uint8_t(st_.csr & 0xFF) : uint8_t(st_.csr >> 8);
            csr_read_phase_ ^= 1;
            return v;
        }
        default:
            return 0x00;
    }
}

void Sed1335::write_command(uint8_t c) {
    note_access();
    exec_command(c);
}

void Sed1335::write_data(uint8_t v) {
    note_access();
    if (cmd_ == CMD_MWRITE) {
        vram_[st_.csr & kMask] = v;
        step_csr(0);
        return;
    }
    param(v);
}

// ------------------------------------------------------------ commands ---

void Sed1335::exec_command(uint8_t c) {
    cmd_ = c;
    pcount_ = 0;
    switch (c) {
        case CMD_SYSTEM_SET:
        case CMD_SCROLL:
        case CMD_CSRFORM:
        case CMD_CGRAM_ADR:
        case CMD_HDOT_SCR:
        case CMD_OVLAY:
        case CMD_CSRW:
            break;  // parameters follow
        case CMD_DISP_ON:
        case CMD_DISP_OFF:
            // The optional parameter (FC/FP flags) is latched; a bare command
            // re-uses the last one.  The RS7000 OS sends 0x58 + 0x14 and later a
            // bare 0x59.
            st_.display_on = (c & 1) != 0;
            break;
        case CMD_SLEEP_IN:
            st_.sleeping = true;
            break;
        case CMD_CSRDIR_R:
        case CMD_CSRDIR_L:
        case CMD_CSRDIR_U:
        case CMD_CSRDIR_D:
            st_.csrdir = c;
            break;
        case CMD_CSRR:
            csr_read_phase_ = 0;
            break;
        case CMD_MWRITE:
        case CMD_MREAD:
            break;
        default:
            {
                char buf[40];
                std::snprintf(buf, sizeof buf, "unknown command 0x%02X", c);
                warn(buf);
            }
            break;
    }
}

void Sed1335::param(uint8_t v) {
    State& s = st_;
    const int n = pcount_++;
    switch (cmd_) {
        case CMD_SYSTEM_SET:
            switch (n) {
                case 0:
                    s.m0 = v & 1;
                    s.m1 = (v >> 1) & 1;
                    s.m2 = (v >> 2) & 1;
                    s.ws = (v >> 3) & 1;
                    s.iv = (v >> 5) & 1;
                    break;
                case 1: s.wf = (v & 0x80) != 0; s.fx = (v & 7) + 1; break;
                case 2: s.fy = (v & 0x0F) + 1; break;
                case 3: s.cr = v + 1; break;
                case 4: s.tcr = v + 1; break;
                case 5: s.lf = v + 1; break;
                case 6: s.ap = uint16_t((s.ap & 0xFF00) | v); break;
                case 7:
                    s.ap = uint16_t((s.ap & 0x00FF) | (v << 8));
                    s.initialised = true;
                    s.sleeping = false;
                    if (!s.m0) warn("internal CG ROM mode (M0=0) is not modelled; text cells render blank");
                    break;
                default: break;
            }
            break;

        case CMD_SCROLL:
            switch (n) {
                case 0: s.sad1 = uint16_t((s.sad1 & 0xFF00) | v); break;
                case 1: s.sad1 = uint16_t((s.sad1 & 0x00FF) | (v << 8)); break;
                case 2: s.sl1 = v + 1; break;
                case 3: s.sad2 = uint16_t((s.sad2 & 0xFF00) | v); break;
                case 4: s.sad2 = uint16_t((s.sad2 & 0x00FF) | (v << 8)); break;
                case 5: s.sl2 = v + 1; break;
                case 6: s.sad3 = uint16_t((s.sad3 & 0xFF00) | v); break;
                case 7: s.sad3 = uint16_t((s.sad3 & 0x00FF) | (v << 8)); break;
                case 8: s.sad4 = uint16_t((s.sad4 & 0xFF00) | v); break;
                case 9: s.sad4 = uint16_t((s.sad4 & 0x00FF) | (v << 8)); break;
                default: break;
            }
            break;

        case CMD_CSRFORM:
            if (n == 0) s.crx = (v & 0x0F) + 1;
            else if (n == 1) { s.cry = (v & 0x0F) + 1; s.cm = (v & 0x80) != 0; }
            break;

        case CMD_CGRAM_ADR:
            if (n == 0) s.sag = uint16_t((s.sag & 0xFF00) | v);
            else if (n == 1) s.sag = uint16_t((s.sag & 0x00FF) | (v << 8));
            break;

        case CMD_HDOT_SCR:
            if (n == 0) s.hdot = v & 7;
            break;

        case CMD_OVLAY:
            if (n == 0) {
                s.mx = Mx(v & 3);
                s.dm1 = (v >> 2) & 1;
                s.dm2 = (v >> 3) & 1;
                s.ov = (v >> 4) & 1;
                if (s.ov) warn("three-layer composition (OV=1) is approximated: block 3 is drawn as a graphics layer over the whole screen");
            }
            break;

        case CMD_CSRW:
            if (n == 0) s.csr = uint16_t((s.csr & 0xFF00) | v);
            else if (n == 1) s.csr = uint16_t((s.csr & 0x00FF) | (v << 8));
            break;

        case CMD_DISP_ON:
        case CMD_DISP_OFF:
            if (n == 0) {
                disp_param_ = v;
                s.fc = v & 3;
                s.fp1 = (v >> 2) & 3;
                s.fp2 = (v >> 4) & 3;
                s.fp3 = (v >> 6) & 3;
            }
            break;

        default:
            break;  // stray data byte, ignored like the real part
    }
}

// ------------------------------------------------------------- render ---

bool Sed1335::flash_on(uint8_t mode, bool is_cursor) const {
    switch (mode) {
        case 0: return false;
        case 1: return true;
        case 2: return (frames_ % 32) < 16;                       // fFR/32
        case 3: return is_cursor ? (frames_ % 64) < 32            // fFR/64
                                 : (frames_ % 4) < 2;             // fFR/4
    }
    return false;
}

void Sed1335::draw_gfx_line(const State& s, uint16_t line_addr, uint8_t* out, int cols) const {
    for (int c = 0; c < cols; ++c) {
        uint8_t b = vram_[(line_addr + c) & kMask];
        for (int x = 0; x < s.fx; ++x) out[c * s.fx + x] = (b >> (7 - x)) & 1;
    }
}

void Sed1335::draw_text_line(const State& s, int /*y*/, uint16_t sad, int row, uint8_t* out, int cols,
                             bool with_cursor) const {
    const int lines_per_glyph = s.m2 ? 16 : 8;
    const bool cursor_vis = with_cursor && s.fc != 0 && flash_on(s.fc, true);
    for (int c = 0; c < cols; ++c) {
        const uint16_t cell = uint16_t(sad + c);
        const uint8_t code = vram_[cell & kMask];
        uint8_t bits = 0;
        if (s.m0 && row < lines_per_glyph) {
            // External CG: SAG + code * (8 | 16) + line.  The address is a 16-bit
            // value but only VA0..VA14 exist, hence the mask (0xF000 -> 0x7000).
            const uint32_t off = s.m2 ? (uint32_t(code) << 4) | uint32_t(row) : (uint32_t(code) << 3) | uint32_t(row & 7);
            bits = vram_[(s.sag + off) & kMask];
        }
        for (int x = 0; x < s.fx; ++x) out[c * s.fx + x] = (bits >> (7 - x)) & 1;

        if (cursor_vis && cell == s.csr) {
            const bool hit = s.cm ? (row < s.cry) : (row == s.cry - 1);
            if (hit)
                for (int x = 0; x < s.crx && x < s.fx; ++x) out[c * s.fx + x] = 1;
        }
    }
}

Frame Sed1335::render() const {
    Frame f;
    render_into(f);
    return f;
}

void Sed1335::render_into(Frame& f) const {
    const State& s = st_;
    if (!s.initialised || s.cr <= 0 || s.lf <= 0) {
        f.width = f.height = 0;
        f.px.clear();
        return;
    }
    const int W = s.cr * s.fx;
    f.width = W;
    f.height = s.lf;
    f.px.assign(size_t(W) * s.lf, 0);
    if (s.sleeping || !s.display_on) return;

    const int cols = s.cr + (s.hdot ? 1 : 0);   // one extra column feeds the dot scroll
    const int rawW = cols * s.fx;
    std::vector<uint8_t> l1(rawW), l2(rawW), l3(rawW);

    auto active = [&](uint8_t fp) { return fp != 0 && flash_on(fp, false); };
    const int fy = std::max(1, s.fy);

    for (int y = 0; y < s.lf; ++y) {
        bool have1 = false, have2 = false, have3 = false;

        // ---- layer 1: block 1 above SL1 lines, block 3 below ----
        if (y < s.sl1) {
            if (active(s.fp1)) {
                if (s.dm1) draw_gfx_line(s, uint16_t(s.sad1 + y * s.ap), l1.data(), cols);
                else draw_text_line(s, y, uint16_t(s.sad1 + (y / fy) * s.ap), y % fy, l1.data(), cols, true);
                have1 = true;
            }
        } else if (!s.ov && active(s.fp3)) {
            const int yy = y - s.sl1;
            if (s.dm2) draw_gfx_line(s, uint16_t(s.sad3 + yy * s.ap), l1.data(), cols);
            else draw_text_line(s, y, uint16_t(s.sad3 + (yy / fy) * s.ap), yy % fy, l1.data(), cols, true);
            have1 = true;
        }

        // ---- layer 2: block 2 (always graphics); block 4 below SL2 on dual panels ----
        if (active(s.fp2)) {
            if (y < s.sl2) {
                draw_gfx_line(s, uint16_t(s.sad2 + y * s.ap), l2.data(), cols);
                have2 = true;
            } else if (s.ws) {
                draw_gfx_line(s, uint16_t(s.sad4 + (y - s.sl2) * s.ap), l2.data(), cols);
                have2 = true;
            }
        }

        // ---- layer 3 (OV=1 only): block 3 as graphics over the whole screen ----
        if (s.ov && active(s.fp3)) {
            draw_gfx_line(s, uint16_t(s.sad3 + y * s.ap), l3.data(), cols);
            have3 = true;
        }

        // ---- compose ----
        std::vector<uint8_t> acc;
        bool have = false;
        auto merge = [&](const std::vector<uint8_t>& src) {
            if (!have) { acc = src; have = true; return; }
            for (int x = 0; x < rawW; ++x) {
                switch (s.mx) {
                    case MX_XOR: acc[x] ^= src[x]; break;
                    case MX_AND: acc[x] &= src[x]; break;
                    case MX_OR:
                    case MX_POR: acc[x] |= src[x]; break;   // identical for 1 bpp
                }
            }
        };
        if (have1) merge(l1);
        if (have2) merge(l2);
        // SED1335 datasheet (OVLAY): MX combines layers 1 and 2 only; layer 3 is always ORed on top: (L1 MX L2) | L3
        if (have3) {
            if (!have) { acc = l3; have = true; }
            else for (int x = 0; x < rawW; ++x) acc[x] |= l3[x];
        }
        if (!have) continue;

        // horizontal dot scroll: drop the first HDOT pixels
        std::copy(acc.begin() + s.hdot, acc.begin() + s.hdot + W, f.px.begin() + size_t(y) * W);
    }
}

}  // namespace rs7000lcd
