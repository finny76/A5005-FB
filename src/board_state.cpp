// Peripheral state() implementations and sparse wave_ram codec for Board::save_state() / load_state().
#include "wave_ram_codec.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "fdc765.hpp"
#include "mb89352.hpp"
#include "rs7000lcd/sed1335.hpp"
#include "rs7000lcd/state_io.hpp"
#include "scsi_disk.hpp"

namespace rs7000lcd {

namespace {

void sync_sed1335_fields(StateIO &s, Sed1335::State &st)
{
    s.v(st.initialised); s.v(st.sleeping);
    s.v(st.iv); s.v(st.ws);
    s.v(st.m0); s.v(st.m1); s.v(st.m2);
    s.v(st.wf);
    s.v(st.fx); s.v(st.fy);
    s.v(st.cr); s.v(st.tcr); s.v(st.lf);
    s.v(st.ap);
    s.v(st.sad1); s.v(st.sad2); s.v(st.sad3); s.v(st.sad4);
    s.v(st.sl1); s.v(st.sl2);
    s.v(st.sag);
    s.v(st.hdot);
    uint8_t mx = uint8_t(st.mx);
    s.v(mx);
    if (s.reading()) {
        if (!s.ok() || mx > uint8_t(MX_POR)) { s.fail("invalid SED1335 overlay op"); return; }
        st.mx = Mx(mx);
    }
    s.v(st.dm1); s.v(st.dm2); s.v(st.ov);
    s.v(st.display_on);
    s.v(st.fc);
    s.v(st.fp1); s.v(st.fp2); s.v(st.fp3);
    s.v(st.crx); s.v(st.cry);
    s.v(st.cm);
    s.v(st.csr);
    s.v(st.csrdir);
}

}  // namespace

void Sed1335::state(StateIO &s)
{
    s.tag("sed1335");
    if (s.writing()) {
        sync_sed1335_fields(s, st_);
        s.fixed(vram_, "LCD memory");
        s.v(cmd_);
        s.v(pcount_);
        s.v(sysset_);
        s.v(csr_read_phase_);
        s.v(disp_param_);
        s.v(now_ns_);
        s.v(busy_until_ns_);
        s.v(frames_);
        s.v(frame_acc_ns_);
        return;
    }

    // Failure-atomic staged read: validate all hardware invariants before mutating *this.
    State st{};
    std::vector<uint8_t> vram(vram_.size(), 0);
    uint8_t cmd = 0;
    int pcount = 0;
    std::array<uint8_t, 8> sysset{};
    uint8_t csr_read_phase = 0;
    uint8_t disp_param = 0;
    uint64_t now_ns = 0, busy_until_ns = 0, frames = 0;
    double frame_acc_ns = 0.0;

    sync_sed1335_fields(s, st);
    s.fixed(vram, "LCD memory");
    s.v(cmd);
    s.v(pcount);
    s.v(sysset);
    s.v(csr_read_phase);
    s.v(disp_param);
    s.v(now_ns);
    s.v(busy_until_ns);
    s.v(frames);
    s.v(frame_acc_ns);
    if (!s.ok()) return;

    if (pcount < 0 || csr_read_phase > 1 ||
        st.fx < 1 || st.fx > 8 || st.fy < 1 || st.fy > 16 ||
        st.hdot < 0 || st.hdot > 7 || (st.initialised && st.hdot > st.fx) ||
        st.sl1 < 0 || st.sl1 > 256 || st.sl2 < 0 || st.sl2 > 256 ||
        st.crx < 1 || st.crx > 16 || st.cry < 1 || st.cry > 16 ||
        !std::isfinite(frame_acc_ns) || frame_acc_ns < 0.0 || frame_acc_ns > 1e9) {
        s.fail("invalid SED1335 state");
        return;
    }
    const int min_dim = st.initialised ? 1 : 0;
    if (st.cr < min_dim || st.cr > 256 || st.tcr < min_dim || st.tcr > 256 ||
        st.lf < min_dim || st.lf > 256) {
        s.fail("invalid SED1335 geometry");
        return;
    }
    if (st.tcr > 0 && st.lf > 0 && cfg_.fosc_hz > 0.0) {
        const double period = double(st.tcr) * double(st.lf) * 9.0 * 1e9 / cfg_.fosc_hz;
        if (frame_acc_ns >= period * 2.0) {
            s.fail("SED1335 frame accumulator out of range");
            return;
        }
    }

    st_ = st;
    vram_ = std::move(vram);
    cmd_ = cmd;
    pcount_ = pcount;
    sysset_ = sysset;
    csr_read_phase_ = csr_read_phase;
    disp_param_ = disp_param;
    now_ns_ = now_ns;
    busy_until_ns_ = busy_until_ns;
    frames_ = frames;
    frame_acc_ns_ = frame_acc_ns;
}

}  // namespace rs7000lcd

namespace a4000 {

namespace {

size_t wave_ram_page_count(size_t size)
{
    return size ? (size - 1) / kWaveRamPageBytes + 1 : 0;
}

bool page_is_zero(const uint8_t *p, size_t n)
{
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8);
        if (w != 0) return false;
    }
    for (; i < n; ++i)
        if (p[i] != 0) return false;
    return true;
}

bool valid_spc_phase(uint8_t p)
{
    return p == Mb89352::DataOut || p == Mb89352::DataIn || p == Mb89352::Command ||
           p == Mb89352::Status || p == Mb89352::MsgOut || p == Mb89352::MsgIn;
}

}  // namespace

uint64_t fnv1a_64(const uint8_t *data, size_t size)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) h = (h ^ data[i]) * 0x100000001b3ull;
    return h;
}

void encode_wave_ram(const uint8_t *data, size_t size, rs7000lcd::StateIO &s)
{
    s.tag("waveram");
    uint64_t total_bytes = size;
    uint32_t page_bytes = uint32_t(kWaveRamPageBytes);
    uint8_t mode = kWaveRamModeDelta2Split;
    s.v(total_bytes);
    s.v(page_bytes);
    s.v(mode);

    const size_t num_pages = wave_ram_page_count(size);
    std::vector<uint32_t> pages;
    pages.reserve(num_pages);
    for (size_t p = 0; p < num_pages; ++p) {
        const size_t off = p * kWaveRamPageBytes;
        const size_t n = std::min(kWaveRamPageBytes, size - off);
        if (!page_is_zero(data + off, n)) pages.push_back(uint32_t(p));
    }
    uint32_t non_zero = uint32_t(pages.size());
    s.v(non_zero);
    // Pre-reserve exact page storage in StateIO to avoid geometric reallocations on large populated SIMMs.
    s.reserve(pages.size() * (sizeof(uint32_t) + kWaveRamPageBytes) + 16);

    uint8_t buf[kWaveRamPageBytes];
    for (uint32_t p : pages) {
        s.v(p);
        const size_t off = size_t(p) * kWaveRamPageBytes;
        const size_t n = std::min(kWaveRamPageBytes, size - off);
        const uint8_t *src = data + off;
        const size_t m = n / 2;
        uint16_t s0 = 0, s1 = 0;
        for (size_t i = 0; i < m; ++i) {
            const uint16_t cur = uint16_t(uint16_t(src[2 * i]) | uint16_t(uint16_t(src[2 * i + 1]) << 8));
            const uint16_t pred = (i == 0) ? 0u : (i == 1) ? s0 : uint16_t(uint16_t(2u * s1) - s0);
            const uint16_t res = uint16_t(cur - pred);
            const uint16_t zz = uint16_t((res << 1) ^ (uint16_t(0) - (res >> 15)));
            buf[i] = uint8_t(zz >> 8);
            buf[m + i] = uint8_t(zz & 0xFFu);
            if (i == 0) s0 = cur;
            else if (i == 1) s1 = cur;
            else { s0 = s1; s1 = cur; }
        }
        if (n & 1u) buf[n - 1] = src[n - 1];
        s.raw(buf, n);
    }
}

bool decode_wave_ram(uint8_t *dst, size_t expected_size, rs7000lcd::StateIO &s)
{
    s.tag("waveram");
    uint64_t total_bytes = 0;
    uint32_t page_bytes = 0;
    uint8_t mode = 0;
    uint32_t non_zero = 0;
    s.v(total_bytes);
    s.v(page_bytes);
    s.v(mode);
    s.v(non_zero);
    if (!s.ok()) return false;
    if (total_bytes != expected_size) { s.fail("sample RAM size differs from this machine's"); return false; }
    if (page_bytes != kWaveRamPageBytes) { s.fail("unsupported sample RAM page size"); return false; }
    if (mode != kWaveRamModeDelta2Split) { s.fail("unsupported sample RAM encoding"); return false; }
    const size_t num_pages = wave_ram_page_count(expected_size);
    if (non_zero > num_pages) { s.fail("invalid sample RAM page count"); return false; }

    if (dst && expected_size > 0) std::memset(dst, 0, expected_size);
    uint8_t buf[kWaveRamPageBytes];
    bool have_prev = false;
    uint32_t prev_page = 0;
    for (uint32_t k = 0; k < non_zero; ++k) {
        uint32_t p = 0;
        s.v(p);
        if (!s.ok()) return false;
        if (p >= num_pages || (have_prev && p <= prev_page)) { s.fail("invalid sample RAM page index"); return false; }
        have_prev = true;
        prev_page = p;
        const size_t off = size_t(p) * kWaveRamPageBytes;
        const size_t n = std::min(kWaveRamPageBytes, expected_size - off);
        s.raw(buf, n);
        if (!s.ok()) return false;
        if (!dst) continue;  // Dry-run validation mode: verified structure & length without mutating dst.

        uint8_t *out = dst + off;
        const size_t m = n / 2;
        uint16_t s0 = 0, s1 = 0;
        for (size_t i = 0; i < m; ++i) {
            const uint16_t zz = uint16_t(uint16_t(buf[i]) << 8 | buf[m + i]);
            const uint16_t res = uint16_t((zz >> 1) ^ (uint16_t(0) - (zz & 1u)));
            const uint16_t pred = (i == 0) ? 0u : (i == 1) ? s0 : uint16_t(uint16_t(2u * s1) - s0);
            const uint16_t cur = uint16_t(pred + res);
            out[2 * i] = uint8_t(cur & 0xFFu);
            out[2 * i + 1] = uint8_t(cur >> 8);
            if (i == 0) s0 = cur;
            else if (i == 1) s1 = cur;
            else { s0 = s1; s1 = cur; }
        }
        if (n & 1u) out[n - 1] = buf[n - 1];
    }
    return s.ok();
}

void Fdc765::state(rs7000lcd::StateIO &s)
{
    // Controller state only (the inserted disk image, geometry, write-protect and dirty flags stay host-owned).
    s.tag("fdc");
    if (s.writing()) {
        uint8_t st = uint8_t(st_);
        s.v(st);
        s.v(cmd_); s.v(ctl_); s.v(pcn_); s.v(ctl_written_);
        s.v(need_); s.v(got_); s.v(nres_); s.v(rpos_);
        s.v(par_); s.v(res_);
        s.v(int_pending_); s.v(res_int_); s.v(int_st0_);
        s.v(changed_); s.v(empty_polls_);
        return;
    }

    uint8_t st = 0, cmd = 0, ctl = 0, pcn = 0, int_st0 = 0;
    bool ctl_written = false, int_pending = false, res_int = false, changed = true;
    int need = 0, got = 0, nres = 0, rpos = 0, empty_polls = 0;
    uint8_t par[9] = {}, res[10] = {};
    s.v(st);
    s.v(cmd); s.v(ctl); s.v(pcn); s.v(ctl_written);
    s.v(need); s.v(got); s.v(nres); s.v(rpos);
    s.v(par); s.v(res);
    s.v(int_pending); s.v(res_int); s.v(int_st0);
    s.v(changed); s.v(empty_polls);
    if (!s.ok()) return;
    if (st > uint8_t(Result) || need < 0 || need > 9 || got < 0 || got > 9 ||
        nres < 0 || nres > 10 || rpos < 0 || rpos > 10 || empty_polls < 0 ||
        (st == uint8_t(Params) && (need == 0 || got >= need)) ||
        (st == uint8_t(Result) && (nres == 0 || rpos >= nres))) {
        s.fail("invalid FDC state");
        return;
    }
    st_ = State(st); cmd_ = cmd; ctl_ = ctl; pcn_ = pcn; ctl_written_ = ctl_written;
    need_ = need; got_ = got; nres_ = nres; rpos_ = rpos;
    std::memcpy(par_, par, sizeof par_);
    std::memcpy(res_, res, sizeof res_);
    int_pending_ = int_pending; res_int_ = res_int; int_st0_ = int_st0;
    changed_ = changed; empty_polls_ = empty_polls;
}

void ScsiDisk::write_proto_state(rs7000lcd::StateIO &s) const
{
    s.tag("scsi");
    bool cd = cdrom_;
    uint64_t sz = st_ ? st_->size() : 0;
    uint64_t bs = bs_;
    std::vector<uint8_t> in = in_;
    uint64_t out_len = out_len_;
    uint32_t out_lba = out_lba_;
    uint8_t status = status_, sense_key = sense_key_, asc = asc_, last_op = last_op_;
    bool ua = unit_attention_;
    s.v(cd); s.v(sz); s.v(bs);
    s.vec(in, 16u << 20);
    s.v(out_len); s.v(out_lba);
    s.v(status); s.v(sense_key); s.v(asc); s.v(last_op); s.v(ua);
}

bool ScsiDisk::read_proto_state(rs7000lcd::StateIO &s, ProtoState &out)
{
    s.tag("scsi");
    uint64_t bs = 0, out_len = 0;
    s.v(out.cdrom); s.v(out.size); s.v(bs);
    s.vec(out.in, 16u << 20);
    s.v(out_len); s.v(out.out_lba);
    s.v(out.status); s.v(out.sense_key); s.v(out.asc); s.v(out.last_op); s.v(out.unit_attention);
    if (!s.ok()) return false;
    if (bs != 512 && bs != 1024 && bs != 2048) { s.fail("invalid SCSI block size"); return false; }
    if (out_len > (16u << 20)) { s.fail("invalid SCSI transfer length"); return false; }
    out.bs = size_t(bs);
    out.out_len = size_t(out_len);
    return true;
}

void ScsiDisk::clear_protocol_state()
{
    in_.clear();
    out_len_ = 0;
    out_lba_ = 0;
    status_ = 0;
    sense_key_ = 0;
    asc_ = 0;
    last_op_ = 0;
    bus_reset();
}

bool ScsiDisk::apply_proto_state(const ProtoState &ps)
{
    const uint64_t cur_sz = st_ ? st_->size() : 0;
    if (ps.cdrom != cdrom_ || ps.size != cur_sz) {
        clear_protocol_state();
        return false;
    }
    bs_ = ps.bs;
    in_ = ps.in;
    out_len_ = ps.out_len;
    out_lba_ = ps.out_lba;
    status_ = ps.status;
    sense_key_ = ps.sense_key;
    asc_ = ps.asc;
    last_op_ = ps.last_op;
    unit_attention_ = ps.unit_attention;
    return true;
}

bool ScsiDisk::state(rs7000lcd::StateIO &s)
{
    if (s.writing()) {
        write_proto_state(s);
        return s.ok();
    }
    ProtoState ps;
    if (!read_proto_state(s, ps)) return false;
    return apply_proto_state(ps);
}

bool Mb89352::load_staged(rs7000lcd::StateIO &s, StagedTargets &out)
{
    s.tag("spc");
    uint8_t reg[16] = {};
    uint8_t id = 7, ints = 0, ph = 0;
    uint64_t select_due = 0, dbytes = 0, pos = 0, want = 0;
    int connected = -1;
    bool atn = false, ack = false, xfer = false, xfer_dma = false;
    std::vector<uint8_t> buf;
    uint32_t tc = 0;

    s.v(reg); s.v(id); s.v(ints); s.v(select_due); s.v(dbytes);
    s.v(connected); s.v(atn); s.v(ack); s.v(ph);
    s.vec(buf, 16u << 20);
    s.v(pos); s.v(want); s.v(xfer); s.v(xfer_dma); s.v(tc);
    if (!s.ok()) return false;
    if (id > 7 || connected < -1 || connected > 7 || !valid_spc_phase(ph) ||
        pos > buf.size() || want > (16u << 20)) {
        s.fail("invalid SPC state");
        return false;
    }

    uint8_t mask = 0;
    s.v(mask);
    if (!s.ok()) return false;
    out = StagedTargets{};
    out.mask = mask;
    for (int i = 0; i < 8; ++i) {
        if (!(mask & (1u << i))) continue;
        std::vector<uint8_t> slot;
        s.vec(slot, 32u << 20);
        if (!s.ok()) return false;
        rs7000lcd::StateIO r(slot.data(), slot.size());
        if (!ScsiDisk::read_proto_state(r, out.proto[i])) { s.fail(r.error()); return false; }
        if (r.position() != slot.size()) { s.fail("trailing bytes in SCSI target state"); return false; }
    }

    std::memcpy(reg_, reg, sizeof reg_);
    id_ = id; ints_ = ints; select_due_ = select_due; data_bytes = dbytes;
    connected_ = connected; atn_ = atn; ack_ = ack; phase_ = Phase(ph);
    buf_ = std::move(buf); pos_ = size_t(pos); want_ = size_t(want);
    xfer_ = xfer; xfer_dma_ = xfer_dma; tc_ = tc;
    return true;
}

void Mb89352::commit_targets(const StagedTargets &st)
{
    bool connected_valid = connected_ >= 0 && ((st.mask & (1u << connected_)) != 0) && target[connected_] != nullptr;
    for (int i = 0; i < 8; ++i) {
        if (!target[i]) continue;
        if (st.mask & (1u << i)) {
            const bool matched = target[i]->apply_proto_state(st.proto[i]);
            if (!matched && connected_ == i) connected_valid = false;
        } else {
            // Host attached a drive that was absent at save time: clear any pre-load protocol state.
            target[i]->clear_protocol_state();
        }
    }
    if (connected_ >= 0 && !connected_valid) {
        connected_ = -1;
        xfer_ = false;
        xfer_dma_ = false;
        tc_ = 0;
        buf_.clear();
        pos_ = 0;
        want_ = 0;
    }
}

void Mb89352::state(rs7000lcd::StateIO &s)
{
    if (s.writing()) {
        s.tag("spc");
        s.v(reg_); s.v(id_); s.v(ints_); s.v(select_due_); s.v(data_bytes);
        s.v(connected_); s.v(atn_); s.v(ack_);
        uint8_t ph = uint8_t(phase_);
        s.v(ph);
        s.vec(buf_, 16u << 20);
        uint64_t pos = pos_, want = want_;
        s.v(pos); s.v(want); s.v(xfer_); s.v(xfer_dma_); s.v(tc_);
        uint8_t mask = 0;
        for (int i = 0; i < 8; ++i)
            if (target[i]) mask |= uint8_t(1u << i);
        s.v(mask);
        for (int i = 0; i < 8 && s.ok(); ++i) {
            if (!(mask & (1u << i))) continue;
            std::vector<uint8_t> slot;
            rs7000lcd::StateIO w(slot);
            target[i]->write_proto_state(w);
            if (!w.ok()) { s.fail(w.error()); return; }
            s.vec(slot, 32u << 20);
        }
        return;
    }
    StagedTargets st;
    if (!load_staged(s, st)) return;
    commit_targets(st);
}

}  // namespace a4000
