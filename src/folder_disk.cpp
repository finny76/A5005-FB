#include <cstdio>
#include "folder_disk.hpp"
#include "sfs_volume.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>

namespace fs = std::filesystem;

namespace a4000fs {

namespace {
std::time_t to_time_t(const fs::file_time_type &t)
{
    using namespace std::chrono;
    return system_clock::to_time_t(time_point_cast<system_clock::duration>(t - fs::file_time_type::clock::now() + system_clock::now()));
}

std::string upper(std::string s) { for (auto &c : s) c = char(std::toupper(uint8_t(c))); return s; }

// sorted children of a host directory, each with its 8.3 name ("" for hidden ones, which are not copied)
std::vector<std::pair<fs::directory_entry, std::string>> children(const fs::path &dir)
{
    std::vector<fs::directory_entry> v;
    std::error_code ec;
    for (auto &e : fs::directory_iterator(dir, ec)) v.push_back(e);
    std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.path().filename().string() < b.path().filename().string(); });
    std::vector<std::string> taken;
    std::vector<std::pair<fs::directory_entry, std::string>> out;
    for (auto &e : v) {
        const std::string host = e.path().filename().string();
        if (host.empty() || host[0] == '.') { out.push_back({e, ""}); continue; }
        std::string sn = FatVolume::short_name(host, taken);
        taken.push_back(sn);
        out.push_back({e, sn});
    }
    return out;
}

uint64_t tree_bytes(const fs::path &dir)
{
    uint64_t n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec); it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (ec) break;
        if (it->is_regular_file(ec)) n += it->file_size(ec) + 32768;   // and a cluster's slack
        else n += 32768;
    }
    return n;
}

bool import_dir(FatVolume &vol, const fs::path &host, const std::string &disk, FolderReport *rep, std::string *err)
{
    for (auto &[e, sn] : children(host)) {
        const std::string hostname = e.path().filename().string();
        const std::string cpath = disk.empty() ? sn : disk + "/" + sn;
        if (sn.empty()) { rep->skipped.push_back(e.path().string() + ": hidden"); continue; }
        std::error_code ec;
        const std::time_t mt = to_time_t(fs::last_write_time(e.path(), ec));
        if (upper(hostname) != sn) rep->renamed.push_back({(host / hostname).string(), cpath});
        if (e.is_directory(ec)) {
            if (!vol.mkdir(cpath, mt, err)) return false;
            ++rep->dirs;
            if (!import_dir(vol, e.path(), cpath, rep, err)) return false;
        } else if (e.is_regular_file(ec)) {
            std::ifstream f(e.path(), std::ios::binary);
            std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (!vol.write_file(cpath, data, mt, err)) { if (err) *err = cpath + ": " + *err; return false; }
            ++rep->files; rep->bytes += data.size();
        } else {
            rep->skipped.push_back(e.path().string() + ": not a regular file");
        }
    }
    return true;
}

bool export_dir(const FatVolume &vol, const std::string &disk, const fs::path &host, FolderReport *rep, std::string *err)
{
    std::vector<FatEntry> entries;
    if (!vol.list(disk, &entries, err)) return false;
    std::error_code ec;
    fs::create_directories(host, ec);
    std::map<std::string, std::string> existing;              // 8.3 name -> the host's own spelling
    for (auto &[e, sn] : children(host)) if (!sn.empty()) existing[sn] = e.path().filename().string();
    for (auto &e : entries) {
        const std::string spelling = existing.count(e.name) ? existing[e.name] : e.name;
        const fs::path hp = host / spelling;
        const std::string cp = disk.empty() ? e.name : disk + "/" + e.name;
        if (e.dir) {
            if (!export_dir(vol, cp, hp, rep, err)) return false;
            continue;
        }
        std::vector<uint8_t> data;
        if (!vol.read_file(cp, &data, err)) return false;
        bool same = false;
        if (fs::is_regular_file(hp, ec) && fs::file_size(hp, ec) == data.size()) {
            std::ifstream f(hp, std::ios::binary);
            std::vector<uint8_t> cur((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            same = cur == data;
        }
        if (same) { ++rep->unchanged; continue; }
        std::ofstream f(hp, std::ios::binary | std::ios::trunc);
        if (!f) { if (err) *err = "cannot write " + hp.string(); return false; }
        f.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
        f.close();
        ++rep->written;
    }
    return true;
}

// ---- the A4000's own format (SFS): folder <-> disk ----
const char *const kSfsMark = "A4000 DISK.txt";   // in a folder drive's folder: the drive is in the A4000's format
const char *const kCats[] = {"SMPL", "SBNK", "SBAC", "SEQU", "PROG"};
bool is_cat(const std::string &n) { for (auto c : kCats) if (n == c) return true; return false; }

// A4000 name -> host file name: trailing spaces dropped; '/', '%', control and non-ASCII bytes as %XX
std::string host_name(const std::string &a)
{
    std::string t = a;
    while (!t.empty() && t.back() == ' ') t.pop_back();
    std::string o;
    for (unsigned char c : t) {
        if (c == '/' || c == '%' || c == '\\' || c < 0x20 || c > 0x7E) { char b[4]; std::snprintf(b, sizeof b, "%%%02X", c); o += b; }
        else o += char(c);
    }
    if (o.empty() || o == "." || o == "..") o = "%2E" + o.substr(o.empty() ? 0 : 1);
    return o;
}
// host file name -> A4000 name: %XX decoded; padded with spaces to 16 (as the A4000 names volumes, samples, programs ...)
std::string sfs_name(const std::string &h, bool pad)
{
    std::string o;
    for (size_t i = 0; i < h.size(); ++i) {
        if (h[i] == '%' && i + 2 < h.size() && std::isxdigit(uint8_t(h[i + 1])) && std::isxdigit(uint8_t(h[i + 2]))) {
            o += char(std::stoi(h.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else if (uint8_t(h[i]) == 0xEF && i + 2 < h.size() && (uint8_t(h[i + 1]) & 0xFE) == 0x80 && (uint8_t(h[i + 2]) & 0xC0) == 0x80) {
            // U+F000..U+F07F: how Windows drives under WSL (and Samba) keep * ? : " < > | in names (U+F02A for *)
            o += char(((uint8_t(h[i + 1]) & 1) << 6) | (uint8_t(h[i + 2]) & 0x3F));
            i += 2;
        } else if (h.compare(i, 4, "#Uf0") == 0 && i + 5 < h.size() && std::isxdigit(uint8_t(h[i + 4])) && std::isxdigit(uint8_t(h[i + 5]))) {
            o += char(std::stoi(h.substr(i + 4, 2), nullptr, 16));   // the same as some zip tools write it: "#Uf02a" for *
            i += 5;
        } else o += h[i];
    }
    if (o.size() > 16) o.resize(16);
    if (pad && o.size() < 16) o.resize(16, ' ');
    return o;
}

// a host folder that holds an A4000 volume: one of SMPL, SBNK, SBAC, SEQU, PROG in it
bool is_volume_dir(const fs::path &p)
{
    std::error_code ec;
    for (auto c : kCats) if (fs::is_directory(p / c, ec)) return true;
    return false;
}

bool sfs_import(SfsVolume &vol, uint32_t dir, const fs::path &host, int depth, FolderReport *rep, std::string *err)
{
    std::vector<fs::directory_entry> v;
    std::error_code ec;
    for (auto &e : fs::directory_iterator(host, ec)) v.push_back(e);
    // by name; a volume's SMPL, SBNK, SBAC, SEQU, PROG in the A4000's own order
    auto key = [](const fs::directory_entry &e) {
        const std::string n = e.path().filename().string();
        for (int i = 0; i < 5; ++i) if (n == kCats[i]) return std::string(1, char('0' + i));
        return "9" + n;
    };
    std::sort(v.begin(), v.end(), [&](auto &a, auto &b) { return key(a) < key(b); });
    for (auto &e : v) {
        const std::string hn = e.path().filename().string();
        if (hn.empty() || hn[0] == '.' || (depth == 0 && hn == kSfsMark)) continue;
        const bool d = e.is_directory(ec);
        if (depth == 0 && (!d || !is_volume_dir(e.path()))) { rep->skipped.push_back(e.path().string() + ": not an A4000 volume folder"); continue; }
        const std::string an = sfs_name(hn, !(depth == 1 && d && is_cat(hn)));
        if (d) {
            uint32_t ino;
            if (!vol.mkdir(dir, an, &ino, err)) { if (err) *err = e.path().string() + ": " + *err; return false; }
            ++rep->dirs;
            if (!sfs_import(vol, ino, e.path(), depth + 1, rep, err)) return false;
        } else if (e.is_regular_file(ec)) {
            std::ifstream f(e.path(), std::ios::binary);
            std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (!vol.write_file(dir, an, data, err)) { if (err) *err = e.path().string() + ": " + *err; return false; }
            ++rep->files; rep->bytes += data.size();
        }
    }
    return true;
}

bool write_if_changed(const fs::path &hp, const std::vector<uint8_t> &data, FolderReport *rep, std::string *err)
{
    std::error_code ec;
    if (fs::is_regular_file(hp, ec) && fs::file_size(hp, ec) == data.size()) {
        std::ifstream f(hp, std::ios::binary);
        std::vector<uint8_t> cur((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (cur == data) { ++rep->unchanged; return true; }
    }
    std::ofstream f(hp, std::ios::binary | std::ios::trunc);
    if (!f) { if (err) *err = "cannot write " + hp.string(); return false; }
    f.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
    ++rep->written;
    return true;
}

bool sfs_export(const SfsVolume &vol, uint32_t dir, const fs::path &host, int depth, FolderReport *rep, std::string *err)
{
    std::vector<SfsEntry> es;
    if (!vol.list(dir, &es, err)) return false;
    std::error_code ec;
    fs::create_directories(host, ec);
    for (auto &e : es) {
        if (depth == 0 && e.name.rfind("sfserr", 0) == 0) continue;   // the file system's own
        const fs::path hp = host / host_name(e.name);
        if (e.dir) { if (!sfs_export(vol, e.inode, hp, depth + 1, rep, err)) return false; continue; }
        std::vector<uint8_t> data;
        if (!vol.read(e.inode, &data, err)) { rep->skipped.push_back(hp.string() + ": " + *err); continue; }
        if (!write_if_changed(hp, data, rep, err)) return false;
    }
    return true;
}
}  // namespace

uint64_t folder_disk_bytes(const std::string &folder, unsigned size_mb)
{
    const uint64_t MB = 1 << 20;
    uint64_t want;
    if (size_mb == 0) {
        want = tree_bytes(folder) + 256 * MB;
        want = std::max<uint64_t>(want, 128 * MB);
    } else
        want = std::max<uint64_t>(uint64_t(std::max(64u, std::min(2047u, size_mb))) * MB, tree_bytes(folder) + 16 * MB);
    want = std::min<uint64_t>(want, 2047 * MB);
    return (want + MB - 1) / MB * MB;
}

bool build_volume(const std::string &folder, SectorImage *img, const std::string &label, FolderReport *rep, std::string *err)
{
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) { if (err) *err = "not a folder: " + folder; return false; }
    FolderReport local;
    if (!rep) rep = &local;
    if (folder_has_volumes(folder)) {   // the A4000's own format, so it can save to the drive and load what it saved
        if (!SfsVolume::format(*img, "New Partition", err)) return false;
        SfsVolume vol;
        if (!vol.open(*img, 3, err)) return false;
        rep->sfs = true;
        return sfs_import(vol, SfsVolume::kRoot, folder, 0, rep, err);
    }
    if (!FatVolume::format(*img, Layout::Flat, label, err)) return false;
    FatVolume vol;
    if (!vol.open(*img, err)) return false;
    return import_dir(vol, folder, "", rep, err);
}

bool export_volume(SectorImage &img, const std::string &folder, FolderReport *rep, std::string *err)
{
    FolderReport local;
    if (!rep) rep = &local;
    if (SfsVolume::is_sfs(img)) {
        rep->sfs = true;
        {   // the folder keeps the drive in the A4000's format even while nothing is saved on it yet (a disk just formatted)
            std::error_code ec;
            const fs::path mark = fs::path(folder) / kSfsMark;
            if (!fs::exists(mark, ec)) {
                std::ofstream f(mark, std::ios::trunc);
                f << "This folder is an A4000 disk (the A-Series emulator's folder drive, formatted by the A4000).\n"
                     "Delete this file to make the folder a FAT disk again (the A4000 can then load and import from it, but not save to it).\n";
            }
        }
        const auto parts = SfsVolume::partitions(img);
        if (parts.empty()) { if (err) *err = "an A4000 disk with no partition yet"; return false; }
        for (size_t i = 0; i < parts.size(); ++i) {
            SfsVolume vol;
            if (!vol.open(img, parts[i], err)) return false;
            const fs::path dest = i ? fs::path(folder) / ("PARTITION " + std::to_string(i + 1)) : fs::path(folder);
            if (!sfs_export(vol, SfsVolume::kRoot, dest, 0, rep, err)) return false;
        }
        return true;
    }
    const auto vols = FatVolume::find_volumes(img);
    if (vols.empty()) {
        // not a FAT disk (yet): keep its first MB for a look, and say what sector 0 holds
        FatVolume probe;
        std::string why;
        probe.open(img, &why);
        const fs::path head = fs::temp_directory_path() / "aseries_folder_drive_head.bin";
        {
            std::ofstream f(head, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char *>(img.data.data()), std::streamsize(std::min<size_t>(img.data.size(), 1u << 20)));
        }
        char hex[3 * 16 + 1] = {};
        for (int i = 0; i < 16 && i < int(img.data.size()); ++i) std::snprintf(hex + 3 * i, 4, "%02X ", img.data[size_t(i)]);
        std::string used;                             // where the disk has data: the first runs of non-empty sectors
        int runs = 0;
        for (size_t l = 0, n = img.sectors(); l < n && runs < 8;) {
            auto empty = [&](size_t k) { const uint8_t *q = img.at(k); for (int i = 0; i < 512; ++i) if (q[i]) return false; return true; };
            if (empty(l)) { ++l; continue; }
            size_t e = l;
            while (e + 1 < n && !empty(e + 1)) ++e;
            used += (runs ? ", " : "") + std::to_string(l) + (e > l ? "-" + std::to_string(e) : "");
            ++runs; l = e + 1;
        }
        if (err) *err = why + "; sector 0 starts " + std::string(hex) + "; sectors with data: " + (used.empty() ? "none" : used) +
                        " (first MB saved in " + head.string() + ")";
        return false;
    }
    for (size_t i = 0; i < vols.size(); ++i) {     // the first volume into the folder, any others into PARTITION 2, 3, 4
        FatVolume vol;
        if (!vol.open_at(img, vols[i], err)) return false;
        const fs::path dest = i ? fs::path(folder) / ("PARTITION " + std::to_string(i + 1)) : fs::path(folder);
        if (!export_dir(vol, "", dest.string(), rep, err)) return false;
    }
    return true;
}

}  // namespace a4000fs

namespace a4000fs {
bool folder_has_volumes(const std::string &folder)
{
    std::error_code ec;
    if (fs::exists(fs::path(folder) / kSfsMark, ec)) return true;
    for (auto &e : fs::directory_iterator(folder, ec))
        if (e.is_directory(ec) && e.path().filename().string()[0] != '.' && is_volume_dir(e.path())) return true;
    return false;
}
}  // namespace a4000fs
