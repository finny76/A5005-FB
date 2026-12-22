// aseries_vst3_host: loads A-Series.vst3 as a host would and plays it without a sound card (a test: README_Technical.md, "Play it in a DAW").
//
//   aseries_vst3_host PLUGIN.vst3 OUT.wav [seconds=20] [rate=48000] [block=480] [wait=30] [firmware folder] [options]
//
// With a firmware folder it first writes it into the shared A-Series.settings (as Setup would), so the plug-in boots; options
// is a comma list: a4000 (the machine), noturbo (boot in real time, the boot heard through processBlock), noload (disks read in
// real time).
// It waits `wait` seconds (wall time) calling processBlock so the plug-in can boot, renders `seconds` of audio to OUT.wav
// with notes on MIDI channel 1 from 4 s on (ASERIES_HOLD: seconds each is held; ASERIES_RT: rendered in real time), prints the MIDI
// the plug-in sent back, then saves the state, loads it into a
// second instance and prints the sizes.  It also opens the editor once (ASERIES_SHOW seconds, the host's audio thread running in real
// time meanwhile; ASERIES_SHOW_WAV=FILE keeps what it played, to look for holes in a note held on the panel).
// ASERIES_MULTI_OUT=1: Multiple Audio Out (Settings) on in the settings first, every output bus on, and OUT.wav gets all of them
// (main L/R, AS1..AS6, DIGITAL L/R, ASSIGNABLE OUT L/R: 12 channels).  ASERIES_SYSEX=HEX: SysEx sent at 1 s of the render (before the notes).
// ASERIES_LATENCY=N: instead of the 8 notes, N note-ons (C4, 120 ms) from 4 s on, 150-450 ms apart, each at a random sample of its block;
// prints, per note, its place in the block and the time from the event to the first output sample past 1% of the note's peak (negative:
// it sounded before its event), then the spread (needs something that sounds on a note: a program, e.g. made with ASERIES_SYSEX).
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: aseries_vst3_host PLUGIN.vst3 OUT.wav [seconds] [rate] [block] [wait] [firmware folder] [a4000,noturbo]\n"); return 2; }
    juce::ScopedJuceInitialiser_GUI init;
    const double seconds = argc > 3 ? std::atof(argv[3]) : 20, rate = argc > 4 ? std::atof(argv[4]) : 48000;
    const int block = argc > 5 ? std::atoi(argv[5]) : 480;
    const double wait = argc > 6 ? std::atof(argv[6]) : 30;
    const bool multi = std::getenv("ASERIES_MULTI_OUT") != nullptr;
    {   // the setting a new instance starts from (off unless asked, so a stereo run after a multi-out run is stereo)
        juce::PropertiesFile::Options o;
        o.applicationName = "A-Series"; o.filenameSuffix = "settings"; o.folderName = "A-Series"; o.osxLibrarySubFolder = "Application Support";
        juce::PropertiesFile pf(o);
        pf.setValue("multi_out", multi);
        pf.saveIfNeeded();
    }
    if (argc > 7) {
        juce::PropertiesFile::Options o;
        o.applicationName = "A-Series";
        o.filenameSuffix = "settings";
        o.folderName = "A-Series";
        o.osxLibrarySubFolder = "Application Support";
        juce::PropertiesFile pf(o);
        pf.setValue("fw_folder", juce::File::getCurrentWorkingDirectory().getChildFile(argv[7]).getFullPathName());
        const juce::StringArray opts = juce::StringArray::fromTokens(argc > 8 ? argv[8] : "", ",", "");
        pf.setValue("a5000", !opts.contains("a4000"));
        pf.setValue("turbo_boot", !opts.contains("noturbo"));
        pf.setValue("fast_load", !opts.contains("noload"));
        if (const char* b = std::getenv("ASERIES_BROWSE")) pf.setValue("library", juce::String(b));   // the file browser's library folder
        pf.saveIfNeeded();
        std::printf("settings: %s\n", pf.getFile().getFullPathName().toRawUTF8());
    }

    juce::VST3PluginFormat fmt;
    juce::OwnedArray<juce::PluginDescription> descs;
    fmt.findAllTypesForFile(descs, juce::String(argv[1]));
    if (descs.isEmpty()) { std::fprintf(stderr, "no plug-in found in %s\n", argv[1]); return 1; }
    const auto& d = *descs[0];
    std::printf("plug-in: %s by %s, %s, instrument %d, inputs %d outputs %d\n", d.name.toRawUTF8(), d.manufacturerName.toRawUTF8(),
                d.pluginFormatName.toRawUTF8(), d.isInstrument ? 1 : 0, d.numInputChannels, d.numOutputChannels);
    juce::String err;
    std::unique_ptr<juce::AudioPluginInstance> p = fmt.createInstanceFromDescription(d, rate, block, err);
    if (!p) { std::fprintf(stderr, "cannot create: %s\n", err.toRawUTF8()); return 1; }
    if (multi) p->enableAllBuses();
    const double ain_hz = std::getenv("ASERIES_AUDIO_IN") ? std::atof(std::getenv("ASERIES_AUDIO_IN")) : 0;
    const int nch = multi ? p->getTotalNumOutputChannels() : 2;
    long ain_n = 0;
    auto fill_in = [&](juce::AudioBuffer<float>& b) {              // (the input and the output share the buffer: filled before each block)
        if (ain_hz <= 0) return;
        for (int i = 0; i < b.getNumSamples(); ++i, ++ain_n) {
            const float v = 0.5f * float(std::sin(6.283185307179586 * ain_hz * double(ain_n) / rate));
            for (int c = 0; c < std::min(2, b.getNumChannels()); ++c) b.setSample(c, i, v);
        }
    };
    // ASERIES_AUDIO_IN=HZ: the plug-in's audio input on, a sine of that frequency (half of full scale) in it
    if (ain_hz > 0) { if (p->getBusCount(true) < 1 || !p->getBus(true, 0)->enable(true)) { std::fprintf(stderr, "the plug-in has no audio input\n"); return 1; } }
    else if (!multi) p->setPlayConfigDetails(0, 2, rate, block);
    p->prepareToPlay(rate, block);
    std::printf("output buses %d, channels %d:", p->getBusCount(false), p->getTotalNumOutputChannels());
    for (int b = 0; b < p->getBusCount(false); ++b)
        std::printf(" [%s %d%s]", p->getBus(false, b)->getName().toRawUTF8(), p->getBus(false, b)->getNumberOfChannels(),
                    p->getBus(false, b)->isEnabled() ? "" : " off");
    std::printf("\n");
    std::printf("accepts midi %d, produces midi %d, latency %d\n", p->acceptsMidi() ? 1 : 0, p->producesMidi() ? 1 : 0, p->getLatencySamples());

    juce::AudioBuffer<float> buf(nch, block);
    juce::MidiBuffer midi;
    const auto t0 = std::chrono::steady_clock::now();
    auto wall = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    const long per_wait = long(wait * rate / block);
    for (long n = 0; n < per_wait && wall() < wait * 4; ++n) {     // booting, in real time or faster: silence meanwhile
        midi.clear();
        buf.clear();
        p->processBlock(buf, midi);
        if ((n & 15) == 0) juce::MessageManager::getInstance()->runDispatchLoopUntil(1);
        const double ahead = double(n) * block / rate - wall();
        if (ahead > 0.01) std::this_thread::sleep_for(std::chrono::milliseconds(int(ahead * 1000)));
    }
    std::printf("booted for %.1f s\n", wall());

    juce::File f = juce::File::getCurrentWorkingDirectory().getChildFile(argv[2]);
    if (auto* ed = p->createEditorIfNeeded()) {                    // the editor in a window, as a host shows it, for
        if (const char* sc = std::getenv("ASERIES_SCALE")) ed->setScaleFactor(float(std::atof(sc)));   // a host's display scaling
        std::printf("editor: %d x %d\n", ed->getWidth(), ed->getHeight());   // ASERIES_SHOW seconds (to take a picture of the screen)
        juce::DocumentWindow w("A-Series", juce::Colours::black, 0, true);
        w.setUsingNativeTitleBar(false);
        w.setTitleBarHeight(0);
        w.setContentNonOwned(ed, true);
        w.setTopLeftPosition(0, 0);
        w.setVisible(true);
        const double show = std::getenv("ASERIES_SHOW") ? std::atof(std::getenv("ASERIES_SHOW")) : 0.3;
        // as a host runs: blocks on an audio thread in real time, the messages (the editor) on this one
        std::atomic<bool> stop{false};
        double peak_shown = 0;
        std::vector<float> rec;                                    // ASERIES_SHOW_WAV: what played meanwhile (left), to a WAV
        const bool keep = std::getenv("ASERIES_SHOW_WAV") != nullptr;
        std::thread audio([&] {
            juce::AudioBuffer<float> ab(2, block);
            juce::MidiBuffer am;
            const double t_show = wall();
            for (long n = 0; !stop; ++n) {
                am.clear();
                ab.clear();
                p->processBlock(ab, am);
                peak_shown = std::max(peak_shown, double(ab.getMagnitude(0, block)));
                if (keep) rec.insert(rec.end(), ab.getReadPointer(0), ab.getReadPointer(0) + block);
                const double ahead = double(n) * block / rate - (wall() - t_show);
                if (ahead > 0.002) std::this_thread::sleep_for(std::chrono::microseconds(int(ahead * 1e6)));
            }
        });
        juce::MessageManager::getInstance()->runDispatchLoopUntil(int(show * 1000));
        stop = true;
        audio.join();
        std::printf("while the editor showed: peak %.3f\n", peak_shown);
        if (keep) {
            juce::File sf = juce::File::getCurrentWorkingDirectory().getChildFile(std::getenv("ASERIES_SHOW_WAV"));
            sf.deleteFile();
            juce::AudioBuffer<float> sb(1, int(rec.size()));
            sb.copyFrom(0, 0, rec.data(), int(rec.size()));
            juce::WavAudioFormat wv;
            if (auto* os = sf.createOutputStream().release()) {
                std::unique_ptr<juce::AudioFormatWriter> w(wv.createWriterFor(os, rate, 1, 16, {}, 0));
                if (w) w->writeFromAudioSampleBuffer(sb, 0, sb.getNumSamples());
            }
        }
        w.clearContentComponent();
        delete ed;
    }

    juce::AudioBuffer<float> out(nch, int(seconds * rate) + block);
    std::vector<double> peaks(size_t(nch), 0.0);
    juce::MemoryBlock sysex;
    if (const char* h = std::getenv("ASERIES_SYSEX")) sysex.loadFromHexString(h);
    const int total = int(seconds * rate);
    int midi_out = 0;
    std::string seen;
    const double t_render = wall();
    double peak = 0;
    const bool rt = std::getenv("ASERIES_RT") != nullptr;              // in real time, as a host's audio thread (the keeper runs beside)
    const double hold = std::getenv("ASERIES_HOLD") ? std::atof(std::getenv("ASERIES_HOLD")) : 0.45;   // how long each note is held
    const int lat_n = std::getenv("ASERIES_LATENCY") ? std::atoi(std::getenv("ASERIES_LATENCY")) : 0;
    std::vector<int> lat_on;                                       // ASERIES_LATENCY: the note-ons' sample positions
    {
        uint32_t rnd = 12345;
        double t = 4.0;
        for (int k = 0; k < lat_n; k++) {
            rnd = rnd * 1103515245u + 12345u;
            const int at = int(t * rate);
            if (at + int(0.13 * rate) >= total) break;
            lat_on.push_back(at);
            t += 0.15 + 0.3 * double((rnd >> 8) & 0xFFFF) / 65536.0;
        }
    }
    for (int pos = 0; pos < total; pos += block) {
        if (rt) {
            const double ahead = double(pos) / rate - (wall() - t_render);
            if (ahead > 0.002) std::this_thread::sleep_for(std::chrono::microseconds(int(ahead * 1e6)));
        }
        midi.clear();
        const int sx = int(1.0 * rate);
        if (sysex.getSize() && sx >= pos && sx < pos + block) {        // one or more F0..F7 messages
            const uint8_t* d8 = (const uint8_t*)sysex.getData();
            for (size_t i = 0; i < sysex.getSize();) {
                size_t j = i;
                while (j < sysex.getSize() && d8[j] != 0xF7) ++j;
                midi.addEvent(juce::MidiMessage(d8 + i, int(std::min(j + 1, sysex.getSize()) - i)), sx - pos);
                i = j + 1;
            }
        }
        for (int on : lat_on) {
            const int off = on + int(0.12 * rate);
            if (on >= pos && on < pos + block) midi.addEvent(juce::MidiMessage::noteOn(1, 60, uint8_t(100)), on - pos);
            if (off >= pos && off < pos + block) midi.addEvent(juce::MidiMessage::noteOff(1, 60), off - pos);
        }
        for (int k = 0; k < 8 && !lat_n; ++k) {                    // C3 E3 G3 C4 twice, from 4 s on
            static const int notes[] = {48, 52, 55, 60, 48, 52, 55, 60};
            const int on = int((4.0 + k * (hold + 0.15)) * rate), off = on + int(hold * rate);
            if (on >= pos && on < pos + block) midi.addEvent(juce::MidiMessage::noteOn(1, notes[k], uint8_t(100)), on - pos);
            if (off >= pos && off < pos + block) midi.addEvent(juce::MidiMessage::noteOff(1, notes[k]), off - pos);
        }
        buf.clear();
        fill_in(buf);
        p->processBlock(buf, midi);
        for (const auto m : midi) {
            ++midi_out;
            if (seen.size() < 600) { seen += m.getMessage().getDescription().toStdString(); seen += " | "; }
        }
        for (int c = 0; c < nch; ++c) {
            out.copyFrom(c, pos, buf, c, 0, std::min(block, total - pos));
            peaks[size_t(c)] = std::max(peaks[size_t(c)], double(buf.getMagnitude(c, 0, block)));
        }
        peak = std::max(peak, double(buf.getMagnitude(0, block)));
    }
    const double took = wall() - t_render;
    std::printf("rendered %.1f s in %.1f s (%.2fx real time), peak %.3f, MIDI out %d: %s\n", seconds, took, seconds / took, peak, midi_out, seen.c_str());

    f.deleteFile();
    juce::WavAudioFormat wav;
    if (auto* os = f.createOutputStream().release()) {
        std::unique_ptr<juce::AudioFormatWriter> w(wav.createWriterFor(os, rate, unsigned(nch), 16, {}, 0));
        if (w) w->writeFromAudioSampleBuffer(out, 0, total);
    }

    if (!lat_on.empty()) {                                         // ASERIES_LATENCY: the event -> the first sample past 1% of the peak
        std::vector<double> v;
        auto lvl = [&](int f) { return f < 0 || f >= total ? 0.f : std::max(std::fabs(out.getSample(0, f)), std::fabs(out.getSample(1, f))); };
        std::printf("latency: block %d at %.0f Hz; per note: place in its block / ms to sound\n", block, rate);
        for (int on : lat_on) {
            float base = 0, pk = 0;                                // (from a block before the event: a note can sound early)
            const int from = on - block;
            for (int f = from - 400; f < from; f++) base = std::max(base, lvl(f));
            for (int f = from; f < on + int(0.1 * rate); f++) pk = std::max(pk, lvl(f));
            const float thr = base + std::max(2e-4f, (pk - base) / 100);
            int hit = -1;
            for (int f = from; f < on + int(0.1 * rate); f++) if (lvl(f) > thr) { hit = f; break; }
            if (hit >= 0) v.push_back((hit - on) * 1000.0 / rate);
            if (v.size() <= 12) std::printf("  %4d / %s\n", on % block, hit >= 0 ? juce::String((hit - on) * 1000.0 / rate, 2).toRawUTF8() : "none");
        }
        if (!v.empty()) {
            std::vector<double> s = v;
            std::sort(s.begin(), s.end());
            double sum = 0, sq = 0;
            for (double x : s) { sum += x; sq += x * x; }
            const double mean = sum / double(s.size()), sd = std::sqrt(std::max(0.0, sq / double(s.size()) - mean * mean));
            std::printf("latency: %zu of %zu notes heard: min %.2f median %.2f mean %.2f max %.2f ms; jitter sd %.2f, p95-p5 %.2f, max-min %.2f ms (one block = %.2f ms)\n",
                        s.size(), lat_on.size(), s.front(), s[s.size() / 2], mean, s.back(), sd, s[s.size() * 95 / 100] - s[s.size() * 5 / 100],
                        s.back() - s.front(), block * 1000.0 / rate);
        }
    }
    std::printf("channel peaks:");
    for (double v : peaks) std::printf(" %.3f", v);
    std::printf("\n");
    if (multi) { p->releaseResources(); p.reset(); return 0; }   // (the state tests below are for the stereo run)
    juce::MemoryBlock state;
    p->getStateInformation(state);
    std::printf("state: %zu bytes\n", state.getSize());
    p->releaseResources();
    std::unique_ptr<juce::AudioPluginInstance> q = fmt.createInstanceFromDescription(d, rate, block, err);
    if (q) {
        q->setStateInformation(state.getData(), int(state.getSize()));
        juce::MemoryBlock s2;
        q->getStateInformation(s2);
        std::printf("second instance: state %zu bytes after loading\n", s2.getSize());
    }
    q.reset();
    p.reset();
    return 0;
}
