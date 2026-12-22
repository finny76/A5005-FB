// 24LC32-style I2C serial EEPROM (4 KB, 12-bit addresses, 32-byte write pages), driven by bit-banged SCL / SDA.
// The board feeds it the levels the CPU drives; sda_out() is the level the EEPROM adds (false = it pulls the line low).
// No write-cycle busy time: the chip acknowledges at once.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace a4000 {

class Eeprom24 {
public:
    explicit Eeprom24(size_t size = 4096) : mem_(size, 0xFF) {}

    std::vector<uint8_t> &data() { return mem_; }
    const std::vector<uint8_t> &data() const { return mem_; }
    bool dirty() const { return dirty_; }
    void clear_dirty() const { dirty_ = false; }
    bool busy() const { return state_ != Idle; }
    uint64_t write_count() const { return writes_; }

    // The master's SCL and SDA levels (the level it drives, or the pulled-up high when the pin is an input).
    void master(bool scl, bool sda)
    {
        if (scl && pscl_) {                         // SDA moving while SCL stays high
            if (psda_ && !sda) start();
            else if (!psda_ && sda) stop();
        } else if (scl && !pscl_) rising(sda);
        else if (!scl && pscl_) falling();
        pscl_ = scl;
        psda_ = sda;
    }

    bool sda_out() const { return out_; }           // true = released

    template <typename IO> void state(IO &s)
    {
        s.tag("eeprom");
        if (s.writing()) {
            s.fixed(mem_, "EEPROM");
            uint8_t st = uint8_t(state_);
            s.v(st); s.v(bit_);
            s.v(shift_); s.v(txbyte_); s.v(addr_);
            s.v(pscl_); s.v(psda_); s.v(out_); s.v(tx_); s.v(txnext_); s.v(master_ack_);
            return;
        }
        std::vector<uint8_t> mem_tmp(mem_.size(), 0xFF);
        s.fixed(mem_tmp, "EEPROM");
        uint8_t st = 0;
        int bit = 0;
        uint8_t shift = 0, txbyte = 0;
        uint32_t addr = 0;
        bool pscl = true, psda = true, out = true, tx = false, txnext = false, mack = false;
        s.v(st); s.v(bit);
        s.v(shift); s.v(txbyte); s.v(addr);
        s.v(pscl); s.v(psda); s.v(out); s.v(tx); s.v(txnext); s.v(mack);
        if (!s.ok()) return;
        if (st > uint8_t(Wdata)) { s.fail("invalid EEPROM state"); return; }
        if (bit < 0 || bit > 9) { s.fail("invalid EEPROM bit counter"); return; }
        mem_ = std::move(mem_tmp);
        state_ = State(st); bit_ = bit;
        shift_ = shift; txbyte_ = txbyte; addr_ = addr;
        pscl_ = pscl; psda_ = psda; out_ = out; tx_ = tx; txnext_ = txnext; master_ack_ = mack;
    }

private:
    enum State { Idle, Dev, AddrHi, AddrLo, Wdata };

    void start() { state_ = Dev; bit_ = 0; shift_ = 0; tx_ = false; txnext_ = false; out_ = true; }
    void stop() { state_ = Idle; bit_ = 0; tx_ = false; txnext_ = false; out_ = true; }

    void rising(bool sda)
    {
        if (state_ == Idle) return;
        ++bit_;
        if (bit_ <= 8) {
            if (!tx_) shift_ = uint8_t(shift_ << 1 | (sda ? 1 : 0));
        } else {
            if (tx_) master_ack_ = !sda;            // the 9th clock of a byte we sent: SDA low = acknowledged
        }
    }

    void load_byte()
    {
        if (mem_.empty()) { txbyte_ = 0xFF; out_ = true; return; }
        txbyte_ = mem_[addr_ % mem_.size()];
        addr_ = uint32_t((addr_ + 1) % mem_.size());
        out_ = (txbyte_ & 0x80) != 0;
    }

    void falling()
    {
        if (state_ == Idle) return;
        if (bit_ == 8 && !tx_) {                    // a whole byte received: decide the acknowledge for the 9th clock
            bool ack = true;
            switch (state_) {
            case Dev:
                if ((shift_ & 0xF0) == 0xA0) {
                    if (shift_ & 1) txnext_ = true; // read: start sending after the acknowledge
                    else state_ = AddrHi;
                } else { ack = false; state_ = Idle; }
                break;
            case AddrHi: addr_ = uint32_t(shift_ & 0x0F) << 8; state_ = AddrLo; break;
            case AddrLo: addr_ |= shift_; state_ = Wdata; break;
            case Wdata:
                if (!mem_.empty()) {
                    const size_t i = addr_ % mem_.size();
                    if (mem_[i] != shift_) {
                        mem_[i] = shift_;
                        dirty_ = true;
                        ++writes_;
                    }
                }
                addr_ = (addr_ & ~31u) | ((addr_ + 1) & 31u);
                break;
            default: break;
            }
            out_ = !ack;                            // low = acknowledge
        } else if (bit_ == 9) {
            bit_ = 0;
            shift_ = 0;
            if (txnext_) { txnext_ = false; tx_ = true; load_byte(); }
            else if (tx_) {
                if (master_ack_) load_byte();
                else { tx_ = false; state_ = Idle; out_ = true; }
            } else out_ = true;
        } else if (tx_ && bit_ >= 1 && bit_ <= 7) {
            out_ = ((txbyte_ >> (7 - bit_)) & 1) != 0;
        } else if (tx_ && bit_ == 8) {
            out_ = true;                            // let go of SDA for the master's acknowledge
        }
    }

    std::vector<uint8_t> mem_;
    State state_ = Idle;
    int bit_ = 0;
    uint8_t shift_ = 0, txbyte_ = 0;
    uint32_t addr_ = 0;
    bool pscl_ = true, psda_ = true, out_ = true, tx_ = false, txnext_ = false, master_ack_ = false;
    mutable bool dirty_ = false;
    uint64_t writes_ = 0;
};

}  // namespace a4000
