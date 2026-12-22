// aseries_boot <firmware.pgm | decoded.bin> [--seconds S] [--dip HEX] [--jit] [--quiet] [--hz N]
// Boots the A4000 firmware on the interpreter, prints its console text, and lists the addresses nothing is mapped at.
//
// --aieb1 installs the AIEB1 I/O expansion board (src/aieb1.hpp): samples whose Output is AsgnOut 1&2 / 3&4 / 5&6 or DIG&OPT sound
// on its ASSIGNABLE OUT 1-6 and DIGITAL / OPTICAL OUT instead of the main output.  --aieb1-wav F records AS1..AS6, DIGITAL L,
// DIGITAL R as one 8-channel WAV; --aieb1-monitor also mixes AS1..AS6 into the main output (odd outputs left, even right) to hear them.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "a4000.hpp"
#include "aieb1.hpp"
#include "cd_image.hpp"
#include "rs7000lcd/png_writer.hpp"

static bool slurp(const char *path, std::vector<uint8_t> &out)
{
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize(size_t(n));
    const bool ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

namespace smu2000 { extern bool g_verbose; }

int main(int argc, char **argv)
{
    if (std::getenv("A4K_SWP_LOG")) smu2000::g_verbose = true;   // the SWP30's log (key-ons with their sample addresses ...) on stderr

    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <firmware.pgm | decoded.bin> [--seconds S] [--dip HEX] [--jit] [--quiet] [--hz N] [--eeprom FILE] [--jumps N] [--dump-onchip] [--aieb1] [--aieb1-wav F] [--aieb1-monitor] [--audio-in F.wav | --audio-in-sine HZ[:AMP]]\n", argv[0]);
        return 2;
    }
    a4000::Options opt;
    double seconds = 2.0;
    bool quiet = false, dump = false;
    size_t jumps = 0;
    std::string wav_path, slave_path, midi_out_path;
    bool aieb1_on = false, aieb1_monitor = false;
    std::string aieb1_wav;
    std::string audio_in_wav;                // --audio-in: a 16-bit PCM WAV (mono or stereo, 44.1 kHz) played into the A/D input from the start
    double ain_hz = 0, ain_amp = 0.5;        // --audio-in-sine: a sine of ain_hz at ain_amp of full scale, both channels
    unsigned midi_speed = 1;
    std::string lcd_png, keyscan, floppy, serial, dump_dram, floppy_late;
    std::vector<std::pair<double, std::string>> monitor_at;
    struct ScsiArg { int id; std::string path; bool cdrom; };
    std::vector<ScsiArg> scsi;
    std::string script;   // comma list: key names (PLAY, F1, KNOB3 ...), En:d (encoder n 0-4, d steps), Wms (wait), Mhex (MIDI IN bytes), KEY/ms (hold), KEY+ / KEY- (press / release), S:file.png (LCD)
    int press_row = -1, press_bit = -1; double settle = 0.8; int turn_enc = -1, turn_delta = 0;
    bool services = false, dpm = false;
    double svc_after_ms = -1, dpm_after_ms = 0;
    std::vector<std::pair<uint32_t, uint32_t>> ignore;
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (a == "--dip" && i + 1 < argc) opt.dip = uint8_t(std::strtoul(argv[++i], nullptr, 16));
        else if (a == "--hz" && i + 1 < argc) opt.cpu_hz = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--jit") opt.jit = true;
        else if (a == "--wav" && i + 1 < argc) wav_path = argv[++i];
        else if (a == "--audio-in" && i + 1 < argc) audio_in_wav = argv[++i];
        else if (a == "--audio-in-sine" && i + 1 < argc) { ain_hz = std::atof(argv[++i]); if (const char *c = std::strchr(argv[i], ':')) ain_amp = std::atof(c + 1); }
        else if (a == "--aieb1") aieb1_on = true;
        else if (a == "--aieb1-monitor") { aieb1_on = true; aieb1_monitor = true; }
        else if (a == "--aieb1-wav" && i + 1 < argc) { aieb1_on = true; aieb1_wav = argv[++i]; }
        else if (a == "--midi-out" && i + 1 < argc) midi_out_path = argv[++i];   // every MIDI OUT byte, to a file
        else if (a == "--midi-speed" && i + 1 < argc) midi_speed = unsigned(std::atoi(argv[++i]));
        else if (a == "--simm" && i + 1 < argc) opt.sample_ram_mb = unsigned(std::atoi(argv[++i]));
        else if (a == "--no-sound") opt.sound = false;
        else if (a == "--ignore" && i + 2 < argc) { const uint32_t lo = uint32_t(std::strtoul(argv[i + 1], nullptr, 16)), hi = uint32_t(std::strtoul(argv[i + 2], nullptr, 16)); ignore.emplace_back(lo, hi); i += 2; }
        else if (a == "--services") services = true;
        else if (a == "--dpm") dpm = true;
        else if (a == "--dpm-after" && i + 1 < argc) { dpm = true; dpm_after_ms = std::atof(argv[++i]); }
        else if (a == "--a5000") opt.a5000 = true;
        else if (a == "--real-floppy") opt.fast_floppy = false;   // the floppy driver's own per-byte sleeps (about a minute a disk)
        else if (a == "--slave" && i + 1 < argc) { slave_path = argv[++i]; opt.a5000 = true; }   // 0475slv1.pgm (or its decoded image): the A5000's slave
        else if (a == "--slave-uart") opt.slave_uart = true;
        else if (a == "--slave-dip" && i + 1 < argc) opt.slave_dip = uint8_t(std::strtoul(argv[++i], nullptr, 16));
        else if (a == "--services-after" && i + 1 < argc) { services = true; svc_after_ms = std::atof(argv[++i]); }
        else if (a == "--lcd" && i + 1 < argc) lcd_png = argv[++i];
        else if (a == "--eeprom" && i + 1 < argc) opt.eeprom_path = argv[++i];
        else if (a == "--quiet") quiet = true;
        else if (a == "--dump-onchip") dump = true;
        else if (a == "--press" && i + 2 < argc) { press_row = std::atoi(argv[++i]); press_bit = std::atoi(argv[++i]); }
        else if (a == "--turn" && i + 2 < argc) { turn_enc = std::atoi(argv[++i]); turn_delta = std::atoi(argv[++i]); }
        else if (a == "--monitor" && i + 1 < argc) monitor_at.emplace_back(0.0, argv[++i]);
        else if (a == "--monitor-at" && i + 2 < argc) { const double t = std::atof(argv[++i]); monitor_at.emplace_back(t, argv[++i]); }
        else if (a == "--dump-dram" && i + 1 < argc) dump_dram = argv[++i];
        else if (a == "--serial" && i + 1 < argc) serial = argv[++i];
        else if (a == "--floppy" && i + 1 < argc) floppy = argv[++i];
        else if ((a == "--scsi" || a == "--cdrom") && i + 2 < argc) scsi.push_back({std::atoi(argv[i + 1]), argv[i + 2], a == "--cdrom"}), i += 2;
        else if (a == "--insert" && i + 1 < argc) floppy_late = argv[++i];
        else if (a == "--script" && i + 1 < argc) script = argv[++i];
        else if (a == "--settle" && i + 1 < argc) settle = std::atof(argv[++i]);
        else if (a == "--keyscan" && i + 1 < argc) keyscan = argv[++i];
        else if (a == "--jumps" && i + 1 < argc) jumps = size_t(std::strtoul(argv[++i], nullptr, 10));
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    opt.console_to_stdout = !quiet;

    // a .pgm update file ("A4000/5000 ms C" master, "A5000      sl C" slave) or an image already decoded for 0x40000
    auto firmware = [&](const char *path, std::vector<uint8_t> &image, uint32_t &load) -> bool {
        std::vector<uint8_t> file;
        load = 0x40000;
        if (!slurp(path, file)) { std::fprintf(stderr, "cannot read %s\n", path); return false; }
        if (file.size() > 10 && (std::memcmp(file.data(), "A4000/5000", 10) == 0 || std::memcmp(file.data(), "A5000", 5) == 0)) {
            std::string err;
            if (!a4000::decode_pgm(file, image, load, err)) { std::fprintf(stderr, "%s: %s\n", path, err.c_str()); return false; }
            std::fprintf(stderr, "decoded %s: %zu bytes for 0x%X\n", path, image.size(), load);
        } else image = file;
        return true;
    };
    std::vector<uint8_t> image;
    uint32_t load = 0x40000;
    if (!firmware(argv[1], image, load)) return 1;

    a4000::Board board(opt);
    if (!board.load_app(image, load)) { std::fprintf(stderr, "the image does not fit the flash\n"); return 1; }
    board.set_midi_speed(midi_speed);
    // AIEB1 I/O expansion board: on the master chip's serial outputs (the firmware has no presence test for it)
    a4000::Aieb1 aieb1;
    if (aieb1_on) {
        aieb1.monitor = aieb1_monitor;
        if (!aieb1_wav.empty()) {
            std::string err;
            if (!aieb1.open_wav(aieb1_wav, &err)) { std::fprintf(stderr, "aieb1: %s\n", err.c_str()); return 1; }
        }
        board.set_aieb1(&aieb1);
        board.set_aux_out(true);          // (AsgnOut L&R apart too: the AIEB1 audio queue line below)
        std::fprintf(stderr, "aieb1: I/O expansion board installed (AS1-AS6, DIGITAL/OPTICAL OUT%s%s%s)\n",
                     aieb1_monitor ? "; AS outputs mixed into the main output" : "", aieb1_wav.empty() ? "" : "; recording to ", aieb1_wav.c_str());
    }
    if (!slave_path.empty()) {
        std::vector<uint8_t> simg; uint32_t sload = 0x40000;
        if (!firmware(slave_path.c_str(), simg, sload)) return 1;
        if (!board.load_slave(simg, sload)) { std::fprintf(stderr, "the slave image does not fit its flash\n"); return 1; }
    }
    if (services) board.trace_services(true);
    if (dpm && dpm_after_ms <= 0) board.trace_dpm(true);
    if (jumps) {
        board.trace_jumps(jumps, 0);
        for (const auto &r : ignore) board.trace_jumps_ignore(r.first, r.second);
    }
    board.reset();
    for (auto &m : monitor_at) { for (char &c : m.second) if (c == '|') c = '\r'; board.monitor_input(m.second, m.first); }   // '|' = Enter
    for (const auto &sa : scsi) {
        std::vector<uint8_t> img;
        if (sa.cdrom) {   // .cue sheets, raw 2352-byte and 2048-byte images (src/cd_image.hpp)
            auto cd = std::make_shared<a4000::CdImage>();
            std::string err;
            if (!a4000::cd_open_path(sa.path, *cd, err) || !board.attach_scsi_cd(sa.id, cd)) { std::fprintf(stderr, "%s: %s\n", sa.path.c_str(), err.empty() ? "cannot attach" : err.c_str()); return 1; }
            std::fprintf(stderr, "CD-ROM %s on SCSI id %d: %zu track(s), %u sectors\n", sa.path.c_str(), sa.id, cd->tracks.size(), cd->leadout);
            continue;
        }
        if (!slurp(sa.path.c_str(), img) || !board.attach_scsi(sa.id, img, sa.cdrom)) { std::fprintf(stderr, "%s: cannot attach as SCSI id %d\n", sa.path.c_str(), sa.id); return 1; }
    }
    if (!floppy.empty()) {
        std::vector<uint8_t> img;
        if (!slurp(floppy.c_str(), img) || !board.insert_disk(img)) { std::fprintf(stderr, "%s: not a floppy image of a known size\n", floppy.c_str()); return 1; }
    }
    std::fprintf(stderr, "reset: PC=%08X SP=%08X\n", board.pc(), board.reg(15));

    // every run goes through here: 10 ms slices, the SWP30B's output collected for --wav
    std::vector<int16_t> wav;
    int16_t peak = 0;
    int aux_peak[a4000::Board::kAuxChannels] = {};               // the AIEB1's outputs as audio_take hands them on (the plug-in's buses)
    uint64_t aux_frames = 0;
    uint64_t taken = 0;                                          // frames taken so far (frame f = machine time f / 44100 s)
    std::vector<int16_t> *lat_rec = nullptr;                     // L:N: the main pair's frames from lat_from on (left, right)
    uint64_t lat_from = 0;
    auto drain = [&] {
        int16_t buf[2048], aux[1024 * a4000::Board::kAuxChannels];
        while (size_t n = board.audio_take(buf, 1024, aieb1_on ? aux : nullptr)) {
            if (lat_rec)
                for (size_t k = 0; k < n; k++)
                    if (taken + k >= lat_from) { lat_rec->push_back(buf[2 * k]); lat_rec->push_back(buf[2 * k + 1]); }
            taken += n;
            for (size_t k = 0; k < 2 * n; k++) peak = std::max<int16_t>(peak, int16_t(std::min(32767, std::abs(int(buf[k])))));
            if (aieb1_on) {
                for (size_t k = 0; k < n * a4000::Board::kAuxChannels; k++)
                    aux_peak[k % a4000::Board::kAuxChannels] = std::max(aux_peak[k % a4000::Board::kAuxChannels], std::abs(int(aux[k])));
                aux_frames += n;
            }
            if (!wav_path.empty()) wav.insert(wav.end(), buf, buf + 2 * n);
        }
    };
    // the A/D input: frames for the machine time of each slice (the same count the machine renders), from a WAV or a sine
    std::vector<int16_t> ain_data;           // L R ... of the WAV
    if (!audio_in_wav.empty()) {
        std::vector<uint8_t> w;
        if (!slurp(audio_in_wav.c_str(), w) || w.size() < 44 || std::memcmp(w.data(), "RIFF", 4) || std::memcmp(w.data() + 8, "WAVE", 4)) { std::fprintf(stderr, "%s: not a WAV file\n", audio_in_wav.c_str()); return 1; }
        int ch = 0, bits = 0; size_t dpos = 0, dlen = 0;
        for (size_t p = 12; p + 8 <= w.size();) {
            const uint32_t len = uint32_t(w[p + 4]) | uint32_t(w[p + 5]) << 8 | uint32_t(w[p + 6]) << 16 | uint32_t(w[p + 7]) << 24;
            if (!std::memcmp(&w[p], "fmt ", 4) && p + 24 <= w.size()) { ch = w[p + 10]; bits = w[p + 22]; }
            if (!std::memcmp(&w[p], "data", 4)) { dpos = p + 8; dlen = std::min<size_t>(len, w.size() - dpos); break; }
            p += 8 + len + (len & 1);
        }
        if (bits != 16 || (ch != 1 && ch != 2) || !dpos) { std::fprintf(stderr, "%s: needs 16-bit PCM, mono or stereo (44.1 kHz)\n", audio_in_wav.c_str()); return 1; }
        for (size_t p = 0; p + 2 * ch <= dlen; p += 2 * size_t(ch)) {
            const int16_t l = int16_t(w[dpos + p] | w[dpos + p + 1] << 8), r = ch == 2 ? int16_t(w[dpos + p + 2] | w[dpos + p + 3] << 8) : l;
            ain_data.push_back(l); ain_data.push_back(r);
        }
    }
    uint64_t ain_pos = 0, ain_cyc = 0;       // frames fed so far; cycles accounted
    auto feed_in = [&](uint64_t cycles) {
        if (audio_in_wav.empty() && ain_hz <= 0) return;
        ain_cyc += cycles;
        const uint64_t due = ain_cyc * a4000::Board::kSampleRate / opt.cpu_hz;
        std::vector<int16_t> f;
        for (; ain_pos < due; ain_pos++) {
            int16_t l = 0, r = 0;
            if (ain_hz > 0) l = r = int16_t(std::lround(32767.0 * ain_amp * std::sin(6.283185307179586 * ain_hz * double(ain_pos) / a4000::Board::kSampleRate)));
            else if (2 * ain_pos + 1 < ain_data.size()) { l = ain_data[2 * ain_pos]; r = ain_data[2 * ain_pos + 1]; }
            f.push_back(l); f.push_back(r);
        }
        if (!f.empty()) board.audio_input(f.data(), f.size() / 2);
    };
    auto run = [&](uint64_t n) {
        while (n) {
            if (dpm && dpm_after_ms > 0 && board.cycles() >= uint64_t(dpm_after_ms / 1000.0 * opt.cpu_hz)) { board.trace_dpm(true); dpm_after_ms = 0; }
            const uint64_t s = std::min<uint64_t>(n, opt.cpu_hz / 100); feed_in(s); board.run_cycles(s); n -= s; drain();
        }
    };
    const uint64_t total = uint64_t(seconds * opt.cpu_hz);
    const uint64_t slice = opt.cpu_hz / 100;
    while (board.cycles() < total) run(slice);
    if (!floppy_late.empty()) {   // insert a floppy after the boot run, then run `settle` seconds
        std::vector<uint8_t> img;
        if (!slurp(floppy_late.c_str(), img) || !board.insert_disk(img)) { std::fprintf(stderr, "%s: not a floppy image of a known size\n", floppy_late.c_str()); return 1; }
        run(uint64_t(settle * opt.cpu_hz));
    }
    if (!script.empty()) {
        static const char *names[] = {"F1", "F2", "F3", "F4", "F5", "F6", "COMMAND", "ASSIGNABLE", "AUDITION", "PLAY", "EDIT", "REC", "DISK", "UTILITY",
                                      "KNOB1", "KNOB2", "KNOB3", "KNOB4", "KNOB5"};
        size_t pos = 0;
        while (pos <= script.size()) {
            const size_t e = script.find(',', pos);
            const std::string tok = script.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
            pos = e == std::string::npos ? script.size() + 1 : e + 1;
            if (tok.empty()) continue;
            if (tok[0] == 'W') { run(uint64_t(std::atof(tok.c_str() + 1) / 1000.0 * opt.cpu_hz)); continue; }
            if ((tok[0] == 'H' || tok[0] == 'C') && tok.size() > 3 && tok[1] == ':') {   // H:id:image / C:id:image - a hard disk / CD-ROM image attached now
                std::vector<uint8_t> img; const int id = std::atoi(tok.c_str() + 2);
                if (!slurp(tok.substr(tok.find(':', 2) + 1).c_str(), img) || !board.attach_scsi(id, img, tok[0] == 'C')) std::fprintf(stderr, "%s: cannot attach\n", tok.c_str());
                continue;
            }
            if (tok[0] == 'O' && tok.size() > 3 && tok[1] == ':') {   // O:id:path - the SCSI disk at id as it is now, to a file
                const int id = std::atoi(tok.c_str() + 2);
                const auto *im = board.scsi_image(id);
                if (FILE *f = im ? std::fopen(tok.substr(tok.find(':', 2) + 1).c_str(), "wb") : nullptr) { std::fwrite(im->data(), 1, im->size(), f); std::fclose(f); }
                else std::fprintf(stderr, "%s: no disk image at that id\n", tok.c_str());
                continue;
            }
            if (tok[0] == 'P' && tok.size() > 1 && tok[1] == ':') {   // P:addr=val - poke a byte (hex)
                const size_t eq = tok.find('=');
                board.write8(uint32_t(std::stoul(tok.substr(2, eq - 2), nullptr, 16)), uint8_t(std::stoul(tok.substr(eq + 1), nullptr, 16)));
                continue;
            }
            if (tok[0] == 'D' && tok.size() > 1 && tok[1] == ':') {   // D:path - the master's SRAM (32 KB) then DRAM (8 MB), for diffing
                if (FILE *f = std::fopen(tok.substr(2).c_str(), "wb")) {
                    for (uint32_t base : {0x400000u, 0x1000000u})
                        for (uint32_t a = base, end = base + (base == 0x400000u ? 0x8000u : 0x800000u); a < end; a += 4) {
                            const uint32_t v = board.read32(a);
                            const uint8_t b[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
                            std::fwrite(b, 1, 4, f);
                        }
                    std::fclose(f);
                }
                continue;
            }
            if (tok[0] == 'S' && tok.size() > 1 && tok[1] == ':') {   // S:path.png - the LCD now (2x)
                const auto f = board.lcd_frame();
                if (f.width > 0) {
                    const int k = 2;
                    std::vector<uint8_t> rgb(size_t(f.width) * k * f.height * k * 3);
                    for (int y = 0; y < f.height * k; y++) for (int x = 0; x < f.width * k; x++) {
                        const bool on = f.at(x / k, y / k) != 0; uint8_t *q = &rgb[(size_t(y) * f.width * k + x) * 3];
                        q[0] = on ? 0x10 : 0xB7; q[1] = on ? 0x20 : 0xC2; q[2] = on ? 0x10 : 0x2A; }
                    rs7000lcd::write_png_rgb(tok.substr(2), f.width * k, f.height * k, rgb.data());
                }
                continue;
            }
            if (tok[0] == 'I' && tok.size() > 1 && tok[1] == ':') {   // I:file - MIDI IN bytes from a file, run until all are received
                std::string bytes;
                if (FILE *f = std::fopen(tok.substr(2).c_str(), "rb")) { char b[65536]; size_t n; while ((n = std::fread(b, 1, sizeof b, f)) > 0) bytes.append(b, n); std::fclose(f); }
                const uint64_t t0 = board.cycles();
                board.serial_input(bytes);
                while (board.serial_pending()) run(uint64_t(0.05 * opt.cpu_hz));
                std::fprintf(stderr, "%s: %zu bytes in %.2f s\n", tok.c_str(), bytes.size(), double(board.cycles() - t0) / opt.cpu_hz);
                continue;
            }
            if (tok[0] == 'M' && tok.size() > 1 && tok.size() % 2 == 1) {   // Mhex: MIDI IN bytes, e.g. M903C64 (note on), then 1 s
                std::string bytes;
                for (size_t k = 1; k + 1 < tok.size(); k += 2) bytes += char(std::stoi(tok.substr(k, 2), nullptr, 16));
                const double at = board.audio_frames() / double(a4000::Board::kSampleRate);
                board.serial_input(bytes); run(uint64_t(1.0 * opt.cpu_hz));
                std::fprintf(stderr, "after %s (sent at %.3f s of sound): %d voices sounding (slave %d)\n", tok.c_str(), at, board.sounding_voices(), board.slave_sounding_voices());
                continue;
            }
            if (tok.rfind("FD:", 0) == 0 || tok == "EJECT") {   // FD:image - a floppy into the drive now (as a host's browser: out, in); EJECT
                std::fprintf(stderr, "%s at t=%.1f ms\n", tok.c_str(), board.cycles() * 1000.0 / opt.cpu_hz);
                std::vector<uint8_t> img;
                board.eject_disk();
                if (tok != "EJECT" && (!slurp(tok.c_str() + 3, img) || !board.insert_disk(img))) std::fprintf(stderr, "%s: not a floppy image of a known size\n", tok.c_str());
                continue;
            }
            if (tok[0] == 'L' && tok.size() > 2 && tok[1] == ':') {
                // L:N[:KEY[:CH]] - MIDI-to-audio latency: N note-ons (velocity 100) each sent at a random time (to 0.1 ms), 120 ms held,
                // 150-450 ms apart.  For each: when the 3 bytes were in (the UART), when a voice started (the chips' voice count, looked
                // at every 0.1 ms), and the first frame of the main pair whose level is past 1% of the full note's peak.  The board's
                // queue is drained every 0.1 ms, so the host side adds nothing: this is the sampler alone (firmware, chips, delay).
                int nn = std::atoi(tok.c_str() + 2), key = 60, ch = 0;
                if (const size_t c1 = tok.find(':', 2); c1 != std::string::npos) {
                    key = std::atoi(tok.c_str() + c1 + 1);
                    if (const size_t c2 = tok.find(':', c1 + 1); c2 != std::string::npos) ch = std::atoi(tok.c_str() + c2 + 1) & 15;
                }
                const uint64_t step = opt.cpu_hz / 10000;            // 0.1 ms
                std::vector<int16_t> rec;
                uint32_t rnd = 12345;
                auto rand01 = [&] { rnd = rnd * 1103515245u + 12345u; return double((rnd >> 8) & 0xFFFF) / 65536.0; };
                struct Hit { double sent, rx, voice; uint64_t sent_frame; };
                std::vector<Hit> hits;
                drain();
                lat_from = taken; lat_rec = &rec;
                for (int k = 0; k < nn; k++) {
                    run(uint64_t((0.15 + 0.3 * rand01()) * opt.cpu_hz));
                    const int before = board.sounding_voices();
                    const uint64_t t0 = board.cycles();
                    Hit h{};
                    h.sent = double(t0) / opt.cpu_hz;
                    h.sent_frame = uint64_t(h.sent * a4000::Board::kSampleRate);
                    board.serial_input(std::string{char(0x90 | ch), char(key), char(100)});
                    h.rx = h.voice = -1;
                    for (int i = 0; i < 1200 && (h.rx < 0 || h.voice < 0); i++) {   // up to 120 ms
                        board.run_cycles(step); drain();
                        const double t = double(board.cycles() - t0) / opt.cpu_hz * 1000;
                        if (h.rx < 0 && !board.serial_pending()) h.rx = t;
                        if (h.voice < 0 && board.sounding_voices() > before) h.voice = t;
                    }
                    run(uint64_t(0.12 * opt.cpu_hz) - std::min<uint64_t>(uint64_t(0.12 * opt.cpu_hz), board.cycles() - t0));
                    board.serial_input(std::string{char(0x80 | ch), char(key), char(0)});
                    hits.push_back(h);
                }
                run(uint64_t(0.3 * opt.cpu_hz));
                lat_rec = nullptr;
                // onsets: the note's peak within 100 ms of its sending, then the first frame past 1% of it
                std::vector<double> on;
                std::fprintf(stderr, "L: %d notes (key %d, channel %d): ms after sending: bytes in / voice on / sound (1%% of peak)\n", nn, key, ch + 1);
                for (const Hit &h : hits) {
                    const int64_t f0 = int64_t(h.sent_frame) - int64_t(lat_from);
                    const int64_t span = a4000::Board::kSampleRate / 10;
                    auto lvl = [&](int64_t f) { if (f < 0 || size_t(2 * f + 1) >= rec.size()) return 0; return std::max(std::abs(int(rec[size_t(2 * f)])), std::abs(int(rec[size_t(2 * f + 1)]))); };
                    int base = 0, peak = 0;
                    for (int64_t f = f0 - 400; f < f0; f++) base = std::max(base, lvl(f));
                    for (int64_t f = f0; f < f0 + span; f++) peak = std::max(peak, lvl(f));
                    const int thr = base + std::max(8, (peak - base) / 100);
                    double t = -1;
                    for (int64_t f = f0; f < f0 + span; f++) if (lvl(f) > thr) { t = (double(f + int64_t(lat_from)) / a4000::Board::kSampleRate - h.sent) * 1000; break; }
                    std::fprintf(stderr, "  at %8.4f s: %6.2f / %6.2f / %6.2f   (peak %d, rest %d)\n", h.sent, h.rx, h.voice, t, peak, base);
                    if (t >= 0) on.push_back(t);
                }
                if (!on.empty()) {
                    std::vector<double> v = on;
                    std::sort(v.begin(), v.end());
                    double sum = 0, sq = 0;
                    for (double x : v) { sum += x; sq += x * x; }
                    const double mean = sum / double(v.size()), sd = std::sqrt(std::max(0.0, sq / double(v.size()) - mean * mean));
                    std::fprintf(stderr, "L: sound after %zu of %d notes: min %.2f  median %.2f  mean %.2f  max %.2f ms; jitter: sd %.2f, p95-p5 %.2f, max-min %.2f ms\n",
                                 v.size(), nn, v.front(), v[v.size() / 2], mean, v.back(), sd, v[v.size() * 95 / 100] - v[v.size() * 5 / 100], v.back() - v.front());
                }
                continue;
            }
            if (tok[0] == 'E' && tok.find(':') != std::string::npos) {
                const int en = std::atoi(tok.c_str() + 1), d = std::atoi(tok.c_str() + tok.find(':') + 1);
                for (int k = 0; k < std::abs(d); k++) { board.encoder(en, d); run(uint64_t(0.03 * opt.cpu_hz)); }
                run(uint64_t(1.5 * opt.cpu_hz));
                continue;
            }
            int code = -1;
            double hold = 0.3;                                  // KEY/ms holds the key that long; KEY+ presses it, KEY- lets it go
            std::string kname = tok;
            int edge = 0;
            if (!kname.empty() && (kname.back() == '+' || kname.back() == '-')) { edge = kname.back() == '+' ? 1 : -1; kname.pop_back(); }
            if (const size_t sl = tok.find('/'); sl != std::string::npos) { hold = std::atof(tok.c_str() + sl + 1) / 1000.0; kname = tok.substr(0, sl); }
            for (int k = 0; k < 19; k++) if (kname == names[k]) code = k;
            if (code < 0) { std::fprintf(stderr, "--script: unknown key %s\n", tok.c_str()); return 1; }
            const int row = code < 8 ? 0 : code < 14 ? 1 : 2, bit = code < 8 ? code : code < 14 ? code - 8 : code - 14;
            if (edge) { board.set_key(row, bit, edge > 0); run(uint64_t(0.2 * opt.cpu_hz)); continue; }
            board.set_key(row, bit, true); run(uint64_t(hold * opt.cpu_hz));
            board.set_key(row, bit, false); run(uint64_t(3.0 * opt.cpu_hz));
        }
    }
    if (!serial.empty()) {   // type into the debug monitor / MIDI in, then run `settle` seconds
        for (char &c : serial) if (c == '|') c = '\r';
        board.serial_input(serial); run(uint64_t(settle * opt.cpu_hz));
    }
    if (press_row >= 0) {   // one key press (after the boot run), then the result is rendered by --lcd
        board.set_key(press_row, press_bit, true);  run(uint64_t(0.25 * opt.cpu_hz));
        board.set_key(press_row, press_bit, false); run(uint64_t(settle * opt.cpu_hz));
    }
    if (turn_enc >= 0) {   // encoder steps, 30 ms apart
        for (int k = 0; k < std::abs(turn_delta); k++) { board.encoder(turn_enc, turn_delta); run(uint64_t(0.03 * opt.cpu_hz)); }
        run(uint64_t(settle * opt.cpu_hz));
    }

    std::fprintf(stderr, "\nran %.3f s of machine time (%llu cycles), PC=%08X PR? SP=%08X, console %zu chars\n",
                 double(board.cycles()) / opt.cpu_hz, (unsigned long long)board.cycles(), board.pc(), board.reg(15), board.console().size());
    if (board.has_slave()) {
        std::fprintf(stderr, "slave: PC=%08X, %.3f s, LED latch %02X, UART text %zu chars\n", board.slave_pc(), double(board.slave_cycles()) / opt.cpu_hz, board.slave_leds(), board.slave_console().size());
        if (!board.slave_console().empty()) std::fprintf(stderr, "---- slave UART ----\n%s\n--------------------\n", board.slave_console().c_str());
        std::fprintf(stderr, "slave unmapped pages: %zu\n", board.slave_unmapped()->size());
        for (const auto &kv : *board.slave_unmapped())
            std::fprintf(stderr, "  %08X  first %s at %08X by pc=%08X   reads %llu writes %llu\n", kv.first, kv.second.first_write ? "write" : "read",
                         kv.second.first_addr, kv.second.pc, (unsigned long long)kv.second.reads, (unsigned long long)kv.second.writes);
    }
    {
        const std::string mo = board.take_midi_out();
        if (!midi_out_path.empty())
            if (FILE *f = std::fopen(midi_out_path.c_str(), "wb")) { std::fwrite(mo.data(), 1, mo.size(), f); std::fclose(f); }
        std::fprintf(stderr, "MIDI OUT: %zu bytes", mo.size());
        for (size_t k = 0; k < mo.size() && k < 48; k++) std::fprintf(stderr, " %02X", uint8_t(mo[k]));
        std::fprintf(stderr, "\n");
    }
    std::fprintf(stderr, "unmapped 256-byte pages touched: %zu\n", board.unmapped().size());
    for (const auto &kv : board.unmapped())
        std::fprintf(stderr, "  %08X  first %s at %08X by pc=%08X   reads %llu writes %llu\n", kv.first, kv.second.first_write ? "write" : "read",
                     kv.second.first_addr, kv.second.pc, (unsigned long long)kv.second.reads, (unsigned long long)kv.second.writes);
    board.save_eeprom();
    std::fprintf(stderr, "sound: %llu frames rendered, peak %d, %d voices sounding\n", (unsigned long long)board.audio_frames(), int(peak), board.sounding_voices());
    if (aieb1_on) {
        board.set_aieb1(nullptr);
        aieb1.close_wav();
        std::fprintf(stderr, "AIEB1: %llu frames; output peaks", (unsigned long long)aieb1.stats().frames);
        for (int c = 0; c < a4000::Aieb1::kChannels; ++c) std::fprintf(stderr, " %s %d", a4000::Aieb1::kChannelNames[c], aieb1.stats().peak[c]);
        std::fprintf(stderr, "%s%s\n", aieb1_wav.empty() ? "" : "; written to ", aieb1_wav.c_str());
        std::fprintf(stderr, "AIEB1 audio queue (AS1..AS6, DIGITAL L/R, ASSIGNABLE OUT L/R): %llu frames; peaks", (unsigned long long)aux_frames);
        for (int c = 0; c < a4000::Board::kAuxChannels; ++c) std::fprintf(stderr, " %d", aux_peak[c]);
        std::fprintf(stderr, "\n");
    }
    if (!wav_path.empty()) {
        if (FILE *f = std::fopen(wav_path.c_str(), "wb")) {
            const uint32_t data = uint32_t(wav.size() * 2), rate = a4000::Board::kSampleRate;
            auto u32le = [&](uint32_t v) { const uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}; std::fwrite(b, 1, 4, f); };
            auto u16le = [&](uint16_t v) { const uint8_t b[2] = {uint8_t(v), uint8_t(v >> 8)}; std::fwrite(b, 1, 2, f); };
            std::fwrite("RIFF", 1, 4, f); u32le(36 + data); std::fwrite("WAVEfmt ", 1, 8, f); u32le(16); u16le(1); u16le(2); u32le(rate); u32le(rate * 4); u16le(4); u16le(16);
            std::fwrite("data", 1, 4, f); u32le(data);
            for (int16_t v : wav) u16le(uint16_t(v));
            std::fclose(f);
        }
    }
    if (dpm) {
        std::fprintf(stderr, "dual-port window accesses (%zu):\n", board.dpm_log().size());
        for (const auto &x : board.dpm_log())
            std::fprintf(stderr, "  %9.3f ms  %s pc=%08X  %s%d  [%06X] %s %0*X\n", 1000.0 * double(x.cycles) / opt.cpu_hz, x.slave ? "slv" : "mst", x.pc, x.write ? "W" : "R", x.size * 8,
                         x.addr, x.write ? "<-" : "->", x.size * 2, x.value);
    }
    if (services) {
        struct G { uint64_t n = 0, first = 0; std::map<uint32_t, uint64_t> callers; };
        std::map<std::pair<int, int>, G> g;   // (code, mailbox or -1)
        for (const auto &c : board.services()) {
            int mb = -1;
            if (c.code == -283) mb = int(c.r4);            // send: r4 = mailbox, r5 = message
            else if (c.code == -284) mb = int(c.r5);       // receive: r4 = buffer, r5 = mailbox
            auto &e = g[{c.code, mb}];
            if (!e.n++) e.first = c.cycles;
            e.callers[c.pr]++;
        }
        if (svc_after_ms >= 0)
            for (const auto &c : board.services()) {
                const double ms = 1000.0 * double(c.cycles) / opt.cpu_hz;
                if (ms >= svc_after_ms) std::fprintf(stderr, "  %9.3f ms  code %5d  r4=%08X r5=%08X r6=%08X r7=%08X  from %X\n", ms, c.code, c.r4, c.r5, c.r6, c.r7, c.pr);
            }
        std::fprintf(stderr, "kernel service calls (%zu): code, mailbox, count, first (ms), callers (pr:count)\n", board.services().size());
        for (const auto &kv : g) {
            std::fprintf(stderr, "  %5d  mb %2d  %7llu  %9.3f ms  ", kv.first.first, kv.first.second, (unsigned long long)kv.second.n,
                         1000.0 * double(kv.second.first) / opt.cpu_hz);
            int k = 0;
            for (const auto &cl : kv.second.callers) { if (k++ == 4) { std::fprintf(stderr, " ..."); break; } std::fprintf(stderr, " %X:%llu", cl.first, (unsigned long long)cl.second); }
            std::fprintf(stderr, "\n");
        }
    }
    if (!dump_dram.empty()) {   // 8 MB at 0x01000000, for diffing / searching
        if (FILE *f = std::fopen(dump_dram.c_str(), "wb")) {
            for (uint32_t a = 0x01000000; a < 0x01800000; a += 4) { const uint32_t v = board.read32(a); const uint8_t b[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)}; std::fwrite(b, 1, 4, f); }
            std::fclose(f);
        }
    }
    if (!keyscan.empty()) {   // press every panel matrix bit in turn and save the LCD after each (to find the key mapping)
        auto save = [&](const std::string &path) {
            const auto f = board.lcd_frame();
            if (f.width <= 0) return;
            std::vector<uint8_t> rgb(size_t(f.width) * f.height * 3);
            for (int y = 0; y < f.height; y++) for (int x = 0; x < f.width; x++) {
                const bool on = f.at(x, y) != 0; uint8_t *q = &rgb[(size_t(y) * f.width + x) * 3];
                q[0] = on ? 0x10 : 0xB7; q[1] = on ? 0x20 : 0xC2; q[2] = on ? 0x10 : 0x2A; }
            rs7000lcd::write_png_rgb(path, f.width, f.height, rgb.data());
        };
        save(keyscan + "/base.png");
        for (int row = 0; row < 3; row++) for (int bit = 0; bit < 8; bit++) {
            board.set_key(row, bit, true);  run(uint64_t(0.25 * opt.cpu_hz));
            board.set_key(row, bit, false); run(uint64_t(0.6 * opt.cpu_hz));
            char nm[64]; std::snprintf(nm, sizeof nm, "/r%db%d.png", row, bit); save(keyscan + nm);
        }
    }
    if (!lcd_png.empty()) {
        const auto &st = board.lcd().state();
        size_t nz = 0;
        for (uint8_t b : board.lcd().vram()) nz += b != 0;
        std::fprintf(stderr, "SED1335: initialised %d, display_on %d, sleeping %d, C/R %d, L/F %d, FX %d FY %d, SAD1 %04X SAD2 %04X, SL1 %d, mode M0-2 %d%d%d, vram non-zero bytes %zu, frames %llu\n",
                     st.initialised, st.display_on, st.sleeping, st.cr, st.lf, st.fx, st.fy, st.sad1, st.sad2, st.sl1, st.m0, st.m1, st.m2, nz,
                     (unsigned long long)board.lcd().frame_count());
        std::fprintf(stderr, "  AP %u SAD3 %04X SAD4 %04X SL2 %d MX %d DM1 %d DM2 %d OV %d FC %d FP1 %d FP2 %d FP3 %d SAG %04X\n",
                     st.ap, st.sad3, st.sad4, st.sl2, int(st.mx), st.dm1, st.dm2, st.ov, st.fc, st.fp1, st.fp2, st.fp3, st.sag);
        for (const auto &w : board.lcd().warnings()) std::fprintf(stderr, "  warning: %s\n", w.c_str());
        if (const char *lp = std::getenv("A4K_LAYERS")) {   // raw dump of the three 3200-byte graphics layers, for inspection
            if (FILE *lf = std::fopen(lp, "wb")) { std::fwrite(board.lcd().vram().data(), 1, board.lcd().vram().size(), lf); std::fclose(lf); }
        }
        const auto f = board.lcd_frame();
        if (f.width > 0 && f.height > 0) {
            const int k = 3;   // pixel size
            std::vector<uint8_t> rgb(size_t(f.width) * k * f.height * k * 3);
            for (int y = 0; y < f.height * k; y++)
                for (int x = 0; x < f.width * k; x++) {
                    const bool on = f.at(x / k, y / k) != 0;
                    uint8_t *q = &rgb[(size_t(y) * f.width * k + x) * 3];
                    q[0] = on ? 0x10 : 0xB7; q[1] = on ? 0x20 : 0xC2; q[2] = on ? 0x10 : 0x2A;
                }
            rs7000lcd::write_png_rgb(lcd_png, f.width * k, f.height * k, rgb.data());
            std::fprintf(stderr, "LCD %dx%d -> %s\n", f.width, f.height, lcd_png.c_str());
        } else std::fprintf(stderr, "LCD: not set up (no frame)\n");
    }
    if (jumps) {
        std::fprintf(stderr, "the last branch targets:");
        { const auto j = board.jumps(); for (size_t i = 0; i < j.size(); i++) std::fprintf(stderr, "%s%X", i % 12 ? " " : "\n  ", j[i]); }
        std::fprintf(stderr, "\n");
    }
    if (dump) {
        auto row = [&](uint32_t lo, uint32_t hi, const char *what) {
            std::fprintf(stderr, "%s\n", what);
            for (uint32_t a = lo; a <= hi; a += 16) {
                std::fprintf(stderr, "  %08X:", a);
                for (uint32_t i = 0; i < 16 && a + i <= hi; i++) std::fprintf(stderr, " %02X", board.onchip8(a + i));
                std::fprintf(stderr, "\n");
                if (board.has_slave()) {
                    std::fprintf(stderr, "  slave   :");
                    for (uint32_t i = 0; i < 16 && a + i <= hi; i++) std::fprintf(stderr, " %02X", board.slave_onchip8(a + i));
                    std::fprintf(stderr, "\n");
                }
            }
        };
        row(0xFFFF81A0, 0xFFFF81BF, "SCI0 (81A0: SMR BRR SCR TDR SSR RDR) / SCI1 (81B0)");
        row(0xFFFF8240, 0xFFFF829F, "MTU TSTR/TSYR (8240), ch0 TCR.. (8260), ch1 (8280)");
        row(0xFFFF8348, 0xFFFF8357, "INTC IPRA..IPRE, ICR");
        row(0xFFFF83D0, 0xFFFF83DF, "CMT CMSTR (83D0), CMCSR0 CMCNT0 CMCOR0 (83D2..), CMCSR1.. (83D8..)");
        row(0xFFFF8620, 0xFFFF862F, "BSC");
    }
    std::fprintf(stderr, "disk bytes moved: %llu\n", (unsigned long long)board.disk_bytes());   // (a load, as a host sees it: Board::disk_bytes)
    return 0;
}
