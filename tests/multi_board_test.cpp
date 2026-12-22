// Regression test: multiple a4000::Board instances must keep independent per-CPU PC hooks
// so concurrent execution and destroying one Board never corrupts or UAFs another Board.
#include "a4000.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

void put32(std::vector<uint8_t> &v, size_t off, uint32_t x)
{
    v[off + 0] = uint8_t(x >> 24);
    v[off + 1] = uint8_t(x >> 16);
    v[off + 2] = uint8_t(x >> 8);
    v[off + 3] = uint8_t(x);
}

void put16(std::vector<uint8_t> &v, size_t off, uint16_t x)
{
    v[off + 0] = uint8_t(x >> 8);
    v[off + 1] = uint8_t(x);
}

// Synthetic SH-2 ROM loaded at 0x40000: loops calling kConsolePutc (0x1705F0) with r4 = ch.
std::vector<uint8_t> make_putc_rom(char ch)
{
    constexpr uint32_t kLoad = 0x00040000;
    constexpr uint32_t kEntry = 0x00040400;
    constexpr uint32_t kPutc = 0x001705F0;
    std::vector<uint8_t> rom(0x140000, 0x00);
    put32(rom, 0, kEntry);       // reset PC
    put32(rom, 4, 0x01001000);   // reset SP
    // 0x40400: mov #ch, r4
    put16(rom, 0x400, uint16_t(0xE400u | uint8_t(ch)));
    // 0x40402: mov.l @(8, pc), r0   -> ((0x40402 + 4) & ~3) + 8 = 0x4040C
    put16(rom, 0x402, 0xD002);
    // 0x40404: jsr @r0
    put16(rom, 0x404, 0x400B);
    // 0x40406: nop
    put16(rom, 0x406, 0x0009);
    // 0x40408: bra 0x40400 (disp = (0x40400 - 0x4040C) / 2 = -6 = 0xFFA)
    put16(rom, 0x408, 0xAFFA);
    // 0x4040A: nop
    put16(rom, 0x40A, 0x0009);
    // 0x4040C: .long 0x001705F0
    put32(rom, 0x40C, kPutc);
    // 0x1705F0: rts; nop (fallback if hook did not short-circuit)
    put16(rom, kPutc - kLoad + 0, 0x000B);
    put16(rom, kPutc - kLoad + 2, 0x0009);
    return rom;
}

bool all_char(const std::string &s, char ch)
{
    if (s.empty()) return false;
    for (char c : s) if (c != ch) return false;
    return true;
}

}  // namespace

int main()
{
    a4000::Options opt;
    opt.console_to_stdout = false;
    opt.console_ignore_gate = true;
    opt.console_hle = true;
    opt.sample_ram_mb = 0;   // keep memory footprint tiny in unit test

    auto a = std::make_unique<a4000::Board>(opt);
    auto b = std::make_unique<a4000::Board>(opt);
    if (!a->load_app(make_putc_rom('A')) || !b->load_app(make_putc_rom('B'))) {
        std::fprintf(stderr, "load_app failed\n");
        return 1;
    }
    a->reset();
    b->reset();

    // Run both boards concurrently on separate threads.
    std::thread ta([&] { a->run_cycles(2000); });
    std::thread tb([&] { b->run_cycles(2000); });
    ta.join();
    tb.join();

    if (!all_char(a->console(), 'A') || !all_char(b->console(), 'B')) {
        std::fprintf(stderr, "concurrent hook mismatch: a='%s' (%zu), b='%s' (%zu)\n",
                     a->console().substr(0, 16).c_str(), a->console().size(),
                     b->console().substr(0, 16).c_str(), b->console().size());
        return 1;
    }

    // Destroy B while A continues running; A's PC hook must stay intact.
    const size_t before = a->console().size();
    b.reset();
    a->run_cycles(2000);
    if (a->console().size() <= before || !all_char(a->console(), 'A')) {
        std::fprintf(stderr, "board A hook broken after destroying board B: before=%zu after=%zu\n",
                     before, a->console().size());
        return 1;
    }

    std::printf("multi_board_test: OK (A=%zu chars)\n", a->console().size());
    return 0;
}
