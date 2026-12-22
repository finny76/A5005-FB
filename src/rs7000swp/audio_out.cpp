#include "rs7000swp/audio_out.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>

#if defined(__unix__) || defined(__APPLE__)
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#define RS7K_POSIX 1
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <pthread.h>
#define RS7K_COREAUDIO 1
#endif
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>                     // timeBeginPeriod (winmm)
#include <initguid.h>                     // the WASAPI GUIDs and property keys below are defined in this file
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#define RS7K_WASAPI 1
#endif

namespace rs7000swp {

// ---------------------------------------------------------------------------------------------- ring
AudioRing::AudioRing(size_t capacity_frames) : cap_(capacity_frames), buf_(capacity_frames * 2, 0) {}

size_t AudioRing::size() const {
    return size_t(w_.load(std::memory_order_acquire) - r_.load(std::memory_order_acquire));
}

size_t AudioRing::push(const int16_t* lr, size_t frames) {
    const uint64_t w = w_.load(std::memory_order_relaxed), r = r_.load(std::memory_order_acquire);
    const size_t n = std::min(frames, cap_ - size_t(w - r));
    for (size_t i = 0; i < n; ++i) {
        const size_t k = size_t((w + i) % cap_) * 2;
        buf_[k] = lr[2 * i]; buf_[k + 1] = lr[2 * i + 1];
    }
    w_.store(w + n, std::memory_order_release);
    return n;
}

size_t AudioRing::pop(int16_t* lr, size_t frames) {
    const uint64_t r = r_.load(std::memory_order_relaxed), w = w_.load(std::memory_order_acquire);
    const size_t n = std::min(frames, size_t(w - r));
    for (size_t i = 0; i < n; ++i) {
        const size_t k = size_t((r + i) % cap_) * 2;
        lr[2 * i] = buf_[k]; lr[2 * i + 1] = buf_[k + 1];
    }
    r_.store(r + n, std::memory_order_release);
    return n;
}

void apply_gain(int16_t* lr, size_t samples, float gain) {
    if (gain >= 0.9999f) return;
    for (size_t i = 0; i < samples; ++i) {
        const float v = std::round(lr[i] * gain);
        lr[i] = int16_t(std::max(-32768.f, std::min(32767.f, v)));
    }
}

// ---------------------------------------------------------------------------------------------- base
struct AudioOutput::Thread { std::thread t; };

AudioOutput::AudioOutput(size_t ring_frames, size_t block_frames, size_t target_frames)
    : ring_(ring_frames), block_(block_frames), target_(target_frames) {}

AudioOutput::~AudioOutput() { close(false); }

bool AudioOutput::parse_outs(const std::string& text, unsigned* pairs, std::string* err) {
    unsigned m = 0;
    size_t i = 0;
    while (i <= text.size()) {
        size_t j = text.find(',', i);
        if (j == std::string::npos) j = text.size();
        const std::string t = text.substr(i, j - i);
        unsigned a = 0, b = 0;
        char extra = 0;
        if (std::sscanf(t.c_str(), "%u-%u%c", &a, &b, &extra) != 2 || a < 1 || a > 7 || a % 2 == 0 || b != a + 1) {
            if (err) *err = "--audio-outs: '" + t + "' is not a channel pair (1-2, 3-4, 5-6 or 7-8; several with commas)";
            return false;
        }
        m |= 1u << (a / 2);
        i = j + 1;
    }
    *pairs = m;
    return m != 0;
}

unsigned AudioOutput::channels_for(unsigned pairs) {
    unsigned top = 0;
    for (unsigned p = 0; p < 4; ++p) if (pairs >> p & 1) top = p;
    return 2 * (top + 1);
}

const int16_t* AudioOutput::widen(const int16_t* lr, size_t frames) {
    if (out_channels_ == 2 && pairs_ == 1) return lr;
    const unsigned ch = out_channels_;
    wide_.assign(frames * ch, 0);
    for (size_t f = 0; f < frames; ++f)
        for (unsigned p = 0; p < ch / 2; ++p)
            if (pairs_ >> p & 1) { wide_[f * ch + 2 * p] = lr[2 * f]; wide_[f * ch + 2 * p + 1] = lr[2 * f + 1]; }
    return wide_.data();
}

void AudioOutput::start() {
    running_ = true;
    thread_.reset(new Thread);
    thread_->t = std::thread([this] { thread_main(); });
}

void AudioOutput::push(const int16_t* lr, size_t frames) {
    frames_in_ += frames;
    const size_t n = ring_.push(lr, frames);
    if (n < frames) dropped_ += frames - n;
}

void AudioOutput::thread_main() {
    std::vector<int16_t> block(block_ * 2);
    // Start playing only once the emulator has queued the latency target: before that the device is not fed at all.
    // Otherwise the first audio blocks of a run, which arrive while the emulator is still starting up (wave image,
    // first JIT translations), drain the ring at once and count as underruns although nothing is behind.
    bool primed = false;
    for (;;) {
        const bool stopping = stop_.load();
        if (stopping && (!drain_.load() || ring_.size() == 0)) break;
        if (!primed && !stopping) {
            if (ring_.size() < std::max<size_t>(target_, block_)) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
            primed = true;
        }
        if (!stopping && ring_.size() < block_ && buffered_seconds() > wait_threshold_) {   // not due yet: wait for the emulator
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        const size_t n = ring_.pop(block.data(), block_);
        if (n) started_audio_ = true;
        if (n < block_) {
            std::fill(block.begin() + long(n * 2), block.end(), int16_t(0));
            silence_ += block_ - n;
            if (started_audio_ && !stopping) underruns_++;
        }
        if (!write(block.data(), block_)) { errors_++; failed_ = true; break; }
        played_ += block_;
    }
    if (!failed_ && drain_.load()) drain_device();
    running_ = false;
}

void AudioOutput::close(bool drain) {
    if (!thread_) return;
    drain_ = drain;
    stop_ = true;
    if (thread_->t.joinable()) thread_->t.join();
    thread_.reset();
}

AudioOutput::Stats AudioOutput::stats() const {
    Stats s;
    s.frames_in = frames_in_; s.frames_dropped = dropped_; s.frames_played = played_;
    s.silence_frames = silence_; s.underruns = underruns_; s.device_errors = errors_;
    return s;
}

// ---------------------------------------------------------------------------------------------- null
namespace {
constexpr size_t kBlock = AudioOutput::kRate / 100;               // 10 ms

// How far a writer that started at t0 and has written `written` frames is ahead of the real-time clock (>= 0).
double ahead_of_clock(bool begun, std::chrono::steady_clock::time_point t0, uint64_t written) {
    if (!begun) return 0;
    const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return std::max(0.0, double(written) / AudioOutput::kRate - el);
}
constexpr size_t kRing = AudioOutput::kRate * 2;                  // 2 s

class NullOutput : public AudioOutput {
public:
    NullOutput(size_t target) : AudioOutput(kRing, kBlock, target) { desc_ = "null (real-time clock, no sound)"; }
    bool open() { start(); return true; }
    ~NullOutput() override { close(false); }
protected:
    bool write(const int16_t*, size_t frames) override {
        using clk = std::chrono::steady_clock;
        if (!begun_) { t0_ = clk::now(); begun_ = true; }
        written_ += frames;
        std::this_thread::sleep_until(t0_ + std::chrono::microseconds(written_ * 1000000 / kRate));
        return true;
    }
    double buffered_seconds() override { return ahead_of_clock(begun_, t0_, written_); }
private:
    bool begun_ = false;
    std::chrono::steady_clock::time_point t0_;
    uint64_t written_ = 0;
};

#ifdef RS7K_POSIX
// ---------------------------------------------------------------------------------------------- command pipe
class CommandOutput : public AudioOutput {
public:
    CommandOutput(size_t target) : AudioOutput(kRing, kBlock, target) {}
    ~CommandOutput() override {
        close(false);
        if (pipe_) ::pclose(pipe_);
    }
    bool open(const std::string& cmd, unsigned latency_ms, std::string* err) {
        std::signal(SIGPIPE, SIG_IGN);                 // a player that exits must not kill the emulator
        pipe_ = ::popen(cmd.c_str(), "w");
        if (!pipe_) { if (err) *err = "cannot start: " + cmd; return false; }
#ifdef F_SETPIPE_SZ
        // A default pipe holds ~370 ms of audio; shrink it towards half the latency target (the kernel rounds up
        // to a page, so this is a best effort).
        const int want = int(std::max<size_t>(4096, size_t(latency_ms) * kRate * 4 / 2000));
        (void)::fcntl(fileno(pipe_), F_SETPIPE_SZ, want);
#endif
        desc_ = "command: " + cmd;
        prime_ = size_t(latency_ms) * kRate / 2000;
        start();
        return true;
    }
protected:
    // The player normally clocks this thread by blocking the pipe, but a command that reads as fast as it can
    // (a file, a network tool) would let it race; so writes are also held to the real-time rate, at most half the
    // latency ahead (which keeps the player's own buffer primed).
    bool write(const int16_t* lr, size_t frames) override {
        using clk = std::chrono::steady_clock;
        if (!begun_) { t0_ = clk::now(); begun_ = true; }
        if (written_ > prime_)
            std::this_thread::sleep_until(t0_ + std::chrono::microseconds((written_ - prime_) * 1000000 / kRate));
        written_ += frames;
        const size_t n = std::min(frames, kBlock);
        const int16_t* w = widen(lr, n);
        const size_t ch = out_channels_;
        unsigned char b[kBlock * 16];
        for (size_t i = 0; i < n * ch; ++i) { b[2 * i] = uint8_t(w[i]); b[2 * i + 1] = uint8_t(uint16_t(w[i]) >> 8); }
        if (std::fwrite(b, 2 * ch, n, pipe_) != n || std::fflush(pipe_) != 0) {
            error_ = std::string("audio command stopped accepting data (") + std::strerror(errno) + ")";
            return false;
        }
        return true;
    }
    double buffered_seconds() override { return ahead_of_clock(begun_, t0_, written_); }
private:
    FILE* pipe_ = nullptr;
    bool begun_ = false;
    std::chrono::steady_clock::time_point t0_;
    uint64_t written_ = 0;
    size_t prime_ = 0;
};

// ---------------------------------------------------------------------------------------------- PulseAudio
// The few libpulse-simple declarations needed, so no headers are required (the ABI has been stable since 0.9).
struct pa_simple;
struct PaSampleSpec { int format; uint32_t rate; uint8_t channels; };
struct PaBufferAttr { uint32_t maxlength, tlength, prebuf, minreq, fragsize; };
constexpr int kPaSampleS16LE = 3, kPaStreamPlayback = 1;
using pa_simple_new_t = pa_simple* (*)(const char*, const char*, int, const char*, const char*, const PaSampleSpec*,
                                       const void*, const PaBufferAttr*, int*);
using pa_simple_write_t = int (*)(pa_simple*, const void*, size_t, int*);
using pa_simple_drain_t = int (*)(pa_simple*, int*);
using pa_simple_free_t = void (*)(pa_simple*);
using pa_strerror_t = const char* (*)(int);
using pa_simple_get_latency_t = uint64_t (*)(pa_simple*, int*);

class PulseOutput : public AudioOutput {
public:
    PulseOutput(size_t target) : AudioOutput(kRing, kBlock, target) {}
    ~PulseOutput() override {
        close(false);
        if (s_ && free_) free_(s_);
        if (lib_) ::dlclose(lib_);
    }
    bool open(const std::string& sink, unsigned latency_ms, std::string* err) {
        lib_ = ::dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_GLOBAL);
        if (!lib_) {
            if (err) *err = "libpulse-simple.so.0 not found (install the libpulse0 package), or use --audio cmd:... / browser";
            return false;
        }
        auto sym = [&](const char* n) { return ::dlsym(lib_, n); };
        new_ = reinterpret_cast<pa_simple_new_t>(sym("pa_simple_new"));
        write_ = reinterpret_cast<pa_simple_write_t>(sym("pa_simple_write"));
        pa_drain_ = reinterpret_cast<pa_simple_drain_t>(sym("pa_simple_drain"));
        free_ = reinterpret_cast<pa_simple_free_t>(sym("pa_simple_free"));
        strerror_ = reinterpret_cast<pa_strerror_t>(sym("pa_strerror"));   // lives in libpulse, loaded as a dependency
        latency_ = reinterpret_cast<pa_simple_get_latency_t>(sym("pa_simple_get_latency"));
        if (!new_ || !write_ || !free_) { if (err) *err = "libpulse-simple.so.0 lacks the pa_simple_* functions"; return false; }
        PaSampleSpec ss{kPaSampleS16LE, kRate, uint8_t(out_channels_)};
        const uint32_t none = 0xFFFFFFFFu;
        // Half of the latency in the server's buffer, the other half is the ring's target.
        PaBufferAttr attr{none, uint32_t(size_t(latency_ms) * kRate * 2 * out_channels_ / 2000), none, none, none};
        // More than 2 channels: front L/R, rear L/R, side L/R, then aux (the order of ALSA's surround profiles, so
        // a USB device's channels 3-4 are "rear").  pa_channel_map = {uint8 channels; int map[32]}.
        struct { uint8_t channels; int map[32]; } cmap{};
        cmap.channels = uint8_t(out_channels_);
        const int pos[8] = {1, 2, 5, 6, 10, 11, 12, 13};   // FRONT_L/R, REAR_L/R, SIDE_L/R, AUX0/1
        for (unsigned c = 0; c < out_channels_; ++c) cmap.map[c] = pos[c];
        int e = 0;
        s_ = new_(nullptr, "RS7000 emulator", kPaStreamPlayback, sink.empty() ? nullptr : sink.c_str(), "SWP30 output",
                  &ss, out_channels_ > 2 ? &cmap : nullptr, &attr, &e);
        if (!s_) {
            if (err) {
                *err = std::string("cannot connect to the PulseAudio server: ") + (strerror_ ? strerror_(e) : "error " + std::to_string(e));
                const char* ps = std::getenv("PULSE_SERVER");
                if (!ps) *err += " (PULSE_SERVER is not set; under WSL2 it is normally unix:/mnt/wslg/PulseServer)";
            }
            return false;
        }
        desc_ = "PulseAudio" + (sink.empty() ? std::string(" (default sink)") : " sink " + sink);
        start();
        return true;
    }
protected:
    bool write(const int16_t* lr, size_t frames) override {
        int e = 0;
        if (write_(s_, widen(lr, frames), frames * 2 * out_channels_, &e) < 0) {      // the server's native byte order is fine: S16LE on x86/ARM hosts
            error_ = std::string("PulseAudio write failed: ") + (strerror_ ? strerror_(e) : std::to_string(e));
            return false;
        }
        return true;
    }
    void drain_device() override { int e = 0; if (pa_drain_) pa_drain_(s_, &e); }
    double buffered_seconds() override {
        if (!latency_) return 0;
        int e = 0;
        const uint64_t us = latency_(s_, &e);
        return us == uint64_t(-1) ? 0 : double(us) / 1e6;
    }
private:
    void* lib_ = nullptr;
    pa_simple* s_ = nullptr;
    pa_simple_new_t new_ = nullptr;
    pa_simple_write_t write_ = nullptr;
    pa_simple_drain_t pa_drain_ = nullptr;
    pa_simple_free_t free_ = nullptr;
    pa_strerror_t strerror_ = nullptr;
    pa_simple_get_latency_t latency_ = nullptr;
};
#endif
#ifdef RS7K_COREAUDIO
// ---------------------------------------------------------------------------------------------- CoreAudio (macOS)
// An AUHAL output unit on the default output device (or the first whose name contains the text after "coreaudio:"),
// fed 44.1 kHz int16 interleaved; the unit converts to the device's rate and format, so a 48 kHz device works too.
// write() puts blocks into a small FIFO that the render callback empties, and waits while it is full: that wait clocks
// the audio thread, and through the ring the emulator, on the device's clock, as WASAPI's event does.  Half the latency
// target is the FIFO, the other half the ring (as for the other outputs); the device's own I/O buffer is asked to be
// small (kIoFrames), so --audio-latency 20 is about 20 ms plus the device's.
class CoreAudioOutput : public AudioOutput {
public:
    explicit CoreAudioOutput(size_t target) : AudioOutput(kRing, kBlock, target), fifo_(kRing) {}
    ~CoreAudioOutput() override {
        close(false);
        if (unit_) { AudioOutputUnitStop(unit_); AudioUnitUninitialize(unit_); AudioComponentInstanceDispose(unit_); }
    }
    bool open(const std::string& want, unsigned latency_ms, std::string* err) {
        auto fail = [&](const std::string& what, OSStatus st) {
            if (err) *err = "CoreAudio: " + what + (st ? " (error " + std::to_string(int(st)) + ")" : std::string());
            return false;
        };
        fifo_target_ = std::max<size_t>(kBlock, size_t(latency_ms) * kRate / 2000);
        wait_threshold_ = std::min(0.015, 0.4 * fifo_target_ / kRate);   // wait while the device still has 40 % of its queue
        AudioObjectID dev = kAudioObjectUnknown;
        std::string name;
        if (!find_device(want, &dev, &name))
            return fail(want.empty() ? std::string("no default output device") : "no output device whose name contains '" + want + "'", 0);
        AudioComponentDescription d{kAudioUnitType_Output, kAudioUnitSubType_HALOutput, kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent c = AudioComponentFindNext(nullptr, &d);
        if (!c) return fail("no HAL output unit", 0);
        OSStatus st = AudioComponentInstanceNew(c, &unit_);
        if (st) return fail("cannot create the output unit", st);
        if ((st = AudioUnitSetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof dev)))
            return fail("cannot select the device", st);
        UInt32 io = kIoFrames;                                    // a small device buffer (the device may round it)
        AudioUnitSetProperty(unit_, kAudioDevicePropertyBufferFrameSize, kAudioUnitScope_Global, 0, &io, sizeof io);
        AudioStreamBasicDescription f{};
        f.mSampleRate = kRate;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
        f.mChannelsPerFrame = out_channels_;
        f.mBitsPerChannel = 16;
        f.mBytesPerFrame = f.mBytesPerPacket = 2 * out_channels_;
        f.mFramesPerPacket = 1;
        if ((st = AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f)))
            return fail(out_channels_ > 2 ? "cannot play " + std::to_string(out_channels_) + " channels on this device" : std::string("cannot play 44.1 kHz stereo"), st);
        AURenderCallbackStruct cb{&CoreAudioOutput::render, this};
        if ((st = AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb)))
            return fail("cannot set the render callback", st);
        if ((st = AudioUnitInitialize(unit_))) return fail("cannot start the output unit", st);
        UInt32 got = 0, sz = sizeof got;
        AudioUnitGetProperty(unit_, kAudioDevicePropertyBufferFrameSize, kAudioUnitScope_Global, 0, &got, &sz);
        Float64 dev_rate = 0;
        sz = sizeof dev_rate;
        AudioObjectPropertyAddress ra{kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        AudioObjectGetPropertyData(dev, &ra, 0, nullptr, &sz, &dev_rate);
        char b[200];
        std::snprintf(b, sizeof b, " (CoreAudio, device buffer %u frames at %.0f Hz, queue %.0f ms)", unsigned(got), dev_rate,
                      fifo_target_ * 1000.0 / kRate);
        desc_ = name + b;
        if (out_channels_ > 2) desc_ += ", " + std::to_string(out_channels_) + " channels";
        if ((st = AudioOutputUnitStart(unit_))) return fail("cannot start playing", st);
        start();
        return true;
    }
protected:
    bool write(const int16_t* lr, size_t frames) override {
        if (!qos_) { pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); qos_ = true; }
        const int16_t* w = widen(lr, frames);
        int waited = 0;
        while (frames) {
            const size_t level = queued();
            if (level >= fifo_target_) {                          // full: wait for the device to take some
                if (++waited > 4000) { error_ = "CoreAudio: the device stopped taking audio"; return false; }
                std::this_thread::sleep_for(std::chrono::microseconds(500));
                continue;
            }
            waited = 0;
            const size_t n = std::min(fifo_target_ - level, frames);
            fifo_.push(w, n * out_channels_ / 2);                 // the FIFO counts pairs of samples
            w += n * out_channels_;
            frames -= n;
        }
        return true;
    }
    void drain_device() override {
        for (int i = 0; i < 400 && queued(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    double buffered_seconds() override { return double(queued()) / kRate; }
private:
    static constexpr UInt32 kIoFrames = 128;
    size_t queued() const { return fifo_.size() * 2 / out_channels_; }   // device frames in the FIFO
    static OSStatus render(void* self, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 frames, AudioBufferList* io) {
        auto* me = static_cast<CoreAudioOutput*>(self);
        auto* out = static_cast<int16_t*>(io->mBuffers[0].mData);
        const size_t samples = size_t(frames) * me->out_channels_;
        const size_t got = me->fifo_.pop(out, samples / 2) * 2;
        if (got < samples) std::memset(out + got, 0, (samples - got) * 2);   // ran dry: silence
        return noErr;
    }
    static std::string device_name(AudioObjectID id) {
        AudioObjectPropertyAddress na{kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        CFStringRef s = nullptr;
        UInt32 n = sizeof s;
        if (AudioObjectGetPropertyData(id, &na, 0, nullptr, &n, &s) || !s) return {};
        char b[256] = {0};
        CFStringGetCString(s, b, sizeof b, kCFStringEncodingUTF8);
        CFRelease(s);
        return b;
    }
    static bool find_device(const std::string& want, AudioObjectID* dev, std::string* name) {
        AudioObjectPropertyAddress a{kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        UInt32 sz = sizeof *dev;
        if (want.empty()) {
            if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &sz, dev) || *dev == kAudioObjectUnknown) return false;
            *name = device_name(*dev);
            if (name->empty()) *name = "default output";
            return true;
        }
        a.mSelector = kAudioHardwarePropertyDevices;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, nullptr, &sz)) return false;
        std::vector<AudioObjectID> ids(sz / sizeof(AudioObjectID));
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &sz, ids.data())) return false;
        auto lower = [](std::string t) { for (char& ch : t) ch = char(std::tolower(static_cast<unsigned char>(ch))); return t; };
        const std::string w = lower(want);
        for (AudioObjectID id : ids) {
            AudioObjectPropertyAddress oa{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
            UInt32 n = 0;
            if (AudioObjectGetPropertyDataSize(id, &oa, 0, nullptr, &n) || n == 0) continue;   // no output streams
            const std::string nm = device_name(id);
            if (lower(nm).find(w) != std::string::npos) { *dev = id; *name = nm; return true; }
        }
        return false;
    }
    AudioRing fifo_;
    size_t fifo_target_ = kBlock;
    AudioComponentInstance unit_ = nullptr;
    bool qos_ = false;
};
#endif
#ifdef RS7K_WASAPI
// ---------------------------------------------------------------------------------------------- WASAPI (Windows)
// Shared-mode WASAPI on the default render device (or the first device whose name contains the text after
// "wasapi:").  The stream is 44.1 kHz 16-bit stereo; Windows converts it to the device's mix format
// (AUTOCONVERTPCM), so a 48 kHz device works too.  Event-driven: write() waits on the device's buffer event, so the
// audio thread, and through the ring the emulator, run on the sound card's clock.
DEFINE_GUID(kClsidMMDeviceEnumerator, 0xBCDE0395, 0xE52F, 0x467C, 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E);
DEFINE_GUID(kIidIMMDeviceEnumerator, 0xA95664D2, 0x9614, 0x4F35, 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6);
DEFINE_GUID(kIidIAudioClient, 0x1CB9AD4C, 0xDBFA, 0x4C32, 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2);
DEFINE_GUID(kIidIAudioRenderClient, 0xF294ACFC, 0x3146, 0x4483, 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2);
DEFINE_GUID(kSubtypePcm, 0x00000001, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71);
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

std::string hr_text(HRESULT hr) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
    char m[256] = {0};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(hr), 0, m, sizeof m, nullptr);
    std::string t(m);
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ' || t.back() == '.')) t.pop_back();
    return t.empty() ? std::string(b) : t + " (" + b + ")";
}
std::string narrow(const wchar_t* w) {
    if (!w) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}
std::string lower_ascii(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c + 32); return s; }
template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

// The friendly names of the active render devices (for the error message when a name does not match).
std::vector<std::pair<std::string, IMMDevice*>> render_devices(IMMDeviceEnumerator* en) {
    std::vector<std::pair<std::string, IMMDevice*>> out;
    IMMDeviceCollection* col = nullptr;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) return out;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        IMMDevice* d = nullptr;
        if (FAILED(col->Item(i, &d))) continue;
        std::string name = "device " + std::to_string(i);
        IPropertyStore* ps = nullptr;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) name = narrow(v.pwszVal);
            PropVariantClear(&v);
            ps->Release();
        }
        out.push_back({name, d});
    }
    col->Release();
    return out;
}

class WasapiOutput : public AudioOutput {
public:
    WasapiOutput(size_t target) : AudioOutput(kRing, kBlock, target) {}
    ~WasapiOutput() override {
        close(false);
        if (client_) client_->Stop();
        release(render_); release(client_); release(device_); release(enum_);
        if (event_) CloseHandle(event_);
        if (com_) CoUninitialize();
    }
    bool open(const std::string& want, unsigned latency_ms, std::string* err) {
        auto fail = [&](const std::string& what, HRESULT hr) { if (err) *err = "WASAPI: " + what + ": " + hr_text(hr); return false; };
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_ = SUCCEEDED(hr);                       // S_FALSE = already initialised on this thread (still balanced)
        hr = CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL, kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&enum_));
        if (FAILED(hr)) return fail("no device enumerator", hr);
        std::string name;
        if (want.empty()) {
            hr = enum_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
            if (FAILED(hr)) return fail("no default output device", hr);
            for (auto& d : render_devices(enum_)) {     // only for the description
                LPWSTR a = nullptr, b = nullptr;
                if (SUCCEEDED(d.second->GetId(&a)) && SUCCEEDED(device_->GetId(&b)) && wcscmp(a, b) == 0) name = d.first;
                CoTaskMemFree(a); CoTaskMemFree(b);
                d.second->Release();
            }
        } else {
            std::string names;
            for (auto& d : render_devices(enum_)) {
                if (!device_ && lower_ascii(d.first).find(lower_ascii(want)) != std::string::npos) { device_ = d.second; name = d.first; continue; }
                names += "\n    " + d.first;
                d.second->Release();
            }
            if (!device_) { if (err) *err = "WASAPI: no output device matches '" + want + "'; the devices are:" + (names.empty() ? std::string(" (none)") : names); return false; }
        }
        hr = device_->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client_));
        if (FAILED(hr)) return fail("cannot open the device", hr);

        DWORD mask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        if (out_channels_ > 2) {
            // Several output pairs (--audio-outs): open the device with its own channel count and speaker layout, so
            // Windows passes the channels straight through instead of remixing them.
            WAVEFORMATEX* mix = nullptr;
            if (FAILED(hr = client_->GetMixFormat(&mix)) || !mix) return fail("GetMixFormat", hr);
            const unsigned dev_ch = mix->nChannels;
            DWORD dev_mask = 0;
            if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
                dev_mask = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix)->dwChannelMask;
            CoTaskMemFree(mix);
            if (dev_ch < out_channels_) {
                if (err) *err = "WASAPI: '" + (name.empty() ? std::string("the default output") : name) + "' has " +
                                std::to_string(dev_ch) + " output channels; --audio-outs needs " + std::to_string(out_channels_) +
                                ".  Some drivers show each output pair as its own device (e.g. line out and headphones): play to "
                                "both with --audio-also, e.g. --audio \"wasapi:<line out device>\" --audio-also "
                                "\"wasapi:<headphone device>\"; --audio wasapi:? lists the devices";
                return false;
            }
            out_channels_ = dev_ch;
            mask = dev_mask;
        }
        WAVEFORMATEXTENSIBLE f{};
        f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        f.Format.nChannels = WORD(out_channels_);
        f.Format.nSamplesPerSec = kRate;
        f.Format.wBitsPerSample = 16;
        f.Format.nBlockAlign = WORD(out_channels_ * 2);
        f.Format.nAvgBytesPerSec = kRate * f.Format.nBlockAlign;
        f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        f.Samples.wValidBitsPerSample = 16;
        f.dwChannelMask = mask;
        f.SubFormat = kSubtypePcm;
        // Half of the latency in the device buffer, the other half is the ring's target (as for PulseAudio).
        const REFERENCE_TIME buffer = REFERENCE_TIME(latency_ms) * 10000 / 2;
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 buffer, 0, reinterpret_cast<WAVEFORMATEX*>(&f), nullptr);
        if (FAILED(hr)) return fail(out_channels_ > 2 ? "cannot start a 44.1 kHz " + std::to_string(out_channels_) + "-channel stream"
                                                       : std::string("cannot start a 44.1 kHz stereo stream"), hr);
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_ || FAILED(hr = client_->SetEventHandle(event_))) return fail("SetEventHandle", hr);
        if (FAILED(hr = client_->GetBufferSize(&buffer_frames_))) return fail("GetBufferSize", hr);
        if (FAILED(hr = client_->GetService(kIidIAudioRenderClient, reinterpret_cast<void**>(&render_)))) return fail("no render client", hr);
        REFERENCE_TIME def = 0, min = 0;
        client_->GetDevicePeriod(&def, &min);
        char d[160];
        std::snprintf(d, sizeof d, " (WASAPI shared, buffer %.1f ms, device period %.1f ms)", buffer_frames_ * 1000.0 / kRate, def / 10000.0);
        desc_ = (name.empty() ? std::string("default output") : name) + d;
        if (out_channels_ > 2) desc_ += ", " + std::to_string(out_channels_) + " channels";
        if (FAILED(hr = client_->Start())) return fail("Start", hr);
        start();
        return true;
    }
protected:
    bool write(const int16_t* lr, size_t frames) override {
        if (!thread_com_) {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            thread_com_ = true;
            // Windows' multimedia scheduler (MMCSS) "Pro Audio" class: this thread is then not held up by ordinary
            // programs, as in audio software.  avrt.dll is loaded by name so a system without it still runs.
            if (HMODULE av = LoadLibraryW(L"avrt.dll")) {
                using set_t = HANDLE (WINAPI*)(LPCWSTR, LPDWORD);
                if (auto set = reinterpret_cast<set_t>(reinterpret_cast<void*>(GetProcAddress(av, "AvSetMmThreadCharacteristicsW")))) {
                    DWORD task = 0;
                    mmcss_ = set(L"Pro Audio", &task) != nullptr;
                }
            }
            if (!mmcss_) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        }
        while (frames) {
            UINT32 pad = 0;
            HRESULT hr = client_->GetCurrentPadding(&pad);
            if (FAILED(hr)) { error_ = "WASAPI: " + hr_text(hr); return false; }
            const size_t room = buffer_frames_ > pad ? buffer_frames_ - pad : 0;
            if (room == 0) {
                if (WaitForSingleObject(event_, 200) == WAIT_TIMEOUT && ++timeouts_ > 25) { error_ = "WASAPI: the device stopped taking audio"; return false; }
                continue;
            }
            timeouts_ = 0;
            const size_t n = std::min(room, frames);
            BYTE* dst = nullptr;
            if (FAILED(hr = render_->GetBuffer(UINT32(n), &dst))) { error_ = "WASAPI: " + hr_text(hr); return false; }
            std::memcpy(dst, widen(lr, n), n * 2 * out_channels_);
            render_->ReleaseBuffer(UINT32(n), 0);
            lr += n * 2;
            frames -= n;
        }
        return true;
    }
    void drain_device() override {
        for (int i = 0; i < 200; ++i) {
            UINT32 pad = 0;
            if (FAILED(client_->GetCurrentPadding(&pad)) || pad == 0) break;
            Sleep(5);
        }
    }
    double buffered_seconds() override {
        UINT32 pad = 0;
        return client_ && SUCCEEDED(client_->GetCurrentPadding(&pad)) ? double(pad) / kRate : 0;
    }
private:
    bool com_ = false, thread_com_ = false, mmcss_ = false;
    IMMDeviceEnumerator* enum_ = nullptr;
    IMMDevice* device_ = nullptr;
    IAudioClient* client_ = nullptr;
    IAudioRenderClient* render_ = nullptr;
    HANDLE event_ = nullptr;
    UINT32 buffer_frames_ = 0;
    int timeouts_ = 0;
};
#endif
}  // namespace

std::vector<std::pair<std::string, std::string>> AudioOutput::devices() {
    std::vector<std::pair<std::string, std::string>> out;
#ifdef RS7K_WASAPI
    out.push_back({"wasapi", "Default output (WASAPI)"});
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en)))) {
        for (auto& d : render_devices(en)) { out.push_back({"wasapi:" + d.first, d.first}); d.second->Release(); }
        en->Release();
    }
    if (SUCCEEDED(co)) CoUninitialize();
#endif
#ifdef RS7K_COREAUDIO
    out.push_back({"coreaudio", "Default output (CoreAudio)"});
#endif
#if defined(RS7K_POSIX) && !defined(__APPLE__)
    {
    out.push_back({"pulse", "Default output (PulseAudio)"});
    if (FILE* p = popen("pactl list short sinks 2>/dev/null", "r")) {            // index, name, driver, ...
        char line[512];
        while (std::fgets(line, sizeof line, p)) {
            std::istringstream ss(line);
            std::string idx, name;
            if (ss >> idx >> name) out.push_back({"pulse:" + name, name});
        }
        pclose(p);
    }
    }
#endif
    out.push_back({"null", "No device (paced by the wall clock)"});
    return out;
}

std::unique_ptr<AudioOutput> AudioOutput::open(const std::string& spec, unsigned latency_ms, std::string* err, unsigned pairs) {
    latency_ms = std::max(20u, std::min(2000u, latency_ms));
    pairs = pairs ? pairs : 1u;
    auto outs = [pairs](AudioOutput* o) { o->pairs_ = pairs; o->out_channels_ = channels_for(pairs); };
    const size_t target = std::max<size_t>(kBlock, size_t(latency_ms) * kRate / 2000);   // half the latency in the ring
    if (spec == "null") {
        std::unique_ptr<NullOutput> o(new NullOutput(target));
        outs(o.get());
        o->open();
        return o;
    }
#ifdef RS7K_POSIX
    if (spec == "pulse" || spec.rfind("pulse:", 0) == 0) {
        std::unique_ptr<PulseOutput> o(new PulseOutput(target));
        outs(o.get());
        if (!o->open(spec.size() > 6 ? spec.substr(6) : std::string(), latency_ms, err)) return nullptr;
        return o;
    }
    if (spec.rfind("cmd:", 0) == 0 && spec.size() > 4) {
        std::unique_ptr<CommandOutput> o(new CommandOutput(target));
        outs(o.get());
        if (!o->open(spec.substr(4), latency_ms, err)) return nullptr;
        return o;
    }
#endif
#ifdef RS7K_COREAUDIO
    if (spec == "coreaudio" || spec.rfind("coreaudio:", 0) == 0 || spec == "default") {
        std::unique_ptr<CoreAudioOutput> o(new CoreAudioOutput(target));
        outs(o.get());
        if (!o->open(spec.rfind("coreaudio:", 0) == 0 ? spec.substr(10) : std::string(), latency_ms, err)) return nullptr;
        return o;
    }
#endif
#ifdef RS7K_WASAPI
    if (spec == "wasapi" || spec.rfind("wasapi:", 0) == 0 || spec == "default") {
        std::unique_ptr<WasapiOutput> o(new WasapiOutput(target));
        outs(o.get());
        if (!o->open(spec.rfind("wasapi:", 0) == 0 ? spec.substr(7) : std::string(), latency_ms, err)) return nullptr;
        return o;
    }
    if (err) *err = "unknown audio device '" + spec + "' (on Windows use wasapi, wasapi:NAME or null)";
    return nullptr;
#endif
    if (spec.rfind("wasapi", 0) == 0) {
        if (err) *err = "'" + spec + "' is the Windows build's output (rs7000_boot.exe, README_WINDOWS.md); this Linux build "
                        "(also under WSL2) has pulse, pulse:SINK, cmd:COMMAND and null";
        return nullptr;
    }
#ifdef RS7K_COREAUDIO
    if (err) *err = "unknown audio device '" + spec + "' (on macOS use coreaudio, coreaudio:NAME, cmd:COMMAND or null)";
#else
    if (err) *err = "unknown audio device '" + spec + "' (use pulse, pulse:SINK, cmd:COMMAND or null)";
#endif
    return nullptr;
}

void use_fine_timer() {
#if defined(_WIN32)
    static bool done = false;
    if (done) return;
    done = true;
    if (timeBeginPeriod(1) == TIMERR_NOERROR) std::atexit([] { timeEndPeriod(1); });
#endif
}

// ---------------------------------------------------------------------------------------------- pacer
void RealtimePacer::reset(double emulated_s) {
    t0_ = clk::now();
    e0_ = emulated_s;
    started_ = true;
}

double RealtimePacer::wait(double emulated_s) {
    if (!started_) { reset(emulated_s); return 0; }
    const auto now = clk::now();
    const double wall = std::chrono::duration<double>(now - t0_).count();
    const double ahead = (emulated_s - e0_) - wall;
    if (ahead > lead_ + 0.005) {                          // 5 ms of hysteresis: fewer, longer sleeps
        const double s = ahead - lead_;
        std::this_thread::sleep_for(std::chrono::duration<double>(s));
        return s;
    }
    if (-ahead > max_behind_) { t0_ = now; e0_ = emulated_s; ++slips_; }
    return 0;
}

}  // namespace rs7000swp
