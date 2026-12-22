// A SCSI direct-access disk (or a read-only CD-ROM) backed by an image in memory: 512-byte blocks (2048 for a CD-ROM).
// Commands: TEST UNIT READY, REZERO, REQUEST SENSE, FORMAT UNIT, READ(6/10), WRITE(6/10), SEEK, INQUIRY, MODE SELECT(6), MODE SENSE(6/10),
// START STOP, PREVENT ALLOW, READ CAPACITY, VERIFY, SYNCHRONIZE CACHE, READ TOC (CD-ROM); anything else: CHECK CONDITION, ILLEGAL REQUEST.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace rs7000lcd { class StateIO; }

namespace a4000 {

// one track of a CD-ROM, for READ TOC (src/cd_image.hpp makes them from .cue sheets and raw images)
struct CdTrack { int number = 1; bool audio = false; uint32_t start = 0; };

// Where a target's blocks live: the whole image in memory, or a reader supplied by the host (a large image the browser hands over as a
// File and reads in slices) with the writes kept here, 512 bytes at a time, on top of it.
class BlockStore {
public:
    virtual ~BlockStore() = default;
    virtual uint64_t size() const = 0;
    virtual void read(uint64_t off, uint8_t *dst, size_t n) = 0;
    virtual void write(uint64_t off, const uint8_t *src, size_t n) = 0;
    virtual const std::vector<uint8_t> *image() const { return nullptr; }   // the memory store's bytes
    virtual const std::vector<CdTrack> *tracks() const { return nullptr; }   // a CD image's tracks (else: one data track)
};

class MemoryStore : public BlockStore {
public:
    explicit MemoryStore(std::vector<uint8_t> img) : img_(std::move(img))
    {
        img_.resize((img_.size() + 2047) / 2048 * 2048, 0);   // whole 2048-byte blocks, so any block length divides it
        if (img_.empty()) img_.resize(2048, 0);
    }
    uint64_t size() const override { return img_.size(); }
    void read(uint64_t off, uint8_t *dst, size_t n) override { std::memcpy(dst, img_.data() + off, n); }
    void write(uint64_t off, const uint8_t *src, size_t n) override { std::memcpy(img_.data() + off, src, n); }
    const std::vector<uint8_t> *image() const override { return &img_; }
private:
    std::vector<uint8_t> img_;
};

class HostStore : public BlockStore {
public:
    using Reader = std::function<void(uint64_t off, uint8_t *dst, size_t n)>;
    using Writer = std::function<void(uint64_t off, const uint8_t *src, size_t n)>;
    // with a writer, writes go straight through to the host (an image file written back) instead of the overlay
    HostStore(uint64_t size, Reader rd, Writer wr = {}) : size_(size / 2048 * 2048), rd_(std::move(rd)), wr_(std::move(wr)) {}
    uint64_t size() const override { return size_; }
    void read(uint64_t off, uint8_t *dst, size_t n) override
    {
        rd_(off, dst, n);
        if (ovl_.empty()) return;
        for (auto it = ovl_.lower_bound(off / 512); it != ovl_.end() && it->first * 512 < off + n; ++it) {
            const uint64_t b = it->first * 512, from = std::max(b, off), to = std::min(b + 512, off + n);
            std::memcpy(dst + (from - off), it->second.data() + (from - b), size_t(to - from));
        }
    }
    void write(uint64_t off, const uint8_t *src, size_t n) override
    {
        if (wr_) { wr_(off, src, n); return; }
        for (uint64_t p = off; p < off + n;) {
            const uint64_t blk = p / 512, b = blk * 512, to = std::min(b + 512, off + n);
            auto it = ovl_.find(blk);
            if (it == ovl_.end()) { it = ovl_.emplace(blk, std::vector<uint8_t>(512)).first; if (p != b || to != b + 512) rd_(b, it->second.data(), 512); }
            std::memcpy(it->second.data() + (p - b), src + (p - off), size_t(to - p));
            p = to;
        }
    }
    const std::map<uint64_t, std::vector<uint8_t>> &overlay() const { return ovl_; }   // written 512-byte blocks, by block number
private:
    uint64_t size_;
    Reader rd_;
    Writer wr_;
    std::map<uint64_t, std::vector<uint8_t>> ovl_;
};

class ScsiDisk {
public:
    ScsiDisk(std::vector<uint8_t> image, bool cdrom = false, std::string vendor = "EMULATED", std::string product = "A4000 DISK")
        : ScsiDisk(std::make_shared<MemoryStore>(std::move(image)), cdrom, std::move(vendor), std::move(product)) {}
    ScsiDisk(std::shared_ptr<BlockStore> store, bool cdrom, std::string vendor, std::string product)
        : st_(std::move(store)), cdrom_(cdrom), vendor_(std::move(vendor)), product_(std::move(product))
    {
        bs_ = cdrom_ ? 2048 : 512;
    }

    static size_t cdb_length(uint8_t op) { return op < 0x20 ? 6 : op < 0x60 ? 10 : op >= 0xA0 && op < 0xC0 ? 12 : 6; }

    void bus_reset() { unit_attention_ = true; bs_ = cdrom_ ? 2048 : 512; }
    bool dirty() const { return dirty_; }
    void clean() { dirty_ = false; }
    const std::vector<uint8_t> *image() const { return st_->image(); }   // null for a host store
    BlockStore &store() { return *st_; }
    uint32_t blocks() const { return uint32_t(std::min<uint64_t>(st_->size() / bs_, 0xFFFFFFFFu)); }

    // one command: sets up the data to send (data_in), the data expected (data_out_length) and the status
    bool trace = false;
    void command(const std::vector<uint8_t> &cdb)
    {
        command_(cdb);
        if (trace) { std::fprintf(stderr, "scsi cmd"); for (uint8_t b : cdb) std::fprintf(stderr, " %02x", b); std::fprintf(stderr, " -> status %02x in %zu out %zu bs %zu sense %x/%02x\n", status_, in_.size(), out_len_, bs_, sense_key_, asc_); }
    }
    void command_(const std::vector<uint8_t> &cdb)
    {
        in_.clear(); out_len_ = 0; out_lba_ = 0; status_ = 0;
        const uint8_t op = cdb.empty() ? 0xFF : cdb[0];
        auto lba6 = [&] { return uint32_t(cdb[1] & 0x1F) << 16 | uint32_t(cdb[2]) << 8 | cdb[3]; };
        auto lba10 = [&] { return uint32_t(cdb[2]) << 24 | uint32_t(cdb[3]) << 16 | uint32_t(cdb[4]) << 8 | cdb[5]; };
        auto len10 = [&] { return uint32_t(cdb[7]) << 8 | cdb[8]; };
        last_op_ = op;

        if (unit_attention_ && op != 0x12 && op != 0x03) {           // first command after a reset (not INQUIRY / REQUEST SENSE)
            unit_attention_ = false;
            return check(0x06, 0x29);                                // UNIT ATTENTION, power on / reset
        }
        switch (op) {
        case 0x00: case 0x01: case 0x1B: case 0x1E: case 0x35: case 0x0B: case 0x2B: break;   // TUR, REZERO, START STOP, PREVENT, SYNC, SEEK
        case 0x03: {                                                 // REQUEST SENSE
            uint8_t s[18] = {0x70, 0, sense_key_, 0, 0, 0, 0, 10, 0, 0, 0, 0, asc_, 0, 0, 0, 0, 0};
            in_.assign(s, s + std::min<size_t>(18, cdb[4] ? cdb[4] : 4));
            sense_key_ = 0; asc_ = 0;
            break;
        }
        case 0x04: {                                                 // FORMAT UNIT
            if (cdrom_) return check(0x05, 0x20);
            const std::vector<uint8_t> z(65536, 0);
            for (uint64_t o = 0; o < st_->size(); o += z.size()) st_->write(o, z.data(), size_t(std::min<uint64_t>(z.size(), st_->size() - o)));
            dirty_ = true;
            break;
        }
        case 0x12: {                                                 // INQUIRY
            uint8_t q[36] = {};
            q[0] = cdrom_ ? 0x05 : 0x00; q[1] = cdrom_ ? 0x80 : 0x00; q[2] = 0x02; q[3] = 0x02; q[4] = 31;
            std::memset(q + 8, ' ', 28);
            std::memcpy(q + 8, vendor_.data(), std::min<size_t>(8, vendor_.size()));
            std::memcpy(q + 16, product_.data(), std::min<size_t>(16, product_.size()));
            std::memcpy(q + 32, "1.0 ", 4);
            in_.assign(q, q + std::min<size_t>(36, cdb[4]));
            break;
        }
        case 0x25: {                                                 // READ CAPACITY
            const uint32_t last = blocks() - 1;
            const uint8_t c[8] = {uint8_t(last >> 24), uint8_t(last >> 16), uint8_t(last >> 8), uint8_t(last), 0, 0, uint8_t(bs_ >> 8), uint8_t(bs_)};
            in_.assign(c, c + 8);
            break;
        }
        case 0x08: return read(lba6(), cdb[4] ? cdb[4] : 256);
        case 0x28: return read(lba10(), len10());
        case 0x0A: return write(lba6(), cdb[4] ? cdb[4] : 256);
        case 0x2A: case 0x2E: return write(lba10(), len10());
        case 0x2F: break;                                            // VERIFY: always fine
        case 0x15: out_len_ = cdb[4]; out_lba_ = UINT32_MAX; break; // MODE SELECT(6): take the data and ignore it
        case 0x1A: case 0x5A: {                                      // MODE SENSE(6/10): header + block descriptor (+ an empty page list)
            const uint32_t n = blocks();
            std::vector<uint8_t> m;
            if (op == 0x1A) m = {11, uint8_t(cdrom_ ? 0x05 : 0x00), 0, 8};
            else m = {0, 14, uint8_t(cdrom_ ? 0x05 : 0x00), 0, 0, 0, 0, 8};
            const uint8_t bd[8] = {0, uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n), 0, 0, uint8_t(bs_ >> 8), uint8_t(bs_)};
            m.insert(m.end(), bd, bd + 8);
            const size_t want = op == 0x1A ? cdb[4] : len10();
            m.resize(std::min(m.size(), want ? want : m.size()));
            in_ = m;
            break;
        }
        case 0x43: {                                                 // READ TOC (CD-ROM): the image's tracks, or one data track
            if (!cdrom_) return check(0x05, 0x20);
            in_ = toc(cdb);
            if (in_.empty()) return check(0x05, 0x24);               // invalid field (no such track)
            in_.resize(std::min<size_t>(in_.size(), len10() ? len10() : in_.size()));
            break;
        }
        default: return check(0x05, 0x20);                           // ILLEGAL REQUEST, invalid command
        }
    }

    size_t data_in_length() const { return in_.size(); }
    std::vector<uint8_t> data_in() const { return in_; }
    size_t data_out_length() const { return out_len_; }
    void data_out(const std::vector<uint8_t> &d)
    {
        if (out_lba_ == UINT32_MAX) {                                // MODE SELECT data: header (4) + block descriptor (8) sets the block length
            if (d.size() >= 12 && d[3] >= 8) {
                const size_t len = size_t(d[9]) << 16 | size_t(d[10]) << 8 | d[11];
                if (len == 512 || len == 1024 || len == 2048) bs_ = len;   // the A4000 sets 512 on a CD-ROM before reading
            }
            return;
        }
        const uint64_t off = uint64_t(out_lba_) * bs_;
        if (off + d.size() <= st_->size()) { st_->write(off, d.data(), d.size()); dirty_ = true; }
    }
    uint8_t status() const { return status_; }
    uint8_t last_op() const { return last_op_; }
    // Transient SCSI protocol state (excludes BlockStore image bytes) for failure-atomic state restore.
    struct ProtoState {
        bool cdrom = false;
        uint64_t size = 0;
        size_t bs = 512;
        std::vector<uint8_t> in;
        size_t out_len = 0;
        uint32_t out_lba = 0;
        uint8_t status = 0, sense_key = 0, asc = 0, last_op = 0;
        bool unit_attention = true;
    };
    void write_proto_state(rs7000lcd::StateIO &s) const;
    static bool read_proto_state(rs7000lcd::StateIO &s, ProtoState &out);
    // Applies parsed protocol state; returns false (and resets target) if geometry/kind differs.
    bool apply_proto_state(const ProtoState &ps);
    void clear_protocol_state();
    bool state(rs7000lcd::StateIO &s);

private:
    std::shared_ptr<BlockStore> st_;
    bool cdrom_;
    std::string vendor_, product_;
    size_t bs_ = 512;
    std::vector<uint8_t> in_;
    size_t out_len_ = 0;
    uint32_t out_lba_ = 0;
    uint8_t status_ = 0, sense_key_ = 0, asc_ = 0, last_op_ = 0;
    bool unit_attention_ = true, dirty_ = false;

    // READ TOC data: format 0 (the tracks from cdb[6] on, then the lead-out) or 1 (the first track of the last session);
    // addresses as LBA or, with cdb[1] bit 1, as MSF (LBA + 150 frames)
    std::vector<uint8_t> toc(const std::vector<uint8_t> &cdb) const
    {
        std::vector<CdTrack> one{CdTrack{}};
        const std::vector<CdTrack> &ts = st_->tracks() && !st_->tracks()->empty() ? *st_->tracks() : one;
        const uint32_t leadout = uint32_t(st_->size() / 2048);
        const bool msf = cdb.size() > 1 && (cdb[1] & 2);
        const int format = cdb.size() > 9 ? cdb[9] >> 6 : 0;
        auto addr = [&](std::vector<uint8_t> &v, uint32_t lba) {
            if (msf) { const uint32_t f = lba + 150; v.insert(v.end(), {0, uint8_t(f / 4500), uint8_t(f / 75 % 60), uint8_t(f % 75)}); }
            else v.insert(v.end(), {uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba)});
        };
        auto entry = [&](std::vector<uint8_t> &v, int number, bool audio, uint32_t lba) {
            v.insert(v.end(), {0, uint8_t(audio ? 0x10 : 0x14), uint8_t(number), 0});
            addr(v, lba);
        };
        std::vector<uint8_t> v = {0, 0, uint8_t(ts.front().number), uint8_t(ts.back().number)};
        if (format == 1) {
            v[2] = 1; v[3] = 1;
            entry(v, ts.front().number, ts.front().audio, ts.front().start);
        } else {
            const int from = cdb.size() > 6 ? cdb[6] : 0;
            if (from > ts.back().number && from != 0xAA) return {};
            for (const CdTrack &t : ts) if (t.number >= from) entry(v, t.number, t.audio, t.start);
            entry(v, 0xAA, false, leadout);
        }
        const size_t len = v.size() - 2;
        v[0] = uint8_t(len >> 8); v[1] = uint8_t(len);
        return v;
    }
    void check(uint8_t key, uint8_t asc) { status_ = 0x02; sense_key_ = key; asc_ = asc; in_.clear(); out_len_ = 0; }
    void read(uint32_t lba, uint32_t count)
    {
        if (uint64_t(lba) + count > blocks()) return check(0x05, 0x21);   // LBA out of range
        in_.resize(size_t(count) * bs_);
        st_->read(uint64_t(lba) * bs_, in_.data(), in_.size());
    }
    void write(uint32_t lba, uint32_t count)
    {
        if (cdrom_) return check(0x07, 0x27);                        // write protected
        if (uint64_t(lba) + count > blocks()) return check(0x05, 0x21);
        out_lba_ = lba; out_len_ = size_t(count) * bs_;
    }
};

}  // namespace a4000
