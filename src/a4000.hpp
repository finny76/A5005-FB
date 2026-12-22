// Yamaha A4000 board: SH7043A (S-MU2000's CPU and on-chip peripherals) + flash, SRAM, DRAM and the devices the firmware
// probes at boot.  First milestones (docs/PLAN.md): the firmware boots on the interpreter and its console text comes out.
//
// Nothing of Yamaha's is in this repository: the firmware file is given at run time and stays on the user's disk.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "rs7000lcd/sed1335.hpp"

namespace a4000 {

class CdImage;

// The A4000/5000 update file ("A4000/5000 ms C", .pgm) -> the image the CPU runs (flash 0x40000 upward).
// Format (docs/FIRMWARE_FORMAT.md): header with load / end address at 0x78 / 0x7C, a 256-word dictionary at 0x80, then blocks
// of u16 length + compressed data from 0x280; each block is decoded on its own.
bool decode_pgm(const std::vector<uint8_t> &file, std::vector<uint8_t> &image, uint32_t &load, std::string &err);
// Write a file atomically (temp file in the same directory + flush + replace), with UTF-8 paths on every platform.
// Does not create missing parent directories.
bool write_atomic_file(const std::string &path, const uint8_t *data, size_t size);
// Write a settings EEPROM image atomically (temp file + replace), with UTF-8 paths on every platform.
bool write_eeprom_file(const std::string &path, const uint8_t *data, size_t size);

// Verified header metadata extracted from a Board::save_state() snapshot without constructing a Board.
struct StateInfo {
    uint32_t cpu_hz = 0;
    uint8_t dip = 0;
    uint8_t slave_dip = 0;
    bool a5000 = false;
    bool has_slave = false;
    unsigned sample_ram_mb = 0;   // Options::sample_ram_mb: 0, 8, 16, 32, 64, or 128
    uint64_t wave_ram_bytes = 0;
    uint64_t master_flash_hash = 0;
    uint64_t slave_flash_hash = 0;
};
bool inspect_state_header(const uint8_t *data, size_t size, StateInfo &out,
                          std::string *err = nullptr, bool verify_payload = true);

struct Options {
    uint32_t cpu_hz = 28000000;     // SCI BRR = 27 for 31.25 kbaud needs 28 MHz
    uint8_t  dip = 0x0C;            // the byte at 0x00F80003: bit 3 = debug console, bit 2 = SCI0 (docs/FINDINGS.md section 3)
    bool     console_to_stdout = true;
    bool     console_ignore_gate = true;
    bool     fast_floppy = true;     // skip the floppy driver's per-byte 10 ms sleeps (loads ~10x faster; false = the real timing)
    bool     console_hle = true;     // the console putc (0x1705F0) returns at once after the character is captured (no SIO task needed)   // capture characters even when the firmware's own console flag (0x01728E14) is off
    bool     a5000 = false;         // A5000: the dual-port memory at 0x400000 (its read-back probe makes the firmware pick the A5000 names) and, with
                                    // load_slave(), the slave processor behind it; without the slave firmware a stand-in answers.  A4000: nothing there
    uint8_t  slave_dip = 0x00;      // A5000: the slave's DIP byte (0xF80003 on its bus)
    bool     slave_uart = false;    // A5000: a debug UART on the slave's 0x900011 (its text: Board::slave_console(), A4K_SLAVE_TTY=1 to stderr)
    bool     jit = false;           // the PC hook for the console needs the interpreter
    bool     idle_skip = true;      // time in the kernel's idle loop passes without running it (up to the next event): the same machine,
                                    // far less host time when the firmware waits (disk loads, mostly waiting); docs/FINDINGS.md section 29
    unsigned unmapped_pages_logged = 64;
    std::string eeprom_path;        // the settings EEPROM (4 KB, UTF-8 path), loaded at start and written by save_eeprom(); empty: blank, not kept
    unsigned sample_ram_mb = 128;   // SIMMs on top of the 4 MB on the board: 0, 8, 16, 32, 64 (a pair of 4 .. 32 MB modules) or 128
    bool     sound = true;          // keep the SWP30B's output for audio_take(); the chip always runs (the firmware times delays with its sample counter)
};

// One kernel service call (debug trace): the stub's function code and the argument registers at entry.
struct ServiceCall { uint64_t cycles = 0; int code = 0; uint32_t r4 = 0, r5 = 0, r6 = 0, r7 = 0, pr = 0; };

// One access to the 0x400000 window (the dual-port memory shared with the slave processor [?]), for the handshake trace.
struct DpmAccess { uint64_t cycles = 0; uint32_t pc = 0, addr = 0, value = 0; int size = 0; bool write = false, slave = false; };

class Aieb1;

class Board {
public:
    explicit Board(const Options &o = Options());
    ~Board();
    Board(const Board &) = delete;
    Board &operator=(const Board &) = delete;

    // The application image goes into the flash at `load`.  The boot block (flash 0x00000-0x3FFFF) is not dumped yet, so a stand-in is
    // made: the application's vector table is copied to address 0, which is where the CPU reads its reset vector.
    bool load_app(const std::vector<uint8_t> &image, uint32_t load = 0x40000);
    // A5000 (Options::a5000): the slave processor's firmware (0475slv1.pgm decoded), before reset().  Without it a stand-in answers the master.
    bool load_slave(const std::vector<uint8_t> &image, uint32_t load = 0x40000);
    bool has_slave() const;
    const std::string &slave_console() const;
    uint32_t slave_pc() const;
    uint64_t slave_cycles() const;
    uint8_t slave_leds() const;             // last byte written to the slave's 0xF80007

    const rs7000lcd::Sed1335 &lcd() const;
    rs7000lcd::Frame lcd_frame() const;     // the SED1335 output (1 byte per pixel)
    static constexpr size_t kEepromSize = 4096;
    bool save_eeprom() const;       // to Options::eeprom_path; clears eeprom_dirty() on success
    bool eeprom_dirty() const;      // written since load / eeprom_clean() / save_eeprom()
    void eeprom_clean();
    bool eeprom_busy() const;       // I2C transaction in progress
    uint64_t eeprom_writes() const; // monotonic count of EEPROM byte changes
    std::vector<uint8_t> &eeprom_data();   // the 4 KB settings EEPROM (load before reset() / save any time)
    const std::vector<uint8_t> &eeprom_data() const;
    // Last word written to a panel output latch, by address bits 23-20: 0xB = 0xB80000 (button LEDs, active low, bit n = key n [?]), 0xF = 0xF00000, 6 = 0x600000.
    uint16_t latch(int index) const;
    // Floppy: a raw sector image (1440 / 720 / 1200 / 1232 KB).  insert_disk returns false for an unknown size.
    bool insert_disk(std::vector<uint8_t> image, bool write_protect = false);
    void eject_disk();
    // SCSI: a disk image (512-byte blocks) or a CD-ROM image (2048-byte blocks, read only) at id 0-6 (the A4000 itself is 7).  Attach before reset().
    bool attach_scsi(int id, std::vector<uint8_t> image, bool cdrom = false);
    // a target whose blocks the host reads on demand (size in bytes); writes stay in memory on top of it (scsi_overlay)
    bool attach_scsi_host(int id, uint64_t size, std::function<void(uint64_t, uint8_t *, size_t)> reader, bool cdrom = false,
                          std::function<void(uint64_t, const uint8_t *, size_t)> writer = {});
    // a CD-ROM made from a CdImage (src/cd_image.hpp: .cue sheets, raw 2352-byte and 2048-byte images, data and audio tracks)
    bool attach_scsi_cd(int id, std::shared_ptr<CdImage> cd);
    const std::map<uint64_t, std::vector<uint8_t>> *scsi_overlay(int id) const;
    void detach_scsi(int id);
    const std::vector<uint8_t> *scsi_image(int id) const;
    bool scsi_dirty(int id) const;
    void scsi_clean(int id);
    // Bytes into the SCI receivers (31,250 baud pacing): port 0 = MIDI IN (A5000: IN A) on SCI1, or SCI0 when only that one receives (the
    // DBUG+ monitor, DIP bit 3); port 1 = the A5000's MIDI IN B on SCI0.
    void serial_input(const std::string &bytes, int port = 0);
    size_t serial_pending(int port = 0) const;   // bytes not yet received
    void set_midi_in_speed(unsigned factor);      // MIDI IN at factor x 31,250 baud (1 = real time)
    void set_midi_speed(unsigned factor);         // MIDI IN and OUT (port A) at factor x 31,250 baud: the editor's transfers
    // MIDI OUT: the bytes the firmware sent on SCI1 since the last call
    std::string take_midi_out();
    // Keystrokes for the DBUG+ monitor (needs DIP bit 3), delivered at its getchar (0x170658) from machine time at_ms on.  While nothing is
    // due the monitor task sleeps in 10-tick steps.  Once used, the monitor never waits on the (unemulated) serial port.
    void monitor_input(const std::string &keys, double at_ms = 0);
    const std::vector<uint8_t> &disk_image() const;
    bool disk_dirty() const;     // written since insert / disk_clean()
    void disk_clean();
    uint8_t fdc_control() const; // last value written to 0xE00001 (drive select / motor [?])
    // Front panel: key rows (0-2, bit 0-7 as the 0xA00000 read sees them) and encoders 0-4 (delta sign = direction).
    void set_key(int row, int bit, bool down);
    void encoder(int index, int delta);
    void reset();
    void run_cycles(uint64_t n);

    // Sound: the SWP30B's output, 44.1 kHz stereo, interleaved 16-bit.  The queue keeps the newest second; take what you play.
    static constexpr int kSampleRate = 44100;
    size_t audio_available() const;
    size_t audio_take(int16_t *out, size_t frames, int16_t *aux = nullptr);
    // aux: with set_aux_out on, the other outputs for the same frames, 10 values a frame: the AIEB1's AS1..AS6, DIGITAL L/R (zeros
    // without one: set_aieb1) and the main board's ASSIGNABLE OUT L/R (zeros for frames from before it was set); nullptr drops them.
    static constexpr int kAuxChannels = 10;
    // Off (the default): ASSIGNABLE OUT L/R is mixed into the main pair (one stereo output to listen to).  On: it is kept apart, in aux.
    void set_aux_out(bool on);
    // The output mutes as the board wires them (on by default): SPFMUTE, IC51 1Q = bit 8 of the word written to 0xF00000 (the SPF's
    // MUTEI -> OPMUTE -> the PCM1716s' MUTE: their soft mute, 1024 frames each way), and RES (reset: the shunt transistors at the
    // jacks, and the DACs' mute through the SPF).  It acts on STEREO OUT and ASSIGNABLE OUT L/R, not on the AIEB1's own outputs.
    void set_output_mutes(bool on);
    int sounding_voices() const;            // both chips on an A5000
    int slave_sounding_voices() const;
    uint64_t audio_frames() const;          // frames rendered since reset
    // The AIEB1 I/O expansion board (src/aieb1.hpp) on the chips' serial outputs: fed every frame, its monitor mixed into the
    // sound above; its outputs in audio_take's aux with set_aux_out.  nullptr = none (the board is the caller's; it must outlive the Board or be taken away first).
    void set_aieb1(Aieb1 *board);
    // The A/D input (the PCM1800 IC807 -> the SPF, IC11): 44.1 kHz stereo, interleaved signed 16-bit, as many frames as the host has
    // recorded.  The machine takes one frame for each one it renders (while the firmware has the input DMA on), silence when none is
    // queued.  Not in step with audio_take: the caller keeps the two balanced (the plug-in feeds each host block's frames just before it
    // renders that block).
    static constexpr int kInputLead = 16, kInputMax = 8192;
    void audio_input(const int16_t *lr, size_t frames);
    size_t audio_input_queued() const;
    // Discard queued host A/D input and unread serial/MIDI streams (used by DAW hosts after state restore).
    void clear_host_inputs();

    uint64_t cycles() const;
    uint64_t disk_bytes() const;     // block data the FDC and the SPC moved so far (a load: a host may run the machine ahead; not the
                                     // audio input's DMA, not the small replies of a drive's status polls)
    void set_fast(bool on);          // the host runs the machine ahead and drops its sound: the effects DSP rests meanwhile
    uint32_t pc() const;
    uint32_t reg(int n) const;
    uint32_t read32(uint32_t addr);
    uint8_t  read8(uint32_t addr);
    void     write8(uint32_t addr, uint8_t v);   // the master's bus (the editor bridge, debugging)
    uint8_t  onchip8(uint32_t addr);        // SH7043A on-chip register read (debug; reads can have side effects)
    uint8_t  slave_onchip8(uint32_t addr);
    const std::string &console() const { return console_; }

    // Debug: the targets of the last `limit` taken branches (recording starts once the console has printed `after_chars` characters).
    void trace_jumps(size_t limit, size_t after_chars = 0);
    void trace_services(bool on);                         // record every kernel service call (OS V1.50 stubs)
    const std::vector<ServiceCall> &services() const;
    void trace_dpm(bool on);                              // log every access to 0x400000-0x407FFF
    const std::vector<DpmAccess> &dpm_log() const;
    void trace_jumps_ignore(uint32_t lo, uint32_t hi);   // leave an address range out of the trace
    std::vector<uint32_t> jumps() const;

    // Accesses to addresses nothing is mapped at (page of 256 bytes -> first PC, count), for finding the next device to model.
    struct Unmapped { uint32_t pc = 0; uint64_t reads = 0, writes = 0; uint32_t first_addr = 0; bool first_write = false; };
    const std::map<uint32_t, Unmapped> &unmapped() const { return unmapped_; }
    const std::map<uint32_t, Unmapped> *slave_unmapped() const;

    bool aux_out() const;
    bool output_mutes() const;
    bool fast() const;
    unsigned midi_speed() const;
    // Whole-machine snapshot (CPU, SWP30B, RAM, peripherals, sparse wave_ram; external disk images stay host-owned).
    // load_state() is failure-atomic: any failure leaves the live Board untouched. Restore is instantaneous (callers
    // loading under live audio should fade/reset downstream resamplers); host fast-forward (set_fast) is cleared on load.
    bool save_state(std::vector<uint8_t> &out);
    bool load_state(const uint8_t *data, size_t size, std::string *err = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
    std::string console_;
    std::map<uint32_t, Unmapped> unmapped_;
    friend struct Impl;
};

}  // namespace a4000
