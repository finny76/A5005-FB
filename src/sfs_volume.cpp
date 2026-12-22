// The A4000's own hard-disk file system: see sfs_volume.hpp and docs/FINDINGS.md section 27.
#include "sfs_volume.hpp"

#include <algorithm>
#include <cstring>

namespace a4000fs {
namespace {

#include "sfs_format_template.inc"

constexpr uint32_t kItabBlocks = 358, kRecs = 14, kRecLen = 72, kInodes = kItabBlocks * kRecs;
uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t be16(const uint8_t *p) { return uint16_t(p[0] << 8 | p[1]); }
void put32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
void put16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
const char kMagic[] = "YAMAHA_dev3";

}  // namespace

bool SfsVolume::is_sfs(const SectorImage &img)
{
    return img.sectors() > 8 && std::memcmp(img.at(0), kMagic, 11) == 0;
}

std::vector<uint32_t> SfsVolume::partitions(const SectorImage &img)
{
    std::vector<uint32_t> v;
    if (!is_sfs(img)) return v;
    // the first partition from the disk header, the next ones each after the one before (a partition's length at +2, 0x11C)
    uint32_t p = be32(img.at(1) + 0xA8);
    while (p + 8 < img.sectors() && std::memcmp(img.at(p + 2), kMagic, 11) == 0 && v.size() < 16) {
        v.push_back(p);
        const uint32_t len = be32(img.at(p + 2) + 0x11C);
        if (!len) break;
        p += len;
    }
    return v;
}

bool SfsVolume::open(SectorImage &img, uint32_t part, std::string *err)
{
    img_ = &img;
    part_ = part;
    if (part + 8 >= img.sectors() || std::memcmp(img.at(part + 2), kMagic, 11) != 0) { if (err) *err = "no SFS partition there"; return false; }
    const uint8_t *sb = img.at(part + 2);
    nblocks_ = be32(sb + 0x90);
    bmap2_ = be32(sb + 0x9C);
    itab_ = be32(sb + 0xA4);
    if (!nblocks_ || part + 2ull * nblocks_ > img.sectors() + 2 || !itab_ || itab_ + kItabBlocks >= nblocks_) {
        if (err) *err = "SFS partition header out of range";
        return false;
    }
    return true;
}

std::string SfsVolume::partition_name() const
{
    std::string s(reinterpret_cast<const char *>(img_->at(part_ + 2) + 0x40), 16);
    while (!s.empty() && (s.back() == ' ' || s.back() == 0)) s.pop_back();
    return s;
}

bool SfsVolume::get_inode(uint32_t n, Inode *in) const
{
    if (n >= kInodes) return false;
    const uint8_t *r = blk(itab_ + n / kRecs) + 2 + kRecLen * (n % kRecs);
    in->blocks = be32(r);
    in->size = be32(r + 4);
    for (int k = 0; k < 4; ++k)
        for (int j = 0; j < 3; ++j) in->ext[k][j] = be32(r + 8 + 12 * k + 4 * j);
    std::memcpy(in->tail, r + 0x38, 16);
    return in->tail[8] != 0;
}

void SfsVolume::put_inode(uint32_t n, const Inode &in)
{
    uint8_t *b = blk(itab_ + n / kRecs);
    put16(b, 1);
    uint8_t *r = b + 2 + kRecLen * (n % kRecs);
    put32(r, in.blocks);
    put32(r + 4, in.size);
    for (int k = 0; k < 4; ++k)
        for (int j = 0; j < 3; ++j) put32(r + 8 + 12 * k + 4 * j, in.ext[k][j]);
    std::memcpy(r + 0x38, in.tail, 16);
}

bool SfsVolume::read(uint32_t n, std::vector<uint8_t> *out, std::string *err) const
{
    Inode in;
    if (!get_inode(n, &in)) { if (err) *err = "inode " + std::to_string(n) + " not in use"; return false; }
    if (be32(in.tail) != 0xFFFFFFFFu || be32(in.tail + 4) != 0xFFFFFFFFu) {
        if (err) *err = "inode " + std::to_string(n) + " has more than 4 extents (not read yet)";
        return false;
    }
    out->clear();
    out->reserve(in.size);
    for (int k = 0; k < 4 && out->size() < in.size; ++k) {
        const uint32_t st = in.ext[k][0], nb = in.ext[k][1], by = in.ext[k][2];
        if (!nb) continue;   // a slot can be empty with the next one in use
        if (st + nb > nblocks_ || by > nb * 1024u) { if (err) *err = "inode " + std::to_string(n) + ": extent out of range"; return false; }
        const uint8_t *p = blk(st);
        out->insert(out->end(), p, p + std::min<size_t>(by, in.size - out->size()));
    }
    if (out->size() != in.size) { if (err) *err = "inode " + std::to_string(n) + ": extents shorter than the file"; return false; }
    return true;
}

bool SfsVolume::list(uint32_t dir, std::vector<SfsEntry> *out, std::string *err) const
{
    std::vector<uint8_t> raw;
    if (!read(dir, &raw, err)) return false;
    out->clear();
    for (size_t o = 0; o + 32 <= raw.size(); o += 32) {
        const uint8_t *e = &raw[o];
        const uint16_t nl = be16(e + 2);
        const uint32_t ino = be32(e + 4);
        if (!nl || nl > 25) continue;
        SfsEntry s;
        s.name.assign(reinterpret_cast<const char *>(e + 8), nl - 1);
        if (s.name == "." || s.name == "..") continue;
        s.inode = ino;
        Inode in;
        if (!get_inode(ino, &in)) continue;
        s.dir = in.tail[8] == 0x94;
        s.size = in.size;
        out->push_back(s);
    }
    return true;
}

// ---- making a disk ----

bool SfsVolume::format(SectorImage &img, const std::string &name, std::string *err)
{
    const uint32_t S = uint32_t(img.sectors());
    if (S < (64u << 11) || S > (2048u << 11)) { if (err) *err = "an SFS disk is 64 MB .. 2 GB here"; return false; }
    std::fill(img.data.begin(), img.data.end(), 0);
    for (const auto &r : kFormatTemplate) std::memcpy(img.at(r.lba) + r.off, r.bytes, r.len);
    const uint32_t part = 3, N = S - part, NB = N / 2, bmb = (NB + 8191) / 8192, bmap2 = 2 + bmb, itab = bmap2 + bmb;
    for (uint32_t l : {0u, 1u}) { put32(img.at(l) + 0xA0, S); put32(img.at(l) + 0xAC, N); }
    for (uint32_t l : {part, part + 2}) {
        uint8_t *sb = img.at(l);
        put32(sb + 0x90, NB);
        put32(sb + 0x9C, bmap2);
        put32(sb + 0xA4, itab);
        put32(sb + 0x11C, N);
        put32(sb + 0x14C, S);
        put32(sb + 0x17C, N);
        std::string nm = name.substr(0, 16);
        nm.resize(16, ' ');
        std::memcpy(sb + 0x40, nm.data(), 16);
    }
    SfsVolume v;
    if (!v.open(img, part, err)) return false;
    // inode 0 "sfserram" (bmb blocks), 1 the root (2 blocks), 2 "sfserrlog" (empty); the data blocks from the inode table's end
    const uint32_t data0 = itab + kItabBlocks;
    Inode ram;
    ram.blocks = bmb; ram.size = bmb * 1024;
    ram.ext[0][0] = data0; ram.ext[0][1] = bmb; ram.ext[0][2] = bmb * 1024;
    const uint8_t ram_tail[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x94, 0, 0, 0, 0, 1, 0, 1};
    std::memcpy(ram.tail, ram_tail, 16);
    v.put_inode(0, ram);
    Inode root;
    root.blocks = 2; root.size = 128;
    root.ext[0][0] = data0 + bmb; root.ext[0][1] = 2; root.ext[0][2] = 128;
    const uint8_t root_tail[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x94, 'd', 'i', 'r', 0, 2, 0, 0};
    std::memcpy(root.tail, root_tail, 16);
    v.put_inode(1, root);
    Inode log;
    const uint8_t log_tail[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x94, 0, 0, 0, 0, 1, 0, 0};
    std::memcpy(log.tail, log_tail, 16);
    v.put_inode(2, log);
    uint8_t *rd = v.blk(data0 + bmb);
    auto ent = [&](int i, const char *nm, uint32_t ino) {
        uint8_t *e = rd + 32 * i;
        put16(e, 32);
        put16(e + 2, uint16_t(std::strlen(nm) + 1));
        put32(e + 4, ino);
        std::memcpy(e + 8, nm, std::strlen(nm));
    };
    ent(0, ".", 1); ent(1, "..", 1); ent(2, "sfserrlog", 2); ent(3, "sfserram", 0);
    for (uint32_t b = data0; b < data0 + bmb + 2; ++b)
        for (uint32_t m : {2u, bmap2}) v.blk(m + b / 8192)[(b % 8192) / 8] |= uint8_t(0x80 >> (b % 8));
    return true;
}

bool SfsVolume::alloc(uint32_t n, uint32_t *start)
{
    // the first run of n free blocks after the inode table (first fit)
    uint32_t run = 0;
    for (uint32_t b = itab_ + kItabBlocks; b < nblocks_; ++b) {
        const bool used = blk(2 + b / 8192)[(b % 8192) / 8] & (0x80 >> (b % 8));
        run = used ? 0 : run + 1;
        if (run == n) {
            *start = b + 1 - n;
            for (uint32_t k = *start; k <= b; ++k)
                for (uint32_t m : {2u, bmap2_}) blk(m + k / 8192)[(k % 8192) / 8] |= uint8_t(0x80 >> (k % 8));
            std::memset(blk(*start), 0, size_t(n) * 1024);
            return true;
        }
    }
    return false;
}

bool SfsVolume::new_inode(uint32_t *n)
{
    Inode in;
    for (uint32_t k = 3; k < kInodes; ++k)
        if (!get_inode(k, &in)) { *n = k; return true; }
    return false;
}

bool SfsVolume::add_entry(uint32_t dir, const std::string &name, uint32_t ino, std::string *err)
{
    // "sfserrlog"'s flag: 0 as FORMAT leaves it, 1 once anything was written.  With 0 and anything on the disk, the A4000 stops
    // responding when it lists the disk (FINDINGS 27).
    Inode lg;
    get_inode(2, &lg);
    if (lg.tail[15] != 1) { lg.tail[15] = 1; put_inode(2, lg); }
    Inode d;
    if (!get_inode(dir, &d) || d.tail[8] != 0x94) { if (err) *err = "not a directory"; return false; }
    if (d.ext[1][1]) { if (err) *err = "directory too large"; return false; }
    if (d.size + 32 > d.ext[0][1] * 1024u) {
        // grow: a new run twice the size, the entries copied over
        uint32_t st;
        const uint32_t nb = d.ext[0][1] * 2;
        if (!alloc(nb, &st)) { if (err) *err = "disk full"; return false; }
        std::memcpy(blk(st), blk(d.ext[0][0]), d.size);
        for (uint32_t k = d.ext[0][0]; k < d.ext[0][0] + d.ext[0][1]; ++k)
            for (uint32_t m : {2u, bmap2_}) blk(m + k / 8192)[(k % 8192) / 8] &= uint8_t(~(0x80 >> (k % 8)));
        d.ext[0][0] = st; d.ext[0][1] = nb; d.blocks = nb;
    }
    uint8_t *e = blk(d.ext[0][0]) + d.size;
    std::memset(e, 0, 32);
    put16(e, 32);
    put16(e + 2, uint16_t(name.size() + 1));
    put32(e + 4, ino);
    std::memcpy(e + 8, name.data(), std::min<size_t>(name.size(), 24));
    d.size += 32;
    d.ext[0][2] = d.size;
    put_inode(dir, d);
    return true;
}

bool SfsVolume::mkdir(uint32_t dir, const std::string &name, uint32_t *ino, std::string *err)
{
    if (name.empty() || name.size() > 23) { if (err) *err = "bad name"; return false; }
    uint32_t n, st;
    if (!new_inode(&n)) { if (err) *err = "no free inode"; return false; }
    if (!alloc(2, &st)) { if (err) *err = "disk full"; return false; }
    Inode in;
    in.blocks = 2; in.size = 64;
    in.ext[0][0] = st; in.ext[0][1] = 2; in.ext[0][2] = 64;
    const uint8_t tail[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x94, 'd', 'i', 'r', 0, 2, 0, 1};
    std::memcpy(in.tail, tail, 16);
    uint8_t *e = blk(st);
    put16(e, 32); put16(e + 2, 2); put32(e + 4, n); e[8] = '.';
    put16(e + 32, 32); put16(e + 34, 3); put32(e + 36, dir); e[40] = '.'; e[41] = '.';
    put_inode(n, in);
    if (!add_entry(dir, name, n, err)) return false;
    Inode p;
    get_inode(dir, &p);
    p.tail[13] = uint8_t(p.tail[13] + 1);   // the parent's link count: one more ".."
    put_inode(dir, p);
    *ino = n;
    return true;
}

bool SfsVolume::write_file(uint32_t dir, const std::string &name, const std::vector<uint8_t> &data, std::string *err)
{
    if (name.empty() || name.size() > 23) { if (err) *err = "bad name"; return false; }
    uint32_t n, st = 0;
    if (!new_inode(&n)) { if (err) *err = "no free inode"; return false; }
    const uint32_t nb = std::max<uint32_t>(2, uint32_t((data.size() + 2047) / 2048 * 2));
    if (!alloc(nb, &st)) { if (err) *err = "disk full"; return false; }
    std::memcpy(blk(st), data.data(), data.size());
    Inode in;
    in.blocks = nb; in.size = uint32_t(data.size());
    in.ext[0][0] = st; in.ext[0][1] = nb; in.ext[0][2] = uint32_t(data.size());
    const uint8_t tail[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x9e, 0, 0, 0, 0, 1, 0, 1};
    std::memcpy(in.tail, tail, 16);
    put_inode(n, in);
    return add_entry(dir, name, n, err);
}

uint64_t SfsVolume::free_bytes() const
{
    uint64_t f = 0;
    for (uint32_t b = itab_ + kItabBlocks; b < nblocks_; ++b)
        if (!(blk(2 + b / 8192)[(b % 8192) / 8] & (0x80 >> (b % 8)))) f += 1024;
    return f;
}

}  // namespace a4000fs
