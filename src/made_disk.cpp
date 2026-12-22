#include "made_disk.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>

namespace a4000fs {

namespace fs = std::filesystem;

namespace {

std::string u8s(const fs::path &p) { const auto u = p.u8string(); return std::string(u.begin(), u.end()); }
std::string lower(std::string s) { for (char &c : s) c = char(std::tolower(uint8_t(c))); return s; }

std::FILE *open_read(const fs::path &p)
{
#if defined(_WIN32)
    return _wfopen(p.wstring().c_str(), L"rb");
#else
    return std::fopen(p.c_str(), "rb");
#endif
}

// ---------------------------------------------------------------------------------------------------- inflate (as zlib's puff.c)
struct Bits {
    const uint8_t *in; size_t n, pos = 0; uint32_t buf = 0; int cnt = 0; bool bad = false;
    int need(int k)
    {
        uint32_t v = buf;
        while (cnt < k) {
            if (pos >= n) { bad = true; return 0; }
            v |= uint32_t(in[pos++]) << cnt;
            cnt += 8;
        }
        buf = v >> k;
        cnt -= k;
        return int(v & ((1u << k) - 1));
    }
};
struct Huff { short count[16]; short symbol[288]; };

int decode(Bits &s, const Huff &h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= s.need(1);
        if (s.bad) return -1;
        const int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

int construct(Huff &h, const short *length, int n)
{
    for (int len = 0; len < 16; len++) h.count[len] = 0;
    for (int sym = 0; sym < n; sym++) h.count[length[sym]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len < 16; len++) { left <<= 1; left -= h.count[len]; if (left < 0) return left; }
    short offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = short(offs[len] + h.count[len]);
    for (int sym = 0; sym < n; sym++) if (length[sym]) h.symbol[offs[length[sym]]++] = short(sym);
    return left;
}

bool codes(Bits &s, std::vector<uint8_t> &out, const Huff &lencode, const Huff &distcode)
{
    static const short lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const short lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const short dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const short dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;) {
        int sym = decode(s, lencode);
        if (sym < 0) return false;
        if (sym < 256) { out.push_back(uint8_t(sym)); continue; }
        if (sym == 256) return true;
        sym -= 257;
        if (sym >= 29) return false;
        const int len = lbase[sym] + s.need(lext[sym]);
        const int ds = decode(s, distcode);
        if (ds < 0 || ds >= 30) return false;
        const size_t dist = size_t(dbase[ds] + s.need(dext[ds]));
        if (s.bad || dist > out.size()) return false;
        const size_t from = out.size() - dist;
        for (int k = 0; k < len; k++) out.push_back(out[from + size_t(k)]);
    }
}

}  // namespace

bool inflate_raw(const uint8_t *in, size_t n, std::vector<uint8_t> &out)
{
    Bits s{in, n};
    int last;
    do {
        last = s.need(1);
        const int type = s.need(2);
        if (s.bad) return false;
        if (type == 0) {                                // stored
            s.buf = 0; s.cnt = 0;
            if (s.pos + 4 > n) return false;
            const unsigned len = in[s.pos] | (in[s.pos + 1] << 8);
            const unsigned nlen = in[s.pos + 2] | (in[s.pos + 3] << 8);
            s.pos += 4;
            if (len != (~nlen & 0xFFFF) || s.pos + len > n) return false;
            out.insert(out.end(), in + s.pos, in + s.pos + len);
            s.pos += len;
        } else if (type == 1) {                         // fixed codes
            static Huff lencode, distcode;
            static bool made = false;
            if (!made) {
                short lengths[288];
                int sym = 0;
                for (; sym < 144; sym++) lengths[sym] = 8;
                for (; sym < 256; sym++) lengths[sym] = 9;
                for (; sym < 280; sym++) lengths[sym] = 7;
                for (; sym < 288; sym++) lengths[sym] = 8;
                construct(lencode, lengths, 288);
                for (sym = 0; sym < 30; sym++) lengths[sym] = 5;
                construct(distcode, lengths, 30);
                made = true;
            }
            if (!codes(s, out, lencode, distcode)) return false;
        } else if (type == 2) {                         // dynamic codes
            static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            short lengths[320];
            const int nlen = s.need(5) + 257, ndist = s.need(5) + 1, ncode = s.need(4) + 4;
            if (s.bad || nlen > 286 || ndist > 30) return false;
            int index = 0;
            for (; index < ncode; index++) lengths[order[index]] = short(s.need(3));
            for (; index < 19; index++) lengths[order[index]] = 0;
            Huff lencode{}, distcode{};
            if (construct(lencode, lengths, 19) != 0) return false;
            index = 0;
            while (index < nlen + ndist) {
                int symbol = decode(s, lencode);
                if (symbol < 0) return false;
                if (symbol < 16) { lengths[index++] = short(symbol); continue; }
                int len = 0, rep;
                if (symbol == 16) { if (index == 0) return false; len = lengths[index - 1]; rep = 3 + s.need(2); }
                else if (symbol == 17) rep = 3 + s.need(3);
                else rep = 11 + s.need(7);
                if (s.bad || index + rep > nlen + ndist) return false;
                while (rep--) lengths[index++] = short(len);
            }
            if (lengths[256] == 0) return false;
            const int le = construct(lencode, lengths, nlen);
            if (le < 0 || (le > 0 && nlen - lencode.count[0] != 1)) return false;
            const int de = construct(distcode, lengths + nlen, ndist);
            if (de < 0 || (de > 0 && ndist - distcode.count[0] != 1)) return false;
            if (!codes(s, out, lencode, distcode)) return false;
        } else
            return false;
    } while (!last);
    return true;
}

// ---------------------------------------------------------------------------------------------------- the zip's directory
namespace {

struct ZipEntry { std::string path; uint32_t csize = 0, usize = 0, local = 0; uint16_t method = 0; };

unsigned r16(const uint8_t *p) { return p[0] | (p[1] << 8); }
uint32_t r32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

bool read_at(std::FILE *f, uint64_t off, size_t n, std::vector<uint8_t> &out)
{
    out.resize(n);
#if defined(_WIN32)
    if (_fseeki64(f, int64_t(off), SEEK_SET) != 0) return false;
#else
    if (fseeko(f, off_t(off), SEEK_SET) != 0) return false;
#endif
    return std::fread(out.data(), 1, n, f) == n;
}

// the central directory (the end record within the last 64 KB); files only
bool zip_dir(std::FILE *f, std::vector<ZipEntry> &es, std::string &err)
{
#if defined(_WIN32)
    _fseeki64(f, 0, SEEK_END);
    const uint64_t size = uint64_t(_ftelli64(f));
#else
    fseeko(f, 0, SEEK_END);
    const uint64_t size = uint64_t(ftello(f));
#endif
    const size_t tail = size_t(std::min<uint64_t>(size, 65557));
    std::vector<uint8_t> t;
    if (tail < 22 || !read_at(f, size - tail, tail, t)) { err = "not a zip"; return false; }
    size_t e = std::string::npos;
    for (size_t k = tail - 22 + 1; k-- > 0;) if (r32(&t[k]) == 0x06054b50) { e = k; break; }
    if (e == std::string::npos) { err = "not a zip (or a zip64, not read here)"; return false; }
    const unsigned count = r16(&t[e + 10]);
    const uint32_t dsize = r32(&t[e + 12]), doff = r32(&t[e + 16]);
    std::vector<uint8_t> d;
    if (uint64_t(doff) + dsize > size || !read_at(f, doff, dsize, d)) { err = "a damaged zip"; return false; }
    size_t p = 0;
    for (unsigned i = 0; i < count; i++) {
        if (p + 46 > d.size() || r32(&d[p]) != 0x02014b50) { err = "a damaged zip"; return false; }
        ZipEntry z;
        z.method = uint16_t(r16(&d[p + 10]));
        z.csize = r32(&d[p + 20]);
        z.usize = r32(&d[p + 24]);
        const unsigned nl = r16(&d[p + 28]), xl = r16(&d[p + 30]), cl = r16(&d[p + 32]);
        z.local = r32(&d[p + 42]);
        if (p + 46 + nl > d.size()) { err = "a damaged zip"; return false; }
        z.path.assign(reinterpret_cast<const char *>(&d[p + 46]), nl);
        std::replace(z.path.begin(), z.path.end(), '\\', '/');
        p += 46 + nl + xl + cl;
        if (!z.path.empty() && z.path.back() != '/') es.push_back(std::move(z));
    }
    return true;
}

bool zip_read(std::FILE *f, const ZipEntry &z, std::vector<uint8_t> &out, std::string &err)
{
    std::vector<uint8_t> h;
    if (!read_at(f, z.local, 30, h) || r32(h.data()) != 0x04034b50) { err = "cannot read " + z.path + " in the zip"; return false; }
    std::vector<uint8_t> raw;
    if (!read_at(f, uint64_t(z.local) + 30 + r16(&h[26]) + r16(&h[28]), z.csize, raw)) { err = "cannot read " + z.path + " in the zip"; return false; }
    out.clear();
    if (z.method == 0) out = std::move(raw);
    else if (z.method == 8) { out.reserve(z.usize); if (!inflate_raw(raw.data(), raw.size(), out)) { err = z.path + ": damaged in the zip"; return false; } }
    else { err = z.path + ": a compression this reader does not know"; return false; }
    if (out.size() != z.usize) out.resize(z.usize);
    return true;
}

std::string dir_of(const std::string &p) { const size_t s = p.rfind('/'); return s == std::string::npos ? std::string() : p.substr(0, s + 1); }
std::string base_of(const std::string &p) { const size_t s = p.rfind('/'); return s == std::string::npos ? p : p.substr(s + 1); }

// the entries that go on the disk: those beside YAMAHA.SYM (an A3000 / A4000 volume), else all
std::vector<const ZipEntry *> chosen(const std::vector<ZipEntry> &es, const ZipEntry **sym)
{
    *sym = nullptr;
    for (const auto &e : es) {
        std::string b = base_of(e.path);
        for (char &c : b) c = char(std::toupper(uint8_t(c)));
        if (b == "YAMAHA.SYM") { *sym = &e; break; }
    }
    std::vector<const ZipEntry *> out;
    for (const auto &e : es) if (!*sym || dir_of(e.path) == dir_of((*sym)->path)) out.push_back(&e);
    return out;
}

}  // namespace

bool zip_files(const fs::path &zp, std::vector<NamedData> &files, std::string &label, std::string &err)
{
    std::FILE *f = open_read(zp);
    if (!f) { err = "cannot read " + u8s(zp.filename()); return false; }
    std::vector<ZipEntry> es;
    bool ok = zip_dir(f, es, err);
    const ZipEntry *sym = nullptr;
    std::vector<uint8_t> sym_data;
    if (ok)
        for (const ZipEntry *e : chosen(es, &sym)) {
            NamedData nd{base_of(e->path), {}};
            if (!(ok = zip_read(f, *e, nd.data, err))) break;
            if (e == sym) sym_data = nd.data;
            files.push_back(std::move(nd));
        }
    std::fclose(f);
    if (!ok) return false;
    if (files.empty()) { err = "the zip holds no files"; return false; }
    std::string n = u8s(zp.filename());
    if (n.size() > 4 && lower(n.substr(n.size() - 4)) == ".zip") n.resize(n.size() - 4);
    if (n.size() > 9 && n[8] == '-' && n.substr(0, 8).find_first_not_of("0123456789abcdef") == std::string::npos) n = n.substr(9);
    label = n;
    if (sym_data.size() > 17) {
        std::string t(sym_data.begin() + 1, sym_data.begin() + 17);
        if (const size_t z = t.find('\0'); z != std::string::npos) t.resize(z);
        while (!t.empty() && t.back() == ' ') t.pop_back();
        while (!t.empty() && t.front() == ' ') t.erase(0, 1);
        if (!t.empty()) label = t;
    }
    return true;
}

bool zip_volume(const fs::path &zp, std::vector<uint8_t> &image, bool &floppy, std::string &label, std::string &err)
{
    std::vector<NamedData> files;
    if (!zip_files(zp, files, label, err)) return false;
    return make_volume(files, label, image, floppy, err);
}

bool plan_made(const fs::path &p, Made &made, std::string &err)
{
    std::vector<uint64_t> sizes;
    std::string ext = u8s(p.extension());
    if (lower(ext) == ".zip") {
        std::FILE *f = open_read(p);
        if (!f) { err = "cannot read " + u8s(p.filename()); return false; }
        std::vector<ZipEntry> es;
        const bool ok = zip_dir(f, es, err);
        std::fclose(f);
        if (!ok) return false;
        const ZipEntry *sym = nullptr;
        for (const ZipEntry *e : chosen(es, &sym)) sizes.push_back(e->usize);
        if (sizes.empty()) { err = "the zip holds no files"; return false; }
    } else {
        std::error_code ec;
        sizes.push_back(fs::file_size(p, ec));
        if (ec) { err = "cannot read " + u8s(p.filename()); return false; }
    }
    uint64_t sectors = 0;
    for (uint64_t z : sizes) sectors += (z + 511) / 512;
    made = sizes.size() + 1 <= 224 && sectors <= 2847 ? Made::Floppy : Made::HardDisk;
    return true;
}

// ---------------------------------------------------------------------------------------------------- FAT12 / FAT16 volumes
namespace {
void w16(uint8_t *p, unsigned v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (8 * i)); }
std::string clean83(const std::string& t)
{
    std::string o;
    for (char c : t) {
        const char u = char(std::toupper(uint8_t(c)));
        o += (std::isalnum(uint8_t(u)) && uint8_t(u) < 128) || std::string("!#$%&'()-@^_`{}~").find(u) != std::string::npos ? u : '_';
    }
    return o;
}
std::array<char, 11> short_name(const std::string& name)
{
    const size_t dot = name.rfind('.');
    std::string base = clean83(dot != std::string::npos && dot > 0 ? name.substr(0, dot) : name);
    std::string ext = clean83(dot != std::string::npos && dot > 0 ? name.substr(dot + 1) : "").substr(0, 3);
    if (base.find_first_not_of('_') == std::string::npos) base.clear();
    if (base.empty()) base = "FILE";
    if (base.size() > 8) base = base.substr(0, 6) + "~1";
    std::array<char, 11> o;
    o.fill(' ');
    std::copy(base.begin(), base.end(), o.begin());
    std::copy(ext.begin(), ext.end(), o.begin() + 8);
    return o;
}
std::array<char, 11> label11(const std::string& text)
{
    std::array<char, 11> o;
    o.fill(' ');
    for (size_t i = 0; i < std::min<size_t>(11, text.size()); i++) {
        const char u = char(std::toupper(uint8_t(text[i])));
        o[i] = (std::isalnum(uint8_t(u)) && uint8_t(u) < 128) || u == ' ' || u == '_' || u == '-' ? u : '_';
    }
    return o;
}
void dir_entry(uint8_t* at, const std::array<char, 11>& n, uint8_t attr, unsigned cluster, uint32_t size)
{
    std::memcpy(at, n.data(), 11);
    at[11] = attr;
    const std::time_t now = std::time(nullptr);
    std::tm t{};
#ifdef _WIN32
    localtime_s(&t, &now);
#else
    localtime_r(&now, &t);
#endif
    const unsigned tm = unsigned((t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec >> 1));
    const unsigned dt = unsigned(((std::max(1980, t.tm_year + 1900) - 1980) << 9) | ((t.tm_mon + 1) << 5) | t.tm_mday);
    w16(at + 14, tm); w16(at + 16, dt); w16(at + 18, dt); w16(at + 22, tm); w16(at + 24, dt);
    w16(at + 26, cluster);
    w32(at + 28, size);
}
struct Geo { unsigned spc, root, total, media, fat_secs, spt, heads; bool fat16; };
bool lay_out(const std::vector<NamedData>& files, const std::vector<std::array<char, 11>>& names, const std::string& label, const Geo& p,
             std::vector<uint8_t>& img)
{
    const unsigned data_sec = 1 + 2 * p.fat_secs + p.root * 32 / 512, cb = p.spc * 512;
    if (files.size() + 1 > p.root) return false;
    uint64_t need = 0;
    for (const auto& f : files) need += (f.data.size() + cb - 1) / cb;
    if (data_sec + need * p.spc > p.total) return false;
    img.assign(size_t(p.total) * 512, 0);
    uint8_t* b = img.data();
    const uint8_t jmp[3] = {0xEB, 0x3C, 0x90};
    std::memcpy(b, jmp, 3);
    std::memcpy(b + 3, "MSWIN4.1", 8);
    w16(b + 11, 512); b[13] = uint8_t(p.spc); w16(b + 14, 1); b[16] = 2; w16(b + 17, p.root);
    if (p.total < 65536) w16(b + 19, p.total); else w32(b + 32, p.total);
    b[21] = uint8_t(p.media); w16(b + 22, p.fat_secs); w16(b + 24, p.spt); w16(b + 26, p.heads);
    b[36] = p.media == 0xF0 ? 0 : 0x80; b[38] = 0x29; w32(b + 39, 0x4A4D3034);
    const auto l11 = label11(label);
    std::memcpy(b + 43, l11.data(), 11);
    std::memcpy(b + 54, p.fat16 ? "FAT16   " : "FAT12   ", 8);
    b[510] = 0x55; b[511] = 0xAA;
    std::vector<uint8_t> fat(size_t(p.fat_secs) * 512, 0);
    auto set = [&](unsigned n, unsigned v) {
        if (p.fat16) { w16(&fat[n * 2], v); return; }
        const unsigned o = (n * 3) >> 1;
        if (n & 1) { fat[o] = uint8_t((fat[o] & 0x0F) | ((v << 4) & 0xF0)); fat[o + 1] = uint8_t(v >> 4); }
        else { fat[o] = uint8_t(v & 0xFF); fat[o + 1] = uint8_t((fat[o + 1] & 0xF0) | ((v >> 8) & 0x0F)); }
    };
    const unsigned eoc = p.fat16 ? 0xFFFF : 0xFFF;
    set(0, p.fat16 ? 0xFFF8 : 0xF00 | p.media);
    set(1, eoc);
    uint8_t* root = b + (1 + 2 * p.fat_secs) * 512;
    dir_entry(root, l11, 0x08, 0, 0);
    unsigned c = 2;
    for (size_t i = 0; i < files.size(); i++) {
        const unsigned n = unsigned((files[i].data.size() + cb - 1) / cb);
        dir_entry(root + 32 * (i + 1), names[i], 0x20, n ? c : 0, uint32_t(files[i].data.size()));
        if (!files[i].data.empty()) std::memcpy(b + (size_t(data_sec) + size_t(c - 2) * p.spc) * 512, files[i].data.data(), files[i].data.size());
        for (unsigned k = 0; k < n; k++) set(c + k, k == n - 1 ? eoc : c + k + 1);
        c += n;
    }
    std::memcpy(b + 512, fat.data(), fat.size());
    std::memcpy(b + 512 + fat.size(), fat.data(), fat.size());
    return true;
}
}  // namespace

bool make_volume(const std::vector<NamedData>& files, const std::string& label, std::vector<uint8_t>& image, bool& floppy, std::string& err)
{
    std::vector<std::array<char, 11>> names;                      // BASE~k.EXT when two clash
    std::set<std::string> seen;
    for (const auto& f : files) {
        auto n = short_name(f.name);
        for (int k = 1; seen.count(std::string(n.begin(), n.end())); k++) {
            std::string base(n.begin(), n.begin() + 8);
            while (!base.empty() && base.back() == ' ') base.pop_back();
            const size_t t = base.rfind('~');
            if (t != std::string::npos && t + 1 < base.size() && base.find_first_not_of("0123456789", t + 1) == std::string::npos) base.resize(t);
            const std::string tag = "~" + std::to_string(k);
            base = base.substr(0, 8 - tag.size()) + tag;
            const auto ext = short_name(f.name);
            n.fill(' ');
            std::copy(base.begin(), base.end(), n.begin());
            std::copy(ext.begin() + 8, ext.end(), n.begin() + 8);
        }
        seen.insert(std::string(n.begin(), n.end()));
        names.push_back(n);
    }
    if (lay_out(files, names, label, {1, 224, 2880, 0xF0, 9, 18, 2, false}, image)) { floppy = true; return true; }
    floppy = false;
    const uint64_t MB = 1 << 20;
    uint64_t bytes = 0;
    for (const auto& f : files) bytes += f.data.size();
    const unsigned total = unsigned((std::max<uint64_t>(32 * MB, uint64_t(double(bytes) * 1.05) + 4 * MB) + MB - 1) / MB * MB / 512);
    unsigned spc = 4, fat_secs = 0;
    for (;;) {
        const unsigned cl = (total - 1 - 32) / spc;
        fat_secs = ((cl + 2) * 2 + 511) / 512;
        if ((total - 1 - 2 * fat_secs - 32) / spc <= 65524 || spc >= 64) break;
        spc *= 2;
    }
    if (lay_out(files, names, label, {spc, 512, total, 0xF8, fat_secs, 32, 64, true}, image)) return true;
    err = "too many files or too large for one volume";
    return false;
}

}  // namespace a4000fs
