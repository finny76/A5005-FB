// The A4000 / A5000's own hard-disk file system ("SFS": what DISK's FORMAT writes, the only kind of disk SAVE writes to), as far
// as docs/FINDINGS.md section 27 has it: enough to read every file off a disk the A4000 wrote, and to make a disk (format and
// files) the A4000 mounts and loads from.
//
// A disk: LBA 0-1 "YAMAHA_dev3" (the disk: sector count at 0xA0, the partition's start at 0xA8 and length at 0xAC); a partition
// starts with two copies of its own header (partition +0 and +2: "YAMAHA_dev3", the name at 0x40, the size in 1 KB blocks at
// 0x90, the second bitmap's block at 0x9C, the inode table's block at 0xA4).  Blocks are 1 KB from the partition's start.
// Bitmaps (two copies, blocks 2 and 0x9C): bit b (MSB first) set = block b in use.  Inode table: 358 blocks, each a 2-byte header
// and 14 records of 72 bytes (big-endian): blocks, size, 4 extents {start, blocks, bytes}, 8 bytes 0xFF, the mode (0x94 a
// directory, 0x9E a file), "dir\0" for a directory, the link count, a flag.  Directories: 32-byte entries {u16 32, u16 name
// length + 1, u32 inode, 24-byte name}.  Inode 0 "sfserram", 1 the root, 2 "sfserrlog".
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "fat_volume.hpp"

namespace a4000fs {

struct SfsEntry {
    std::string name;   // as stored: A4000 names are 16 characters, padded with spaces
    bool dir = false;
    uint32_t inode = 0;
    uint32_t size = 0;
};

class SfsVolume {
public:
    // A disk the A4000 formatted: "YAMAHA_dev3" at LBA 0.
    static bool is_sfs(const SectorImage &img);
    // Its partitions' first sectors.
    static std::vector<uint32_t> partitions(const SectorImage &img);
    bool open(SectorImage &img, uint32_t part_lba, std::string *err);
    std::string partition_name() const;
    bool list(uint32_t dir_inode, std::vector<SfsEntry> *out, std::string *err) const;
    bool read(uint32_t inode, std::vector<uint8_t> *out, std::string *err) const;
    static constexpr uint32_t kRoot = 1;

    // Formats `img` (its size set: 64 MB .. 2 GB) as the A4000 does: one partition named `name`.
    static bool format(SectorImage &img, const std::string &name, std::string *err);
    // Adds a directory or a file to directory `dir`; the new inode in *inode.
    bool mkdir(uint32_t dir, const std::string &name, uint32_t *inode, std::string *err);
    bool write_file(uint32_t dir, const std::string &name, const std::vector<uint8_t> &data, std::string *err);
    uint64_t free_bytes() const;

private:
    struct Inode { uint32_t blocks = 0, size = 0; uint32_t ext[4][3] = {}; uint8_t tail[16] = {}; };
    uint8_t *blk(uint32_t b) const { return img_->at(part_ + 2u * b); }
    bool get_inode(uint32_t n, Inode *in) const;
    void put_inode(uint32_t n, const Inode &in);
    bool alloc(uint32_t blocks, uint32_t *start);
    bool new_inode(uint32_t *n);
    bool add_entry(uint32_t dir, const std::string &name, uint32_t inode, std::string *err);
    SectorImage *img_ = nullptr;
    uint32_t part_ = 0, nblocks_ = 0, bmap2_ = 0, itab_ = 0;
};

}  // namespace a4000fs
