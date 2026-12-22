// WebAssembly front end for the A4000 board: a flat C API that web/aseries_web.js drives from the panel page.
//
//   a4k_alloc(n)                 -> buffer for the firmware file (the user's own .pgm or decoded image; nothing of Yamaha's is built in)
//   a4k_simm(mb)                 -> SIMMs for the next a4k_init: 0 (4 MB on the board), 32, 64 or 128
//   a4k_init(buf, n)             -> 0 ok, else an error code; decodes a .pgm, loads the flash, resets
//   a4k_eeprom()                 -> pointer to the 4 KB settings EEPROM (write the saved copy here right after a4k_init)
//   a4k_run(ms)                  -> runs that much machine time; returns the cycles run
//   a4k_key(code, down)          -> key codes 0..18 as in the firmware's test-mode table (0x1A9428): 0 PROGRAM .. 13 UTILITY, 14-18 KNOB1-5 push
//   a4k_encoder(index, delta)    -> queued; one step per encoder every 6 ms of machine time (the panel task reads the latches every ~5.7 ms)
//   a4k_frame()                  -> 320 x 80, 1 bit per pixel, MSB first, 40 bytes per row (the panel page's lcd.writeFrame format)
//   a4k_leds()                   -> lit button LEDs, bit n = key n (0xB80000 latch inverted)
//   a4k_console(), a4k_console_len()   -> boot text so far
//   a4k_alloc_disk(n) + a4k_disk_insert(n, wp), a4k_disk_eject(), a4k_disk_data/size/dirty/clean()   -> floppy image
//   a4k_midi_buf() + a4k_midi(n)  -> MIDI IN bytes
//   a4k_scsi_attach_host(id, size, cdrom) + import a4k_host.read(id, offset, ptr, n)   -> a SCSI target read on demand
//   a4k_audio_take(max) -> frames copied to a4k_audio_buf() (44.1 kHz stereo, interleaved int16); a4k_voices() -> sounding voices
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "a4000.hpp"

namespace {
a4000::Board *board = nullptr;
std::vector<uint8_t> file;
uint8_t frame[3200];
unsigned simm_mb = 0;     // SIMMs for the next a4k_init (a4k_simm)
int enc_queue[5] = {};

// row / bit in the 0xA00000 reads for each key code: the firmware builds its key word as row0 | row1 << 8 | row2 << 14 (0x1286C8)
void key_pos(int code, int &row, int &bit)
{
    if (code < 8) { row = 0; bit = code; }
    else if (code < 14) { row = 1; bit = code - 8; }
    else { row = 2; bit = code - 14; }
}
}  // namespace

extern "C" {

__attribute__((export_name("a4k_alloc"))) uint8_t *a4k_alloc(uint32_t n) { file.assign(n, 0); return file.data(); }

__attribute__((export_name("a4k_init"))) int a4k_init(uint8_t *, uint32_t n)
{
    file.resize(n);
    std::vector<uint8_t> image;
    uint32_t load = 0x40000;
    if (file.size() > 10 && std::memcmp(file.data(), "A4000/5000", 10) == 0) {
        std::string err;
        if (!a4000::decode_pgm(file, image, load, err)) return 1;
    } else image = file;
    delete board;
    a4000::Options o;
    o.dip = 0x00;
    o.console_to_stdout = false;
    o.sample_ram_mb = simm_mb;
    board = new a4000::Board(o);
    if (!board->load_app(image, load)) { delete board; board = nullptr; return 2; }
    board->reset();
    for (int &q : enc_queue) q = 0;
    return 0;
}

// SIMMs for the next a4k_init: 0 (the 4 MB on the board only), 32, 64 or 128 MB
__attribute__((export_name("a4k_simm"))) void a4k_simm(uint32_t mb) { simm_mb = mb; }

__attribute__((export_name("a4k_eeprom"))) uint8_t *a4k_eeprom() { return board ? board->eeprom_data().data() : nullptr; }
__attribute__((export_name("a4k_eeprom_size"))) uint32_t a4k_eeprom_size() { return board ? uint32_t(board->eeprom_data().size()) : 0; }

__attribute__((export_name("a4k_run"))) double a4k_run(double ms)
{
    if (!board) return 0;
    const uint64_t start = board->cycles();
    const double hz = 28000000.0;
    while (ms > 0) {
        const double slice = ms < 6.0 ? ms : 6.0;
        for (int i = 0; i < 5; i++)
            if (enc_queue[i]) { const int d = enc_queue[i] > 0 ? 1 : -1; board->encoder(i, d); enc_queue[i] -= d; }
        board->run_cycles(uint64_t(slice * hz / 1000.0));
        ms -= slice;
    }
    return double(board->cycles() - start);
}

__attribute__((export_name("a4k_key"))) void a4k_key(int code, int down)
{
    if (!board || code < 0 || code > 21) return;
    int row, bit;
    key_pos(code, row, bit);
    board->set_key(row, bit, down != 0);
}

__attribute__((export_name("a4k_encoder"))) void a4k_encoder(int index, int delta)
{
    if (index >= 0 && index < 5) enc_queue[index] += delta;
}

__attribute__((export_name("a4k_frame"))) uint8_t *a4k_frame()
{
    std::memset(frame, 0, sizeof frame);
    if (!board) return frame;
    const auto f = board->lcd_frame();
    const int w = f.width < 320 ? f.width : 320, h = f.height < 80 ? f.height : 80;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (f.at(x, y)) frame[y * 40 + (x >> 3)] |= uint8_t(0x80 >> (x & 7));
    return frame;
}

__attribute__((export_name("a4k_leds"))) uint32_t a4k_leds() { return board ? uint32_t(~board->latch(0xB) & 0x3FFF) : 0; }

// floppy: copy the image into a4k_alloc_disk(n), then a4k_disk_insert(n, write_protect); 0 = ok, 1 = unknown size
std::vector<uint8_t> disk_buf;
__attribute__((export_name("a4k_alloc_disk"))) uint8_t *a4k_alloc_disk(uint32_t n) { disk_buf.assign(n, 0); return disk_buf.data(); }
__attribute__((export_name("a4k_disk_insert"))) int a4k_disk_insert(uint32_t n, int wp) { if (!board) return 2; disk_buf.resize(n); return board->insert_disk(disk_buf, wp != 0) ? 0 : 1; }
__attribute__((export_name("a4k_disk_eject"))) void a4k_disk_eject() { if (board) board->eject_disk(); }
__attribute__((export_name("a4k_disk_data"))) const uint8_t *a4k_disk_data() { return board ? board->disk_image().data() : nullptr; }
__attribute__((export_name("a4k_disk_size"))) uint32_t a4k_disk_size() { return board ? uint32_t(board->disk_image().size()) : 0; }
__attribute__((export_name("a4k_disk_dirty"))) int a4k_disk_dirty() { return board && board->disk_dirty() ? 1 : 0; }
__attribute__((export_name("a4k_disk_clean"))) void a4k_disk_clean() { if (board) board->disk_clean(); }
__attribute__((export_name("a4k_fdc_control"))) uint32_t a4k_fdc_control() { return board ? board->fdc_control() : 0; }

// SCSI: copy the image into a4k_alloc_disk(n) first, then a4k_scsi_attach(id, n, cdrom); attach before a4k_init's reset takes effect is not needed
__attribute__((export_name("a4k_scsi_attach"))) int a4k_scsi_attach(int id, uint32_t n, int cdrom) { if (!board) return 2; disk_buf.resize(n); return board->attach_scsi(id, disk_buf, cdrom != 0) ? 0 : 1; }
// SCSI from the host: blocks are read on demand through the a4k_host.read import (the page reads its File in slices); writes stay in
// the core (a4k_scsi_ovl_*: the written 512-byte blocks, to put on top of the original when saving).  size in bytes (up to 2^53).
__attribute__((import_module("a4k_host"), import_name("read"))) void host_read(int id, double off, uint8_t *dst, uint32_t n);
__attribute__((export_name("a4k_scsi_attach_host"))) int a4k_scsi_attach_host(int id, double size, int cdrom)
{
    if (!board) return 2;
    return board->attach_scsi_host(id, uint64_t(size), [id](uint64_t o, uint8_t *d, size_t n) { host_read(id, double(o), d, uint32_t(n)); }, cdrom != 0) ? 0 : 1;
}
std::vector<std::pair<uint64_t, const uint8_t *>> ovl_snap;
__attribute__((export_name("a4k_scsi_ovl_count"))) uint32_t a4k_scsi_ovl_count(int id)
{
    ovl_snap.clear();
    if (auto *m = board ? board->scsi_overlay(id) : nullptr) for (auto &kv : *m) ovl_snap.emplace_back(kv.first, kv.second.data());
    return uint32_t(ovl_snap.size());
}
__attribute__((export_name("a4k_scsi_ovl_block"))) double a4k_scsi_ovl_block(uint32_t i) { return i < ovl_snap.size() ? double(ovl_snap[i].first) : -1; }
__attribute__((export_name("a4k_scsi_ovl_data"))) const uint8_t *a4k_scsi_ovl_data(uint32_t i) { return i < ovl_snap.size() ? ovl_snap[i].second : nullptr; }
__attribute__((export_name("a4k_scsi_clean"))) void a4k_scsi_clean(int id) { if (board) board->scsi_clean(id); }
__attribute__((export_name("a4k_scsi_detach"))) void a4k_scsi_detach(int id) { if (board) board->detach_scsi(id); }
__attribute__((export_name("a4k_scsi_dirty"))) int a4k_scsi_dirty(int id) { return board && board->scsi_dirty(id) ? 1 : 0; }
__attribute__((export_name("a4k_scsi_data"))) const uint8_t *a4k_scsi_data(int id) { auto *v = board ? board->scsi_image(id) : nullptr; return v ? v->data() : nullptr; }
__attribute__((export_name("a4k_scsi_size"))) uint32_t a4k_scsi_size(int id) { auto *v = board ? board->scsi_image(id) : nullptr; return v ? uint32_t(v->size()) : 0; }

// sound: the SWP30B's output since the last call (the board keeps the newest second when nobody takes it)
int16_t audio_buf[2 * 8192];
__attribute__((export_name("a4k_audio_buf"))) int16_t *a4k_audio_buf() { return audio_buf; }
__attribute__((export_name("a4k_audio_take"))) uint32_t a4k_audio_take(uint32_t max)
{
    if (!board) return 0;
    return uint32_t(board->audio_take(audio_buf, max < 8192 ? max : 8192));
}
// MIDI IN: write up to 256 bytes at a4k_midi_buf(), then a4k_midi(n); they arrive at 31,250 baud
char midi_buf[256];
__attribute__((export_name("a4k_midi_buf"))) char *a4k_midi_buf() { return midi_buf; }
__attribute__((export_name("a4k_midi"))) void a4k_midi(uint32_t n) { if (board && n <= sizeof midi_buf) board->serial_input(std::string(midi_buf, n)); }
__attribute__((export_name("a4k_voices"))) int a4k_voices() { return board ? board->sounding_voices() : 0; }

__attribute__((export_name("a4k_console"))) const char *a4k_console() { return board ? board->console().c_str() : ""; }
__attribute__((export_name("a4k_console_len"))) uint32_t a4k_console_len() { return board ? uint32_t(board->console().size()) : 0; }

}  // extern "C"

// libc++abi for wasm32-wasi is built without exceptions; operator new still names these.  Nothing here throws on purpose.
extern "C" void *__cxa_allocate_exception(unsigned long) { std::abort(); }
extern "C" void __cxa_throw(void *, void *, void (*)(void *)) { std::abort(); }
extern "C" void __cxa_rethrow() { std::abort(); }   // libc++'s iostreams (pulled in by the SWP30 core's logging) name it
