// Host MIDI ports (include/rs7000lcd/midi_ports.hpp).
#include "rs7000lcd/midi_ports.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>
#include <fstream>
#endif

namespace rs7000lcd {

namespace {
std::string lower(std::string s) { for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }
unsigned data_bytes(uint8_t status) {
    switch (status & 0xF0) {
    case 0xC0: case 0xD0: return 1;
    case 0xF0: return status == 0xF2 ? 2 : (status == 0xF1 || status == 0xF3) ? 1 : 0;
    default: return 2;
    }
}
// Splits a byte stream into whole messages (running status written out, real-time bytes on their own).
struct Assembler {
    std::vector<uint8_t> msg; unsigned need = 0; uint8_t running = 0; bool sysex = false;
    template <class F> void feed(uint8_t b, F&& out) {
        if (b >= 0xF8) { out(&b, 1); return; }
        if (sysex) {
            msg.push_back(b);
            if (b == 0xF7) { out(msg.data(), msg.size()); msg.clear(); sysex = false; return; }
            if (!(b & 0x80)) { if (msg.size() > 65536) { msg.clear(); sysex = false; } return; }
            msg.pop_back(); msg.clear(); sysex = false;                 // a status byte ends a broken SysEx
        }
        if (b == 0xF0) { msg.assign(1, b); sysex = true; running = 0; return; }
        if (b & 0x80) {
            msg.assign(1, b); need = data_bytes(b); running = b < 0xF0 ? b : 0;
            if (!need) { out(msg.data(), 1); msg.clear(); }
            return;
        }
        if (msg.empty()) { if (!running) return; msg.assign(1, running); need = data_bytes(running); }
        msg.push_back(b);
        if (--need == 0) { out(msg.data(), msg.size()); msg.clear(); }
    }
};
}  // namespace

std::vector<std::vector<uint8_t>> MidiPorts::split_messages(const std::vector<uint8_t>& bytes) {
    std::vector<std::vector<uint8_t>> out;
    Assembler a;
    for (uint8_t b : bytes) a.feed(b, [&](const uint8_t* m, size_t n) { out.emplace_back(m, m + n); });
    return out;
}

int MidiPorts::pick(const std::vector<std::string>& names, const std::string& want) {
    if (want.empty()) return -1;
    char* end = nullptr;
    const long n = std::strtol(want.c_str(), &end, 10);
    if (end && *end == 0 && n >= 0 && size_t(n) < names.size()) return int(n);
    for (size_t i = 0; i < names.size(); ++i) if (lower(names[i]) == lower(want)) return int(i);
    for (size_t i = 0; i < names.size(); ++i) if (lower(names[i]).find(lower(want)) != std::string::npos) return int(i);
    return -1;
}

#if defined(_WIN32)
// ================================================================================================ Windows (WinMM)
struct MidiPorts::Impl {
    HMIDIIN in = nullptr;
    HMIDIOUT out[2] = {nullptr, nullptr};
    std::mutex m, om;                                       // om: the outputs (send() and close_output() on different threads)
    std::vector<uint8_t> rx;
    MIDIHDR sysex_hdr[4] = {};
    char sysex_buf[4][4096] = {};
    Assembler asmb[2];

    static void CALLBACK in_cb(HMIDIIN, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR) {
        Impl* self = reinterpret_cast<Impl*>(inst);
        if (msg == MIM_DATA) {
            const uint8_t st = uint8_t(p1 & 0xFF);
            const unsigned n = st >= 0xF8 ? 0 : data_bytes(st);
            std::lock_guard<std::mutex> g(self->m);
            self->rx.push_back(st);
            if (n >= 1) self->rx.push_back(uint8_t((p1 >> 8) & 0x7F));
            if (n >= 2) self->rx.push_back(uint8_t((p1 >> 16) & 0x7F));
        } else if (msg == MIM_LONGDATA) {
            MIDIHDR* h = reinterpret_cast<MIDIHDR*>(p1);
            std::lock_guard<std::mutex> g(self->m);
            self->rx.insert(self->rx.end(), h->lpData, h->lpData + h->dwBytesRecorded);
            h->dwUser = 1;                                      // handed back to the device in take_input()
        }
    }
    void requeue() {
        for (auto& h : sysex_hdr)
            if (h.dwUser == 1 && in) { h.dwUser = 0; h.dwBytesRecorded = 0; midiInAddBuffer(in, &h, sizeof h); }
    }
    void send_msg(unsigned port, const uint8_t* b, size_t n) {
        HMIDIOUT o = out[port];
        if (!o) return;
        if (b[0] != 0xF0) {
            DWORD w = b[0];
            if (n > 1) w |= DWORD(b[1]) << 8;
            if (n > 2) w |= DWORD(b[2]) << 16;
            midiOutShortMsg(o, w);
            return;
        }
        MIDIHDR h = {};
        std::vector<char> data(b, b + n);
        h.lpData = data.data(); h.dwBufferLength = DWORD(n);
        if (midiOutPrepareHeader(o, &h, sizeof h) != MMSYSERR_NOERROR) return;
        if (midiOutLongMsg(o, &h, sizeof h) == MMSYSERR_NOERROR)
            for (int i = 0; i < 2000 && !(h.dwFlags & MHDR_DONE); ++i) Sleep(1);   // SysEx is rare: wait for it here
        midiOutUnprepareHeader(o, &h, sizeof h);
    }
};

std::vector<std::string> MidiPorts::list_inputs() {
    std::vector<std::string> v;
    for (UINT i = 0, n = midiInGetNumDevs(); i < n; ++i) { MIDIINCAPSA c = {}; v.push_back(midiInGetDevCapsA(i, &c, sizeof c) == MMSYSERR_NOERROR ? c.szPname : "?"); }
    return v;
}
std::vector<std::string> MidiPorts::list_outputs() {
    std::vector<std::string> v;
    for (UINT i = 0, n = midiOutGetNumDevs(); i < n; ++i) { MIDIOUTCAPSA c = {}; v.push_back(midiOutGetDevCapsA(i, &c, sizeof c) == MMSYSERR_NOERROR ? c.szPname : "?"); }
    return v;
}
MidiPorts::MidiPorts() : impl_(new Impl) {}
MidiPorts::~MidiPorts() { close_input(); close_output(0); close_output(1); }
void MidiPorts::close_input() {
    if (impl_->in) {
        midiInStop(impl_->in); midiInReset(impl_->in);
        for (auto& h : impl_->sysex_hdr) { midiInUnprepareHeader(impl_->in, &h, sizeof h); h = MIDIHDR{}; }
        midiInClose(impl_->in);
        impl_->in = nullptr;
    }
    std::lock_guard<std::mutex> g(impl_->m);
    impl_->rx.clear();
    in_name_.clear();
}
void MidiPorts::close_output(unsigned port) {
    port &= 1;
    std::lock_guard<std::mutex> g(impl_->om);
    if (impl_->out[port]) { midiOutReset(impl_->out[port]); midiOutClose(impl_->out[port]); impl_->out[port] = nullptr; }
    out_name_[port].clear();
}
bool MidiPorts::open_input(const std::string& want, std::string* err) {
    const auto names = list_inputs();
    const int i = pick(names, want);
    if (i < 0) { if (err) *err = "no MIDI input matches '" + want + "'"; return false; }
    if (midiInOpen(&impl_->in, UINT(i), DWORD_PTR(&Impl::in_cb), DWORD_PTR(impl_.get()), CALLBACK_FUNCTION) != MMSYSERR_NOERROR) {
        impl_->in = nullptr;
        if (err) *err = "cannot open MIDI input '" + names[size_t(i)] + "' (in use by another program?)";
        return false;
    }
    for (int k = 0; k < 4; ++k) {
        MIDIHDR& h = impl_->sysex_hdr[k];
        h.lpData = impl_->sysex_buf[k]; h.dwBufferLength = sizeof impl_->sysex_buf[k];
        midiInPrepareHeader(impl_->in, &h, sizeof h);
        midiInAddBuffer(impl_->in, &h, sizeof h);
    }
    midiInStart(impl_->in);
    in_name_ = names[size_t(i)];
    return true;
}
bool MidiPorts::open_output(unsigned port, const std::string& want, std::string* err) {
    port &= 1;
    const auto names = list_outputs();
    const int i = pick(names, want);
    if (i < 0) { if (err) *err = "no MIDI output matches '" + want + "'"; return false; }
    std::lock_guard<std::mutex> g(impl_->om);
    if (midiOutOpen(&impl_->out[port], UINT(i), 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        impl_->out[port] = nullptr;
        if (err) *err = "cannot open MIDI output '" + names[size_t(i)] + "' (in use by another program?)";
        return false;
    }
    out_name_[port] = names[size_t(i)];
    return true;
}
std::vector<uint8_t> MidiPorts::take_input() {
    std::vector<uint8_t> v;
    { std::lock_guard<std::mutex> g(impl_->m); v.swap(impl_->rx); }
    impl_->requeue();
    return v;
}
void MidiPorts::send(unsigned port, uint8_t byte) {
    port &= 1;
    std::lock_guard<std::mutex> g(impl_->om);
    if (!impl_->out[port]) return;
    impl_->asmb[port].feed(byte, [&](const uint8_t* b, size_t n) { impl_->send_msg(port, b, n); });
}

#else
// ================================================================================================ Linux (ALSA raw MIDI)
struct MidiPorts::Impl {
    int in = -1, out[2] = {-1, -1};
    std::mutex om;                                          // the outputs (send() and close_output() on different threads)
};
namespace {
struct Dev { std::string path, name; };
std::vector<Dev> raw_devices() {
    std::vector<Dev> v;
    DIR* d = opendir("/dev/snd");
    if (!d) return v;
    while (dirent* e = readdir(d)) {
        int card = -1, dev = -1;
        if (std::sscanf(e->d_name, "midiC%dD%d", &card, &dev) != 2) continue;
        std::string name;
        std::ifstream f("/proc/asound/card" + std::to_string(card) + "/id");
        std::getline(f, name);
        v.push_back({std::string("/dev/snd/") + e->d_name, (name.empty() ? "card " + std::to_string(card) : name) + " (" + e->d_name + ")"});
    }
    closedir(d);
    std::sort(v.begin(), v.end(), [](const Dev& a, const Dev& b) { return a.path < b.path; });
    return v;
}
std::vector<std::string> names_of(const std::vector<Dev>& v) { std::vector<std::string> n; for (auto& d : v) n.push_back(d.name); return n; }
}  // namespace
std::vector<std::string> MidiPorts::list_inputs() { return names_of(raw_devices()); }
std::vector<std::string> MidiPorts::list_outputs() { return names_of(raw_devices()); }
MidiPorts::MidiPorts() : impl_(new Impl) {}
MidiPorts::~MidiPorts() { close_input(); close_output(0); close_output(1); }
void MidiPorts::close_input() { if (impl_->in >= 0) ::close(impl_->in); impl_->in = -1; in_name_.clear(); }
void MidiPorts::close_output(unsigned port) {
    port &= 1;
    std::lock_guard<std::mutex> g(impl_->om);
    if (impl_->out[port] >= 0) ::close(impl_->out[port]);
    impl_->out[port] = -1;
    out_name_[port].clear();
}
bool MidiPorts::open_input(const std::string& want, std::string* err) {
    const auto devs = raw_devices();
    const int i = pick(names_of(devs), want);
    const std::string path = i >= 0 ? devs[size_t(i)].path : want.rfind("/dev/", 0) == 0 ? want : std::string();
    if (path.empty()) { if (err) *err = "no MIDI input matches '" + want + "'"; return false; }
    impl_->in = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);
    if (impl_->in < 0) { if (err) *err = "cannot open " + path; return false; }
    in_name_ = i >= 0 ? devs[size_t(i)].name : path;
    return true;
}
bool MidiPorts::open_output(unsigned port, const std::string& want, std::string* err) {
    port &= 1;
    const auto devs = raw_devices();
    const int i = pick(names_of(devs), want);
    const std::string path = i >= 0 ? devs[size_t(i)].path : want.rfind("/dev/", 0) == 0 ? want : std::string();
    if (path.empty()) { if (err) *err = "no MIDI output matches '" + want + "'"; return false; }
    std::lock_guard<std::mutex> g(impl_->om);
    impl_->out[port] = ::open(path.c_str(), O_WRONLY);
    if (impl_->out[port] < 0) { if (err) *err = "cannot open " + path; return false; }
    out_name_[port] = i >= 0 ? devs[size_t(i)].name : path;
    return true;
}
std::vector<uint8_t> MidiPorts::take_input() {
    std::vector<uint8_t> v;
    if (impl_->in < 0) return v;
    uint8_t b[512];
    for (;;) { const ssize_t n = ::read(impl_->in, b, sizeof b); if (n <= 0) break; v.insert(v.end(), b, b + n); }
    return v;
}
void MidiPorts::send(unsigned port, uint8_t byte) {
    std::lock_guard<std::mutex> g(impl_->om);
    const int fd = impl_->out[port & 1];
    if (fd >= 0) { const ssize_t r = ::write(fd, &byte, 1); (void)r; }
}
#endif

}  // namespace rs7000lcd
