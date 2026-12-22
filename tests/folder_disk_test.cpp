// folder_disk_test: a host folder as a SCSI disk (src/folder_disk.cpp): built into a FAT16 volume, changed as the A4000 would
// (a new file in a new folder, a changed file), written back; then checked on the host.
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>

#include "folder_disk.hpp"
#include "sfs_volume.hpp"

namespace fs = std::filesystem;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static std::string slurp(const fs::path &p) { std::ifstream f(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()); }

int main()
{
    const fs::path dir = fs::temp_directory_path() / "aseries_folder_disk_test";
    fs::remove_all(dir);
    fs::create_directories(dir / "Drums");
    { std::ofstream(dir / "Kick A.wav", std::ios::binary) << std::string(70000, 'k'); }
    { std::ofstream(dir / "Drums" / "SNARE.WAV", std::ios::binary) << "snare"; }
    { std::ofstream(dir / ".hidden", std::ios::binary) << "x"; }

    const uint64_t bytes = a4000fs::folder_disk_bytes(dir.string());
    CHECK(bytes >= 128u << 20 && bytes % (1 << 20) == 0);
    CHECK(a4000fs::folder_disk_bytes(dir.string(), 512) == 512ull << 20);       // a size chosen
    CHECK(a4000fs::folder_disk_bytes(dir.string(), 4000) == 2047ull << 20);     // FAT16's limit
    CHECK(a4000fs::folder_disk_bytes(dir.string(), 10) == 64ull << 20);         // 64 MB at least
    a4000fs::SectorImage img(size_t(bytes / 512));
    a4000fs::FolderReport rep;
    std::string err;
    CHECK(a4000fs::build_volume(dir.string(), &img, "MyFolder", &rep, &err));
    CHECK(rep.files == 2 && rep.dirs == 1 && rep.skipped.size() == 1);

    a4000fs::FatVolume vol;
    CHECK(vol.open(img, &err) && vol.is_fat16());
    a4000fs::FatEntry e;
    CHECK(vol.exists("KICKA~1.WAV", &e) && e.size == 70000);
    CHECK(vol.exists("DRUMS/SNARE.WAV"));
    // the A4000 saves: a new folder with a file, and a changed file
    CHECK(vol.mkdir("PROGS", 0, &err));
    CHECK(vol.write_file("PROGS/PGM1.A3P", std::vector<uint8_t>(5000, 7), 0, &err));
    CHECK(vol.remove("DRUMS/SNARE.WAV", &err) && vol.write_file("DRUMS/SNARE.WAV", std::vector<uint8_t>{'n', 'e', 'w'}, 0, &err));

    a4000fs::FolderReport back;
    CHECK(a4000fs::export_volume(img, dir.string(), &back, &err));
    CHECK(back.written == 2);
    CHECK(fs::file_size(dir / "PROGS" / "PGM1.A3P") == 5000);
    CHECK(slurp(dir / "Drums" / "SNARE.WAV") == "new");         // the host's own folder spelling is kept
    CHECK(fs::file_size(dir / "Kick A.wav") == 70000);         // unchanged, under its long name
    // scan directory entries rather than fs::exists() so NTFS 8.3 short-name aliases for "Kick A.wav" don't false-positive
    bool has_short = false;
    for (const auto &de : fs::directory_iterator(dir)) {
        std::string n = de.path().filename().string();
        for (char &c : n) c = char(std::toupper(static_cast<unsigned char>(c)));
        if (n == "KICKA~1.WAV") has_short = true;
    }
    CHECK(!has_short);

    // a disk the A4000 formatted: a partition table and a boot sector, neither with the 0x55AA signature
    {
        a4000fs::SectorImage d2(size_t(64u << 20) / 512);
        CHECK(a4000fs::FatVolume::format(d2, a4000fs::Layout::Mbr, "A4000", &err));
        d2.at(0)[510] = d2.at(0)[511] = 0;
        a4000fs::FatVolume v2;
        CHECK(v2.open(d2, &err) && v2.partition_start() == 32);
        d2.at(32)[510] = d2.at(32)[511] = 0;
        CHECK(v2.open(d2, &err));
        CHECK(v2.write_file("SAVED.A3P", std::vector<uint8_t>(1234, 9), 0, &err));
        const fs::path d2dir = fs::temp_directory_path() / "aseries_folder_disk_test2";
        fs::remove_all(d2dir);
        a4000fs::FolderReport b2;
        CHECK(a4000fs::export_volume(d2, d2dir.string(), &b2, &err) && b2.written == 1);
        CHECK(fs::file_size(d2dir / "SAVED.A3P") == 1234);
        fs::remove_all(d2dir);
        // an empty disk: no volume, a message that says so
        a4000fs::SectorImage d3(4096);
        CHECK(!a4000fs::export_volume(d3, d2dir.string(), &b2, &err) && err.find("sector 0 is empty") != std::string::npos);
    }

    // the A4000's own format: a disk with a volume, the write-back, and the disk made again from the folder
    {
        a4000fs::SectorImage s1(size_t(128u << 20) / 512);
        CHECK(a4000fs::SfsVolume::format(s1, "New Partition", &err));
        CHECK(a4000fs::SfsVolume::is_sfs(s1) && a4000fs::SfsVolume::partitions(s1).size() == 1);
        a4000fs::SfsVolume v;
        CHECK(v.open(s1, 3, &err));
        uint32_t vol, smpl, prog;
        CHECK(v.mkdir(a4000fs::SfsVolume::kRoot, "New Volume      ", &vol, &err));
        CHECK(v.mkdir(vol, "SMPL", &smpl, &err) && v.mkdir(vol, "PROG", &prog, &err));
        std::vector<uint8_t> big(300000);
        for (size_t i = 0; i < big.size(); ++i) big[i] = uint8_t(i * 7);
        CHECK(v.write_file(smpl, "Kick/Snare 50%  ", big, &err));
        for (int i = 0; i < 70; ++i) CHECK(v.write_file(prog, "Prog " + std::to_string(100 + i) + "        ", std::vector<uint8_t>(500 + i, uint8_t(i)), &err));
        std::vector<a4000fs::SfsEntry> es;
        CHECK(v.list(prog, &es, &err) && es.size() == 70);
        const fs::path sdir = fs::temp_directory_path() / "aseries_folder_disk_sfs";
        fs::remove_all(sdir);
        a4000fs::FolderReport r1;
        CHECK(a4000fs::export_volume(s1, sdir.string(), &r1, &err) && r1.sfs && r1.written == 71);
        CHECK(fs::file_size(sdir / "New Volume" / "SMPL" / "Kick%2FSnare 50%25") == big.size());
        CHECK(fs::exists(sdir / "New Volume" / "PROG" / "Prog 169") && !fs::exists(sdir / "sfserram"));
        CHECK(a4000fs::folder_has_volumes(sdir.string()));
        // made again from the folder: the same names (padded again) and data
        a4000fs::SectorImage s2(size_t(128u << 20) / 512);
        a4000fs::FolderReport r2;
        CHECK(a4000fs::build_volume(sdir.string(), &s2, "X", &r2, &err) && r2.sfs && r2.files == 71);
        a4000fs::SfsVolume w;
        CHECK(w.open(s2, 3, &err));
        CHECK(w.list(a4000fs::SfsVolume::kRoot, &es, &err));
        uint32_t vol2 = 0;
        for (auto &e : es) if (e.name == "New Volume      ") vol2 = e.inode;
        CHECK(vol2 && w.list(vol2, &es, &err) && es.size() == 2 && es[0].name == "SMPL" && es[1].name == "PROG");
        CHECK(w.list(es[0].inode, &es, &err) && es.size() == 1 && es[0].name == "Kick/Snare 50%  ");
        std::vector<uint8_t> back;
        CHECK(w.read(es[0].inode, &back, &err) && back == big);
        a4000fs::FolderReport r3;
        CHECK(a4000fs::export_volume(s2, sdir.string(), &r3, &err) && r3.written == 0 && r3.unchanged == 71);
        // '*' as Windows drives under WSL keep it (U+F02A) and as a zip of such a folder names it ("#Uf02a"): '*' on the disk
        // (Linux: the names are bytes; a Windows build would pass them through the ANSI code page)
#if !defined(_WIN32)
        {
            std::ofstream(sdir / "New Volume" / "PROG" / "Bass \xef\x80\xaa") << "a";
            std::ofstream(sdir / "New Volume" / "PROG" / "Lead #Uf02a") << "b";
            a4000fs::SectorImage s4(size_t(128u << 20) / 512);
            a4000fs::FolderReport r4;
            CHECK(a4000fs::build_volume(sdir.string(), &s4, "X", &r4, &err));
            a4000fs::SfsVolume x;
            CHECK(x.open(s4, 3, &err) && x.list(a4000fs::SfsVolume::kRoot, &es, &err));
            for (auto &e : es) if (e.name == "New Volume      ") vol2 = e.inode;
            CHECK(x.list(vol2, &es, &err) && es[1].name == "PROG" && x.list(es[1].inode, &es, &err));
            int stars = 0;
            for (auto &e : es) stars += e.name == "Bass *          " || e.name == "Lead *          ";
            CHECK(stars == 2);
        }
#endif
        fs::remove_all(sdir);
    }
    {   // a folder drive the A4000 has just formatted (no volume on it yet) stays in the A4000's format: a mark in the folder
        const fs::path edir = fs::temp_directory_path() / "aseries_folder_empty_test";
        fs::remove_all(edir);
        fs::create_directories(edir);
        a4000fs::SectorImage e1(size_t(128u << 20) / 512);
        CHECK(a4000fs::SfsVolume::format(e1, "New Partition", &err));
        a4000fs::FolderReport r1;
        CHECK(a4000fs::export_volume(e1, edir.string(), &r1, &err) && fs::exists(edir / "A4000 DISK.txt"));
        CHECK(a4000fs::folder_has_volumes(edir.string()));
        a4000fs::SectorImage e2(size_t(128u << 20) / 512);
        a4000fs::FolderReport r2;
        CHECK(a4000fs::build_volume(edir.string(), &e2, "X", &r2, &err) && r2.sfs && r2.skipped.empty());
        fs::remove_all(edir);
    }
    fs::remove_all(dir);
    std::printf(fails ? "folder_disk_test: %d failed\n" : "folder_disk_test: ok\n", fails);
    return fails ? 1 : 0;
}
