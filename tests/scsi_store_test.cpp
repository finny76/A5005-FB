// HostStore (a host-read image with the writes on top) and ScsiDisk on it: build with CMake, run with ctest.
#undef NDEBUG   // the checks are asserts; keep them in a Release build
#include "scsi_disk.hpp"
#include <cassert>
#include <cstdio>
using namespace a4000;
int main() {
    std::vector<uint8_t> base(1 << 20); for (size_t i = 0; i < base.size(); i++) base[i] = uint8_t(i * 7);
    HostStore h(base.size(), [&](uint64_t o, uint8_t *d, size_t n) { std::memcpy(d, base.data() + o, n); });
    std::vector<uint8_t> ref = base;
    auto wr = [&](uint64_t o, size_t n, uint8_t v) { std::vector<uint8_t> x(n, v); h.write(o, x.data(), n); std::fill(ref.begin() + o, ref.begin() + o + n, v); };
    wr(500, 30, 1); wr(4096, 512, 2); wr(10000, 3000, 3); wr(511, 2, 4);
    std::vector<uint8_t> got(base.size()); h.read(0, got.data(), got.size());
    assert(got == ref);
    std::vector<uint8_t> part(777); h.read(9999, part.data(), part.size()); assert(std::equal(part.begin(), part.end(), ref.begin() + 9999));
    // a disk on it: WRITE(10) then READ(10)
    auto st = std::make_shared<HostStore>(base.size(), [&](uint64_t o, uint8_t *d, size_t n) { std::memcpy(d, base.data() + o, n); });
    ScsiDisk disk(st, false, "E", "D");
    disk.command({0x00}); disk.command({0x28, 0, 0, 0, 0, 3, 0, 0, 2, 0});
    assert(disk.data_in_length() == 1024 && disk.data_in()[0] == base[1536]);
    disk.command({0x2A, 0, 0, 0, 0, 3, 0, 0, 1, 0}); disk.data_out(std::vector<uint8_t>(512, 0xAB));
    disk.command({0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0}); assert(disk.data_in()[0] == 0xAB && disk.dirty());
    std::printf("overlay blocks %zu, ok\n", st->overlay().size());
}
