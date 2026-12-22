// A host folder as a SCSI hard disk: the folder's files are copied into a FAT16 volume in memory (8.3 names) when the drive is
// attached, and what the A4000 writes to the volume is copied back into the folder (new and changed files; nothing is deleted).
// After the RS7007 emulator's SmartMedia card folder (src/host_card.cpp there).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "fat_volume.hpp"

namespace a4000fs {

struct FolderReport {
    size_t files = 0, dirs = 0;
    uint64_t bytes = 0;
    std::vector<std::string> skipped;                          // "path: reason"
    std::vector<std::pair<std::string, std::string>> renamed;  // host path -> 8.3 path
    size_t written = 0, unchanged = 0;                         // write-back
    bool sfs = false;                                          // the A4000's own format (not FAT)
};

// The size a folder's disk gets.  size_mb 0 (Auto): its files and 256 MB to spare, 128 MB at least.  Otherwise size_mb (64 .. 2047),
// or more when the files need it (their size and 16 MB, to whole MB).  2047 MB (FAT16's limit) at most either way.
uint64_t folder_disk_bytes(const std::string &folder, unsigned size_mb = 0);
// A folder that holds A4000 volumes (folders with SMPL, SBNK, SBAC, SEQU or PROG in them), as the write-back of a disk the A4000
// formatted leaves it.
bool folder_has_volumes(const std::string &folder);
// Makes the disk: a folder with A4000 volumes in the A4000's own format (SFS: the volumes copied in, other files left out, so the
// A4000 can save to it and load what it saved); any other folder as FAT16 without a partition table (load and import only).
bool build_volume(const std::string &folder, SectorImage *img, const std::string &label, FolderReport *rep, std::string *err);
// Copies the disk's files into `folder` (a FAT volume as files and folders; an A4000 disk as volume / SMPL ... / file, names
// without their padding, '/' and '%' as %2F and %25): new and changed files are written; files the disk no longer has are left alone.
bool export_volume(SectorImage &img, const std::string &folder, FolderReport *rep, std::string *err);

}  // namespace a4000fs
