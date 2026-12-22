#include "fat_volume.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include "rs7000lcd/portable_time.hpp"

namespace a4000fs {

namespace {
inline uint16_t rd16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t rd32(const uint8_t* p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24); }
inline void wr16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void wr32(uint8_t* p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }

std::string upper(std::string s) { for (auto& c : s) c = char(std::toupper(uint8_t(c))); return s; }

void pack_name(const std::string& n, uint8_t out[11]) {
    std::memset(out, ' ', 11);
    const auto dot = n.rfind('.');
    const std::string base = dot == std::string::npos ? n : n.substr(0, dot);
    const std::string ext = dot == std::string::npos ? "" : n.substr(dot + 1);
    for (size_t i = 0; i < base.size() && i < 8; ++i) out[i] = uint8_t(std::toupper(uint8_t(base[i])));
    for (size_t i = 0; i < ext.size() && i < 3; ++i) out[8 + i] = uint8_t(std::toupper(uint8_t(ext[i])));
}

std::string unpack_name(const uint8_t* e) {
    std::string b((const char*)e, 8), x((const char*)e + 8, 3);
    while (!b.empty() && b.back() == ' ') b.pop_back();
    while (!x.empty() && x.back() == ' ') x.pop_back();
    return x.empty() ? b : b + "." + x;
}

void put_dos_time(uint8_t* e, std::time_t t) {
    std::tm tm{};
    if (t <= 0) t = 315532800 + 86400 * 365;   // 1981-01-01, a valid DOS date
    gmtime_r(&t, &tm);
    int y = std::max(80, tm.tm_year) - 80;
    if (y > 127) y = 127;
    const uint16_t d = uint16_t(y << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
    const uint16_t tt = uint16_t(tm.tm_hour << 11 | tm.tm_min << 5 | (tm.tm_sec / 2));
    wr16(e + 22, tt); wr16(e + 24, d); wr16(e + 18, d);
}

std::time_t get_dos_time(const uint8_t* e) {
    const uint16_t t = rd16(e + 22), d = rd16(e + 24);
    std::tm tm{};
    tm.tm_year = 80 + (d >> 9); tm.tm_mon = ((d >> 5) & 15) - 1; tm.tm_mday = d & 31;
    tm.tm_hour = t >> 11; tm.tm_min = (t >> 5) & 63; tm.tm_sec = (t & 31) * 2;
    if (tm.tm_mon < 0 || tm.tm_mday == 0) return 0;
    return timegm(&tm);
}
}  // namespace

std::string FatVolume::short_name(const std::string& host, const std::vector<std::string>& taken) {
    auto clean = [](const std::string& s, size_t maxlen) {
        std::string o;
        for (char ch : s) {
            const unsigned char c = ch;
            if (c == ' ' || c == '.') continue;
            if (std::isalnum(c) || std::strchr("!#$%&'()-@^_`{}~", c)) o += char(std::toupper(c)); else o += '_';
        }
        return o.substr(0, maxlen);
    };
    const auto dot = host.rfind('.');
    std::string base = clean(dot == std::string::npos || dot == 0 ? host : host.substr(0, dot), 8);
    std::string ext = dot == std::string::npos || dot == 0 ? "" : clean(host.substr(dot + 1), 3);
    if (base.empty()) base = "_";
    const bool lossless = (dot == std::string::npos ? host.size() : dot) <= 8 && ext.size() == (dot == std::string::npos ? 0 : host.size() - dot - 1) &&
                          upper(host) == (ext.empty() ? base : base + "." + ext);
    auto make = [&](const std::string& b) { return ext.empty() ? b : b + "." + ext; };
    std::string cand = make(base);
    auto clash = [&](const std::string& c) { return std::find(taken.begin(), taken.end(), c) != taken.end(); };
    if (lossless && !clash(cand)) return cand;
    for (int n = 1; n < 100000; ++n) {
        const std::string suf = "~" + std::to_string(n);
        cand = make(base.substr(0, 8 - suf.size()) + suf);
        if (!clash(cand)) return cand;
    }
    return cand;
}

// ---- format --------------------------------------------------------------

bool FatVolume::format(SectorImage& img, Layout layout, const std::string& label, std::string* err) {
    std::fill(img.data.begin(), img.data.end(), uint8_t(0));
    const uint32_t start = layout == Layout::Mbr ? 32 : 0;
    if (img.sectors() <= start + 64) { if (err) *err = "image too small"; return false; }
    const uint32_t total = uint32_t(img.sectors()) - start;

    // Cluster size by the usual Microsoft table; FAT12 below 4085 clusters.
    uint32_t spc = 1;
    if (total > 8400) {
        spc = total <= 32680 ? 2 : total <= 262144 ? 4 : total <= 524288 ? 8 : total <= 1048576 ? 16 : 32;
    }
    bool fat16 = false;
    uint32_t root_entries = 512, fat_sectors = 0, clusters = 0;
    for (;; spc *= 2) {
        const uint32_t root_secs = root_entries * 32 / 512;
        // iterate: clusters depend on FAT size, FAT size on clusters
        for (int it = 0; it < 4; ++it) {
            const uint32_t data = total - 1 - 2 * fat_sectors - root_secs;
            clusters = data / spc;
            fat16 = clusters >= 4085;
            const uint32_t bytes = fat16 ? (clusters + 2) * 2 : ((clusters + 2) * 3 + 1) / 2;
            fat_sectors = (bytes + 511) / 512;
        }
        const uint32_t data = total - 1 - 2 * fat_sectors - root_secs;
        clusters = data / spc;
        if (!(clusters > 65524) || spc >= 128) break;
    }
    if (clusters > 65524) { if (err) *err = "volume too large for FAT16"; return false; }

    uint8_t* bs = img.at(start);
    bs[0] = 0xEB; bs[1] = 0x3E; bs[2] = 0x90;
    std::memcpy(bs + 3, "EMI-DOS ", 8);          // same OEM name as the OS's own templates
    wr16(bs + 11, 512); bs[13] = uint8_t(spc); wr16(bs + 14, 1); bs[16] = 2;
    wr16(bs + 17, root_entries);
    if (total < 65536) wr16(bs + 19, total); else wr32(bs + 32, total);
    bs[21] = 0xF8;
    wr16(bs + 22, fat_sectors);
    wr16(bs + 24, 32); wr16(bs + 26, 4);        // CHS geometry: unused by the OS, plausible for a PC reader
    wr32(bs + 28, start);
    bs[36] = 0x80; bs[38] = 0x29; wr32(bs + 39, 0x52533730);
    char lab[11]; std::memset(lab, ' ', 11);
    for (size_t i = 0; i < label.size() && i < 11; ++i) lab[i] = char(std::toupper(uint8_t(label[i])));
    std::memcpy(bs + 43, lab, 11);
    std::memcpy(bs + 54, fat16 ? "FAT16   " : "FAT12   ", 8);
    bs[510] = 0x55; bs[511] = 0xAA;
    for (uint32_t f = 0; f < 2; ++f) {
        uint8_t* fat = img.at(start + 1 + f * fat_sectors);
        fat[0] = 0xF8; fat[1] = 0xFF; fat[2] = 0xFF;
        if (fat16) fat[3] = 0xFF;
    }
    if (layout == Layout::Mbr) {
        uint8_t* m = img.at(0);
        uint8_t* p = m + 446;
        p[0] = 0x00; p[1] = 0x01; p[2] = 0x01; p[3] = 0x00;       // CHS of the first sector: not meaningful, LBA is used
        p[4] = fat16 ? (total < 32680 ? 0x04 : 0x06) : 0x01;
        p[5] = 0xFE; p[6] = 0xFF; p[7] = 0xFF;
        wr32(p + 8, start); wr32(p + 12, total);
        m[510] = 0x55; m[511] = 0xAA;
    }
    return true;
}

// a FAT boot sector (BPB) at `lba` that fits the image: the 0x55AA signature is not required (a disk formatted by the
// A4000 / A5000 has none)
bool FatVolume::is_boot_sector(const SectorImage& img, uint32_t lba) {
    if (lba >= img.sectors()) return false;
    const uint8_t* bs = img.at(lba);
    if (bs[0] != 0xEB && bs[0] != 0xE9 && bs[21] != 0xF0 && bs[21] < 0xF8) return false;   // a jump, or at least a media byte
    const uint32_t spc = bs[13], res = rd16(bs + 14), nf = bs[16], fs = rd16(bs + 22);
    uint32_t total = rd16(bs + 19);
    if (!total) total = rd32(bs + 32);
    if (rd16(bs + 11) != 512 || !spc || (spc & (spc - 1)) || !res || nf < 1 || nf > 2 || !fs || !rd16(bs + 17)) return false;
    return total > res + nf * fs && lba + uint64_t(total) <= img.sectors();
}

std::vector<uint32_t> FatVolume::find_volumes(const SectorImage& img) {
    std::vector<uint32_t> v;
    if (img.sectors() == 0) return v;
    if (is_boot_sector(img, 0)) { v.push_back(0); return v; }
    const uint8_t* s0 = img.at(0);                    // a partition table (with or without its signature)
    for (int i = 0; i < 4; ++i) {
        const uint8_t* p = s0 + 446 + 16 * i;
        const uint32_t st = rd32(p + 8);
        if (p[4] && st && is_boot_sector(img, st)) v.push_back(st);
    }
    if (!v.empty()) return v;
    // else the boot sectors on the whole disk, one volume after the other: the A4000's own format puts a "YAMAHA_dev3" sector at
    // LBA 0 and its partitions (FAT, "EMI-DOS" boot sectors) further on
    for (uint32_t l = 1; l < img.sectors();) {
        if (!is_boot_sector(img, l)) { ++l; continue; }
        v.push_back(l);
        const uint8_t* bs = img.at(l);
        uint32_t total = rd16(bs + 19);
        if (!total) total = rd32(bs + 32);
        l += total;
    }
    return v;
}

bool FatVolume::open(SectorImage& img, std::string* err) {
    const auto v = find_volumes(img);
    if (v.empty()) {
        img_ = &img; part_start_ = 0;
        const uint8_t* s0 = img.at(0);
        bool blank = true;
        for (int i = 0; i < 512 && blank; ++i) blank = !s0[i];
        if (err) *err = blank ? "no FAT volume (sector 0 is empty)" : "no FAT volume";
        return false;
    }
    return open_at(img, v[0], err);
}

bool FatVolume::open_at(SectorImage& img, uint32_t lba, std::string* err) {
    img_ = &img;
    part_start_ = lba;
    if (!is_boot_sector(img, lba)) { if (err) *err = "bad boot sector"; return false; }
    const uint8_t* bs = img.at(part_start_);
    spc_ = bs[13];
    const uint32_t res = rd16(bs + 14);
    nfats_ = bs[16];
    root_entries_ = rd16(bs + 17);
    uint32_t total = rd16(bs + 19);
    if (!total) total = rd32(bs + 32);
    fat_sectors_ = rd16(bs + 22);
    if (!spc_ || !nfats_ || !fat_sectors_) { if (err) *err = "unsupported BPB (FAT32?)"; return false; }
    fat_start_ = part_start_ + res;
    root_start_ = fat_start_ + nfats_ * fat_sectors_;
    root_sectors_ = (root_entries_ * 32 + 511) / 512;
    data_start_ = root_start_ + root_sectors_;
    clusters_ = (total - res - nfats_ * fat_sectors_ - root_sectors_) / spc_;
    fat16_ = clusters_ >= 4085;
    if (part_start_ + total > img.sectors()) { if (err) *err = "volume extends past the image"; return false; }
    return true;
}

// ---- FAT -----------------------------------------------------------------

uint32_t FatVolume::fat_get(uint32_t c) const {
    const uint8_t* fat = img_->at(fat_start_);
    if (fat16_) return rd16(fat + c * 2);
    const uint32_t o = c + c / 2;
    const uint32_t v = rd16(fat + o);
    return (c & 1) ? v >> 4 : v & 0xFFF;
}

void FatVolume::fat_set(uint32_t c, uint32_t v) {
    for (uint32_t f = 0; f < nfats_; ++f) {
        uint8_t* fat = img_->at(fat_start_ + f * fat_sectors_);
        if (fat16_) { wr16(fat + c * 2, v); continue; }
        const uint32_t o = c + c / 2;
        uint32_t cur = rd16(fat + o);
        cur = (c & 1) ? (cur & 0x000F) | (v << 4) : (cur & 0xF000) | (v & 0xFFF);
        wr16(fat + o, cur);
    }
}

uint32_t FatVolume::free_clusters() const {
    uint32_t n = 0;
    for (uint32_t c = 2; c < clusters_ + 2; ++c) n += fat_get(c) == 0;
    return n;
}

bool FatVolume::alloc_chain(uint32_t n, uint32_t* first, std::string* err) {
    *first = 0;
    if (!n) return true;
    std::vector<uint32_t> got;
    for (uint32_t c = 2; c < clusters_ + 2 && got.size() < n; ++c)
        if (fat_get(c) == 0) got.push_back(c);
    if (got.size() < n) { if (err) *err = "disk full"; return false; }
    const uint32_t eoc = fat16_ ? 0xFFFF : 0xFFF;
    for (size_t i = 0; i < got.size(); ++i) fat_set(got[i], i + 1 < got.size() ? got[i + 1] : eoc);
    *first = got[0];
    return true;
}

void FatVolume::free_chain(uint32_t c) {
    const uint32_t lim = fat16_ ? 0xFFF8 : 0xFF8;
    while (c >= 2 && c < lim) { const uint32_t nx = fat_get(c); fat_set(c, 0); c = nx; }
}

std::vector<uint32_t> FatVolume::chain(uint32_t c) const {
    std::vector<uint32_t> v;
    const uint32_t lim = fat16_ ? 0xFFF8 : 0xFF8;
    while (c >= 2 && c < lim && v.size() <= clusters_) { v.push_back(c); c = fat_get(c); }
    return v;
}

uint8_t* FatVolume::cluster_ptr(uint32_t c) const { return img_->at(data_start_ + size_t(c - 2) * spc_); }

// ---- directories ---------------------------------------------------------

uint8_t* FatVolume::entry_ptr(uint32_t dir, uint32_t idx, bool grow, std::string* err) {
    if (dir == 0) {
        if (idx >= root_entries_) { if (err) *err = "root directory full"; return nullptr; }
        return img_->at(root_start_) + idx * 32;
    }
    const uint32_t per = spc_ * 512 / 32;
    auto ch = chain(dir);
    while (idx / per >= ch.size()) {
        if (!grow) return nullptr;
        uint32_t c;
        if (!alloc_chain(1, &c, err)) return nullptr;
        fat_set(ch.back(), c);
        std::memset(cluster_ptr(c), 0, spc_ * 512);
        ch.push_back(c);
    }
    return cluster_ptr(ch[idx / per]) + (idx % per) * 32;
}

bool FatVolume::find(uint32_t dir, const std::string& name, FatEntry* e, Loc* loc) const {
    uint8_t want[11];
    pack_name(name, want);
    auto* self = const_cast<FatVolume*>(this);
    for (uint32_t i = 0;; ++i) {
        const uint8_t* p = self->entry_ptr(dir, i, false, nullptr);
        if (!p || p[0] == 0) return false;
        if (p[0] == 0xE5 || (p[11] & 0x0F) == 0x0F || (p[11] & 0x08)) continue;
        if (std::memcmp(p, want, 11) == 0) {
            if (e) { e->name = unpack_name(p); e->dir = p[11] & 0x10; e->size = rd32(p + 28); e->cluster = rd16(p + 26); e->mtime = get_dos_time(p); }
            if (loc) *loc = {dir, i};
            return true;
        }
    }
}

std::vector<std::string> FatVolume::split(const std::string& path) {
    std::vector<std::string> v;
    std::string cur;
    for (char c : path) {
        if (c == '/' || c == '\\') { if (!cur.empty()) v.push_back(cur); cur.clear(); } else cur += c;
    }
    if (!cur.empty()) v.push_back(cur);
    return v;
}

bool FatVolume::resolve_dir(const std::vector<std::string>& parts, uint32_t* cluster, std::string* err) const {
    uint32_t cur = 0;
    for (auto& p : parts) {
        FatEntry e;
        if (!find(cur, p, &e, nullptr) || !e.dir) { if (err) *err = "no such directory: " + p; return false; }
        cur = e.cluster;
    }
    *cluster = cur;
    return true;
}

bool FatVolume::add_entry(uint32_t dir, const std::string& name, bool isdir, uint32_t cluster, uint32_t size,
                          std::time_t mtime, std::string* err) {
    uint32_t i = 0;
    uint8_t* p;
    for (;; ++i) {
        p = entry_ptr(dir, i, true, err);
        if (!p) return false;
        if (p[0] == 0 || p[0] == 0xE5) break;
    }
    const bool was_end = p[0] == 0;
    std::memset(p, 0, 32);
    pack_name(name, p);
    p[11] = isdir ? 0x10 : 0x20;
    wr16(p + 26, cluster);
    wr32(p + 28, size);
    put_dos_time(p, mtime);
    if (was_end && dir == 0 && i + 1 < root_entries_) {}      // following entries are already zero
    return true;
}

bool FatVolume::mkdir(const std::string& path, std::time_t mtime, std::string* err) {
    auto parts = split(path);
    if (parts.empty()) return true;
    const std::string name = parts.back();
    parts.pop_back();
    uint32_t parent;
    if (!resolve_dir(parts, &parent, err)) return false;
    FatEntry e;
    if (find(parent, name, &e, nullptr)) return e.dir || (err && (*err = "exists as a file: " + name, false));
    uint32_t c;
    if (!alloc_chain(1, &c, err)) return false;
    std::memset(cluster_ptr(c), 0, spc_ * 512);
    uint8_t* d = cluster_ptr(c);
    std::memset(d, ' ', 11); d[0] = '.'; d[11] = 0x10; wr16(d + 26, c); put_dos_time(d, mtime);
    std::memset(d + 32, ' ', 11); d[32] = d[33] = '.'; d[32 + 11] = 0x10; wr16(d + 32 + 26, parent); put_dos_time(d + 32, mtime);
    return add_entry(parent, name, true, c, 0, mtime, err);
}

bool FatVolume::write_file(const std::string& path, const std::vector<uint8_t>& data, std::time_t mtime, std::string* err) {
    auto parts = split(path);
    if (parts.empty()) { if (err) *err = "empty path"; return false; }
    const std::string name = parts.back();
    parts.pop_back();
    uint32_t parent;
    if (!resolve_dir(parts, &parent, err)) return false;
    FatEntry old; Loc loc;
    if (find(parent, name, &old, &loc)) {
        if (old.dir) { if (err) *err = "is a directory: " + name; return false; }
        free_chain(old.cluster);
        entry_ptr(loc.dir_cluster, loc.index, false, nullptr)[0] = 0xE5;
    }
    const uint32_t cb = cluster_bytes();
    const uint32_t n = uint32_t((data.size() + cb - 1) / cb);
    uint32_t first;
    if (!alloc_chain(n, &first, err)) return false;
    auto ch = chain(first);
    for (size_t i = 0; i < ch.size(); ++i) {
        const size_t off = i * cb;
        const size_t len = std::min<size_t>(cb, data.size() - off);
        std::memcpy(cluster_ptr(ch[i]), &data[off], len);
        if (len < cb) std::memset(cluster_ptr(ch[i]) + len, 0, cb - len);
    }
    if (!add_entry(parent, name, false, first, uint32_t(data.size()), mtime, err)) { free_chain(first); return false; }
    return true;
}

bool FatVolume::read_file(const std::string& path, std::vector<uint8_t>* out, std::string* err) const {
    auto parts = split(path);
    if (parts.empty()) { if (err) *err = "empty path"; return false; }
    const std::string name = parts.back();
    parts.pop_back();
    uint32_t parent;
    if (!resolve_dir(parts, &parent, err)) return false;
    FatEntry e;
    if (!find(parent, name, &e, nullptr) || e.dir) { if (err) *err = "no such file: " + path; return false; }
    out->clear();
    out->reserve(e.size);
    const uint32_t cb = cluster_bytes();
    for (uint32_t c : chain(e.cluster)) {
        const size_t take = std::min<size_t>(cb, e.size - out->size());
        out->insert(out->end(), cluster_ptr(c), cluster_ptr(c) + take);
        if (out->size() >= e.size) break;
    }
    if (out->size() != e.size) { if (err) *err = "truncated chain: " + path; return false; }
    return true;
}

bool FatVolume::list(const std::string& dir, std::vector<FatEntry>* out, std::string* err) const {
    uint32_t cl;
    if (!resolve_dir(split(dir), &cl, err)) return false;
    out->clear();
    auto* self = const_cast<FatVolume*>(this);
    for (uint32_t i = 0;; ++i) {
        const uint8_t* p = self->entry_ptr(cl, i, false, nullptr);
        if (!p || p[0] == 0) break;
        if (p[0] == 0xE5 || (p[11] & 0x0F) == 0x0F || (p[11] & 0x08)) continue;
        if (p[0] == '.') continue;
        FatEntry e;
        e.name = unpack_name(p); e.dir = p[11] & 0x10; e.size = rd32(p + 28); e.cluster = rd16(p + 26); e.mtime = get_dos_time(p);
        out->push_back(e);
    }
    return true;
}

bool FatVolume::exists(const std::string& path, FatEntry* e) const {
    auto parts = split(path);
    if (parts.empty()) return false;
    const std::string name = parts.back();
    parts.pop_back();
    uint32_t parent;
    if (!resolve_dir(parts, &parent, nullptr)) return false;
    return find(parent, name, e, nullptr);
}

bool FatVolume::remove(const std::string& path, std::string* err) {
    auto parts = split(path);
    if (parts.empty()) return false;
    const std::string name = parts.back();
    parts.pop_back();
    uint32_t parent;
    if (!resolve_dir(parts, &parent, err)) return false;
    FatEntry e; Loc loc;
    if (!find(parent, name, &e, &loc)) { if (err) *err = "no such entry: " + path; return false; }
    if (e.dir) {
        std::vector<FatEntry> kids;
        if (!list(path, &kids, err)) return false;
        for (auto& k : kids) if (!remove(path + "/" + k.name, err)) return false;
    }
    free_chain(e.cluster);
    entry_ptr(loc.dir_cluster, loc.index, false, nullptr)[0] = 0xE5;
    return true;
}

}  // namespace a4000fs
