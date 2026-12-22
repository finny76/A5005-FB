// Live audio output for the emulator: a lock-free ring buffer filled by the emulation thread and an audio thread
// that hands fixed-size blocks to a host audio "device".
//
// Devices (AudioOutput::open):
//   "pulse"        PulseAudio through libpulse-simple, loaded at run time (dlopen), so the build needs no audio
//                  headers or libraries.  Works on Linux desktops (PulseAudio or PipeWire's pulse server) and under
//                  WSL2 on Windows 11, where WSLg provides the server (PULSE_SERVER=unix:/mnt/wslg/PulseServer).
//                  Package: libpulse0 (Debian/Ubuntu).  Optional "pulse:SINK" picks a sink by name.
//   "cmd:COMMAND"  Raw interleaved signed 16-bit little-endian stereo at 44100 Hz written to COMMAND's stdin, e.g.
//                  cmd:aplay -q -f S16_LE -r 44100 -c 2
//                  cmd:ffplay -nodisp -loglevel quiet -f s16le -ar 44100 -ch_layout stereo -
//   "wasapi"       Windows build only: shared-mode WASAPI on the default output device, event-driven, 44.1 kHz stereo
//                  converted by Windows to the device's rate.  "wasapi:NAME" picks the first device whose name
//                  contains NAME (case-insensitive).  Lowest latency of the outputs (no WSL / PulseAudio in the way).
//   "coreaudio"    macOS build only: the default output device through an AUHAL output unit, 44.1 kHz stereo
//                  converted by CoreAudio to the device's rate.  "coreaudio:NAME" picks the first output device whose
//                  name contains NAME (case-insensitive).  Like WASAPI, the lowest-latency choice on its system.
//   "null"         Consumes audio at the real-time rate and throws it away (tests, or pacing without sound).
//
// Output pairs (`pairs`, from --audio-outs): the stereo mix can go to more than one channel pair of a multi-channel
// device, e.g. an interface with outputs 1-2 = line out, 3-4 = headphones: bit p = channels 2p+1 / 2p+2.  The device
// is then opened with as many channels as the highest pair needs (WASAPI: the device's own channel count and speaker
// layout; PulseAudio: front L/R, rear L/R, ... as ALSA's surround profiles order them; cmd: that many interleaved
// channels), and the pairs not chosen get silence.  Default: 1 = channels 1-2 only, a plain stereo stream.
//
// Pacing: a device consumes exactly `rate` frames per second of its own clock, so an emulator that waits while
// queued_frames() is above its latency target runs in real time, locked to the audio clock (no drift).  When the
// emulator is slower than real time the ring runs dry; the audio thread then plays silence and counts an underrun.
//
// RealtimePacer is the same idea for the case without a local device (browser streaming, --realtime): it keeps
// emulated time at most `lead` ahead of the wall clock.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rs7000swp {

// Single-producer / single-consumer ring of interleaved stereo int16 frames.
class AudioRing {
public:
    explicit AudioRing(size_t capacity_frames);
    size_t capacity() const { return cap_; }
    size_t size() const;                                    // frames queued
    size_t space() const { return cap_ - size(); }
    size_t push(const int16_t* lr, size_t frames);          // producer; returns frames accepted (may be < frames)
    size_t pop(int16_t* lr, size_t frames);                 // consumer; returns frames taken
private:
    size_t cap_;
    std::vector<int16_t> buf_;
    std::atomic<uint64_t> w_{0}, r_{0};
};

class AudioOutput {
public:
    static constexpr unsigned kRate = 44100;
    static constexpr unsigned kChannels = 2;

    struct Stats {
        uint64_t frames_in = 0;          // pushed by the emulator
        uint64_t frames_dropped = 0;     // ring full (emulator ran ahead without waiting)
        uint64_t frames_played = 0;      // handed to the device, including silence
        uint64_t silence_frames = 0;     // silence played because the ring was empty
        uint64_t underruns = 0;          // blocks that were (partly) silence after audio had started
        uint64_t device_errors = 0;
    };

    // `spec` as above.  `latency_ms` is the queue target (ring + device buffer).  Returns nullptr and fills *err if
    // the device cannot be opened.
    static std::unique_ptr<AudioOutput> open(const std::string& spec, unsigned latency_ms, std::string* err, unsigned pairs = 1);
    // The outputs this build can open, as (spec, label) for a menu (the emulator setup): the default device and each
    // named one where the system lists them (WASAPI; PulseAudio sinks when pactl is there; CoreAudio's default).
    static std::vector<std::pair<std::string, std::string>> devices();
    // "1-2", "3-4", "1-2,3-4" ... (up to 7-8) -> the `pairs` bit mask.  Returns false (and *err) on anything else.
    static bool parse_outs(const std::string& text, unsigned* pairs, std::string* err);
    static unsigned channels_for(unsigned pairs);          // 2 x the highest pair
    virtual ~AudioOutput();

    // Emulation thread.  push() never blocks; frames that do not fit are dropped (counted).
    void push(const int16_t* lr, size_t frames);
    // Frames queued in the ring (not yet given to the device).
    size_t queued_frames() const { return ring_.size(); }
    size_t target_frames() const { return target_; }
    // True while the audio thread is running (a device error stops it; then pace by the wall clock instead).
    bool alive() const { return running_.load() && !failed_.load(); }
    Stats stats() const;
    const std::string& description() const { return desc_; }
    const std::string& last_error() const { return error_; }

    // Stop the audio thread (also done by the destructor).  Plays out what is queued first when drain is true.
    void close(bool drain = true);

protected:
    AudioOutput(size_t ring_frames, size_t block_frames, size_t target_frames);
    // Device side, called on the audio thread.  write() blocks until the device takes the block (that blocking is
    // what clocks the thread); returns false on a device error.
    virtual bool write(const int16_t* lr, size_t frames) = 0;
    virtual void drain_device() {}
    // Seconds of audio the device still has queued (or how far its writer is ahead of real time).  While this is
    // above ~15 ms the audio thread waits for the emulator instead of padding a short block with silence, so a brief
    // stall of the emulation thread does not become an audible gap.  0 = unknown (pad at once).
    virtual double buffered_seconds() { return 0; }
    // How much the device must still hold for the audio thread to wait rather than pad (see buffered_seconds).  An
    // output whose device queue is short (CoreAudio at a low --audio-latency) lowers it, or it would never wait.
    double wait_threshold_ = 0.015;
    void start();                                          // derived open() calls this when the device is ready
    // The block as the device's frames: `lr` itself for plain stereo, else out_channels_ channels with the stereo in
    // the chosen pairs (a buffer kept by this object, valid until the next call).
    const int16_t* widen(const int16_t* lr, size_t frames);
    unsigned out_channels_ = 2, pairs_ = 1;

    std::string desc_, error_;

private:
    void thread_main();
    AudioRing ring_;
    size_t block_, target_;
    std::atomic<bool> running_{false}, stop_{false}, failed_{false}, drain_{true};
    std::atomic<uint64_t> frames_in_{0}, dropped_{0}, played_{0}, silence_{0}, underruns_{0}, errors_{0};
    bool started_audio_ = false;
    struct Thread;
    std::unique_ptr<Thread> thread_;
    std::vector<int16_t> wide_;
};

// Keeps emulated time within `lead` of the wall clock.  Call wait(emulated_seconds) from the emulation loop; it
// sleeps while the emulator is ahead.  If the emulator falls more than `max_behind` behind (slow host, debugger),
// the reference point moves so it does not then race to catch up.
class RealtimePacer {
public:
    explicit RealtimePacer(double lead_s = 0.02, double max_behind_s = 0.25) : lead_(lead_s), max_behind_(max_behind_s) {}
    void reset(double emulated_s);
    // Returns the seconds slept.
    double wait(double emulated_s);
    uint64_t slips() const { return slips_; }               // times the reference was moved (emulator too slow)
    // The host time at which emulated time `emulated_s` is "now" by this pacer's reference (MIDI scheduling).
    bool started() const { return started_; }
    std::chrono::steady_clock::time_point wall_of(double emulated_s) const {
        return t0_ + std::chrono::duration_cast<clk::duration>(std::chrono::duration<double>(emulated_s - e0_));
    }
private:
    using clk = std::chrono::steady_clock;
    double lead_, max_behind_;
    bool started_ = false;
    clk::time_point t0_;
    double e0_ = 0;
    uint64_t slips_ = 0;
};

// Windows: asks for 1 ms timer resolution (timeBeginPeriod) for the rest of the run.  Without it every short sleep
// (the emulator waiting for the audio queue, the audio thread waiting for the emulator) lasts up to 15.6 ms, which
// empties a small audio queue: below ~70 ms of --audio-latency the sound broke up.  Does nothing elsewhere.
void use_fine_timer();

// Scales interleaved samples by `gain` (0..1) with saturation.  Used for the MASTER VOLUME knob on live outputs.
void apply_gain(int16_t* lr, size_t samples, float gain);
// MASTER VOLUME knob position (0..1) to linear gain: an audio-taper approximation (v^2), 0 = silent, 1 = unity.
inline float volume_to_gain(double knob) { return knob <= 0 ? 0.f : knob >= 1 ? 1.f : float(knob * knob); }

}  // namespace rs7000swp
