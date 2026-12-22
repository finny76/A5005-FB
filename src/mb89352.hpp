// Fujitsu MB89352 SCSI protocol controller (SPC) at 0x800000, registers on odd addresses (0x800001 + 2n); the DMA data port is 0x800021
// (DACK cycles reach DREG).  Interrupt: IRQ1 via port F bit 7.  docs/FINDINGS.md sections 11-12.
//
//  n  read            write          n  read   write
//  0  BDID (1 << id)  BDID (id)      8  PCTL   PCTL
//  1  SCTL            SCTL           9  MBC    -
//  2  SCMD            SCMD           A  DREG   DREG
//  3  TMOD            TMOD           B  TEMP   TEMP
//  4  INTS            INTS (1 = clr) C  TCH    TCH
//  5  PSNS            SDGC           D  TCM    TCM
//  6  SSTS            -              E  TCL    TCL
//  7  SERR            -              F  EXBF   -
//
// Behind it: up to 7 SCSI targets (ScsiDisk, src/scsi_disk.hpp).  The model is "instant": a selection or a transfer completes as soon as the
// command is written (or, for DMA, as soon as the DMAC channel for 0x800021 is enabled).
#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <vector>

#include "scsi_disk.hpp"

namespace rs7000lcd { class StateIO; }

namespace a4000 {

class Mb89352 {
public:
    // phases, as the MSG / C/D / I/O bits of PSNS and PCTL bits 2-0
    enum Phase : uint8_t { DataOut = 0, DataIn = 1, Command = 2, Status = 3, MsgOut = 6, MsgIn = 7 };

    std::shared_ptr<ScsiDisk> target[8];
    // dma(buf, n, to_memory): move up to n bytes between buf and the DMAC channel that serves 0x800021; -1 = no channel enabled yet
    std::function<int(uint8_t *buf, int n, bool to_memory)> dma;
    bool trace = false;

    void reset()
    {
        for (auto &r : reg_) r = 0;
        id_ = 7; ints_ = 0; select_due_ = 0; connected_ = -1; atn_ = false; ack_ = false;
        xfer_ = false; xfer_dma_ = false; tc_ = 0;
        phase_ = MsgIn; buf_.clear(); pos_ = 0;
    }

    uint8_t read(int n)
    {
        switch (n & 15) {
        case 0x0: return uint8_t(1u << id_);
        case 0x4: return ints_;
        case 0x5: return psns();
        case 0x6: return ssts();
        case 0x7: return 0x00;                                       // SERR
        case 0x9: return uint8_t(tc_ & 15);                         // MBC
        case 0xA: return dreg_read();
        case 0xB: return connected_ >= 0 && in_phase() ? cur_byte() : reg_[0xB];   // TEMP: the byte on the bus while the target sends
        case 0xC: return uint8_t(tc_ >> 16);
        case 0xD: return uint8_t(tc_ >> 8);
        case 0xE: return uint8_t(tc_);
        default: return reg_[n & 15];
        }
    }

    void write(int n, uint8_t v, uint64_t now, uint64_t select_cycles)
    {
        n &= 15;
        if (trace) std::fprintf(stderr, "spc w%X <- %02X (phase %d, conn %d, tc %u)\n", unsigned(n), v, int(phase_), connected_, unsigned(tc_));
        switch (n) {
        case 0x0: id_ = v & 7; break;
        case 0x1:
            reg_[1] = v;
            if (v & 0x80) { ints_ = 0; select_due_ = 0; connected_ = -1; xfer_ = false; }   // reset and disable
            break;
        case 0x2: reg_[2] = v; command(v, now, select_cycles); break;
        case 0x4: ints_ &= uint8_t(~v); break;                       // writing 1s clears interrupt causes
        case 0x5: break;                                             // SDGC
        case 0xA: dreg_write(v); break;
        case 0xC: tc_ = (tc_ & 0x00FFFF) | uint32_t(v) << 16; break;
        case 0xD: tc_ = (tc_ & 0xFF00FF) | uint32_t(v) << 8; break;
        case 0xE: tc_ = (tc_ & 0xFFFF00) | v; break;
        default: reg_[n] = v; break;
        }
    }

    void tick(uint64_t now)
    {
        if (select_due_ && now >= select_due_) { select_due_ = 0; ints_ |= 0x04; }   // selection time-out
        if (xfer_ && xfer_dma_) run_dma();
    }
    // the board polls while a DMA transfer waits for its channel
    uint64_t next_event(uint64_t now) const { return select_due_ ? select_due_ : (xfer_ && xfer_dma_) ? now + 2000 : 0; }
    bool irq() const { return (reg_[1] & 0x01) && ints_; }          // SCTL bit 0 = interrupt enable
    // Staged target states parsed during load before committing into host-attached ScsiDisk instances.
    struct StagedTargets {
        uint8_t mask = 0;
        ScsiDisk::ProtoState proto[8];
    };
    void state(rs7000lcd::StateIO &s);
    // Failure-atomic staged load: validates SPC and target protocol states without touching host targets.
    bool load_staged(rs7000lcd::StateIO &s, StagedTargets &out);
    void commit_targets(const StagedTargets &st);

private:
    uint8_t reg_[16] = {};
    uint8_t id_ = 7, ints_ = 0;
    uint64_t select_due_ = 0;
public:
    uint64_t data_bytes = 0;                                         // data-phase bytes so far (Board::disk_bytes)
private:
    int connected_ = -1;
    bool atn_ = false, ack_ = false;
    Phase phase_ = MsgIn;
    std::vector<uint8_t> buf_;          // bytes of the current phase (target -> initiator) or collected (initiator -> target)
    size_t pos_ = 0;
    size_t want_ = 0;                   // bytes the target expects in an out phase
    bool xfer_ = false, xfer_dma_ = false;
    uint32_t tc_ = 0;

    bool in_phase() const { return phase_ & 1; }
    // a program transfer in an in phase: the bytes the FIFO would hold now (it fills from the target while the CPU reads DREG)
    size_t pio_avail() const
    {
        if (!xfer_ || xfer_dma_ || connected_ < 0 || !in_phase() || (reg_[8] & 7) != phase_) return 0;
        return std::min<size_t>({tc_, buf_.size() - std::min(pos_, buf_.size()), 8});
    }
    uint8_t cur_byte() const { return pos_ < buf_.size() ? buf_[pos_] : 0; }

    uint8_t psns() const
    {
        if (connected_ < 0) return 0x00;
        uint8_t v = 0x08 | phase_;                                   // BSY + MSG / C/D / I/O
        if (!ack_) v |= 0x80;                                        // REQ
        else v |= 0x40;                                              // ACK
        if (atn_) v |= 0x20;
        return v;
    }
    uint8_t ssts() const
    {
        uint8_t v = 0;
        if (connected_ >= 0) v |= 0x80;                              // connected as initiator
        if (select_due_ || xfer_) v |= 0x20;                         // SPC busy
        if (xfer_) v |= 0x10;                                        // transfer in progress
        if (tc_ == 0) v |= 0x04;
        const size_t fifo = pio_avail();                             // DREG (the 8-byte FIFO) full / empty
        if (fifo >= 8) v |= 0x02; else if (fifo == 0) v |= 0x01;
        return v;
    }

    // ---- the target side ----
    void enter(Phase p)
    {
        phase_ = p; pos_ = 0; buf_.clear(); want_ = 0; ack_ = false;
        auto &t = target[connected_];
        switch (p) {
        case Command: want_ = 6; break;                              // grows to 10 / 12 once the opcode is known
        case DataIn: buf_ = t->data_in(); break;
        case DataOut: want_ = t->data_out_length(); break;
        case Status: buf_.push_back(t->status()); break;
        case MsgIn: buf_.push_back(0x00); break;                     // COMMAND COMPLETE
        case MsgOut: want_ = 1; break;
        }
    }
    void next_phase()                                                // the current phase has all its bytes
    {
        auto &t = target[connected_];
        switch (phase_) {
        case MsgOut: enter(Command); break;                          // IDENTIFY (and anything else) is accepted
        case Command:
            t->command(buf_);
            enter(t->data_in_length() ? DataIn : t->data_out_length() ? DataOut : Status);
            break;
        case DataOut: t->data_out(buf_); enter(Status); break;
        case DataIn: enter(Status); break;
        case Status: enter(MsgIn); break;
        case MsgIn:                                                  // COMMAND COMPLETE sent: the target releases the bus
            connected_ = -1; xfer_ = false; ints_ |= 0x20;           // disconnected
            break;
        }
    }
    // one byte across the bus in the current phase; returns false when the phase does not take / give more bytes
    bool out_byte(uint8_t v)
    {
        if (connected_ < 0 || in_phase()) return false;
        if (phase_ == DataOut && want_ >= 512) data_bytes++;   // (block transfers: not the small replies of a drive's status polls)
        buf_.push_back(v);
        if (phase_ == Command && buf_.size() == 1) want_ = ScsiDisk::cdb_length(v);
        if (buf_.size() >= want_) next_phase();
        return true;
    }
    bool in_byte(uint8_t &v)
    {
        if (connected_ < 0 || !in_phase() || pos_ >= buf_.size()) return false;
        v = buf_[pos_++];
        if (phase_ == DataIn && buf_.size() >= 512) data_bytes++;
        if (pos_ >= buf_.size()) next_phase();
        return true;
    }

    // ---- SPC commands ----
    void command(uint8_t v, uint64_t now, uint64_t select_cycles)
    {
        if (v & 0x10) {                                              // RST out: SCSI bus reset
            connected_ = -1; xfer_ = false; ints_ |= 0x01;
            for (auto &t : target) if (t) t->bus_reset();
        }
        switch (v >> 5) {
        case 0: connected_ = -1; xfer_ = false; select_due_ = 0; break;   // bus release
        case 1: {                                                    // select: TEMP = own id bit | target id bit
            const uint8_t ids = uint8_t(reg_[0xB] & ~(1u << id_));
            int tid = -1;
            for (int i = 0; i < 8; i++) if (ids & (1u << i)) { tid = i; break; }
            if (tid >= 0 && target[tid]) {
                connected_ = tid; ints_ |= 0x10;                     // command complete: selection done
                enter(atn_ ? MsgOut : Command);
                if (trace) std::fprintf(stderr, "spc: selected id %d (%s)\n", tid, atn_ ? "with ATN" : "no ATN");
            } else select_due_ = now + select_cycles;                // nobody answers: time-out later
            break;
        }
        case 2: atn_ = false; break;                                 // reset ATN
        case 3: atn_ = true; break;                                  // set ATN
        case 4:                                                      // transfer TC bytes in the phase PCTL names
            xfer_ = true; xfer_dma_ = !(v & 0x04);
            if ((reg_[8] & 7) != phase_) { xfer_ = false; ints_ |= 0x08; break; }   // phase mismatch: service required
            if (xfer_dma_) run_dma();                                // program transfer: the CPU moves the bytes through DREG, and
            break;                                                   // the SPC stays busy (and the command completes) until TC runs out
        case 5: xfer_ = false; break;                                // transfer pause
        case 6:                                                      // reset ACK/REQ: the target moves on
            if (ack_) { ack_ = false; uint8_t b; if (in_phase()) in_byte(b); else out_byte(reg_[0xB]); }
            break;
        case 7: ack_ = true; break;                                  // set ACK/REQ (manual: TEMP holds the byte)
        }
    }

    // DREG read: in an in phase during a transfer the next byte from the target (program transfer, or DMA acknowledged through DREG);
    // the transfer completes when TC runs out or the target changes phase.  (Before, a program transfer queued all its bytes at once and
    // completed at the start, so the firmware's PIO loop, which waits for SPC busy to clear, ended without reading any: ISO 9660 CDs.)
    uint8_t dreg_read()
    {
        if (!xfer_ || connected_ < 0 || !in_phase() || (reg_[8] & 7) != phase_) return 0;
        uint8_t b = 0;
        if (in_byte(b) && tc_) --tc_;
        if (!tc_ || connected_ < 0 || (reg_[8] & 7) != phase_) finish_xfer();
        return b;
    }
    void dreg_write(uint8_t v)
    {
        if (!xfer_ || connected_ < 0 || in_phase()) return;
        if (out_byte(v) && tc_) --tc_;
        if (!tc_ || connected_ < 0 || (reg_[8] & 7) != phase_) finish_xfer();
    }
    void finish_xfer()
    {
        if (!xfer_) return;
        const bool phase_changed = connected_ < 0 || (reg_[8] & 7) != phase_;
        if (tc_ == 0 || phase_changed) {
            xfer_ = false;
            ints_ |= 0x10;                                           // command complete
            if (tc_ && connected_ >= 0) ints_ |= 0x08;               // the target changed phase before the count ran out
        }
    }
    void run_dma()
    {
        if (!dma || connected_ < 0) return;
        const bool in = in_phase();
        std::vector<uint8_t> chunk;
        while (xfer_ && tc_ && connected_ >= 0 && (reg_[8] & 7) == phase_) {
            if (in) {
                const size_t n = std::min<size_t>(tc_, buf_.size() - pos_);
                if (!n) break;
                chunk.assign(buf_.begin() + long(pos_), buf_.begin() + long(pos_ + n));
                const int moved = dma(chunk.data(), int(n), true);
                if (moved <= 0) return;                              // channel not ready yet: try again later
                for (int i = 0; i < moved; i++) { uint8_t b; in_byte(b); }
                tc_ -= uint32_t(moved);
            } else {
                const size_t n = std::min<size_t>(tc_, want_ > buf_.size() ? want_ - buf_.size() : 0);
                if (!n) break;
                chunk.assign(n, 0);
                const int moved = dma(chunk.data(), int(n), false);
                if (moved <= 0) return;
                for (int i = 0; i < moved; i++) out_byte(chunk[size_t(i)]);
                tc_ -= uint32_t(moved);
            }
        }
        finish_xfer();
    }
};

}  // namespace a4000
