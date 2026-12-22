// Host MIDI ports for the emulated MIDI IN / OUT A / OUT B (rs7000_boot --midi-in-port / --midi-out-a-port /
// --midi-out-b-port, --midi-list).  Windows: the system's MIDI devices (WinMM).  Linux: ALSA raw MIDI devices
// (/dev/snd/midiC<card>D<device>), no library needed.  A port is chosen by its number in --midi-list or by part of
// its name (case-insensitive).
//
// Input arrives on the system's thread (Windows) or is read without blocking (Linux); take_input() hands it to the
// emulation thread.  Output goes out as soon as a message is complete (Windows needs whole messages; Linux gets the
// bytes as they come).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rs7000lcd {

class MidiPorts {
public:
    MidiPorts();
    ~MidiPorts();
    MidiPorts(const MidiPorts&) = delete;
    MidiPorts& operator=(const MidiPorts&) = delete;

    static std::vector<std::string> list_inputs();
    static std::vector<std::string> list_outputs();

    bool open_input(const std::string& want, std::string* err);
    bool open_output(unsigned port, const std::string& want, std::string* err);   // port 0 = OUT A, 1 = OUT B
    // Close a port again (the emulator setup switches ports while the emulator runs; open_* after close_* reopens).
    void close_input();
    void close_output(unsigned port);

    std::vector<uint8_t> take_input();              // emulation thread: bytes received since the last call
    void send(unsigned port, uint8_t byte);          // a byte the OS sent on OUT A (0) / OUT B (1)

    const std::string& input_name() const { return in_name_; }
    const std::string& output_name(unsigned port) const { return out_name_[port & 1]; }
    bool any() const { return !in_name_.empty() || !out_name_[0].empty() || !out_name_[1].empty(); }

    // Chooses a port from a list: a number (index) or a case-insensitive part of the name; -1 if none matches.
    static int pick(const std::vector<std::string>& names, const std::string& want);
    // The whole messages in a byte stream, as sent to a Windows port (running status written out; for tests).
    static std::vector<std::vector<uint8_t>> split_messages(const std::vector<uint8_t>& bytes);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string in_name_, out_name_[2];
};

}  // namespace rs7000lcd
