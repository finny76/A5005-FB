// The plug-in's disks: image files read in place, a host folder as a SCSI hard disk (folder_disk.hpp), CD-ROM images
// (cd_image.hpp), and what goes on the bus for an image file (as build/aseries's "scsi-file auto").
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "cd_image.hpp"
#include "made_disk.hpp"
#include "fat_volume.hpp"

namespace aseries {

std::filesystem::path u8path(const std::string& utf8);
std::string lower_ext(const std::string& name);        // "img", "iso" ... (lower case, no dot)
bool read_file(const std::filesystem::path& p, std::vector<uint8_t>& out);
bool write_file(const std::filesystem::path& p, const std::vector<uint8_t>& data);

// an image file read and written in place (what the A4000 writes goes into the file at once)
struct ImageFile {
    std::FILE* f = nullptr;
    uint64_t size = 0;
    bool writable = false;                             // false: the file could only be opened to read (the A4000's writes are lost)
    std::mutex m;
    std::atomic<uint64_t> writes{0};                   // writes so far (a copy taken meanwhile is taken again)
    ~ImageFile();
    bool open(const std::filesystem::path& p, bool writable);
    void read(uint64_t off, uint8_t* dst, size_t n);
    void write(uint64_t off, const uint8_t* src, size_t n);
    bool copy_to(const std::filesystem::path& dest, std::string& err);   // a copy as it is now (no write in the middle of it)
};

// INTERNAL: the plug-in's own SCSI hard disk, a file in the settings folder, made once in the A4000's format (one partition
// "INTERNAL", ready to save to) of size_mb MB (64 .. 1024: the A4000 formats at most 1 GB a partition)
bool make_internal(const std::filesystem::path& p, unsigned size_mb, std::string& err);

// what a zip (or any other file) becomes when it is loaded: a floppy (its files fit on a 1.44 MB one), else a hard-disk image
using Made = a4000fs::Made;
using a4000fs::make_volume;
using a4000fs::plan_made;
using a4000fs::zip_volume;   // (src/made_disk.hpp)

// a host folder as a hard disk: built from the folder in memory; what the A4000 writes goes back into the folder
struct FolderDrive {
    std::string dir;                                   // UTF-8
    a4000fs::SectorImage img;
    std::mutex m;                                      // the audio thread writes, the message thread copies back
    bool dirty = false;
    std::chrono::steady_clock::time_point last_write;
};
// size_mb: the drive's size (0 = Auto: its files and 256 MB to spare; a4000fs::folder_disk_bytes)
std::shared_ptr<FolderDrive> make_folder_drive(const std::string& dir, std::string& msg, unsigned size_mb = 0);
std::string folder_writeback(FolderDrive& d);          // "" when nothing was written

// what an image from the disk / CD image folder is: a CD-ROM (id 4) or a hard disk (id 0)
bool is_cd_image(const std::filesystem::path& p);
bool is_floppy_name(const std::string& name);         // .img .ima .dsk .xdf .vfd .flp
bool is_drive_name(const std::string& name);          // .img .iso .cue .bin .cdr .toast .ccd .hda .hdi .hds .dsk .raw
bool open_cd(const std::filesystem::path& p, a4000::CdImage& cd, std::string& err);

// The folder browser's files (as web/aseries_vdisk.js): what a file is, and files as a volume the sampler reads - a 1.44 MB FAT12 floppy
// when they fit, else a FAT16 volume (32 MB and up).  Names become 8.3 (BASE~k.EXT when two clash); the label is the volume's.
enum class FileKind { Floppy, CdRom, Disk, Zip, File };
FileKind file_kind(const std::string& name, uint64_t size);
using NamedData = a4000fs::NamedData;
// a zip's files as one volume: those in the folder holding YAMAHA.SYM (an A3000 / A4000 volume) if there is one, else all; the label
// is the volume name from YAMAHA.SYM, else the zip's name

}  // namespace aseries
