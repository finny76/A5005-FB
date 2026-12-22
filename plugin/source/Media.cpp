#include "Media.h"

#include <ctime>

#include <array>

#include <set>

#include <algorithm>
#include <cctype>
#include <cstring>

#include <juce_core/juce_core.h>

#include "folder_disk.hpp"
#include "made_disk.hpp"
#include "sfs_volume.hpp"

namespace fs = std::filesystem;

namespace aseries {

fs::path u8path(const std::string& utf8)
{
    return fs::path(std::u8string(utf8.begin(), utf8.end()));
}

std::string lower_ext(const std::string& name)
{
    const size_t k = name.find_last_of('.');
    std::string x = k == std::string::npos ? "" : name.substr(k + 1);
    for (char& c : x) c = char(std::tolower(uint8_t(c)));
    return x;
}

static std::FILE* open_path(const fs::path& p, const char* mode)
{
#if defined(_WIN32)
    std::wstring wm(mode, mode + std::strlen(mode));
    return _wfopen(p.wstring().c_str(), wm.c_str());
#else
    return std::fopen(p.string().c_str(), mode);
#endif
}

static bool seek(std::FILE* f, uint64_t off)
{
#if defined(_WIN32)
    return _fseeki64(f, int64_t(off), SEEK_SET) == 0;
#else
    return fseeko(f, off_t(off), SEEK_SET) == 0;
#endif
}

bool read_file(const fs::path& p, std::vector<uint8_t>& out)
{
    std::FILE* f = open_path(p, "rb");
    if (!f) return false;
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    if (ec) { std::fclose(f); return false; }
    out.resize(size_t(n));
    const bool ok = n == 0 || std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

bool write_file(const fs::path& p, const std::vector<uint8_t>& data)
{
    std::FILE* f = open_path(p, "wb");
    if (!f) return false;
    const bool ok = data.empty() || std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return std::fclose(f) == 0 && ok;
}

ImageFile::~ImageFile()
{
    if (f) std::fclose(f);
}

bool ImageFile::open(const fs::path& p, bool want_write)
{
    f = open_path(p, want_write ? "r+b" : "rb");
    writable = f != nullptr && want_write;
    if (!f && want_write) f = open_path(p, "rb");
    if (!f) return false;
    std::error_code ec;
    size = fs::file_size(p, ec);
    return !ec;
}

void ImageFile::read(uint64_t off, uint8_t* dst, size_t n)
{
    std::lock_guard<std::mutex> l(m);
    std::memset(dst, 0, n);
    if (off < size && seek(f, off)) {
        const size_t got = std::fread(dst, 1, size_t(std::min<uint64_t>(n, size - off)), f);
        (void)got;
    }
}

void ImageFile::write(uint64_t off, const uint8_t* src, size_t n)
{
    std::lock_guard<std::mutex> l(m);
    if (!writable || off >= size) return;
    if (seek(f, off)) { std::fwrite(src, 1, size_t(std::min<uint64_t>(n, size - off)), f); std::fflush(f); }
    writes++;
}

static std::string u8s(const fs::path& p) { const auto u = p.u8string(); return std::string(u.begin(), u.end()); }

bool ImageFile::copy_to(const fs::path& dest, std::string& err)
{
    std::vector<uint8_t> buf(1 << 20);
    for (int attempt = 0; attempt < 5; attempt++) {
        const uint64_t w0 = writes.load();
        std::FILE* o = open_path(dest, "wb");
        if (!o) { err = "cannot write " + u8s(dest); return false; }
        bool ok = true;
        for (uint64_t off = 0; off < size && ok; off += buf.size()) {
            const size_t n = size_t(std::min<uint64_t>(buf.size(), size - off));
            read(off, buf.data(), n);
            ok = std::fwrite(buf.data(), 1, n, o) == n;
        }
        ok = std::fclose(o) == 0 && ok;
        if (!ok) { err = "cannot write " + u8s(dest) + " (is the disk full?)"; return false; }
        if (writes.load() == w0) return true;          // (the A4000 wrote meanwhile: again)
    }
    err = "the A4000 kept writing to the disk: try again when it is not saving";
    return false;
}

bool make_internal(const fs::path& p, unsigned size_mb, std::string& err)
{
    size_mb = std::clamp(size_mb, 64u, 1024u);
    a4000fs::SectorImage img(size_t(size_mb) << 11);
    if (!a4000fs::SfsVolume::format(img, "INTERNAL", &err)) return false;
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.parent_path() / (u8s(p.filename()) + ".new");
    if (!write_file(tmp, img.data)) { err = "cannot write " + u8s(tmp); return false; }
    fs::rename(tmp, p, ec);
    if (ec) { err = "cannot make " + u8s(p) + ": " + ec.message(); return false; }
    return true;
}


std::shared_ptr<FolderDrive> make_folder_drive(const std::string& dir, std::string& msg, unsigned size_mb)
{
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(u8path(dir), ec)) { msg = "not a folder: " + dir; return nullptr; }
    auto d = std::make_shared<FolderDrive>();
    d->dir = dir;
    const uint64_t bytes = a4000fs::folder_disk_bytes(dir, size_mb);
    d->img = a4000fs::SectorImage(size_t(bytes / 512));
    std::string label = fs::path(dir).filename().string();
    if (label.empty()) label = "FOLDER";
    a4000fs::FolderReport rep;
    std::string err;
    if (!a4000fs::build_volume(dir, &d->img, label.substr(0, 11), &rep, &err)) { msg = dir + ": " + err; return nullptr; }
    const std::string grown = size_mb && (bytes >> 20) > size_mb ? " (more than the " + std::to_string(size_mb) + " MB chosen: its files need it)" : "";
    if (rep.sfs)
        msg = "A4000 disk, " + std::to_string(rep.files) + " file" + (rep.files == 1 ? "" : "s") + ", " + std::to_string(bytes >> 20) + " MB";
    else
        msg = std::to_string(rep.files) + " file" + (rep.files == 1 ? "" : "s") + ", " + std::to_string(bytes >> 20) +
              " MB (format it on the A4000 to save to it)";
    msg += grown;
    return d;
}

std::string folder_writeback(FolderDrive& d)
{
    a4000fs::FolderReport rep;
    std::string err;
    bool ok;
    {
        std::lock_guard<std::mutex> l(d.m);
        d.dirty = false;
        ok = a4000fs::export_volume(d.img, d.dir, &rep, &err);
    }
    if (!ok) return "write-back to " + d.dir + ": " + err;
    return rep.written ? std::to_string(rep.written) + " file" + (rep.written == 1 ? "" : "s") + " written to " + d.dir : "";
}

bool is_floppy_name(const std::string& name)
{
    const std::string x = lower_ext(name);
    return x == "img" || x == "ima" || x == "dsk" || x == "xdf" || x == "vfd" || x == "flp";
}

bool is_drive_name(const std::string& name)
{
    const std::string x = lower_ext(name);
    return x == "img" || x == "iso" || x == "cue" || x == "bin" || x == "cdr" || x == "toast" || x == "ccd" || x == "hda" ||
           x == "hdi" || x == "hds" || x == "raw" || x == "dsk";
}

bool is_cd_image(const fs::path& p)
{
    const std::string x = lower_ext(p.filename().string());
    if (x == "cue" || x == "bin" || x == "iso" || x == "cdr" || x == "toast" || x == "ccd") return true;
    if (x != "img") return false;
    // raw CD sectors (the sync pattern) or ISO 9660 ("CD001" at 0x8001)
    std::FILE* f = open_path(p, "rb");
    if (!f) return false;
    uint8_t h[12] = {}, iso[5] = {};
    const bool ok1 = std::fread(h, 1, 12, f) == 12;
    const bool ok2 = seek(f, 0x8001) && std::fread(iso, 1, 5, f) == 5;
    std::fclose(f);
    static const uint8_t sync[12] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
    return (ok1 && std::memcmp(h, sync, 12) == 0) || (ok2 && std::memcmp(iso, "CD001", 5) == 0);
}

bool open_cd(const fs::path& p, a4000::CdImage& cd, std::string& err)
{
    fs::path open = p;
    const std::string x = lower_ext(p.filename().string());
    if (x == "ccd") open.replace_extension(".img");
    if (x == "bin") {                                  // a .cue of the same name next to it knows the tracks
        fs::path cue = p;
        cue.replace_extension(".cue");
        std::error_code ec;
        if (fs::exists(cue, ec)) open = cue;
    }
    auto file_of = [](const fs::path& fp, a4000::CdImage::File& out) {
        auto f = std::make_shared<ImageFile>();
        if (!f->open(fp, false)) return false;
        out.name = fp.filename().string();
        out.size = f->size;
        out.read = [f](uint64_t o, uint8_t* d, size_t n) { f->read(o, d, n); };
        return true;
    };
    if (lower_ext(open.filename().string()) == "cue") {
        std::vector<uint8_t> text;
        if (!read_file(open, text)) { err = "cannot read " + open.filename().string(); return false; }
        const fs::path dir = open.parent_path();
        return a4000::CdImage::from_cue(std::string(text.begin(), text.end()), [&](const std::string& name, a4000::CdImage::File& f) {
            fs::path fp = dir / u8path(name);
            std::error_code ec;
            if (!fs::exists(fp, ec)) {                   // the name in another case
                for (auto& e : fs::directory_iterator(dir, ec)) {
                    std::string a = e.path().filename().string(), b = name;
                    for (char& c : a) c = char(std::tolower(uint8_t(c)));
                    for (char& c : b) c = char(std::tolower(uint8_t(c)));
                    if (a == b) { fp = e.path(); break; }
                }
            }
            return file_of(fp, f);
        }, cd, err);
    }
    a4000::CdImage::File f;
    if (!file_of(open, f)) { err = "cannot open " + open.filename().string(); return false; }
    return a4000::CdImage::from_single(std::move(f), cd, err);
}


// ---------------------------------------------------------------------------------------------------- the folder browser's files
FileKind file_kind(const std::string& name, uint64_t size)
{
    const std::string e = lower_ext(name);
    if (e == "zip") return FileKind::Zip;
    if (size == 1474560 || size == 737280 || size == 1228800 || size == 1261568) return FileKind::Floppy;
    if ((e == "iso" || e == "cdr" || e == "toast") && size % 2048 == 0) return FileKind::CdRom;
    if ((e == "img" || e == "ima" || e == "hds" || e == "hdf" || e == "hda" || e == "dsk" || e == "raw" || e == "vhd") && size >= 4u * 1024 * 1024)
        return FileKind::Disk;
    return FileKind::File;
}

}  // namespace aseries
