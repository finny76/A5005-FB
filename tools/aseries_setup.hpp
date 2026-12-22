// The emulator's Setup (build/aseries), as in the RS7007 plug-ins' Setup: the firmware folder, the disk / CD image folder, the floppy
// folder, the settings EEPROM file, MIDI ports and sync, audio output and the machine options.  Kept in a settings file between runs:
// Linux $XDG_CONFIG_HOME/aseries/aseries.settings (~/.config/...), Windows %APPDATA%\aseries\aseries.settings; key = value lines.
// (Read from a5005/a5005.settings, else a4000emu/a4000.settings, in the same place while the new file is not there yet: the project's
// names before it was A-Series, m30-m39 and up to m29.)
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace a4000setup {

struct Settings {
    std::string rom_folder, eeprom_file;
    std::string library;                  // the file browser's FILES: floppies, zips, CD and disk images, samples (INTERNAL's backups go
                                          // there); before m48 two: image_folder and floppy_folder (read when library is not set)
    std::string image_folder, floppy_folder;
    std::string scsi_folder;              // a host folder as a hard disk (a FAT16 volume built from it), on SCSI id scsi_folder_id
    int scsi_folder_id = 2;               // 2, 3, 5 or 6 (0: the hard-disk image, 1: INTERNAL, 4: the CD-ROM)
    unsigned scsi_mb = 0;                 // a new disk's size in MB (INTERNAL when made: 0 = 256; the folder drive: 0 = its files + 256)
    std::string midi_in, midi_out;        // host port names ("" = none)
    bool midi_sync = false;               // MIDI clock / Start / Stop / Continue / Song Position from MIDI IN reach the A4000
    bool writeback = false;               // the A4000's changes go back into floppy images (hard-disk images always keep them)
    bool fast_floppy = true, turbo_boot = true;
    bool fast_load = true;                // while a disk moves data the machine runs as fast as it can (the sound pauses)
    std::string audio = "browser";
    unsigned latency_ms = 80, simm = 128;

    static std::filesystem::path file()
    {
        namespace fs = std::filesystem;
#if defined(_WIN32)
        const char *base = std::getenv("APPDATA");
        fs::path dir = base ? fs::path(base) : fs::path(".");
#else
        const char *xdg = std::getenv("XDG_CONFIG_HOME"), *home = std::getenv("HOME");
        fs::path dir = xdg && *xdg ? fs::path(xdg) : home ? fs::path(home) / ".config" : fs::path(".");
#endif
        return dir / "aseries" / "aseries.settings";
    }
    // where it was before the project was named A-Series (A5005), and before that (a4000emu): read when the new file is not there yet
    static std::filesystem::path old_file(int i) { return file().parent_path().parent_path() / (i ? "a4000emu" : "a5005") / (i ? "a4000.settings" : "a5005.settings"); }
    bool load()
    {
        std::FILE *f = std::fopen(file().string().c_str(), "rb");
        for (int i = 0; i < 2 && !f; i++) f = std::fopen(old_file(i).string().c_str(), "rb");
        if (!f) return false;
        char line[4096];
        while (std::fgets(line, sizeof line, f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            const size_t eq = s.find('=');
            if (eq == std::string::npos || s[0] == '#') continue;
            std::string k = s.substr(0, eq), v = s.substr(eq + 1);
            auto trim = [](std::string &x) { x.erase(0, x.find_first_not_of(" \t")); x.erase(x.find_last_not_of(" \t") + 1); };
            trim(k); trim(v);
            const bool b = v == "1" || v == "true" || v == "yes";
            if (k == "rom_folder") rom_folder = v;
            else if (k == "library") library = v;
            else if (k == "image_folder") image_folder = v;
            else if (k == "floppy_folder") floppy_folder = v;
            else if (k == "eeprom_file") eeprom_file = v;
            else if (k == "scsi_folder") scsi_folder = v;
            else if (k == "scsi_folder_id") { scsi_folder_id = std::atoi(v.c_str()); if (scsi_folder_id != 3 && scsi_folder_id != 5 && scsi_folder_id != 6) scsi_folder_id = 2; }
            else if (k == "scsi_mb") scsi_mb = unsigned(std::max(0, std::min(2047, std::atoi(v.c_str()))));
            else if (k == "midi_in") midi_in = v;
            else if (k == "midi_out") midi_out = v;
            else if (k == "midi_sync") midi_sync = b;
            else if (k == "writeback") writeback = b;
            else if (k == "fast_floppy") fast_floppy = b;
            else if (k == "turbo_boot") turbo_boot = b;
            else if (k == "fast_load") fast_load = b;
            else if (k == "audio" && !v.empty()) audio = v;
            else if (k == "audio_latency") latency_ms = unsigned(std::max(10, std::atoi(v.c_str())));
            else if (k == "simm") simm = unsigned(std::atoi(v.c_str()));
        }
        std::fclose(f);
        if (library.empty()) library = !image_folder.empty() ? image_folder : floppy_folder;
        return true;
    }
    bool save() const
    {
        std::error_code ec;
        std::filesystem::create_directories(file().parent_path(), ec);
        std::FILE *f = std::fopen(file().string().c_str(), "wb");
        if (!f) return false;
        std::fprintf(f, "# A4000 / A5000 emulator settings (build/aseries's Setup)\n");
        std::fprintf(f, "rom_folder = %s\nlibrary = %s\neeprom_file = %s\n", rom_folder.c_str(), library.c_str(), eeprom_file.c_str());
        std::fprintf(f, "midi_in = %s\nmidi_out = %s\nmidi_sync = %d\nwriteback = %d\nfast_floppy = %d\nturbo_boot = %d\n", midi_in.c_str(),
                     midi_out.c_str(), midi_sync, writeback, fast_floppy, turbo_boot);
        std::fprintf(f, "audio = %s\naudio_latency = %u\nsimm = %u\n", audio.c_str(), latency_ms, simm);
        std::fprintf(f, "scsi_folder = %s\nscsi_folder_id = %d\nscsi_mb = %u\n", scsi_folder.c_str(), scsi_folder_id, scsi_mb);
        std::fprintf(f, "fast_load = %d\n", fast_load);
        return std::fclose(f) == 0;
    }
};

inline std::string json_str(const std::string &s)
{
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += char(c);
    }
    return o + "\"";
}

inline std::string lower(std::string s) { for (char &c : s) c = char(std::tolower(uint8_t(c))); return s; }
inline std::string ext_of(const std::string &name)
{
    const size_t d = name.find_last_of('.');
    return d == std::string::npos ? std::string() : lower(name.substr(d + 1));
}

struct Entry { std::string name; uint64_t size = 0; bool dir = false; };

// a folder's entries (no hidden ones), folders first, then files, by name
inline std::vector<Entry> list_dir(const std::string &path, std::string *err = nullptr)
{
    namespace fs = std::filesystem;
    std::vector<Entry> v;
    std::error_code ec;
    for (fs::directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        Entry e;
        e.name = it->path().filename().string();
        if (e.name.empty() || e.name[0] == '.') continue;
        std::error_code ec2;
        e.dir = it->is_directory(ec2);
        if (!e.dir) { if (!it->is_regular_file(ec2)) continue; e.size = it->file_size(ec2); }
        v.push_back(e);
    }
    if (ec && err) *err = ec.message();
    std::sort(v.begin(), v.end(), [](const Entry &a, const Entry &b) { return a.dir != b.dir ? a.dir : lower(a.name) < lower(b.name); });
    return v;
}

// the folder browser's reply: {"path":..,"parent":..,"dirs":[..],"files":[{"n":..,"s":..}],"roots":[..]}
inline std::string fs_json(std::string path)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (path.empty() || !fs::is_directory(path, ec)) {
        const char *home = std::getenv("HOME");
#if defined(_WIN32)
        if (!home) home = std::getenv("USERPROFILE");
#endif
        path = home ? home : fs::current_path(ec).string();
    }
    path = fs::weakly_canonical(fs::path(path), ec).string();
    std::string err;
    const auto ents = list_dir(path, &err);
    const fs::path pp = fs::path(path).parent_path();
    std::string o = "{\"path\":" + json_str(path) + ",\"parent\":" + json_str(pp.string() == path ? std::string() : pp.string()) + ",\"dirs\":[";
    bool first = true;
    for (const auto &e : ents) if (e.dir) { o += (first ? "" : ",") + json_str(e.name); first = false; }
    o += "],\"files\":[";
    first = true;
    size_t n = 0;
    for (const auto &e : ents) if (!e.dir && n++ < 400) { o += std::string(first ? "" : ",") + "{\"n\":" + json_str(e.name) + ",\"s\":" + std::to_string(e.size) + "}"; first = false; }
    o += "],\"roots\":[";
    std::vector<std::string> roots;
#if defined(_WIN32)
    for (char d = 'A'; d <= 'Z'; d++) { const std::string r = std::string(1, d) + ":\\"; if (fs::exists(r, ec)) roots.push_back(r); }
#else
    roots.push_back("/");
    if (const char *home = std::getenv("HOME")) roots.push_back(home);
    for (const char *r : {"/mnt", "/media"}) if (fs::is_directory(r, ec)) roots.push_back(r);
#endif
    for (size_t i = 0; i < roots.size(); i++) o += (i ? "," : "") + json_str(roots[i]);
    o += "]";
    if (!err.empty()) o += ",\"error\":" + json_str(err);
    return o + "}";
}

// The firmware in a folder: the master's 0475mst1.pgm ("A4000/5000 ms C") and the A5000 slave's 0475slv1.pgm ("A5000      sl C"),
// or images already decoded for 0x40000 (the master's holds "MST:V%", the slave's "A5000 Slave V").
inline void find_firmware(const std::string &folder, std::string &master, std::string &slave)
{
    master.clear(); slave.clear();
    if (folder.empty()) return;
    for (const auto &e : list_dir(folder)) {
        if (e.dir || e.size < 0x400 || e.size > 16u * 1024 * 1024) continue;
        const std::string p = (std::filesystem::path(folder) / e.name).string();
        std::FILE *f = std::fopen(p.c_str(), "rb");
        if (!f) continue;
        std::vector<char> b(size_t(e.size));
        const bool ok = std::fread(b.data(), 1, b.size(), f) == b.size();
        std::fclose(f);
        if (!ok) continue;
        auto has = [&](const char *s) { return std::search(b.begin(), b.end(), s, s + std::strlen(s)) != b.end(); };
        if (std::memcmp(b.data(), "A4000/5000", 10) == 0 || (master.empty() && has("MST:V%"))) { if (master.empty() || std::memcmp(b.data(), "A4000/5000", 10) == 0) master = p; }
        else if (std::memcmp(b.data(), "A5000", 5) == 0 || has("A5000 Slave V")) { if (slave.empty() || std::memcmp(b.data(), "A5000", 5) == 0) slave = p; }
    }
}

// the files the browsers list from the folders: drive images (hard disks and CDs) and floppies (floppy-sized images and zips)
inline bool is_drive_image(const Entry &e)
{
    const std::string x = ext_of(e.name);
    static const char *exts[] = {"img", "iso", "bin", "cue", "ccd", "cdr", "toast", "hds", "hdd", "hda", "raw"};
    for (const char *k : exts) if (x == k) return !(x == "img" && (e.size == 1474560 || e.size == 737280 || e.size == 1228800 || e.size == 1261568));
    return false;
}
inline bool is_floppy_image(const Entry &e)
{
    const std::string x = ext_of(e.name);
    if (x == "zip") return true;
    return e.size == 1474560 || e.size == 737280 || e.size == 1228800 || e.size == 1261568;
}

}  // namespace a4000setup
