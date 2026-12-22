// CD-ROM images for the SCSI CD-ROM target: plain 2048-byte images (.iso, .img), raw 2352-byte images (.bin, .img: MODE1, MODE2
// form 1, found by the sync pattern and each sector's mode byte) and .cue sheets (one or several files, data and audio tracks,
// INDEX 00 / 01, PREGAP, POSTGAP).  The target sees the disc as 2048-byte blocks of user data (audio sectors and gaps read as zeros)
// and gets the track list for READ TOC.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "scsi_disk.hpp"

namespace a4000 {

class CdImage {
public:
    using Reader = std::function<void(uint64_t off, uint8_t *dst, size_t n)>;
    struct File { std::string name; uint64_t size = 0; Reader read; };
    struct Track {
        CdTrack toc;                      // number, audio, start (LBA of INDEX 01)
        uint32_t length = 0;              // sectors from INDEX 01 to the next track (or the end of its file)
        int file = 0;
        uint64_t offset = 0;              // byte offset of the sector at INDEX 01 in its file
        uint32_t sector = 2048;           // bytes per sector in the file: 2048, 2336, 2352
    };
    std::vector<File> files;
    std::vector<Track> tracks;
    uint32_t leadout = 0;                 // LBA of the lead-out = the disc's length in sectors

    // A single image file: 2352-byte sectors when the size is a whole number of them and the first sector starts with the sync
    // pattern (or the size is not a whole number of 2048-byte sectors), else 2048.  One data track.
    static bool from_single(File f, CdImage &cd, std::string &err)
    {
        cd = CdImage();
        if (f.size < 2048) { err = "too small for a CD image"; return false; }
        uint8_t head[16] = {};
        f.read(0, head, sizeof head);
        static const uint8_t sync[12] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
        const bool raw = f.size % 2352 == 0 && (std::memcmp(head, sync, 12) == 0 || f.size % 2048 != 0);
        Track t;
        t.toc.number = 1; t.toc.audio = false; t.toc.start = 0;
        t.sector = raw ? 2352 : 2048;
        t.length = uint32_t((f.size + t.sector - 1) / t.sector);
        cd.files.push_back(std::move(f));
        cd.tracks.push_back(t);
        cd.leadout = t.length;
        return true;
    }

    // A cue sheet.  open(name, file) finds a FILE named in it (the name as written; the caller decides how to look it up).
    static bool from_cue(const std::string &text, const std::function<bool(const std::string &, File &)> &open, CdImage &cd, std::string &err)
    {
        cd = CdImage();
        struct T { int number = 0; bool audio = false; uint32_t sector = 2352; int file = -1; long idx0 = -1, idx1 = -1; uint32_t pregap = 0, postgap = 0; };
        std::vector<T> ts;
        std::istringstream in(text);
        std::string line;
        int file = -1;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::istringstream ls(line);
            std::string kw;
            ls >> kw;
            for (char &c : kw) c = char(std::toupper(uint8_t(c)));
            if (kw == "FILE") {
                std::string rest;
                std::getline(ls, rest);
                rest.erase(0, rest.find_first_not_of(" \t"));
                std::string name, type;
                if (!rest.empty() && rest[0] == '"') {
                    const size_t q = rest.find('"', 1);
                    if (q == std::string::npos) { err = "cue: unterminated FILE name"; return false; }
                    name = rest.substr(1, q - 1);
                    type = rest.substr(q + 1);
                } else {
                    const size_t sp = rest.find_last_of(" \t");
                    name = sp == std::string::npos ? rest : rest.substr(0, sp);
                    type = sp == std::string::npos ? "" : rest.substr(sp + 1);
                }
                type.erase(0, type.find_first_not_of(" \t"));
                for (char &c : type) c = char(std::toupper(uint8_t(c)));
                File f;
                if (!open(name, f)) { err = "cue: cannot find " + name; return false; }
                f.name = name;
                if (type.rfind("WAVE", 0) == 0) {          // a WAV file: the audio starts after its header
                    const uint64_t skip = wav_data_offset(f);
                    if (!skip) { err = "cue: " + name + " is not a WAV file"; return false; }
                    Reader r = f.read;
                    f.read = [r, skip](uint64_t o, uint8_t *d, size_t n) { r(o + skip, d, n); };
                    f.size = f.size > skip ? f.size - skip : 0;
                }
                cd.files.push_back(std::move(f));
                file = int(cd.files.size()) - 1;
            } else if (kw == "TRACK") {
                T t;
                std::string type;
                ls >> t.number >> type;
                for (char &c : type) c = char(std::toupper(uint8_t(c)));
                if (file < 0) { err = "cue: TRACK before FILE"; return false; }
                t.file = file;
                if (type == "AUDIO") { t.audio = true; t.sector = 2352; }
                else if (type == "MODE1/2048") t.sector = 2048;
                else if (type == "MODE1/2352" || type == "MODE2/2352" || type == "CDI/2352") t.sector = 2352;
                else if (type == "MODE2/2336" || type == "CDI/2336") t.sector = 2336;
                else { err = "cue: track type " + type + " not supported"; return false; }
                ts.push_back(t);
            } else if (kw == "INDEX" || kw == "PREGAP" || kw == "POSTGAP") {
                if (ts.empty()) { if (kw == "INDEX") { err = "cue: INDEX before TRACK"; return false; } continue; }
                int n = 0;
                std::string msf;
                if (kw == "INDEX") ls >> n;
                ls >> msf;
                int m = 0, s = 0, fr = 0;
                if (std::sscanf(msf.c_str(), "%d:%d:%d", &m, &s, &fr) != 3) { err = "cue: bad time " + msf; return false; }
                const long frames = (long(m) * 60 + s) * 75 + fr;
                if (kw == "PREGAP") ts.back().pregap = uint32_t(frames);
                else if (kw == "POSTGAP") ts.back().postgap = uint32_t(frames);
                else if (n == 0) ts.back().idx0 = frames;
                else if (n == 1) ts.back().idx1 = frames;
            }
        }
        if (ts.empty()) { err = "cue: no tracks"; return false; }
        // Lay the tracks out.  Within a file, track k covers the file's frames from its first index (00 or 01) to the next track's;
        // the last track of a file runs to the end of the file.  PREGAP / POSTGAP sectors are not in any file.
        uint64_t lba = 0;                                  // the disc LBA where the current file starts (gaps so far included)
        uint64_t gaps = 0;
        size_t k = 0;
        while (k < ts.size()) {
            const int f = ts[k].file;
            size_t e = k;
            while (e < ts.size() && ts[e].file == f) e++;
            uint64_t off = 0;                              // byte offset of the current track's first index in the file
            long prev_first = 0;
            uint64_t file_sectors = 0;
            for (size_t j = k; j < e; j++) {
                T &t = ts[j];
                if (t.idx1 < 0) { err = "cue: track " + std::to_string(t.number) + " has no INDEX 01"; return false; }
                const long first = t.idx0 >= 0 ? t.idx0 : t.idx1;
                if (j > k) off += uint64_t(first - prev_first) * ts[j - 1].sector;
                prev_first = first;
                gaps += t.pregap;
                Track tr;
                tr.toc.number = t.number; tr.toc.audio = t.audio;
                tr.toc.start = uint32_t(lba + gaps + uint64_t(t.idx1));
                tr.file = f; tr.sector = t.sector;
                tr.offset = off + uint64_t(t.idx1 - first) * t.sector;
                const uint64_t fsize = cd.files[size_t(f)].size;
                if (j + 1 < e) {
                    const long next_first = ts[j + 1].idx0 >= 0 ? ts[j + 1].idx0 : ts[j + 1].idx1;
                    tr.length = uint32_t(std::max<long>(0, next_first - t.idx1));
                } else tr.length = uint32_t(fsize > tr.offset ? (fsize - tr.offset) / t.sector : 0);
                cd.tracks.push_back(tr);
                if (j + 1 == e) file_sectors = uint64_t(t.idx1) + tr.length;
                gaps += t.postgap;
            }
            lba += file_sectors;
            k = e;
        }
        cd.leadout = uint32_t(lba + gaps);
        return true;
    }

    // the 2048 bytes of user data in sector lba (zeros for audio sectors, gaps and anything past the end)
    void read_sector(uint32_t lba, uint8_t *dst) const
    {
        for (const Track &t : tracks) {
            if (lba < t.toc.start || lba >= t.toc.start + t.length) continue;
            if (t.toc.audio) break;
            const File &f = files[size_t(t.file)];
            const uint64_t at = t.offset + uint64_t(lba - t.toc.start) * t.sector;
            if (t.sector == 2048) { read_clipped(f, at, dst, 2048); return; }
            uint32_t skip = t.sector == 2336 ? 8 : 16;     // MODE2/2336: subheader (8); 2352: sync + header (16), + subheader for MODE2
            if (t.sector == 2352) { uint8_t mode = 1; read_clipped(f, at + 15, &mode, 1); if (mode == 2) skip = 24; }
            read_clipped(f, at + skip, dst, 2048);
            return;
        }
        std::memset(dst, 0, 2048);
    }

    std::vector<CdTrack> toc() const
    {
        std::vector<CdTrack> v;
        for (const Track &t : tracks) v.push_back(t.toc);
        return v;
    }

private:
    static void read_clipped(const File &f, uint64_t off, uint8_t *dst, size_t n)
    {
        std::memset(dst, 0, n);
        if (off >= f.size) return;
        f.read(off, dst, size_t(std::min<uint64_t>(n, f.size - off)));
    }
    static uint64_t wav_data_offset(const File &f)
    {
        uint8_t h[12];
        if (f.size < 44) return 0;
        f.read(0, h, 12);
        if (std::memcmp(h, "RIFF", 4) != 0 || std::memcmp(h + 8, "WAVE", 4) != 0) return 0;
        uint64_t p = 12;
        while (p + 8 <= f.size) {
            uint8_t c[8];
            f.read(p, c, 8);
            const uint32_t len = uint32_t(c[4]) | uint32_t(c[5]) << 8 | uint32_t(c[6]) << 16 | uint32_t(c[7]) << 24;
            if (std::memcmp(c, "data", 4) == 0) return p + 8;
            p += 8 + len + (len & 1);
        }
        return 0;
    }
};

// The disc as the SCSI target's block store: 2048 bytes per sector of user data, read-only.
class CdStore : public BlockStore {
public:
    explicit CdStore(std::shared_ptr<CdImage> cd) : cd_(std::move(cd)), toc_(cd_->toc()) {}
    uint64_t size() const override { return uint64_t(cd_->leadout) * 2048; }
    void read(uint64_t off, uint8_t *dst, size_t n) override
    {
        uint8_t sec[2048];
        while (n) {
            const uint32_t lba = uint32_t(off / 2048), in = uint32_t(off % 2048);
            const size_t take = std::min<size_t>(n, 2048 - in);
            cd_->read_sector(lba, sec);
            std::memcpy(dst, sec + in, take);
            dst += take; off += take; n -= take;
        }
    }
    void write(uint64_t, const uint8_t *, size_t) override {}
    const std::vector<CdTrack> *tracks() const override { return &toc_; }
    const CdImage &image_info() const { return *cd_; }
private:
    std::shared_ptr<CdImage> cd_;
    std::vector<CdTrack> toc_;
};

// Opens a CD image file on the host: a .cue sheet (its FILEs are looked up next to it, ignoring case when the exact name is missing)
// or a single image.  The files stay open and are read as needed.
inline bool cd_open_path(const std::string &path, CdImage &cd, std::string &err)
{
    namespace fs = std::filesystem;
    auto open_file = [](const fs::path &p, CdImage::File &f) -> bool {
        std::FILE *fp = std::fopen(p.string().c_str(), "rb");
        if (!fp) return false;
        std::shared_ptr<std::FILE> h(fp, [](std::FILE *x) { std::fclose(x); });
        std::error_code ec;
        f.size = fs::file_size(p, ec);
        if (ec) return false;
        f.name = p.filename().string();
        f.read = [h](uint64_t off, uint8_t *dst, size_t n) {
#if defined(_WIN32)
            if (_fseeki64(h.get(), int64_t(off), SEEK_SET) != 0) { std::memset(dst, 0, n); return; }
#else
            if (fseeko(h.get(), off_t(off), SEEK_SET) != 0) { std::memset(dst, 0, n); return; }
#endif
            const size_t got = std::fread(dst, 1, n, h.get());
            if (got < n) std::memset(dst + got, 0, n - got);
        };
        return true;
    };
    const fs::path p(path);
    std::string ext = p.extension().string();
    for (char &c : ext) c = char(std::tolower(uint8_t(c)));
    if (ext == ".cue") {
        std::FILE *fp = std::fopen(path.c_str(), "rb");
        if (!fp) { err = "cannot read " + path; return false; }
        std::string text;
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, fp)) > 0) text.append(buf, n);
        std::fclose(fp);
        const fs::path dir = p.parent_path();
        auto lower = [](std::string s) { for (char &c : s) c = char(std::tolower(uint8_t(c))); return s; };
        return CdImage::from_cue(text, [&](const std::string &name, CdImage::File &f) {
            fs::path q = dir / fs::path(name).filename();
            if (open_file(q, f)) return true;
            std::error_code ec;
            for (const auto &e : fs::directory_iterator(dir.empty() ? fs::path(".") : dir, ec))
                if (lower(e.path().filename().string()) == lower(fs::path(name).filename().string())) return open_file(e.path(), f);
            return false;
        }, cd, err);
    }
    CdImage::File f;
    if (!open_file(p, f)) { err = "cannot read " + path; return false; }
    return CdImage::from_single(std::move(f), cd, err);
}

}  // namespace a4000
