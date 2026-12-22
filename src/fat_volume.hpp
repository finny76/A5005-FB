// Minimal FAT12/FAT16 volume (8.3 names, subdirectories) on 512-byte sectors.
// Enough to build a SCSI disk from a host folder and read it back (from the RS7007 emulator).  No long file
// names (the A4000 uses 8.3 only), no FAT32.
#pragma once

#include <cstdint>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

namespace a4000fs {

// Flat array of 512-byte sectors in memory.
struct SectorImage {
    std::vector<uint8_t> data;
    explicit SectorImage(size_t sectors = 0) : data(sectors * 512, 0) {}
    size_t sectors() const { return data.size() / 512; }
    uint8_t* at(size_t lba) { return &data[lba * 512]; }
    const uint8_t* at(size_t lba) const { return &data[lba * 512]; }
};

struct FatEntry {
    std::string name;       // 8.3 as stored, e.g. "SONG1.R2S"
    bool dir = false;
    uint32_t size = 0;
    uint32_t cluster = 0;
    std::time_t mtime = 0;
};

enum class Layout { Flat, Mbr };   // boot sector at LBA 0, or MBR + one partition

class FatVolume {
public:
    // Formats the whole image.  Mbr layout puts the partition at LBA 32 (one 16 KB block, aligned
    // to the SmartMedia erase block); Flat has no partition table.
    static bool format(SectorImage& img, Layout layout, const std::string& label, std::string* err);
    // Opens an existing volume (Flat, or Mbr with the first partition).
    bool open(SectorImage& img, std::string* err);
    // Opens the volume whose boot sector is at `lba`.
    bool open_at(SectorImage& img, uint32_t lba, std::string* err);
    // The volumes on a disk: a boot sector at LBA 0, else each partition of the table, else every boot sector on the disk
    // (volume after volume: the A4000's own format, "YAMAHA_dev3" at LBA 0).  The 0x55AA signatures are not required.
    static std::vector<uint32_t> find_volumes(const SectorImage& img);
    static bool is_boot_sector(const SectorImage& img, uint32_t lba);

    bool is_fat16() const { return fat16_; }
    uint32_t cluster_bytes() const { return spc_ * 512u; }
    uint32_t total_clusters() const { return clusters_; }
    uint32_t free_clusters() const;
    uint32_t partition_start() const { return part_start_; }

    // Paths use '/' and 8.3 names, case-insensitive on lookup.
    bool mkdir(const std::string& path, std::time_t mtime, std::string* err);
    bool write_file(const std::string& path, const std::vector<uint8_t>& data, std::time_t mtime, std::string* err);
    bool read_file(const std::string& path, std::vector<uint8_t>* out, std::string* err) const;
    bool list(const std::string& dir, std::vector<FatEntry>* out, std::string* err) const;
    bool remove(const std::string& path, std::string* err);
    bool exists(const std::string& path, FatEntry* e = nullptr) const;

    // Host name -> 8.3 (upper case, invalid characters replaced, ~N suffix on clashes within `taken`).
    static std::string short_name(const std::string& host, const std::vector<std::string>& taken);

private:
    struct Loc { uint32_t dir_cluster; uint32_t index; };
    uint32_t fat_get(uint32_t c) const;
    void fat_set(uint32_t c, uint32_t v);
    bool alloc_chain(uint32_t n, uint32_t* first, std::string* err);
    void free_chain(uint32_t first);
    std::vector<uint32_t> chain(uint32_t first) const;
    uint8_t* cluster_ptr(uint32_t c) const;
    bool resolve_dir(const std::vector<std::string>& parts, uint32_t* cluster, std::string* err) const;
    bool find(uint32_t dir_cluster, const std::string& name, FatEntry* e, Loc* loc) const;
    bool add_entry(uint32_t dir_cluster, const std::string& name, bool dir, uint32_t cluster, uint32_t size,
                   std::time_t mtime, std::string* err);
    uint8_t* entry_ptr(uint32_t dir_cluster, uint32_t index, bool grow, std::string* err);
    static std::vector<std::string> split(const std::string& path);

    SectorImage* img_ = nullptr;
    uint32_t part_start_ = 0, fat_start_ = 0, root_start_ = 0, root_sectors_ = 0, data_start_ = 0;
    uint32_t spc_ = 1, fat_sectors_ = 0, nfats_ = 2, clusters_ = 0, root_entries_ = 0;
    bool fat16_ = true;
};

}  // namespace a4000fs
