// Disks made from files: what a zip of sampler files (or any other file) becomes when it is loaded - a 1.44 MB FAT12 floppy when its
// files fit on one, else a FAT16 hard-disk volume - and the zip reading behind it (stored and deflated entries, no other library).
// Shared by the plug-in (plugin/source/Media.cpp) and build/aseries (tools/aseries_panel.cpp): docs/FINDINGS.md 34.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace a4000fs {

struct NamedData { std::string name; std::vector<uint8_t> data; };

// files -> a 1.44 MB FAT12 floppy (floppy = true) when they fit (1 sector a cluster, 224 root entries with the label, 2847 data
// sectors), else a FAT16 volume big enough (32 MB at least, no partition table).  8.3 names (BASE~k.EXT when two clash).
bool make_volume(const std::vector<NamedData> &files, const std::string &label, std::vector<uint8_t> &image, bool &floppy, std::string &err);

// A zip's files: those beside YAMAHA.SYM when it holds one (an A3000 / A4000 volume), else all; the label from YAMAHA.SYM, else the
// zip's name (a "1d5e0f38-" upload prefix dropped).
bool zip_files(const std::filesystem::path &zip, std::vector<NamedData> &files, std::string &label, std::string &err);
bool zip_volume(const std::filesystem::path &zip, std::vector<uint8_t> &image, bool &floppy, std::string &label, std::string &err);

// What loading a zip (or any other file) makes, from the zip's directory alone (nothing is unpacked): a floppy or a hard disk.
enum class Made { Floppy, HardDisk };
bool plan_made(const std::filesystem::path &p, Made &made, std::string &err);

// raw DEFLATE (RFC 1951) -> out; false on a damaged stream
bool inflate_raw(const uint8_t *in, size_t n, std::vector<uint8_t> &out);

}  // namespace a4000fs
