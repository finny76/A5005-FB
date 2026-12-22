// 24LC32 EEPROM dirty/busy/write tracking, atomic UTF-8 file I/O, Board Port E lifecycle,
// and lock-free EepromSync handoff: build with CMake, run with ctest.
#undef NDEBUG   // the checks are asserts; keep them in a Release build

#include "EepromSync.h"
#include "a4000.hpp"
#include "eeprom24.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#  include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace a4000;

namespace {

fs::path u8_fs_path(const std::string &utf8)
{
    return fs::path(std::u8string(utf8.begin(), utf8.end()));
}

std::string fs_path_u8(const fs::path &p)
{
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

std::vector<uint8_t> read_all(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    assert(in.good());
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct TempDir {
    fs::path path;
    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("aseries_eeprom_test_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        assert(fs::create_directories(path, ec));
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// Minimal I2C bit-bang helpers matching the 24LC32 protocol wired to Eeprom24::master().
void i2c_start(Eeprom24 &e)
{
    e.master(true, true);
    e.master(true, false);
    e.master(false, false);
}

void i2c_stop(Eeprom24 &e)
{
    e.master(false, false);
    e.master(true, false);
    e.master(true, true);
}

bool i2c_send(Eeprom24 &e, uint8_t byte)
{
    for (int bit = 7; bit >= 0; --bit) {
        const bool sda = ((byte >> bit) & 1) != 0;
        e.master(false, sda);
        e.master(true, sda);
        e.master(false, sda);
    }
    // 9th clock: release SDA and sample ACK (low = acknowledged).
    e.master(false, true);
    e.master(true, true);
    const bool ack = !e.sda_out();
    e.master(false, true);
    return ack;
}

uint8_t i2c_recv(Eeprom24 &e, bool master_ack)
{
    uint8_t out = 0;
    for (int bit = 7; bit >= 0; --bit) {
        e.master(false, true);
        e.master(true, true);
        if (e.sda_out()) out |= uint8_t(1u << bit);
        e.master(false, true);
    }
    // 9th clock: master drives ACK (low) or NACK (high).
    const bool ack_line = !master_ack;
    e.master(false, ack_line);
    e.master(true, ack_line);
    e.master(false, ack_line);
    return out;
}

void i2c_write_bytes(Eeprom24 &e, uint16_t addr, const uint8_t *src, size_t n)
{
    i2c_start(e);
    assert(i2c_send(e, 0xA0));
    assert(i2c_send(e, uint8_t((addr >> 8) & 0x0F)));
    assert(i2c_send(e, uint8_t(addr & 0xFF)));
    for (size_t i = 0; i < n; ++i) assert(i2c_send(e, src[i]));
    i2c_stop(e);
}

void i2c_write_paged(Eeprom24 &e, uint16_t addr, const std::vector<uint8_t> &src)
{
    size_t off = 0;
    while (off < src.size()) {
        const uint16_t cur = uint16_t(addr + off);
        const size_t page_rem = 32u - (cur & 31u);
        const size_t chunk = std::min(page_rem, src.size() - off);
        i2c_write_bytes(e, cur, src.data() + off, chunk);
        off += chunk;
    }
}

std::vector<uint8_t> i2c_read_bytes(Eeprom24 &e, uint16_t addr, size_t n)
{
    i2c_start(e);
    assert(i2c_send(e, 0xA0));
    assert(i2c_send(e, uint8_t((addr >> 8) & 0x0F)));
    assert(i2c_send(e, uint8_t(addr & 0xFF)));
    i2c_start(e);
    assert(i2c_send(e, 0xA1));
    assert(e.busy());
    std::vector<uint8_t> out(n);
    for (size_t i = 0; i < n; ++i) out[i] = i2c_recv(e, i + 1 < n);
    i2c_stop(e);
    assert(!e.busy());
    return out;
}

// Bit-bang 24LC32 I2C through the SH7043A Port E registers (PEIORH = 0xFFFF83B4, PEDRH = 0xFFFF83B0;
// PE11 = bit 3 = SCL, PE12 = bit 4 = SDA).
struct BoardI2c {
    Board &b;
    static constexpr uint32_t kPedrh = 0xFFFF83B0;
    static constexpr uint32_t kPeiorh = 0xFFFF83B4;
    static constexpr uint8_t kScl = 0x08;
    static constexpr uint8_t kSda = 0x10;

    void drive(bool scl, bool sda, bool sda_input = false) const
    {
        const uint8_t data = uint8_t((scl ? kScl : 0) | (sda ? kSda : 0));
        const uint8_t ddr = uint8_t(kScl | (sda_input ? 0 : kSda));
        b.write8(kPeiorh, ddr);
        b.write8(kPedrh, data);
    }

    void start() const
    {
        drive(true, true);
        drive(true, false);
        drive(false, false);
    }

    void stop() const
    {
        drive(false, false);
        drive(true, false);
        drive(true, true);
    }

    bool send(uint8_t byte) const
    {
        for (int bit = 7; bit >= 0; --bit) {
            const bool sda = ((byte >> bit) & 1) != 0;
            drive(false, sda);
            drive(true, sda);
            drive(false, sda);
        }
        drive(false, true, true);
        drive(true, true, true);
        const bool ack = (b.read8(kPedrh) & kSda) == 0;
        drive(false, true, true);
        return ack;
    }

    void write_byte(uint16_t addr, uint8_t val) const
    {
        start();
        assert(send(0xA0));
        assert(send(uint8_t((addr >> 8) & 0x0F)));
        assert(send(uint8_t(addr & 0xFF)));
        assert(send(val));
        assert(b.eeprom_busy());
        stop();
        assert(!b.eeprom_busy());
    }
};

void test_i2c_dirty_busy_and_pages()
{
    Eeprom24 e;
    assert(e.data().size() == Board::kEepromSize);
    assert(e.data()[0] == 0xFF && e.data()[Board::kEepromSize - 1] == 0xFF);
    assert(!e.dirty());
    assert(!e.busy());
    assert(e.write_count() == 0);

    // Wrong device address must NACK and not dirty the chip.
    i2c_start(e);
    assert(e.busy());
    assert(!i2c_send(e, 0xB0));
    i2c_stop(e);
    assert(!e.dirty());
    assert(!e.busy());
    assert(e.write_count() == 0);

    // Mid-transaction busy() stays true until STOP.
    i2c_start(e);
    assert(i2c_send(e, 0xA0));
    assert(i2c_send(e, 0x00));
    assert(i2c_send(e, 0x10));
    assert(i2c_send(e, 0x5A));
    assert(e.busy());
    assert(e.data()[0x0010] == 0x5A);
    assert(e.dirty());
    assert(e.write_count() == 1);
    i2c_stop(e);
    assert(!e.busy());

    // Clearing dirty preserves monotonic write_count; writing the same byte is a no-op.
    e.clear_dirty();
    assert(!e.dirty());
    assert(e.write_count() == 1);
    const uint8_t one = 0x5A;
    i2c_write_bytes(e, 0x0010, &one, 1);
    assert(!e.dirty());
    assert(e.write_count() == 1);

    // Multi-page write crossing several 32-byte boundaries (0x40C..0x4EC).
    std::vector<uint8_t> block(225);
    for (size_t i = 0; i < block.size(); ++i) block[i] = uint8_t((i * 37 + 11) & 0xFE);   // distinct from 0xFF
    i2c_write_paged(e, 0x040C, block);
    assert(e.dirty());
    assert(!e.busy());
    assert(e.write_count() == 1 + block.size());
    assert(i2c_read_bytes(e, 0x040C, block.size()) == block);

    // 32-byte page wrap: writing 4 bytes from 0x003E wraps to 0x0020 and leaves 0x0040 untouched.
    const uint8_t wrap[4] = {0x11, 0x22, 0x33, 0x44};
    i2c_write_bytes(e, 0x003E, wrap, 4);
    assert(e.data()[0x003E] == 0x11);
    assert(e.data()[0x003F] == 0x22);
    assert(e.data()[0x0020] == 0x33);
    assert(e.data()[0x0021] == 0x44);
    assert(e.data()[0x0040] == 0xFF);

    // Degenerate zero-size EEPROM must not divide by zero on reads or writes.
    Eeprom24 empty(0);
    i2c_write_bytes(empty, 0x0000, &one, 1);
    assert(!empty.dirty());
    assert(empty.write_count() == 0);
    const auto r = i2c_read_bytes(empty, 0x0000, 2);
    assert(r.size() == 2 && r[0] == 0xFF && r[1] == 0xFF);
}

void test_atomic_file_write(const fs::path &dir)
{
    std::vector<uint8_t> v1(Board::kEepromSize);
    std::vector<uint8_t> v2(Board::kEepromSize);
    for (size_t i = 0; i < Board::kEepromSize; ++i) {
        v1[i] = uint8_t((i * 13 + 3) & 0xFF);
        v2[i] = uint8_t((i * 29 + 7) & 0xFF);
    }

    // Invalid inputs must fail cleanly.
    assert(!write_eeprom_file("", v1.data(), v1.size()));
    assert(!write_eeprom_file(std::string("bad\0name", 8), v1.data(), v1.size()));
    assert(!write_eeprom_file(fs_path_u8(dir / "null.eep"), nullptr, v1.size()));
    assert(!write_eeprom_file(fs_path_u8(dir / "zero.eep"), v1.data(), 0));
    assert(!write_eeprom_file(fs_path_u8(dir / "missing_dir" / "a5000_settings.eep"), v1.data(), v1.size()));

    // Atomic create + replace leaves no temporary files behind.
    const fs::path target = dir / "a5000_settings.eep";
    assert(write_eeprom_file(fs_path_u8(target), v1.data(), v1.size()));
    assert(read_all(target) == v1);
    assert(write_eeprom_file(fs_path_u8(target), v2.data(), v2.size()));
    assert(read_all(target) == v2);

    // Failed writes targeting an existing file must preserve it intact.
    assert(!write_eeprom_file(fs_path_u8(target), nullptr, v1.size()));
    assert(!write_eeprom_file(fs_path_u8(target), v1.data(), 0));
    assert(read_all(target) == v2);

    // Attempting to overwrite an existing directory must fail and clean up its temp file.
    const fs::path subdir = dir / "existing_subdir";
    assert(fs::create_directory(subdir));
    assert(!write_eeprom_file(fs_path_u8(subdir), v1.data(), v1.size()));

#if !defined(_WIN32)
    // On non-root POSIX, writing into a read-only directory must fail without disturbing existing file.
    if (::geteuid() != 0) {
        const fs::path ro_dir = dir / "ro_dir";
        assert(fs::create_directory(ro_dir));
        const fs::path ro_file = ro_dir / "keep.eep";
        assert(write_eeprom_file(fs_path_u8(ro_file), v2.data(), v2.size()));
        fs::permissions(ro_dir, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
        assert(!write_eeprom_file(fs_path_u8(ro_file), v1.data(), v1.size()));
        fs::permissions(ro_dir, fs::perms::owner_all, fs::perm_options::replace);
        assert(read_all(ro_file) == v2);
        for (const auto &entry : fs::directory_iterator(ro_dir))
            assert(fs_path_u8(entry.path().filename()).find(".tmp.") == std::string::npos);
        fs::remove_all(ro_dir);
    }
#endif

    // Concurrent multi-writer atomicity: every successful read must see complete v1 or v2 (never 0-byte or mixed).
    std::atomic<bool> done{false};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> ok_writes{0};
#if defined(_WIN32)
    constexpr int kWriterIters = 40;
#else
    constexpr int kWriterIters = 120;
#endif
    auto writer = [&](const std::vector<uint8_t> &img) {
        const std::string p = fs_path_u8(target);
        for (int i = 0; i < kWriterIters; ++i) {
            const bool ok = write_eeprom_file(p, img.data(), img.size());
#if !defined(_WIN32)
            assert(ok);
#endif
            if (ok) ok_writes.fetch_add(1, std::memory_order_relaxed);
        }
    };
    std::thread w1(writer, std::cref(v1));
    std::thread w2(writer, std::cref(v2));
    std::thread reader([&] {
        std::vector<uint8_t> got;
        char buf[8192];
        while (!done.load(std::memory_order_acquire) || reads.load(std::memory_order_relaxed) == 0) {
            bool opened = false;
            got.clear();
            {
                std::ifstream in(target, std::ios::binary);
                if (in.good()) {
                    opened = true;
                    while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
                        const auto n = in.gcount();
                        if (n > 0)
                            got.insert(got.end(),
                                       reinterpret_cast<const uint8_t *>(buf),
                                       reinterpret_cast<const uint8_t *>(buf) + n);
                    }
                }
            }   // close handle before verifying/sleeping so Windows MoveFileExW is not blocked across sleep
            if (!opened) {
                std::this_thread::yield();
                continue;
            }
            assert(got == v1 || got == v2);
            reads.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
        }
    });
    w1.join();
    w2.join();
    done.store(true, std::memory_order_release);
    reader.join();
    assert(ok_writes.load(std::memory_order_relaxed) > 0);
    assert(reads.load(std::memory_order_relaxed) > 0);

    size_t entries = 0;
    for (const auto &entry : fs::directory_iterator(dir)) {
        const std::string name = fs_path_u8(entry.path().filename());
        assert(name.find(".tmp.") == std::string::npos);
        ++entries;
    }
    assert(entries == 2);   // target + existing_subdir only
    const auto final_bytes = read_all(target);
    assert(final_bytes == v1 || final_bytes == v2);
}

void test_utf8_and_board_lifecycle(const fs::path &dir)
{
    std::vector<uint8_t> v1(Board::kEepromSize, 0xAA);
    std::vector<uint8_t> v2(Board::kEepromSize, 0x55);
    v1[0] = 0xDE; v1[1] = 0xAD; v1[4095] = 0x42;
    v2[0] = 0xBE; v2[1] = 0xEF; v2[4095] = 0x99;

    // Non-ASCII UTF-8 directory and filename ("äöü_é/a5000_ü.eep").
    const fs::path utf8_sub = dir / u8_fs_path("\xC3\xA4\xC3\xB6\xC3\xBC_\xC3\xA9");
    assert(fs::create_directory(utf8_sub));
    const fs::path utf8_file_path = utf8_sub / u8_fs_path("a5000_\xC3\xBC.eep");
    const std::string utf8_file = fs_path_u8(utf8_file_path);

    assert(write_eeprom_file(utf8_file, v1.data(), v1.size()));

    Options o;
    o.console_to_stdout = false;
    o.sound = false;
    o.eeprom_path = utf8_file;
    Board board(o);
    board.reset();

    // Initial load populates eeprom_data() without marking the board dirty.
    assert(board.eeprom_data() == v1);
    assert(!board.eeprom_dirty());
    assert(!board.eeprom_busy());
    assert(board.eeprom_writes() == 0);

    // An untouched board stays clean so dirty-gated teardown won't clobber another writer's file.
    assert(write_eeprom_file(utf8_file, v2.data(), v2.size()));
    assert(!board.eeprom_dirty());
    if (board.eeprom_dirty()) board.save_eeprom();
    assert(read_all(utf8_file_path) == v2);

    // Drive a real I2C write through SH7043A Port E -> dirty becomes true and write count advances.
    BoardI2c i2c{board};
    i2c.write_byte(123, 0x77);
    assert(board.eeprom_data()[123] == 0x77);
    assert(board.eeprom_dirty());
    assert(board.eeprom_writes() == 1);

    // eeprom_clean() clears dirty while preserving monotonic write count.
    board.eeprom_clean();
    assert(!board.eeprom_dirty());
    assert(board.eeprom_writes() == 1);

    // Second real I2C write marks dirty again; save_eeprom() persists via UTF-8 path and clears dirty.
    i2c.write_byte(124, 0x88);
    assert(board.eeprom_dirty());
    assert(board.eeprom_writes() == 2);
    assert(board.save_eeprom());
    assert(!board.eeprom_dirty());
    const auto reloaded = read_all(utf8_file_path);
    assert(reloaded.size() == Board::kEepromSize && reloaded[123] == 0x77 && reloaded[124] == 0x88);

    // Failed save_eeprom() must retain eeprom_dirty() == true so callers retry.
    Options bad_opt;
    bad_opt.console_to_stdout = false;
    bad_opt.sound = false;
    bad_opt.eeprom_path = fs_path_u8(dir / "no_such_dir" / "bad.eep");
    Board bad(bad_opt);
    bad.reset();
    BoardI2c bad_i2c{bad};
    bad_i2c.write_byte(10, 0x33);
    assert(bad.eeprom_dirty());
    assert(!bad.save_eeprom());
    assert(bad.eeprom_dirty());

    // Board with empty eeprom_path returns false on save_eeprom().
    Options blank_opt;
    blank_opt.console_to_stdout = false;
    blank_opt.sound = false;
    Board blank(blank_opt);
    assert(!blank.save_eeprom());
}

void test_eeprom_sync()
{
    using aseries::EepromSync;
    EepromSync sync;
    std::array<uint8_t, Board::kEepromSize> buf{};
    buf.fill(0x11);

    // Invalid captures rejected.
    std::vector<uint8_t> oversized(Board::kEepromSize + 1, 0x99);
    assert(!sync.capture(nullptr, buf.size(), true, 100));
    assert(!sync.capture(buf.data(), 0, true, 100));
    assert(!sync.capture(oversized.data(), oversized.size(), true, 100));
    assert(!sync.has_pending());

    int writes = 0;
    bool last_a5000 = false;
    uint8_t last_tag = 0;
    auto ok_writer = [&](bool a5000, const uint8_t *d, size_t n) {
        assert(n == Board::kEepromSize);
        last_a5000 = a5000;
        last_tag = d[0];
        ++writes;
        return true;
    };

    // Clean flush does nothing.
    assert(sync.flush(false, 1000, 2000, ok_writer) == EepromSync::FlushResult::Clean);
    assert(writes == 0);

    // Debounce: deferred before 2000 ms, written at 2000 ms, clean afterwards.
    assert(sync.capture(buf.data(), buf.size(), true, 1000));
    assert(sync.has_pending());
    assert(sync.flush(false, 2999, 2000, ok_writer) == EepromSync::FlushResult::Deferred);
    assert(writes == 0 && sync.has_pending());
    assert(sync.flush(false, 3000, 2000, ok_writer) == EepromSync::FlushResult::Written);
    assert(writes == 1 && last_a5000 && last_tag == 0x11 && !sync.has_pending());
    assert(sync.flush(false, 5000, 2000, ok_writer) == EepromSync::FlushResult::Clean);
    assert(writes == 1);

    // Forced flush bypasses debounce and honors updated model flag.
    buf.fill(0x22);
    assert(sync.capture(buf.data(), buf.size(), false, 5000));
    assert(sync.flush(true, 5001, 2000, ok_writer) == EepromSync::FlushResult::Written);
    assert(writes == 2 && !last_a5000 && last_tag == 0x22 && !sync.has_pending());

    // Failure backoff: stays pending, defers until retry window, force bypasses backoff,
    // and a newer capture supersedes the failed snapshot cleanly.
    buf.fill(0x33);
    assert(sync.capture(buf.data(), buf.size(), true, 6000));
    int fail_attempts = 0;
    auto failing_writer = [&](bool, const uint8_t *, size_t) {
        ++fail_attempts;
        return false;
    };
    assert(sync.flush(false, 8000, 2000, failing_writer) == EepromSync::FlushResult::Failed);
    assert(fail_attempts == 1 && sync.has_pending());
    assert(sync.flush(false, 9999, 2000, failing_writer) == EepromSync::FlushResult::Deferred);
    assert(fail_attempts == 1);
    // Forced flush bypasses backoff immediately.
    assert(sync.flush(true, 9000, 2000, ok_writer) == EepromSync::FlushResult::Written);
    assert(writes == 3 && last_a5000 && last_tag == 0x33 && !sync.has_pending());

    // Newer capture supersedes a failed snapshot once its own debounce elapses.
    buf.fill(0x44);
    assert(sync.capture(buf.data(), buf.size(), true, 10000));
    assert(sync.flush(false, 12000, 2000, failing_writer) == EepromSync::FlushResult::Failed);
    assert(sync.flush(false, 13500, 2000, ok_writer) == EepromSync::FlushResult::Deferred);
    buf.fill(0x45);
    assert(sync.capture(buf.data(), buf.size(), false, 12500));
    assert(sync.flush(false, 14499, 2000, ok_writer) == EepromSync::FlushResult::Deferred);
    assert(sync.flush(false, 14500, 2000, ok_writer) == EepromSync::FlushResult::Written);
    assert(writes == 4 && !last_a5000 && last_tag == 0x45 && !sync.has_pending());

    // Forced flush catches snapshots published mid-write up to the 4-pass bound, leaving the 5th pending.
    int burst_writes = 0;
    buf.fill(0x50);
    assert(sync.capture(buf.data(), buf.size(), true, 20000));
    assert(sync.flush(true, 20000, 2000, [&](bool, const uint8_t *d, size_t n) {
        assert(n == Board::kEepromSize && d[0] == uint8_t(0x50 + burst_writes));
        ++burst_writes;
        if (burst_writes <= 4) {
            std::array<uint8_t, Board::kEepromSize> next{};
            next.fill(uint8_t(0x50 + burst_writes));
            assert(sync.capture(next.data(), next.size(), true, 20000 + burst_writes));
        }
        return true;
    }) == EepromSync::FlushResult::Written);
    assert(burst_writes == 4 && sync.has_pending());
    assert(sync.flush(true, 20010, 2000, ok_writer) == EepromSync::FlushResult::Written);
    assert(last_tag == 0x54 && !sync.has_pending());

    // Pass-2 failure inside forced flush returns Failed while preserving pass-1's flushed progress.
    int pass2_calls = 0;
    buf.fill(0x60);
    assert(sync.capture(buf.data(), buf.size(), true, 30000));
    assert(sync.flush(true, 30000, 2000, [&](bool, const uint8_t *d, size_t n) {
        assert(n == Board::kEepromSize);
        ++pass2_calls;
        if (pass2_calls == 1) {
            assert(d[0] == 0x60);
            std::array<uint8_t, Board::kEepromSize> next{};
            next.fill(0x61);
            assert(sync.capture(next.data(), next.size(), false, 30001));
            return true;
        }
        assert(d[0] == 0x61);
        return false;
    }) == EepromSync::FlushResult::Failed);
    assert(pass2_calls == 2 && sync.has_pending());
    assert(sync.flush(true, 30002, 2000, ok_writer) == EepromSync::FlushResult::Written);
    assert(!last_a5000 && last_tag == 0x61 && !sync.has_pending());

    // Multi-threaded lock-free stress test (writer vs 2 concurrent flushers: periodic with debounce + forced).
    EepromSync mt;
    constexpr uint64_t kFrames = 50000;
    std::atomic<bool> writer_done{false};
    std::atomic<uint64_t> written_id{0};
    uint64_t prev_flushed_id = 0;   // guarded by EepromSync::io_m_ (only touched inside verify_write)
    std::atomic<uint64_t> last_flushed_id{0};
    std::atomic<uint64_t> flushes_ok{0};

    auto verify_write = [&](bool a5000, const uint8_t *d, size_t n) {
        assert(n == Board::kEepromSize);
        uint64_t id = 0;
        std::memcpy(&id, d, sizeof id);
        assert(id > prev_flushed_id && id <= kFrames);
        prev_flushed_id = id;
        assert(a5000 == ((id & 1u) != 0));
        const uint8_t fill = uint8_t((id * 131u) & 0xFFu);
        for (size_t i = sizeof id; i < n; ++i) assert(d[i] == fill);
        last_flushed_id.store(id, std::memory_order_release);
        flushes_ok.fetch_add(1, std::memory_order_relaxed);
        return true;
    };

    std::thread writer([&] {
        std::array<uint8_t, Board::kEepromSize> page{};
        for (uint64_t id = 1; id <= kFrames; ++id) {
            std::memcpy(page.data(), &id, sizeof id);
            std::memset(page.data() + sizeof id, int((id * 131u) & 0xFFu), page.size() - sizeof id);
            assert(mt.capture(page.data(), page.size(), (id & 1u) != 0, int64_t(id)));
            written_id.store(id, std::memory_order_relaxed);
        }
        writer_done.store(true, std::memory_order_release);
    });
    std::thread keeper([&] {
        while (!writer_done.load(std::memory_order_acquire)) {
            const int64_t cur = int64_t(written_id.load(std::memory_order_relaxed));
            mt.flush(false, cur, 5, verify_write);   // exercises Deferred + Written concurrently with capture()
        }
    });
    std::thread saver([&] {
        while (!writer_done.load(std::memory_order_acquire))
            mt.flush(true, int64_t(kFrames + 5000), 10, verify_write);
    });
    writer.join();
    keeper.join();
    saver.join();

    // Final forced flush guarantees the very last snapshot (kFrames) is never missed.
    mt.flush(true, int64_t(kFrames + 10000), 10, verify_write);
    assert(!mt.has_pending());
    assert(last_flushed_id.load(std::memory_order_acquire) == kFrames);
    assert(flushes_ok.load(std::memory_order_relaxed) > 0);
}

}  // namespace

int main()
{
    TempDir tmp;
    test_i2c_dirty_busy_and_pages();
    test_atomic_file_write(tmp.path);
    test_utf8_and_board_lifecycle(tmp.path);
    test_eeprom_sync();
    std::printf("eeprom tests ok\n");
    return 0;
}
