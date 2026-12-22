// aseries_clap_host: loads A-Series.clap as a CLAP host would, with nothing of JUCE (only the CLAP headers), and checks what a
// host relies on (from RS7007's tests/clap_host.cpp).  The firmware: the folder in the shared A-Series.settings.
//
//   aseries_clap_host A-Series.clap [seconds=40]
//
// Checks: the entry and the factory, the descriptor, the note and audio ports, activate / process with notes on
// MIDI channel 1 from 20 s on (sound; MIDI coming back is reported), the editor (X11; under Xvfb in a test), saving the state
// and loading it into a second instance, deactivate and destroy.  Exit code 0 when every check passes.
#include <X11/Xlib.h>
#include <clap/clap.h>
#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

int fails = 0;
void check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++fails;
}

// ---- the host side -------------------------------------------------------------------------------------------------
const void* host_get_extension(const clap_host_t*, const char*) { return nullptr; }
void host_nothing(const clap_host_t*) {}
const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "aseries_clap_host", "A-Series", "", "1.0",
                           host_get_extension, host_nothing, host_nothing, host_nothing};

// events in: a sorted list of MIDI note events for one block
struct InEvents {
    std::vector<clap_event_midi_t> ev;
    clap_input_events_t list{this, [](const clap_input_events_t* l) { return uint32_t(static_cast<const InEvents*>(l->ctx)->ev.size()); },
                             [](const clap_input_events_t* l, uint32_t i) -> const clap_event_header_t* {
                                 return &static_cast<const InEvents*>(l->ctx)->ev[i].header;
                             }};
    void midi(uint32_t time, uint8_t a, uint8_t b, uint8_t c) {
        clap_event_midi_t e{};
        e.header = {sizeof(clap_event_midi_t), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0};
        e.port_index = 0;
        e.data[0] = a; e.data[1] = b; e.data[2] = c;
        ev.push_back(e);
    }
};

// events out: counted
struct OutEvents {
    int midi = 0, notes = 0, other = 0;
    clap_output_events_t list{this, [](const clap_output_events_t* l, const clap_event_header_t* h) {
        auto* o = static_cast<OutEvents*>(l->ctx);
        if (h->space_id == CLAP_CORE_EVENT_SPACE_ID && h->type == CLAP_EVENT_MIDI) ++o->midi;
        else if (h->space_id == CLAP_CORE_EVENT_SPACE_ID && (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF)) ++o->notes;
        else ++o->other;
        return true;
    }};
};

struct Buf {
    std::vector<uint8_t> data;
    size_t pos = 0;
};
int64_t ostream_write(const clap_ostream_t* s, const void* p, uint64_t n) {
    auto* b = static_cast<Buf*>(s->ctx);
    b->data.insert(b->data.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    return int64_t(n);
}
int64_t istream_read(const clap_istream_t* s, void* p, uint64_t n) {
    auto* b = static_cast<Buf*>(s->ctx);
    const uint64_t k = std::min<uint64_t>(n, b->data.size() - b->pos);
    std::memcpy(p, b->data.data() + b->pos, k);
    b->pos += k;
    return int64_t(k);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s A-Series.clap [seconds]\n", argv[0]); return 2; }
    const double seconds = argc > 2 ? std::atof(argv[2]) : 40;
    const double rate = 44100;
    const uint32_t block = 441;

    // A desktop's window manager creates the WM_* / _NET_WM_* atoms; a bare test display (Xvfb) has none, and JUCE
    // only looks them up (XInternAtom "only if exists"), so it would set properties with atom 0 (BadAtom).  Atoms are
    // server-wide (while a client stays connected): creating them here, before the plug-in is loaded, gives the editor what a desktop gives it.
    if (std::getenv("DISPLAY")) {
        if (Display* d = XOpenDisplay(nullptr)) {
            static const char* const wm_atoms[] = {
                "WM_PROTOCOLS", "WM_TAKE_FOCUS", "WM_DELETE_WINDOW", "_NET_WM_PING", "WM_CHANGE_STATE", "WM_STATE",
                "_NET_WM_WINDOW_TYPE", "_NET_WM_STATE", "_NET_WM_STATE_HIDDEN", "_NET_WM_STATE_FULLSCREEN",
                "_NET_WM_MOVERESIZE", "_NET_FRAME_EXTENTS", "_NET_WORKAREA", "_MOTIF_WM_HINTS", "_WIN_HINTS",
                "KWM_WIN_DECORATION", "_KDE_NET_WM_WINDOW_TYPE_OVERRIDE", "_NET_WM_ALLOWED_ACTIONS",
                "_NET_WM_WINDOW_TYPE_COMBO", "_NET_WM_WINDOW_TYPE_NORMAL"};
            for (const char* a : wm_atoms) XInternAtom(d, a, False);
            XSync(d, False);   // kept open: an X server with no clients left resets, which drops the atoms again
        }
    }

    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    check(lib != nullptr, std::string("dlopen ") + (lib ? "" : dlerror()));
    if (!lib) return 1;
    auto* entry = static_cast<const clap_plugin_entry_t*>(dlsym(lib, "clap_entry"));
    check(entry && clap_version_is_compatible(entry->clap_version), "clap_entry, a compatible CLAP version");
    if (!entry) return 1;
    check(entry->init(argv[1]), "entry init");
    auto* factory = static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
    check(factory && factory->get_plugin_count(factory) == 1, "plug-in factory with one plug-in");
    if (!factory) return 1;
    const clap_plugin_descriptor_t* d = factory->get_plugin_descriptor(factory, 0);
    std::string feats;
    for (const char* const* f = d->features; f && *f; ++f) feats += std::string(feats.empty() ? "" : ", ") + *f;
    std::printf("plug-in: %s \"%s\" %s by %s (%s)\n", d->id, d->name, d->version, d->vendor, feats.c_str());
    const bool is_fx = std::strstr(feats.c_str(), "audio-effect") != nullptr;
    check(std::strstr(feats.c_str(), is_fx ? "audio-effect" : "instrument") != nullptr, is_fx ? "an audio effect" : "an instrument");

    auto make = [&]() {
        const clap_plugin_t* p = factory->create_plugin(factory, &kHost, d->id);
        check(p && p->init(p), "create and init an instance");
        return p;
    };
    const clap_plugin_t* p = make();
    if (!p) return 1;

    auto* np = static_cast<const clap_plugin_note_ports_t*>(p->get_extension(p, CLAP_EXT_NOTE_PORTS));
    auto* ap = static_cast<const clap_plugin_audio_ports_t*>(p->get_extension(p, CLAP_EXT_AUDIO_PORTS));
    check(np && np->count(p, true) == 1 && np->count(p, false) == 1, "a note port in and a note port out");
    if (np) {
        clap_note_port_info_t ni{};
        np->get(p, 0, true, &ni);
        check(ni.supported_dialects & CLAP_NOTE_DIALECT_MIDI, "the note input takes MIDI");
    }
    const uint32_t nports = ap ? ap->count(p, false) : 0;    // the main pair and Multiple Audio Out's five
    const uint32_t ninports = ap ? ap->count(p, true) : 0;   // optional stereo Audio In (aux / sidechain)
    check(ap && nports == 6 && ninports == 1, "six audio outputs (main + AS1-AS2, AS3-AS4, AS5-AS6, Digital Out, AsgnOut L&R) and one audio input");
    if (ap) {
        bool stereo = true, main_first = false;
        for (uint32_t i = 0; i < nports; ++i) {
            clap_audio_port_info_t ai{};
            ap->get(p, i, false, &ai);
            stereo = stereo && ai.channel_count == 2;
            if (i == 0) main_first = (ai.flags & CLAP_AUDIO_PORT_IS_MAIN) != 0;
        }
        check(stereo && main_first, "every output is stereo, the first is the main one");
        clap_audio_port_info_t ini{};
        check(ninports == 1 && ap->get(p, 0, true, &ini) && ini.channel_count == 2 &&
                  (((ini.flags & CLAP_AUDIO_PORT_IS_MAIN) != 0) == is_fx),
              is_fx ? "the audio input is stereo and main (CLAP_AUDIO_PORT_IS_MAIN)"
                    : "the audio input is stereo and aux (not CLAP_AUDIO_PORT_IS_MAIN)");
    }

    // the editor (X11, embedded in a window of ours, as a host does): create, set the parent, show, hide, destroy
    auto* gui = static_cast<const clap_plugin_gui_t*>(p->get_extension(p, CLAP_EXT_GUI));
    Display* dpy = std::getenv("DISPLAY") ? XOpenDisplay(nullptr) : nullptr;
    if (gui && dpy) {
        const bool x11 = gui->is_api_supported(p, CLAP_WINDOW_API_X11, false);
        check(x11, "the editor supports X11 (embedded)");
        if (x11 && gui->create(p, CLAP_WINDOW_API_X11, false)) {
            uint32_t w = 0, h = 0;
            gui->get_size(p, &w, &h);
            check(w > 300 && h > 200, "the editor's size: " + std::to_string(w) + " x " + std::to_string(h));
            const Window parent = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, std::max(1u, w), std::max(1u, h), 0, 0, 0);
            XMapWindow(dpy, parent);
            XFlush(dpy);
            clap_window_t win{};
            win.api = CLAP_WINDOW_API_X11;
            win.x11 = parent;
            check(gui->set_parent(p, &win), "set its parent window");
            check(gui->show(p), "show it");
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            gui->hide(p);
            gui->destroy(p);
            XDestroyWindow(dpy, parent);
            check(true, "hide and destroy it");
        } else if (x11) check(false, "create the editor");
        XCloseDisplay(dpy);
    } else check(gui != nullptr, "an editor (not opened: no DISPLAY)");

    check(p->activate(p, rate, 1, 4096), "activate at 44.1 kHz");
    check(p->start_processing(p), "start processing");

    // a buffer for every input and output port (a CLAP host gives one per port); the main pair is what is checked
    const uint32_t nout = std::max<uint32_t>(1, nports);
    std::vector<std::vector<float>> in_bufs(2 * std::max<uint32_t>(1, ninports), std::vector<float>(block, 0.0f));
    std::vector<float*> in_ptrs(in_bufs.size());
    for (size_t i = 0; i < in_ptrs.size(); ++i) in_ptrs[i] = in_bufs[i].data();
    std::vector<clap_audio_buffer_t> ins(ninports);
    for (uint32_t i = 0; i < ninports; ++i) { ins[i] = {}; ins[i].data32 = in_ptrs.data() + 2 * i; ins[i].channel_count = 2; }
    std::vector<std::vector<float>> bufs(2 * nout, std::vector<float>(block));
    std::vector<float*> ptrs(2 * nout);
    for (size_t i = 0; i < ptrs.size(); ++i) ptrs[i] = bufs[i].data();
    std::vector<clap_audio_buffer_t> outs(nout);
    for (uint32_t i = 0; i < nout; ++i) { outs[i] = {}; outs[i].data32 = ptrs.data() + 2 * i; outs[i].channel_count = 2; }
    std::vector<double> port_peak(nout, 0.0);              // (with Multiple Audio Out on: what each pair carried)
    std::vector<float>& l = bufs[0];
    std::vector<float>& r = bufs[1];
    OutEvents oe;
    double peak_before = 0, peak_notes = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t total = uint64_t(seconds * rate);
    for (uint64_t pos = 0; pos < total; pos += block) {
        InEvents ie;
        const uint64_t half = uint64_t(0.5 * rate);
        if (pos >= uint64_t(20 * rate)) {
            const int k = int((pos - uint64_t(20 * rate)) / half);
            if ((pos - uint64_t(20 * rate)) % half < block) ie.midi(0, 0x90, uint8_t(48 + k % 24), 100);
            if ((pos - uint64_t(20 * rate) + half / 2) % half < block && pos >= uint64_t(20 * rate) + half / 2)
                ie.midi(0, 0x80, uint8_t(48 + ((pos - uint64_t(20 * rate) - half / 2) / half) % 24), 0);
        }
        clap_process_t proc{};
        proc.steady_time = int64_t(pos);
        proc.frames_count = block;
        proc.audio_inputs = ninports ? ins.data() : nullptr;
        proc.audio_inputs_count = ninports;
        proc.audio_outputs = outs.data();
        proc.audio_outputs_count = nout;
        proc.in_events = &ie.list;
        proc.out_events = &oe.list;
        p->process(p, &proc);
        double pk = 0;
        for (uint32_t i = 0; i < block; ++i) pk = std::max<double>(pk, std::max(std::fabs(l[i]), std::fabs(r[i])));
        for (size_t c = 0; c < bufs.size(); ++c)
            for (uint32_t i = 0; i < block; ++i) port_peak[c / 2] = std::max<double>(port_peak[c / 2], std::fabs(bufs[c][i]));
        (pos < uint64_t(20 * rate) ? peak_before : peak_notes) = std::max(pos < uint64_t(20 * rate) ? peak_before : peak_notes, pk);
        // about twice real time: the machine boots on its own thread meanwhile
        const auto due = t0 + std::chrono::microseconds(int64_t(double(pos) / rate * 0.5e6));
        std::this_thread::sleep_until(due);
    }
    std::printf("output peaks:");
    for (double v : port_peak) std::printf(" %.3f", v);
    std::printf("\n");
    std::printf("played %.0f s: peak %.3f before the notes, %.3f with them; MIDI back: %d messages\n", seconds, peak_before,
                peak_notes, oe.midi);
    check(peak_notes > 0.01, "the notes sound");
    std::printf("  (MIDI OUT came back on the note port: %s)\n", oe.midi > 0 ? "yes" : "no: the sampler sends none for notes");

    // the state, into a second instance
    auto* st = static_cast<const clap_plugin_state_t*>(p->get_extension(p, CLAP_EXT_STATE));
    check(st != nullptr, "a state extension");
    Buf saved;
    if (st) {
        clap_ostream_t os{&saved, ostream_write};
        check(st->save(p, &os) && !saved.data.empty(), "save the state (" + std::to_string(saved.data.size()) + " bytes)");
    }
    p->stop_processing(p);
    p->deactivate(p);
    p->destroy(p);

    const clap_plugin_t* q = make();
    if (q && st) {
        auto* st2 = static_cast<const clap_plugin_state_t*>(q->get_extension(q, CLAP_EXT_STATE));
        clap_istream_t is{&saved, istream_read};
        check(st2 && st2->load(q, &is), "a second instance loads it");
        check(q->activate(q, rate, 1, 4096) && q->start_processing(q), "and starts");
        std::this_thread::sleep_for(std::chrono::seconds(8));   // (it restores the machine on its own thread)
        double pk = 0;
        OutEvents oe2;
        for (int b = 0; b < 400; ++b) {
            InEvents ie;
            if (b % 50 == 0) ie.midi(0, 0x90, 60, 100);
            if (b % 50 == 25) ie.midi(0, 0x80, 60, 0);
            clap_process_t proc{};
            proc.frames_count = block;
            proc.audio_inputs = ninports ? ins.data() : nullptr;
            proc.audio_inputs_count = ninports;
            proc.audio_outputs = outs.data();
            proc.audio_outputs_count = nout;
            proc.in_events = &ie.list;
            proc.out_events = &oe2.list;
            q->process(q, &proc);
            for (uint32_t i = 0; i < block; ++i) pk = std::max<double>(pk, std::fabs(l[i]));
        }
        check(pk > 0.01, "and plays on where the first one was (peak " + std::to_string(pk) + ")");
        q->stop_processing(q);
        q->deactivate(q);
        q->destroy(q);
    }
    entry->deinit();
    dlclose(lib);
    std::printf("%s\n", fails ? "FAILED" : "all ok");
    return fails ? 1 : 0;
}
