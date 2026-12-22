// CD images (src/cd_image.hpp): plain, raw MODE1 / MODE2 and .cue sheets (one file, several files, audio tracks, INDEX 00, PREGAP)
// read back the same 2048-byte sectors, and the SCSI target's READ TOC lists their tracks.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <map>

#include "cd_image.hpp"

using namespace a4000;

namespace {

constexpr uint32_t kSectors = 40;

std::vector<uint8_t> user_data()
{
    std::vector<uint8_t> d(kSectors * 2048);
    for (size_t i = 0; i < d.size(); i++) d[i] = uint8_t(i * 7 + i / 2048);
    return d;
}

std::vector<uint8_t> raw(const std::vector<uint8_t> &d, int mode)
{
    std::vector<uint8_t> r;
    for (uint32_t s = 0; s < d.size() / 2048; s++) {
        uint8_t h[16] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 2, 0, uint8_t(mode)};
        r.insert(r.end(), h, h + 16);
        if (mode == 2) { const uint8_t sub[8] = {0, 0, 8, 0, 0, 0, 8, 0}; r.insert(r.end(), sub, sub + 8); }
        r.insert(r.end(), d.begin() + s * 2048, d.begin() + (s + 1) * 2048);
        r.resize(r.size() + (mode == 2 ? 280 : 288), 0);
    }
    return r;
}

CdImage::File mem(const std::string &name, std::shared_ptr<std::vector<uint8_t>> b)
{
    CdImage::File f;
    f.name = name;
    f.size = b->size();
    f.read = [b](uint64_t o, uint8_t *dst, size_t n) { std::memcpy(dst, b->data() + o, n); };
    return f;
}

void check_data(CdImage &cd, uint32_t first, const std::vector<uint8_t> &d)
{
    uint8_t s[2048];
    for (uint32_t i = 0; i < kSectors; i++) {
        cd.read_sector(first + i, s);
        assert(std::memcmp(s, d.data() + i * 2048, 2048) == 0);
    }
}

std::vector<uint8_t> toc(std::shared_ptr<CdImage> cd, bool msf)
{
    ScsiDisk disk(std::make_shared<CdStore>(cd), true, "T", "CD");
    disk.command({0x12, 0, 0, 0, 36, 0});                                   // INQUIRY (clears nothing, skips unit attention)
    disk.command({0x00, 0, 0, 0, 0, 0});                                   // TEST UNIT READY: takes the unit attention
    disk.command({0x43, uint8_t(msf ? 2 : 0), 0, 0, 0, 0, 0, 0x03, 0x24, 0});
    assert(disk.status() == 0);
    return disk.data_in();
}

}  // namespace

int main()
{
    const auto d = user_data();
    std::string err;

    {   // a plain 2048-byte image
        CdImage cd;
        assert(CdImage::from_single(mem("a.iso", std::make_shared<std::vector<uint8_t>>(d)), cd, err));
        assert(cd.leadout == kSectors && cd.tracks.size() == 1 && cd.tracks[0].sector == 2048);
        check_data(cd, 0, d);
    }
    for (int mode : {1, 2}) {   // raw 2352-byte images, found by the sync pattern; MODE2 = form 1 behind its subheader
        CdImage cd;
        assert(CdImage::from_single(mem("a.bin", std::make_shared<std::vector<uint8_t>>(raw(d, mode))), cd, err));
        assert(cd.tracks[0].sector == 2352 && cd.leadout == kSectors);
        check_data(cd, 0, d);
    }
    {   // one file: data track, then an audio track with 2 s of INDEX 00 in the file
        auto bin = std::make_shared<std::vector<uint8_t>>(raw(d, 1));
        bin->resize(bin->size() + 150 * 2352 + 300 * 2352, 0x55);
        const std::string cue = "FILE \"Disc.bin\" BINARY\r\n  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n"
                                "  TRACK 02 AUDIO\r\n    INDEX 00 00:00:40\r\n    INDEX 01 00:02:40\r\n";
        auto cd = std::make_shared<CdImage>();
        assert(CdImage::from_cue(cue, [&](const std::string &n, CdImage::File &f) { assert(n == "Disc.bin"); f = mem(n, bin); return true; }, *cd, err));
        assert(cd->tracks.size() == 2 && cd->tracks[0].length == kSectors);
        assert(cd->tracks[1].toc.audio && cd->tracks[1].toc.start == kSectors + 150 && cd->tracks[1].length == 300);
        assert(cd->leadout == kSectors + 450);
        check_data(*cd, 0, d);
        uint8_t s[2048];
        cd->read_sector(kSectors + 200, s);                                // an audio sector reads as zeros
        for (uint8_t b : s) assert(b == 0);
        const auto t = toc(cd, false);
        // header, track 1 at 0 (data), track 2 at 190 (audio), lead-out at 490
        assert(t.size() == 4 + 3 * 8 && t[1] == 26 && t[2] == 1 && t[3] == 2);
        assert(t[5] == 0x14 && t[6] == 1 && t[11] == 0);
        assert(t[13] == 0x10 && t[14] == 2 && t[19] == kSectors + 150);
        assert(t[22] == 0xAA && (t[26] << 8 | t[27]) == kSectors + 450);
        const auto m = toc(cd, true);                                      // MSF: lead-out at 490 + 150 = 0:08:40
        assert(m[25] == 0 && m[26] == 8 && m[27] == 40);
    }
    {   // two files, the audio track with a PREGAP (not in the file) and a MODE1/2048 data track
        auto data = std::make_shared<std::vector<uint8_t>>(d);
        auto audio = std::make_shared<std::vector<uint8_t>>(75 * 2352, 0x11);
        const std::string cue = "FILE \"d.iso\" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n"
                                "FILE \"a.bin\" BINARY\n  TRACK 02 AUDIO\n    PREGAP 00:02:00\n    INDEX 01 00:00:00\n";
        std::map<std::string, std::shared_ptr<std::vector<uint8_t>>> files = {{"d.iso", data}, {"a.bin", audio}};
        auto cd = std::make_shared<CdImage>();
        assert(CdImage::from_cue(cue, [&](const std::string &n, CdImage::File &f) { f = mem(n, files.at(n)); return true; }, *cd, err));
        assert(cd->tracks.size() == 2 && cd->tracks[1].toc.start == kSectors + 150 && cd->tracks[1].length == 75);
        assert(cd->leadout == kSectors + 150 + 75);
        check_data(*cd, 0, d);
    }
    {   // errors
        CdImage cd;
        assert(!CdImage::from_cue("FILE \"x.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n",
                                  [](const std::string &, CdImage::File &) { return false; }, cd, err));
        assert(err.find("x.bin") != std::string::npos);
    }
    std::printf("cd image tests passed\n");
    return 0;
}
