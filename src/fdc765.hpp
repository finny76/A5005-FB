// Floppy controller at 0xE00000 (uPD765 command set; docs/FINDINGS.md sections 9-11) with one drive and an optional disk image.
//
//   0xE00001 read  = main status (bit 7 RQM, 6 DIO, 4 busy)        0xE00001 write = drive control (0xE1, 0xD1, 0xFF seen)
//   0xE00003       = data (commands, parameters, results)         0xE00005 read  = bit 6 interrupt pending
// The interrupt goes to IRQ1 through port F bit 4.  Sector data moves by the SH7043A DMAC (external request, source or destination 0xE00003):
// the board gives a callback that moves the bytes and updates the channel, and the controller calls it once per command.
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace rs7000lcd { class StateIO; }

namespace a4000 {

class Fdc765 {
public:
    // dma(buf, n, to_memory): move up to n bytes between buf and the DMA channel that serves the FDC; returns the bytes moved (-1: no channel set up)
    std::function<int(uint8_t *buf, int n, bool to_memory)> dma;
    std::function<long()> dma_left;   // bytes the channel still has to move (0 = terminal count reached)

    // The disk image: a plain sector dump, cylinder / head / sector order.  Geometry from the size: 1440 KB (80 x 2 x 18 x 512),
    // 720 KB (80 x 2 x 9 x 512), 1200 KB (80 x 2 x 15 x 512), 1232 KB (77 x 2 x 8 x 1024).  Returns false for any other size.
    static bool known_size(size_t n) { return n == 1474560 || n == 737280 || n == 1228800 || n == 1261568; }
    bool insert(std::vector<uint8_t> image, bool write_protect, bool dirty = false)
    {
        static const struct { size_t size; int cyl, spt, n; } geo[] = {
            {1474560, 80, 18, 2}, {737280, 80, 9, 2}, {1228800, 80, 15, 2}, {1261568, 77, 8, 3}};
        for (const auto &g : geo)
            if (image.size() == g.size) {
                empty_polls_ = 0;
                disk_ = std::move(image); cyls_ = g.cyl; spt_ = g.spt; n_ = g.n; wp_ = write_protect; dirty_ = dirty; changed_ = true;
                return true;
            }
        return false;
    }
    // The drive is a PC-type 3.5" drive: READY is always on (ST3 bit 5) and a disk change shows only in the DSKCHG latch (ST3 bit 3), which
    // a step pulse clears once a disk is in.  The firmware's driver (0x18C756) checks the latch whenever a DISK page asks for the floppy;
    // a not-READY drive would mark the floppy absent until the next power-on (0x015D8C7C).  So no ready-change interrupt either.
    void eject() { disk_.clear(); changed_ = true; empty_polls_ = 0; }
    // ST3 reads that found the drive empty since the last eject (the firmware's poll has seen the floppy go: 3 in one check)
    int empty_polls() const { return empty_polls_; }
    bool has_disk() const { return !disk_.empty(); }
    bool dirty() const { return dirty_; }
    bool write_protected() const { return wp_; }
    bool changed() const { return changed_; }
    const std::vector<uint8_t> &image() const { return disk_; }
    void clear_dirty() { dirty_ = false; }

    uint8_t msr() const { return st_ == Idle ? 0x80 : st_ == Params ? 0x90 : 0xD0; }
    bool irq() const { return int_pending_ || res_int_; }
    uint8_t control() const { return ctl_; }
    // drive control 0xE00001: 0xE1 is written before the 1.2 s spin-up wait, 0xD1 / 0xFF otherwise; bit 4 low = motor on [?]
    bool motor_on() const { return ctl_written_ && !(ctl_ & 0x10); }
    void control_w(uint8_t v) { ctl_ = v; ctl_written_ = true; }
    uint8_t last_cmd() const { return cmd_; }
    void state(rs7000lcd::StateIO &s);
    // Transfers only host-owned disk image/geometry/dirty state (leaves controller registers intact).
    void adopt_media_from(Fdc765 &src)
    {
        disk_ = std::move(src.disk_);
        cyls_ = src.cyls_; spt_ = src.spt_; n_ = src.n_;
        wp_ = src.wp_; dirty_ = src.dirty_;
    }
    void take_media(std::vector<uint8_t> &out, bool &wp, bool &dirty)
    {
        out = std::move(disk_);
        wp = wp_;
        dirty = dirty_;
        disk_.clear();
        wp_ = false;
        dirty_ = false;
    }

    void write(uint8_t v)
    {
        if (st_ == Idle) {
            cmd_ = v; got_ = 0;
            if (v == 0x2B) { need_ = 3; st_ = Params; return; }   // vendor command, 3 parameters, no result (sent from 0x18C608)
            switch (v & 0x1F) {
            case 0x03: case 0x0F: need_ = 2; break;                // specify, seek
            case 0x04: case 0x07: case 0x0A: case 0x12: need_ = 1; break;   // sense drive, recalibrate, read id, perpendicular
            case 0x13: need_ = 3; break;                           // configure
            case 0x0D: need_ = 5; break;                           // format track
            case 0x06: case 0x05: case 0x02: case 0x0C: case 0x09: case 0x11: case 0x19: case 0x1D: need_ = 8; break;
            default: need_ = 0; break;                             // sense interrupt, version, dump registers, invalid
            }
            if (need_) st_ = Params; else finish();
        } else if (st_ == Params) {
            par_[got_++] = v;
            if (got_ >= need_) finish();
        }
    }

    uint8_t read()
    {
        if (st_ != Result) return 0;
        res_int_ = false;
        const uint8_t v = res_[rpos_++];
        if (rpos_ >= nres_) st_ = Idle;
        return v;
    }

private:
    enum State { Idle, Params, Result } st_ = Idle;
    uint8_t cmd_ = 0, ctl_ = 0, pcn_ = 0;
    bool ctl_written_ = false;
    int need_ = 0, got_ = 0, nres_ = 0, rpos_ = 0;
    uint8_t par_[9] = {}, res_[10] = {};
    bool int_pending_ = false, res_int_ = false;
    uint8_t int_st0_ = 0;

    std::vector<uint8_t> disk_;
    int cyls_ = 80, spt_ = 18, n_ = 2;
    bool wp_ = false, dirty_ = false, changed_ = true;
    int empty_polls_ = 0;

    int sector_size() const { return 128 << n_; }
    long offset(int c, int h, int r) const
    {
        if (c < 0 || c >= cyls_ || h < 0 || h > 1 || r < 1 || r > spt_) return -1;
        return ((long(c) * 2 + h) * spt_ + (r - 1)) * sector_size();
    }
    void push(uint8_t v) { res_[nres_++] = v; }
    void result7(uint8_t st0, uint8_t st1, uint8_t st2, uint8_t c, uint8_t h, uint8_t r, uint8_t n)
    {
        push(st0); push(st1); push(st2); push(c); push(h); push(r); push(n);
        res_int_ = true;                                          // the 765 interrupts at the start of the result phase
    }

    // read data / write data / read deleted / write deleted: sectors R..EOT on (C, H), then head 1 with MT, until the DMA count ends
    void transfer(bool write)
    {
        const uint8_t us = par_[0] & 3, hd = (par_[0] >> 2) & 1;
        uint8_t c = par_[1], h = par_[2], r = par_[3], n = par_[4], eot = par_[5];
        const bool mt = cmd_ & 0x80;
        if (!has_disk()) { result7(uint8_t(0x48 | hd << 2 | us), 0, 0, c, h, r, n); return; }   // not ready
        if (write && wp_) { result7(uint8_t(0x40 | hd << 2 | us), 0x02, 0, c, h, r, n); return; }   // not writable
        if (n != n_ || c != pcn_) { result7(uint8_t(0x40 | hd << 2 | us), 0x04, c != pcn_ ? 0x10 : 0, c, h, r, n); return; }   // no data / wrong cylinder
        const int ss = sector_size();
        std::vector<uint8_t> buf(size_t(ss), 0);
        for (;;) {
            const long off = offset(c, h, r);
            if (off < 0) { result7(uint8_t(0x40 | h << 2 | us), 0x04, 0, c, h, r, n); return; }   // sector not found
            int moved;
            if (write) {
                moved = dma ? dma(buf.data(), ss, false) : -1;
                if (moved > 0) { std::copy(buf.begin(), buf.begin() + moved, disk_.begin() + off); dirty_ = true; }
            } else {
                std::copy(disk_.begin() + off, disk_.begin() + off + ss, buf.begin());
                moved = dma ? dma(buf.data(), ss, true) : -1;
            }
            if (moved <= 0) { result7(uint8_t(h << 2 | us), 0, 0, c, h, r, n); return; }   // terminal count before this sector (or no DMA)
            // next sector
            bool end_of_cyl = false;
            if (r < eot) ++r;
            else if (mt && h == 0) { h = 1; r = 1; }
            else { ++c; r = 1; end_of_cyl = true; }
            const bool tc = moved < ss || (dma_left && dma_left() == 0);
            if (tc) { result7(uint8_t(h << 2 | us), 0, 0, c, h, r, n); return; }          // normal end at terminal count
            if (end_of_cyl) { result7(uint8_t(0x40 | h << 2 | us), 0x80, 0, c, h, r, n); return; }   // ran past EOT: end of cylinder
        }
    }

    void format()
    {
        const uint8_t us = par_[0] & 3, hd = (par_[0] >> 2) & 1, n = par_[1], sc = par_[2], fill = par_[4];
        if (!has_disk()) { result7(uint8_t(0x48 | hd << 2 | us), 0, 0, 0, 0, 0, n); return; }
        if (wp_) { result7(uint8_t(0x40 | hd << 2 | us), 0x02, 0, 0, 0, 0, n); return; }
        for (int i = 0; i < sc; i++) {
            uint8_t id[4] = {};
            if (dma) dma(id, 4, false);                           // C, H, R, N of each sector
            const long off = offset(id[0], id[1], id[2]);
            if (off >= 0 && id[3] == n_) { std::fill(disk_.begin() + off, disk_.begin() + off + sector_size(), fill); dirty_ = true; }
        }
        result7(uint8_t(hd << 2 | us), 0, 0, pcn_, hd, sc, n);
    }

    void finish()
    {
        nres_ = 0; rpos_ = 0;
        const uint8_t us = par_[0] & 3, hd = (par_[0] >> 2) & 1;
        switch (cmd_ & 0x1F) {
        case 0x03: break;                                                         // specify
        case 0x04:                                                                // sense drive status -> ST3
            // bit 3 is the drive's disk-change latch on this board, not "two-sided": set after an insert / eject and while the drive is
            // empty, cleared by a step with a disk in (the check at 0x18C760 needs it set, then clear after its seek 1 / recalibrate)
            push(uint8_t((wp_ && has_disk() ? 0x40 : 0) | 0x20 | (pcn_ == 0 ? 0x10 : 0) | (changed_ || !has_disk() ? 0x08 : 0) | (par_[0] & 7)));
            if (!has_disk()) empty_polls_++;
            break;
        case 0x07: if (has_disk() && pcn_ != 0) changed_ = false; pcn_ = 0; int_pending_ = true; int_st0_ = uint8_t(0x20 | us); break;   // recalibrate
        case 0x0F: if (has_disk() && pcn_ != par_[1]) changed_ = false; pcn_ = par_[1]; int_pending_ = true; int_st0_ = uint8_t(0x20 | hd << 2 | us); break;   // seek
        case 0x08:                                                                // sense interrupt status
            if (int_pending_) { push(int_st0_); push(pcn_); int_pending_ = false; } else push(0x80);
            break;
        case 0x10: push(0x90); break;                                             // version: enhanced controller
        case 0x0A:                                                                // read id
            if (has_disk()) result7(uint8_t(hd << 2 | us), 0, 0, pcn_, hd, 1, uint8_t(n_));
            else result7(uint8_t(0x48 | hd << 2 | us), 0, 0, 0, 0, 0, 0);
            break;
        case 0x06: case 0x0C: case 0x02: transfer(false); break;                  // read data / read deleted / read track
        case 0x05: case 0x09: transfer(true); break;                              // write data / write deleted
        case 0x0D: format(); break;
        case 0x13: case 0x12: break;                                              // configure / perpendicular
        case 0x0E: break;   // sent after every operation and never read back: no result phase on this controller (not the 82077's DUMPREG)
        case 0x0B: if (cmd_ == 0x2B) break; push(0x80); break;
        default: push(0x80); break;                                               // invalid command
        }
        st_ = nres_ ? Result : Idle;
    }
};

}  // namespace a4000
