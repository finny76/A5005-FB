#include "EditorModel.h"

#include "NameFont.h"

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_events/juce_events.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <random>
#include <regex>

#include "PluginProcessor.h"
#include "fat_volume.hpp"

namespace aseries {

#include "EditorData.inc"

// ==================================================================================================== the tables and value names
namespace ed {

const std::vector<SampleParam>& sample_params() { static const std::vector<SampleParam> v(std::begin(kSample), std::end(kSample)); return v; }
const std::vector<EasyParam>& easy_params() { static const std::vector<EasyParam> v(std::begin(kEasy), std::end(kEasy)); return v; }
const std::vector<ProgParam>& prog_params() { static const std::vector<ProgParam> v(std::begin(kProg), std::end(kProg)); return v; }
const std::vector<FxCommon>& fx_common() { static const std::vector<FxCommon> v(std::begin(kFxCommon), std::end(kFxCommon)); return v; }
int fx_type_count() { return int(std::size(kFxTypes)); }
const FxTypeDef& fx_type(int t) { return t >= 0 && t < fx_type_count() ? kFxTypes[t] : kFxTypes[0]; }
const FxParamDef& fx_param(const FxTypeDef& t, int k) { return kFxParams[t.first + k]; }
const std::vector<int>& fx_order() { static const std::vector<int> v(std::begin(kFxOrder), std::end(kFxOrder)); return v; }
const LabelSet& label_set(int i) { return kLabelSets[i]; }

namespace {
juce::String sgn(int v) { return v > 0 ? "+" + juce::String(v) : juce::String(v); }
juce::String db(int v) { return sgn(v) + " dB"; }
juce::String pan(int v) { return v == 0 ? juce::String("C") : v < 0 ? "L" + juce::String(-v) : "R" + juce::String(v); }
juce::String ch(int v)
{
    if (v == -2) return "off";
    if (v == -1) return "AUDITION";
    if (v < 16) return "A" + juce::String(v + 1).paddedLeft('0', 2);
    if (v == 16) return "Basic";
    return "B" + juce::String(v - 16).paddedLeft('0', 2);
}
juce::String cc(int v)
{
    static const std::map<int, const char*> n = {{0, "off"}, {1, "ModWheel"}, {2, "BreathCtl"}, {4, "FootCtl"}, {6, "DataEntry"}, {7, "Volume"}, {10, "Pan"},
                                                 {11, "Expression"}, {64, "Sustain"}, {66, "Sostenuto"}, {67, "SoftPedal"}, {69, "Hold2"}};
    auto it = n.find(v);
    return juce::String(v).paddedLeft('0', 3) + (it != n.end() ? juce::String(" ") + it->second : juce::String());
}
juce::String fixed1(int v) { return juce::String(v / 10.0, 1); }
// a value table (kVT_*), with a unit unless the entry ends in a letter
std::function<juce::String(int)> tab(const char* const* t, int n, const char* unit = "")
{
    return [t, n, unit](int v) {
        if (v < 0 || v >= n) return juce::String(v);
        juce::String s = juce::String(juce::CharPointer_UTF8(t[v]));
        const juce::juce_wchar last = s.getLastCharacter();
        if (*unit && !juce::CharacterFunctions::isLetter(last)) s << unit;
        return s;
    };
}
#define VT(name) kVT_##name, int(std::size(kVT_##name))
Show labels(const char* const* l, int n) { Show s; s.labels = l; s.nlabels = n; return s; }
Show fmt(std::function<juce::String(int)> f) { Show s; s.text = std::move(f); return s; }
Show by_kind(const char* k)
{
    const std::string s = k;
    if (s == "signed") return fmt(sgn);
    if (s == "chName") return fmt(ch);
    if (s == "panName") return fmt(pan);
    if (s == "ccName") return fmt(cc);
    if (s == "custom") return fmt([](int v) { return v < 0 ? juce::String("all") : note_name(v); });   // (LFO reset note)
    return {};
}
}  // namespace

juce::String note_name(int k)
{
    static const char* const n[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    return juce::String(n[((k % 12) + 12) % 12]) + juce::String(int(std::floor(k / 12.0)) - 2);
}

Show sample_show(const SampleParam& p)
{
    static const char* const porta[] = {"off", "=Pgm", "rate (fingered)", "rate (full time)", "time (fingered)", "time (full time)"};
    static const char* const aatk[] = {"rate", "hold", "rate2"};
    static const char* const lfow[] = {"Saw", "Triangle", "Square", "S/H"};
    static const char* const eqt[] = {"Peak/dip", "Low shelf", "High shelf"};
    if (p.p2 == 83) {                                  // the sample's controls: device, function, type, range
        if (p.sub2 == 0) return fmt(cc);
        if (p.sub2 == 1) return labels(kSFUNC, int(std::size(kSFUNC)));
        if (p.sub2 == 2) return labels(kCTYPE, int(std::size(kCTYPE)));
        return fmt(sgn);
    }
    switch (p.p2) {
    case 3: return fmt(ch);
    case 4: return labels(kBEND, int(std::size(kBEND)));
    case 12: return labels(kLOOP, int(std::size(kLOOP)));
    case 21: return labels(kFILTER, int(std::size(kFILTER)));
    case 34: return fmt(pan);
    case 42: return labels(porta, 6);
    case 48: return fmt([](int v) { return v ? juce::String(v) : juce::String("off"); });
    case 49: return fmt(tab(VT(EQF)));
    case 50: return fmt([](int v) { return db(v - 64); });
    case 51: return fmt(fixed1);
    case 69: return labels(aatk, 3);
    case 70: return labels(lfow, 4);
    case 79: return labels(kOUT1, int(std::size(kOUT1)));
    case 81: return labels(kOUT2, int(std::size(kOUT2)));
    case 85: return labels(eqt, 3);
    case 9: case 8: case 45: return fmt(sgn);
    default: return {};
    }
}

Show easy_show(const EasyParam& p)
{
    if (p.p4 == 2) return fmt([](int v) { return v == -1 ? juce::String("=Smp") : ch(v); });
    if (p.p4 == 16) return fmt([](int v) { return v == -1 ? juce::String("=Smp") : v ? juce::String(v) : juce::String("off"); });
    if (p.p4 == 4) return fmt(sgn);
    return {};
}

Show prog_show(const ProgParam& p, const std::vector<int>& fx_types)
{
    if (p.pfunc) return fmt([fx_types](int v) { return pfunc_name(v, fx_types); });
    if (p.labels >= 0) return labels(kLabelSets[p.labels].v, kLabelSets[p.labels].n);
    return by_kind(p.fmt);
}

Show fx_common_show(const FxCommon& p)
{
    if (p.labels >= 0) return labels(kLabelSets[p.labels].v, kLabelSets[p.labels].n);
    return by_kind(p.fmt);
}

juce::String pfunc_name(int v, const std::vector<int>& fx_types)
{
    auto fx = [&](int e, int k) {
        const FxTypeDef& t = fx_type(e < int(fx_types.size()) ? fx_types[size_t(e)] : 0);
        juce::String s = "E" + juce::String(e + 1) + "-" + juce::String(k + 1);
        if (k < t.count) s << ": " << fx_param(t, k).name;
        return s;
    };
    static const std::map<int, const char*> fixed = {
        {0, "off"}, {1, "Portamento rate/time"}, {2, "S/H speed"}, {3, "AD in L&R pan"}, {4, "AD in L&R level"}, {5, "Program level"},
        {6, "E1 output level"}, {7, "E1 pan"}, {24, "E2 output level"}, {25, "E2 pan"}, {42, "E3 output level"}, {43, "E3 pan"}, {60, "E1 width"},
        {61, "E2 width"}, {62, "E3 width"}, {63, "Program LFO depth"}, {64, "AD in L pan"}, {65, "AD in R pan"}, {66, "AD in L level"},
        {67, "AD in R level"}, {68, "Ctrl1 range"}, {69, "Ctrl2 range"}, {70, "Ctrl3 range"}, {71, "Ctrl4 range"}, {88, "E4 output level"},
        {89, "E4 pan"}, {90, "E4 width"}, {107, "E5 output level"}, {108, "E5 pan"}, {109, "E5 width"}, {126, "E6 output level"}, {127, "E6 pan"},
        {128, "E6 width"}};
    if (auto it = fixed.find(v); it != fixed.end()) return it->second;
    if (v >= 8 && v <= 23) return fx(0, v - 8);
    if (v >= 26 && v <= 41) return fx(1, v - 26);
    if (v >= 44 && v <= 59) return fx(2, v - 44);
    if (v >= 72 && v <= 87) return fx(3, v - 72);
    if (v >= 91 && v <= 106) return fx(4, v - 91);
    if (v >= 110 && v <= 125) return fx(5, v - 110);
    return juce::String(v);
}

// an effect parameter's value as the sampler shows it, from its name and range
Show fx_show(const char* cname, int min, int max)
{
    const std::string name = cname;
    auto has = [&](const char* re) { return std::regex_search(name, std::regex(re)); };
    auto bal = [](const char* a, const char* b) {
        return fmt([a, b](int v) {
            return v == 64 ? juce::String(a) + "=" + b : v < 64 ? juce::String(a) + juce::String(64 - v) + ">" + b : juce::String(a) + "<" + b + juce::String(v - 64);
        });
    };
    static const char* const phase4[] = {"0°", "90°", "180°", "270°"};
    static const char* const inmode[] = {"mono", "stereo"};
    static const char* const insel[] = {"L", "R", "L&R"};
    static const char* const pandir[] = {"L<>R", "L>>R", "L<<R", "L turn", "R turn", "L/R"};
    static const char* const type5[] = {"S-Hall", "L-Hall", "Random", "Reverse", "Plate", "Spring"};
    static const char* const type1[] = {"type A", "type B"};
    static const char* const amp[] = {"off", "Stack", "Combo", "Tube"};
    static const char* const dev[] = {"Transistor", "Vintage tube", "Distortion 1", "Distortion 2", "Fuzz"};
    static const char* const spk[] = {"Flat", "Stack", "Combo", "Twin", "Radio", "Megaphone"};
    static const char* const wave4[] = {"triangle", "sine", "saw up", "saw down"};
    static const char* const wave3[] = {"triangle", "sine", "random"};
    static const char* const vowel[] = {"a", "i", "u", "e", "o"};
    static const char* const band[] = {"Lo", "Hi", "Mid", "Lo&Hi"};
    static const char* const acc[] = {"sound4", "sound3", "sound2", "sound1", "normal", "rhythm1", "rhythm2", "rhythm3", "rhythm4"};
    static const char* const onoff[] = {"off", "on"};
    static const char* const wetph[] = {"normal", "inverse"};
    static const char* const speed[] = {"slow", "fast"};
    if (has("Dry/Wet|Mix Balance|Fln Mix") && min == 1) return bal("D", "W");
    if (has("ER/Rev")) return bal("E", "R");
    if (has("Low/High Balance")) return bal("L", "H");
    if (has("^Pan[12]?$") && min == 1) return fmt([](int v) { return pan(v - 64); });
    if (has("Feedback|FB Level|Fln FB|Mod Feedback") && !has("Time|Damp|HiDamp") && min == 1 && max == 127) return fmt([](int v) { return sgn(v - 64); });
    if (has("Init Phase") && max == 3) return labels(phase4, 4);
    if (has("LFOPhaseDifference")) return fmt([](int v) { return sgn((v - 64) * 3) + "°"; });
    if (has("Modulation Phase")) return fmt([](int v) { return sgn(int(std::lround((v - 8) * 22.5))) + "°"; });
    if (has("Frequency|Speed|Freq$") && has("LFO|Speed|Mod Speed|AM Speed") && min == 0 && max == 127) return fmt(tab(VT(HZ), " Hz"));
    if (has("EQ.*Freq|EQ Frequency|Crossover|Peak Frequency") && max <= 60) return fmt(tab(VT(EQF)));
    if (has("(LPF|HPF|Cutoff)( Cutoff)? ?Freq|LPF Frequency|HPF Frequency|HPF Freq|CutoffFreq") && !has("Ofst|Offset") && max <= 60)
        return fmt([](int v) {
            if (v >= 0 && v < int(std::size(kVT_FF))) { const juce::String s(kVT_FF[v]); return s == "thru" ? s : s + " Hz"; }
            return juce::String(v) + " Hz";
        });
    if (has("Gain|PostDrive EQ|Dist EQ|Adjust") && min == 52 && max == 76) return fmt([](int v) { return db(v - 64); });
    if (has("Output Gain") && max == 42) return fmt([](int v) { return db(v - 6); });
    if (has("Width|Resonance|LPF Q|Noise LPF Q|^Q$") && min == 10 && max == 120) return fmt(fixed1);
    if (has("Damp") && min == 1 && max <= 19) return fmt(fixed1);
    if (has("Delay|Time") && max >= 1800 && max <= 14800) return fmt([](int v) { return fixed1(v) + " ms"; });
    if (has("Reverb Time") && max == 69) return fmt(tab(VT(RT), " s"));
    if (has("^(Width|Height|Depth)$") && max >= 37 && max <= 104) return fmt(tab(VT(DIM), " m"));
    if (has("^Pitch$")) return fmt([](int v) { return sgn(v - 64); });
    if (has("^Fine[12]$|^Detune$")) return fmt([](int v) { return sgn(v - 64) + " cent"; });
    if (has("Delay Offset") && max == 139) return fmt(tab(VT(MS), " ms"));
    if (has("Sampling FreqCtrl")) return fmt(tab(VT(SF)));
    if (has("Threshold") && max > 90) return fmt([](int v) { return juce::String(v - 127) + " dB"; });
    if (has("Attack") && max == 19) return fmt(tab(VT(C20), " ms"));
    if (has("Release") && max == 15) return fmt(tab(VT(C16), " ms"));
    if (has("Ratio") && max == 7) return fmt([](int v) { return (v >= 0 && v < 8 ? juce::String(kVT_RAT[v]) : juce::String(v)) + ":1"; });
    if (has("Input Mode") && max == 1) return labels(inmode, 2);
    if (has("Input Select") && max == 2) return labels(insel, 3);
    if (has("Pan Direction")) return labels(pandir, 6);
    if (name == "Type" && max == 5) return labels(type5, 6);
    if (name == "Type" && max == 1) return labels(type1, 2);
    if (has("AMP Type") && max == 3) return labels(amp, 4);
    if (name == "Device") return labels(dev, 5);
    if (name == "Speaker Type") return labels(spk, 6);
    if (name == "Presence") return fmt([](int v) { return sgn(v - 10); });
    if (name == "Over Drive" || (has("Drive") && max == 100)) return fmt([](int v) { return juce::String(v) + "%"; });
    if (has("Wave( Type)?$") && max == 3) return labels(wave4, 4);
    if (has("LFO Wave") && max == 2) return labels(wave3, 3);
    if (name == "Vowel") return labels(vowel, 5);
    if (name == "Clip Band") return labels(band, 4);
    if (name == "Accuracy Type") return labels(acc, 9);
    if (has("Emphasis|On/Off SW|Mute|Inverse R") && max == 1) return labels(onoff, 2);
    if (name == "Wet Output Phase") return labels(wetph, 2);
    if (name == "Speed Control") return labels(speed, 2);
    return {};
}
#undef VT

}  // namespace ed

// ==================================================================================================== the protocol
namespace {
using Bytes = std::vector<uint8_t>;
Bytes enc(const std::string& s, size_t n)
{
    Bytes b(n, 32);
    for (size_t i = 0; i < std::min(n, s.size()); i++) b[i] = uint8_t(s[i]) & 0x7F;
    return b;
}
std::string dec(const uint8_t* p, size_t n)
{
    std::string s;
    for (size_t i = 0; i < n; i++) s += p[i] ? char(p[i]) : ' ';
    return s;
}
std::string trim_name(std::string s)
{
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    return s;
}
std::string lower(std::string s) { for (char& c : s) c = char(std::tolower(uint8_t(c))); return s; }
int s8(int v) { return v > 127 ? v - 256 : v; }
uint32_t be(const Bytes& d, size_t o, int n) { uint32_t v = 0; for (int k = 0; k < n; k++) v = v * 256 + (o + size_t(k) < d.size() ? d[o + size_t(k)] : 0); return v; }
Bytes cat(std::initializer_list<Bytes> parts) { Bytes out; for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end()); return out; }

// a bulk dump: F0 43 0n 7A {count(2) body count-bytes checksum}* F7; the first body starts "LM  0474xx" + name(16), the rest nibbles
Bytes parse_bulk(const Bytes& m)
{
    size_t i = 4;
    bool first = true;
    Bytes nib;
    while (i + 1 < m.size() && i < m.size() - 1) {
        const size_t cnt = (size_t(m[i]) << 7) | m[i + 1];
        const size_t b0 = i + 2, b1 = std::min(m.size(), b0 + cnt);
        if (first) { first = false; for (size_t k = b0 + 26; k < b1; k++) nib.push_back(m[k]); }
        else nib.insert(nib.end(), m.begin() + long(b0), m.begin() + long(b1));
        i += 3 + cnt;
    }
    Bytes d(nib.size() / 2);
    for (size_t k = 0; k < d.size(); k++) d[k] = uint8_t((nib[2 * k] << 4) | (nib[2 * k + 1] & 15));
    return d;
}
Bytes obj_select(const std::string& name, int type) { return cat({{0xF0, 0x43, 0x10, 0x58, 0x00}, enc(name, 16), {uint8_t(type), 0xF7}}); }
Bytes obj_edit(std::vector<int> p, uint32_t value, int size)
{
    p.resize(6, 0);
    Bytes b = {0xF0, 0x43, 0x10, 0x58, 0x01};
    for (int x : p) b.push_back(uint8_t(x));
    for (int k = size - 1; k >= 0; k--) { const uint8_t v = uint8_t(value >> (8 * k)); b.push_back(v >> 4); b.push_back(v & 15); }
    b.push_back(0xF7);
    return b;
}
Bytes obj_link(const std::string& upper, int ut, const std::string& lower_, int lt, bool on)
{
    return cat({{0xF0, 0x43, 0x10, 0x58, 0x04}, enc(upper, 16), {uint8_t(ut)}, enc(lower_, 16), {uint8_t(lt), uint8_t(on ? 1 : 0), 0xF7}});
}
std::string prog_name(int i) { return juce::String(i).paddedLeft('0', 3).toStdString(); }
struct Fail : std::runtime_error { using std::runtime_error::runtime_error; };
// the machine as fast as it can go while this lives (Processor::turbo): reading memory, bringing files in
struct Turbo {
    Processor& p;
    explicit Turbo(Processor& pp) : p(pp) { p.turbo(true); }
    ~Turbo() { p.turbo(false); }
};
}  // namespace

EditorModel::EditorModel(Processor& p) : proc(p) { thread_ = std::thread([this] { worker(); }); }

EditorModel::~EditorModel()
{
    *alive_ = false;
    { std::lock_guard<std::mutex> l(q_m_); quit_ = true; q_.clear(); }
    q_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (ed_on_) proc.ed_mode(false);
}

std::string EditorModel::pkey(const std::vector<int>& P)
{
    std::string s;
    for (size_t i = 0; i < P.size(); i++) s += (i ? "," : "") + std::to_string(P[i]);
    return s;
}

void EditorModel::status(const juce::String& t, bool busy)
{
    if (std::getenv("ASERIES_LOG") && t.isNotEmpty()) std::fprintf(stderr, "A-Series editor: %s\n", t.toRawUTF8());
    std::weak_ptr<bool> alive = alive_;
    juce::MessageManager::callAsync([this, alive, t, busy] { if (auto a = alive.lock(); a && *a && on_status) on_status(t, busy); });
}

void EditorModel::changed()
{
    std::weak_ptr<bool> alive = alive_;
    juce::MessageManager::callAsync([this, alive] { if (auto a = alive.lock(); a && *a && on_change) on_change(); });
}

// transfers, one after the other; MIDI port A goes fast while any is under way and back to 31,250 baud 2 s after the last
void EditorModel::job(std::function<void()> fn, std::function<void(const std::string&)> on_error)
{
    std::lock_guard<std::mutex> l(q_m_);
    q_.push_back([this, fn = std::move(fn), on_error = std::move(on_error)] {
        try {
            if (!proc.running()) throw Fail("The sampler is not running.");
            fn();
        } catch (const std::exception& e) {
            if (on_error) on_error(e.what());
            else status(e.what(), false);
            changed();
        }
    });
    q_cv_.notify_all();
}

void EditorModel::worker()
{
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> l(q_m_);
            const bool got = ed_on_ ? q_cv_.wait_for(l, std::chrono::seconds(2), [this] { return quit_ || !q_.empty(); })
                                    : (q_cv_.wait(l, [this] { return quit_ || !q_.empty(); }), true);
            if (quit_) return;
            if (!got || q_.empty()) { l.unlock(); proc.ed_mode(false); ed_on_ = false; ed_gen_ = 0; continue; }
            fn = std::move(q_.front());
            q_.pop_front();
        }
        if (proc.running()) {
            const uint64_t g = proc.engine_gen();
            if (!ed_on_ || g != ed_gen_) {
                { std::lock_guard<std::recursive_mutex> ml(m); model_ = proc.is_a5000() ? "0475" : "0474"; }
                proc.ed_mode(true);
                ed_on_ = true;
                ed_gen_ = g;
                sleep_ms(60);
            }
        }
        fn();
    }
}

void EditorModel::sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

void EditorModel::midi(const Bytes& b)
{
    pump(0);
    inbox_.clear();                                    // replies nobody waits for any more
    proc.ed_send(b);
}

void EditorModel::pump(int wait_ms)
{
    if (wait_ms > 0) sleep_ms(wait_ms);
    Bytes got;
    proc.ed_receive(got);
    for (uint8_t v : got) {
        if (v == 0xF0) in_buf_.assign(1, v);
        else if (!in_buf_.empty()) {
            if (v >= 0xF8) continue;                   // real time, anywhere
            in_buf_.push_back(v);
            if (v == 0xF7) { inbox_.push_back(std::move(in_buf_)); in_buf_.clear(); }
        }
    }
}

EditorModel::Bytes EditorModel::wait_for(const Match& match, int ms)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        while (!inbox_.empty()) {
            Bytes m = std::move(inbox_.front());
            inbox_.pop_front();
            if (match(m)) return m;                    // (others: nobody waits for them)
        }
        if (quit_) throw Fail("closed");
        if (std::chrono::steady_clock::now() > end) throw Fail("no reply");
        pump(2);
    }
}

std::vector<EditorModel::Bytes> EditorModel::wait_all(const std::vector<Match>& ms, int timeout_ms)
{
    std::vector<Bytes> got(ms.size());
    size_t left = ms.size();
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (left && !quit_) {
        while (!inbox_.empty()) {
            Bytes m = std::move(inbox_.front());
            inbox_.pop_front();
            for (size_t i = 0; i < ms.size(); i++)
                if (got[i].empty() && ms[i](m)) { got[i] = std::move(m); left--; break; }
        }
        if (!left || std::chrono::steady_clock::now() > end) break;
        pump(2);
    }
    return got;
}

EditorModel::Bytes EditorModel::request_bulk(const std::string& kind, const std::string& name, int tries)
{
    for (int t = 0; t < tries; t++) {
        midi(cat({{0xF0, 0x43, 0x20, 0x7A}, enc("LM  " + model_ + kind, 10), enc(name, 16), {0xF7}}));
        try {
            const Bytes m = wait_for([&](const Bytes& m) {
                return m.size() > 32 && m[1] == 0x43 && m[3] == 0x7A && dec(&m[14], 2) == kind && trim_name(dec(&m[16], 16)) == trim_name(name);
            }, kind == "OL" ? 6000 : 2500);
            return parse_bulk(m);
        } catch (const Fail&) {
            if (t == tries - 1) throw Fail("the sampler did not send " + kind + " " + trim_name(name));
        }
    }
    return {};
}

void EditorModel::identify()
{
    midi({0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7});
    try {
        const Bytes m = wait_for([](const Bytes& m) { return m.size() > 9 && m[1] == 0x7E && m[3] == 0x06 && m[4] == 0x02; }, 1500);
        model_ = (m[8] | (m[9] << 7)) == 0x1DB ? "0475" : "0474";
    } catch (const Fail&) {
        model_ = proc.is_a5000() ? "0475" : "0474";
    }
}

// ==================================================================================================== the sampler's memory
void EditorModel::read_all()
{
    job([this] {
        Turbo t(proc);
        const auto t0 = std::chrono::steady_clock::now();
        read_all_job();
        if (std::getenv("ASERIES_LOG"))
            std::fprintf(stderr, "A-Series: the sampler's memory read in %.1f s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    });
}

void EditorModel::read_all_job()
{
    forget_history();
    { std::lock_guard<std::recursive_mutex> l(m); waves_.clear(); }
    status("Reading the sampler's memory…", true);
    identify();
    const Bytes d = request_bulk("OL", "Object List");
    std::vector<Object> objs;
    for (size_t k = 0; k + 17 <= d.size(); k += 17) objs.push_back({d[k], trim_name(dec(&d[k + 1], 16))});
    std::vector<std::string> used;                     // programs that have something under them in the list, in their order
    for (size_t i = 0; i < objs.size(); i++)
        if (objs[i].type == 20 && i + 1 < objs.size() && objs[i + 1].type != 20) used.push_back(objs[i].name);
    {
        std::lock_guard<std::recursive_mutex> l(m);
        objects = objs;
        samples.clear(); banks.clear(); programs.clear(); pparams.clear(); bank_of.clear();
    }
    for (const auto& n : used) read_program(n);
    {
        std::lock_guard<std::recursive_mutex> l(m);
        for (int i = 1; i <= 128; i++) if (!programs.count(prog_name(i))) { Program p; p.empty = true; programs[prog_name(i)] = p; }
        if (prog.empty()) prog = used.empty() ? "001" : used[0];
    }
    load_program_objects(prog);
    // which samples are members of a bank (the sampler links a bank, not a member on its own): every bank's member list
    for (const auto& o : objs) {
        if (o.type != 17) continue;
        status("Reading bank " + juce::String(o.name) + "…", true);
        try { read_bank_members(o.name); } catch (const Fail&) {}
    }
    status("", false);
    changed();
}

void EditorModel::read_program(const std::string& n)
{
    const Bytes d = request_bulk("PG", n);
    if (d.size() < 408) throw Fail("program " + n + ": a short dump");
    const uint32_t count = be(d, 94, 2);
    Program p;
    p.name = trim_name(dec(&d[64], 8));
    for (uint32_t k = 0; k < count && 408 + 56 * (k + 1) <= d.size(); k++) {
        Entry e;
        e.ee.assign(d.begin() + long(408 + 56 * k), d.begin() + long(408 + 56 * (k + 1)));
        e.name = trim_name(dec(e.ee.data(), 16));
        e.type = e.ee[20];
        p.entries.push_back(std::move(e));
    }
    std::lock_guard<std::recursive_mutex> l(m);
    programs[n] = std::move(p);
}

EditorModel::Sample& EditorModel::read_sample(const std::string& name, bool force)
{
    {
        std::lock_guard<std::recursive_mutex> l(m);
        if (!force && samples.count(name)) return samples[name];
    }
    const Bytes d = request_bulk("SP", name);
    if (d.size() < 336) throw Fail("sample " + name + ": a short dump");
    Sample s;
    s.block.assign(d.begin() + 112, d.begin() + 336);
    s.wave = trim_name(dec(&d[64], 16));
    s.stereo = d[80] != 0;
    if (s.stereo) s.wave_r = trim_name(dec(&d[80], 16));
    std::lock_guard<std::recursive_mutex> l(m);
    return samples[name] = std::move(s);
}

EditorModel::Bank& EditorModel::read_bank(const std::string& name, bool force)
{
    {
        std::lock_guard<std::recursive_mutex> l(m);
        if (!force && banks.count(name)) return banks[name];
    }
    const Bytes d = request_bulk("SB", name);
    if (d.size() < 312) throw Fail("bank " + name + ": a short dump");
    Bank b;
    const int n = d[304];
    for (int k = 0; k < n && 312 + 20 * k + 16 <= int(d.size()); k++) b.members.push_back(trim_name(dec(&d[size_t(312 + 20 * k)], 16)));
    { std::lock_guard<std::recursive_mutex> l(m); for (const auto& s : b.members) bank_of[s] = name; }
    b.block.assign(d.begin() + 64, d.begin() + 288);
    for (int i = 0; i < 3; i++) b.enable[i] = be(d, size_t(288 + 4 * i), 4);
    const auto members = b.members;
    {
        std::lock_guard<std::recursive_mutex> l(m);
        banks[name] = std::move(b);
    }
    for (const auto& s : members) read_sample(s);
    std::lock_guard<std::recursive_mutex> l(m);
    return banks[name];
}

void EditorModel::read_bank_members(const std::string& name)
{
    const Bytes d = request_bulk("SB", name);
    if (d.size() < 312) return;
    const int n = d[304];
    std::lock_guard<std::recursive_mutex> l(m);
    for (int k = 0; k < n && 312 + 20 * k + 16 <= int(d.size()); k++) bank_of[trim_name(dec(&d[size_t(312 + 20 * k)], 16))] = name;
}

bool EditorModel::in_program(const std::string& prog_no, const std::string& name, int type)
{
    std::lock_guard<std::recursive_mutex> l(m);
    auto it = programs.find(prog_no);
    if (it == programs.end()) return false;
    for (const auto& e : it->second.entries) if (e.name == name && e.type == type) return true;
    return false;
}

void EditorModel::load_program_objects(const std::string& n)
{
    std::vector<Entry> es;
    {
        std::lock_guard<std::recursive_mutex> l(m);
        auto it = programs.find(n);
        if (it == programs.end()) return;
        es = it->second.entries;
    }
    for (const auto& e : es) { if (e.type == 17) read_bank(e.name); else read_sample(e.name); }
}

bool EditorModel::bank_enabled(const Bank* b, int p2) const { return b && ((b->enable[p2 >> 5] >> (p2 & 31)) & 1); }

int EditorModel::read_param(const SampleParam& p, const std::vector<uint8_t>& block)
{
    if (size_t(p.off + p.size) > block.size()) return 0;
    if (p.bit >= 0) return (block[size_t(p.off)] >> p.bit) & 1;
    if (p.bits >= 0) return (block[size_t(p.off)] >> p.bits) & 3;
    const int v = int(be(block, size_t(p.off), p.size));
    return p.sgn ? s8(v) : v;
}

namespace {
void write_param(const SampleParam& p, std::vector<uint8_t>& block, int v)
{
    uint8_t* b = block.data();
    if (p.bit >= 0) { b[p.off] = uint8_t((b[p.off] & ~(1 << p.bit)) | ((v & 1) << p.bit)); return; }
    if (p.bits >= 0) { b[p.off] = uint8_t((b[p.off] & 0x3F) | ((v & 3) << 6)); return; }
    uint32_t u = uint32_t(v);
    for (int k = p.size - 1; k >= 0; k--) { b[p.off + k] = uint8_t(u & 255); u >>= 8; }
    if (p.both >= 0) for (int k = 0; k < p.size; k++) b[p.both + k] = b[p.off + k];
}
}  // namespace

// the zones of a program: one per sample, a bank's members each their own; the program's key / velocity limits applied
std::vector<EditorModel::Zone> EditorModel::zones(const std::string& n)
{
    std::lock_guard<std::recursive_mutex> l(m);
    std::vector<Zone> out;
    auto pit = programs.find(n);
    if (pit == programs.end()) return out;
    const auto& entries = pit->second.entries;
    for (int idx = 0; idx < int(entries.size()); idx++) {
        const Entry& e = entries[size_t(idx)];
        if (e.ee.size() < 56) continue;
        auto one = [&](const std::string& sname, const std::string& bank) {
            auto sit = samples.find(sname);
            if (sit == samples.end()) return;
            const Bank* b = nullptr;
            if (!bank.empty()) { auto bit = banks.find(bank); if (bit != banks.end()) b = &bit->second; }
            auto src = [&](int p2) -> const std::vector<uint8_t>& { return b && bank_enabled(b, p2) ? b->block : sit->second.block; };
            Zone z;
            z.idx = idx; z.sample = sname; z.bank = bank;
            z.orig = src(6)[46];
            int kh = src(10)[58], kl = s8(src(11)[59]);
            if (kh == 128) kh = z.orig;
            if (kl < 0) kl = z.orig;
            const int vh = src(37)[114], vl = src(38)[115];
            z.lim = {e.ee[31], e.ee[30], e.ee[34], e.ee[33]};
            z.raw = {kl, kh, vl, vh};
            z.k0 = std::max(kl, z.lim.kl); z.k1 = std::min(kh, z.lim.kh);
            z.v0 = std::max(vl, z.lim.vl); z.v1 = std::min(vh, z.lim.vh);
            out.push_back(z);
        };
        if (e.type == 17) { auto bit = banks.find(e.name); if (bit != banks.end()) for (const auto& mm : bit->second.members) one(mm, e.name); }
        else one(e.name, "");
    }
    return out;
}

// ==================================================================================================== auto trim and loop
namespace {
struct LoopPlan { uint32_t start, end, lstart, lend; int mode; double bpm = 0; int beats = 0; };

bool rising(const std::vector<int16_t>& x, size_t i) { return i > 0 && i < x.size() && x[i - 1] < 0 && x[i] >= 0; }

// the rising zero crossing nearest to i within `range` words (i itself when there is none)
size_t near_rising(const std::vector<int16_t>& x, size_t i, size_t range)
{
    for (size_t d = 0; d <= range; d++) {
        if (i >= d && rising(x, i - d)) return i - d;
        if (rising(x, i + d)) return i + d;
    }
    return i;
}

// how much two stretches of the wave are alike (normalised correlation, 1 = the same)
double alike(const std::vector<int16_t>& x, size_t a, size_t b, size_t n)
{
    double ab = 0, aa = 0, bb = 0;
    for (size_t k = 0; k < n && a + k < x.size() && b + k < x.size(); k++) {
        const double u = x[a + k], v = x[b + k];
        ab += u * v; aa += u * u; bb += v * v;
    }
    return aa > 0 && bb > 0 ? ab / std::sqrt(aa * bb) : 0;
}

// The beat of a drum loop, in words: the onsets (rises of the level in 2 ms steps) correlated with themselves, the strongest lag
// between 60 and 200 BPM, weighted towards 120 BPM (a tempo taken for its half or double still gives a loop of whole bars),
// then measured again over as many beats as the sound holds for the fraction of a word
double beat_period(const std::vector<int16_t>& x, size_t s, size_t e, int rate)
{
    const size_t hop = std::max<size_t>(16, size_t(rate) / 500), nh = (e - s) / hop;
    if (nh < 8) return 0;
    std::vector<double> lv(nh), fl(nh, 0.0);
    for (size_t k = 0; k < nh; k++) {
        double q = 0;
        for (size_t j = 0; j < hop; j++) { const double v = x[s + k * hop + j]; q += v * v; }
        lv[k] = std::log(1.0 + std::sqrt(q / double(hop)));
    }
    double mean = 0;
    for (size_t k = 1; k < nh; k++) { fl[k] = std::max(0.0, lv[k] - lv[k - 1]); mean += fl[k]; }
    mean /= double(nh);
    for (auto& v : fl) v -= mean;
    const auto acf = [&](double lag) {                 // (a fractional lag between its two neighbours)
        const size_t l0 = size_t(lag);
        const double f = lag - double(l0);
        double a = 0, b = 0;
        for (size_t k = 0; k + l0 + 1 < nh; k++) { a += fl[k] * fl[k + l0]; b += fl[k] * fl[k + l0 + 1]; }
        return (1 - f) * a + f * b;
    };
    const double h = double(hop), lo = double(rate) * 60 / 200 / h, hi = std::min(double(rate) * 60 / 60 / h, double(nh) / 2);
    if (hi <= lo) return 0;
    double best = lo, bestv = -1e300;
    for (size_t L = size_t(lo); L <= size_t(hi); L++) {
        const double bpm = double(rate) * 60 / (double(L) * h), w = std::exp(-0.5 * std::pow(std::log2(bpm / 120) / 0.6, 2));
        const double v = acf(double(L)) * w;
        if (v > bestv) { bestv = v; best = double(L); }
    }
    // over m beats: the peak near m times the lag, to a tenth of a step
    const size_t m = std::max<size_t>(1, size_t(double(nh) * 0.75 / best));
    double bl = best * double(m), bv = -1e300;
    for (double L = best * double(m) - 2.0 * double(m); L <= best * double(m) + 2.0 * double(m); L += 0.1) {
        if (L < 1 || L + 2 >= double(nh)) continue;
        const double v = acf(L);
        if (v > bv) { bv = v; bl = L; }
    }
    return bl / double(m) * h;
}

// The silence is found from the loudest word: the sound starts where it first reaches -40 dB of it and ends where it last reaches
// -54 dB.  Loop points go to rising zero crossings, so that the jump from the loop end back to its start does not click.
LoopPlan plan_trim_loop(const std::vector<int16_t>& x, int mode, uint32_t cur_lstart, uint32_t cur_lend, int cur_mode, int rate = 44100, int bpm = 0)
{
    const size_t n = x.size();
    int peak = 0;
    for (int16_t v : x) peak = std::max(peak, std::abs(int(v)));
    if (peak < 64) throw Fail("the wave is silent");
    const int t_on = std::max(1, int(peak * 0.01)), t_off = std::max(1, int(peak * 0.002));
    size_t s = 0, e = n;
    while (s < n && std::abs(int(x[s])) < t_on) s++;
    while (e > s && std::abs(int(x[e - 1])) < t_off) e--;
    // back to the zero crossing in front of the onset, on to the one after the tail
    while (s > 0 && !(x[s] == 0 || (x[s - 1] < 0) != (x[s] < 0))) s--;
    while (e < n && !(x[e - 1] == 0 || (x[e - 1] < 0) != (e < n && x[e] < 0))) e++;
    LoopPlan p{uint32_t(s), uint32_t(e), uint32_t(s), uint32_t(e), cur_mode};
    if (mode == EditorModel::TrimOnly) {
        // a loop stays where it was, inside the new range
        p.lstart = std::clamp<uint32_t>(cur_lstart, p.start, p.end);
        p.lend = std::clamp<uint32_t>(cur_lend, p.lstart, p.end);
        return p;
    }
    p.mode = 1;                                        // "-→0": the loop plays for as long as the note
    if (mode == EditorModel::LoopWhole) {
        const size_t ls = near_rising(x, s, 256), le = near_rising(x, e, 256);
        p.lstart = uint32_t(std::max(ls, s));
        p.lend = uint32_t(std::clamp(le, size_t(p.lstart) + 1, n));
        p.start = p.lstart;
        p.end = p.lend;
        return p;
    }
    if (mode == EditorModel::LoopBars) {
        // a beat: from the first hit, whole 4/4 bars (as many as the sound fills, rounded; beats when it is shorter than a bar) at
        // the tempo found or given (a sound that ends on the bar line may fall short of it by an eighth of a beat), the loop end on
        // the word most like the start within a quarter of a millisecond of the exact length, so that it keeps time with a host
        const double P = bpm > 0 ? double(rate) * 60 / bpm : beat_period(x, s, e, rate);
        if (P < 16) throw Fail("no tempo found in the sound: choose one");
        long beats = 4 * std::lround(double(e - s) / (4 * P));
        if (beats < 4) beats = std::lround(double(e - s) / P);
        beats = std::max(1L, beats);
        while (beats > 1 && double(s) + double(beats) * P > double(n) + P / 8) beats -= beats > 4 ? 4 : 1;
        if (double(s) + double(beats) * P > double(n) + P / 8) throw Fail("the sound is shorter than a beat at this tempo");
        const size_t le = std::min(n, size_t(std::llround(double(s) + double(beats) * P))), r = std::max<size_t>(1, size_t(rate) / 4000);
        size_t q = std::min(le, n - 1);
        double qc = 1e300;
        const double ds = s > 0 ? double(x[s]) - x[s - 1] : 0;
        for (size_t c = le > r ? le - r : 1; c <= le + r && c < n; c++) {
            const double cost = std::abs(double(x[c]) - x[s]) + 0.5 * std::abs((double(x[c]) - x[c - 1]) - ds) + 0.01 * std::abs(double(c) - double(le));
            if (cost < qc) { qc = cost; q = c; }
        }
        p.start = p.lstart = uint32_t(s);
        p.end = p.lend = uint32_t(std::clamp(q, s + 1, n));
        p.bpm = double(rate) * 60 / P;
        p.beats = int(beats);
        return p;
    }
    // a sustain loop: the period from the autocorrelation in the later part of the sound, a loop of whole periods there
    const size_t len = e - s;
    if (len < 2048) throw Fail("the sound is too short for a sustain loop");
    const size_t c = s + len * 6 / 10, win = std::min<size_t>(2048, (e - c) / 2);
    // the period: the strongest likeness after the first dip below zero (short lags are always alike), up to where it falls again
    size_t best = 0;
    double bestv = 0;
    bool dipped = false;
    for (size_t lag = 8; lag <= std::min<size_t>(4096, e - c - win); lag++) {
        const double v = alike(x, c, c + lag, win);
        if (!dipped) { dipped = v < 0; continue; }
        if (v > bestv + 1e-9) { bestv = v; best = lag; }
        if (best && v < bestv - 0.3) break;            // past the first strong peak
    }
    if (!best) throw Fail("no period found for a sustain loop");
    size_t ls = near_rising(x, c, best);
    const size_t room = e > ls ? e - ls : 0;
    const size_t periods = std::max<size_t>(1, std::min<size_t>(room * 8 / 10, 16384) / best);
    size_t le = ls + periods * best;
    // the end where the sound after it is most like the sound after the start, on a rising zero crossing
    size_t bestle = le;
    double bv = -2;
    for (size_t d = 0; d <= best / 4; d++)
        for (int sg = -1; sg <= 1; sg += 2) {
            const size_t q = sg < 0 ? (le >= d ? le - d : le) : le + d;
            if (q <= ls + 16 || q + 64 >= e) continue;
            const double v = alike(x, ls, q, std::min<size_t>(256, best));
            if (v > bv) { bv = v; bestle = q; }
        }
    le = near_rising(x, bestle, best / 8 + 1);
    p.lstart = uint32_t(ls);
    p.lend = uint32_t(std::clamp(le, ls + 1, n));
    p.end = std::max(p.end, p.lend);
    return p;
}
}  // namespace

std::vector<int16_t> EditorModel::read_wave(const std::string& wave)
{
    midi(cat({{0xF0, 0x43, 0x20, 0x7A}, enc("LM  " + model_ + "WD", 10), enc(wave, 16), {0xF7}}));
    const auto is_wd = [&](const Bytes& m) {
        return m.size() > 38 && m[1] == 0x43 && m[3] == 0x7A && dec(&m[14], 2) == "WD" && trim_name(dec(&m[16], 16)) == trim_name(wave);
    };
    std::vector<int16_t> out;
    size_t total = 0;
    int next = 0;
    for (;;) {
        // one message a block: the 26-byte header, the block number (4 nibbles), the data (nibbles); block 0 starts with the wave's
        // 73-byte object header (its number of words at 20)
        const Bytes m = wait_for(is_wd, 4000);
        const size_t cnt = (size_t(m[4]) << 7) | m[5];
        const size_t b0 = 6, b1 = std::min(m.size() >= 2 ? m.size() - 2 : 0, b0 + cnt);
        if (b1 < b0 + 30) throw Fail("wave " + wave + ": a short block");
        const int block = (m[b0 + 26] << 12) | (m[b0 + 27] << 8) | (m[b0 + 28] << 4) | m[b0 + 29];
        if (block != next) throw Fail("wave " + wave + ": block " + std::to_string(block) + " out of order");
        next++;
        Bytes d;
        d.reserve((b1 - b0 - 30) / 2);
        for (size_t k = b0 + 30; k + 1 < b1; k += 2) d.push_back(uint8_t((m[k] << 4) | (m[k + 1] & 15)));
        size_t off = 0;
        if (block == 0) {
            if (d.size() < 73) throw Fail("wave " + wave + ": a short header");
            total = be(d, 20, 4);
            out.reserve(total);
            off = 73;
        }
        for (size_t k = off; k + 1 < d.size() && out.size() < total; k += 2) out.push_back(int16_t(uint16_t(d[k] << 8 | d[k + 1])));
        if (out.size() >= total) break;
        if (block % 8 == 0) status("Reading the wave " + juce::String(wave) + "… " + juce::String(int(100.0 * double(out.size()) / double(total))) + " %", true);
    }
    return out;
}

// a bulk dump to the sampler: F0 43 00 7A {count(2) body checksum}* F7, the first body the 26-byte header ("LM  0474PG" + name) and
// the data as nibbles, each body under 4096 bytes, its checksum the XOR of its bytes.  Bulk Protect is off and the "MIDI Bulk was
// received." box is confirmed while the editor is open (Processor::ed_mode).
void EditorModel::send_bulk(const std::string& kind, const std::string& name, const Bytes& data)
{
    Bytes nib;
    nib.reserve(data.size() * 2);
    for (uint8_t b : data) { nib.push_back(uint8_t(b >> 4)); nib.push_back(uint8_t(b & 15)); }
    Bytes msg = {0xF0, 0x43, 0x00, 0x7A};
    const Bytes head = cat({enc("LM  " + model_ + kind, 10), enc(name, 16)});
    size_t pos = 0;
    bool first = true;
    while (first || pos < nib.size()) {
        Bytes body = first ? head : Bytes{};
        const size_t take = std::min(nib.size() - pos, size_t(4000) - body.size());
        body.insert(body.end(), nib.begin() + long(pos), nib.begin() + long(pos + take));
        pos += take;
        first = false;
        uint8_t ck = 0;
        for (uint8_t b : body) ck ^= b;
        msg.push_back(uint8_t(body.size() >> 7));
        msg.push_back(uint8_t(body.size() & 127));
        msg.insert(msg.end(), body.begin(), body.end());
        msg.push_back(uint8_t(ck & 127));
    }
    msg.push_back(0xF7);
    const int boxes = proc.ed_boxes_done();
    midi(msg);
    // the firmware stores it (2 s for a program), then shows its box, which is confirmed: on when the box has gone again (a request
    // while it stores goes unanswered); without a box (Bulk Protect on, say) on after 12 s
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (proc.ed_boxes_done() == boxes && std::chrono::steady_clock::now() < end && !quit_) sleep_ms(20);
    sleep_ms(200);
}

std::string EditorModel::program_for(const std::string& sample)
{
    std::string no;
    {
        std::lock_guard<std::recursive_mutex> l(m);
        for (int i = 1; i <= 128 && no.empty(); i++) {
            auto it = programs.find(prog_name(i));
            if (it == programs.end() || it->second.empty || it->second.entries.empty()) no = prog_name(i);
        }
    }
    if (no.empty()) throw Fail("no empty program left for the loop");
    status("Making program " + juce::String(no) + " for " + juce::String(sample) + "…", true);
    midi(obj_link(no, 20, sample, 16, true));
    sleep_ms(200);
    // the name, which a parameter change cannot set: the program's own dump sent back with it
    Bytes d = request_bulk("PG", no);
    if (d.size() < 408) throw Fail("program " + no + ": a short dump");
    const Bytes nm = enc(sample, 8);
    std::copy(nm.begin(), nm.end(), d.begin() + 64);
    send_bulk("PG", no, d);
    read_program(no);
    {
        std::lock_guard<std::recursive_mutex> l(m);
        prog = no;
        sel = {sample, 0};
    }
    load_program_objects(no);
    return no;
}

void EditorModel::auto_trim_loop(const Zone& z, int mode, int bpm) { job([this, z, mode, bpm] { Turbo t(proc); auto_trim_loop_job(z, mode, bpm); }); }

void EditorModel::auto_trim_loop_job(const Zone& z, int mode, int bpm)
{
    forget_history();
    if (!z.bank.empty()) throw Fail("A sample of a bank: edit the sample itself.");
    const Sample s = read_sample(z.sample, true);
    const auto param = [](int p2) -> const SampleParam& {
        for (const auto& p : ed::sample_params()) if (p.p2 == p2 && p.sub < 0) return p;
        throw Fail("no parameter " + std::to_string(p2));
    };
    const SampleParam &pmode = param(12), &pstart = param(13), &pend = param(15), &plstart = param(16), &plend = param(18);
    status("Reading the wave " + juce::String(s.wave) + "…", true);
    const std::vector<int16_t> x = read_wave(s.wave);
    const int rate = std::max(1000, read_param(param(7), s.block));   // the sampling rate
    const LoopPlan p = plan_trim_loop(x, mode, uint32_t(read_param(plstart, s.block)), uint32_t(read_param(plend, s.block)), read_param(pmode, s.block), rate, bpm);
    // in this order every value is inside the range the firmware allows when it gets it (a value outside is ignored): no loop
    // first, the end and the loop end out to the end of the wave, the starts, the loop end, the end, then the loop mode
    const int total = int(x.size());
    set_param_now(z, pmode, 0);
    set_param_now(z, pend, total);
    set_param_now(z, plend, total);
    set_param_now(z, pstart, int(p.start));
    set_param_now(z, plstart, int(p.lstart));
    set_param_now(z, plend, int(p.lend));
    set_param_now(z, pend, int(p.end));
    set_param_now(z, pmode, p.mode);
    const Sample& got = read_sample(z.sample, true);   // what the sampler took
    const bool ok = read_param(pstart, got.block) == int(p.start) && read_param(pend, got.block) == int(p.end) &&
                    read_param(plstart, got.block) == int(p.lstart) && read_param(plend, got.block) == int(p.lend);
    const juce::String points = juce::String(z.sample) + ": start " + juce::String(read_param(pstart, got.block)) + ", end " + juce::String(read_param(pend, got.block)) +
                                ", loop " + juce::String(read_param(plstart, got.block)) + "–" + juce::String(read_param(plend, got.block)) + " of " +
                                juce::String(total) + " words" +
                                (p.beats ? juce::String("; ") + (p.beats % 4 == 0 ? juce::String(p.beats / 4) + (p.beats == 4 ? " bar" : " bars")
                                                                                  : juce::String(p.beats) + (p.beats == 1 ? " beat" : " beats")) +
                                               " at " + juce::String(p.bpm, 2) + " BPM"
                                         : juce::String());
    if (!ok) { status("The sampler did not take all of it: " + points, false); changed(); return; }
    const std::string no = program_for(z.sample);
    status("Program " + juce::String(no) + " \"" + juce::String(trim_name(z.sample.substr(0, 8))) + "\" is ready to play. " + points, false);
    changed();
}

// ==================================================================================================== edits
void EditorModel::select_program(const std::string& n)
{
    { std::lock_guard<std::recursive_mutex> l(m); prog = n; sel = {}; }
    status("Reading program " + juce::String(n) + "…", true);
    job([this, n] { Turbo t(proc); read_program(n); load_program_objects(n); status("", false); changed(); });
}

// a sample parameter of a zone: the bank's value when the bank overrides it, else the sample's
void EditorModel::set_param_now(const Zone& z, const SampleParam& p, int v)
{
    std::string target;
    int ttype;
    {
        std::lock_guard<std::recursive_mutex> l(m);
        Bank* b = nullptr;
        if (!z.bank.empty()) { auto it = banks.find(z.bank); if (it != banks.end() && bank_enabled(&it->second, p.p2)) b = &it->second; }
        if (b) { write_param(p, b->block, v); target = z.bank; ttype = 17; }
        else { auto it = samples.find(z.sample); if (it == samples.end()) return; write_param(p, it->second.block, v); target = z.sample; ttype = 16; }
    }
    const int size = p.bit >= 0 || p.bits >= 0 ? 1 : p.size;
    const uint32_t mask = size == 4 ? 0xFFFFFFFFu : (1u << (8 * size)) - 1;
    std::vector<int> addr = {2, p.p2};
    if (p.sub >= 0) addr.push_back(p.sub);
    if (p.sub2 >= 0) addr.push_back(p.sub2);
    Bytes bytes = cat({obj_select(target, ttype), obj_edit(addr, uint32_t(v) & mask, size)});
    if (p.both >= 0) { const Bytes r = obj_edit({2, p.p2, 1}, uint32_t(v) & mask, size); bytes.insert(bytes.end(), r.begin(), r.end()); }   // the R side
    midi(bytes);
    sleep_ms(30);
}

bool EditorModel::current_param(const Zone& z, const SampleParam& p, int& out)
{
    std::lock_guard<std::recursive_mutex> l(m);
    if (!z.bank.empty()) {
        auto it = banks.find(z.bank);
        if (it != banks.end() && bank_enabled(&it->second, p.p2)) { out = read_param(p, it->second.block); return true; }
    }
    auto it = samples.find(z.sample);
    if (it == samples.end()) return false;
    out = read_param(p, it->second.block);
    return true;
}

void EditorModel::record(const std::string& label, const std::string& key, std::function<void()> undo, std::function<void()> redo)
{
    EditHistory::Entry e;
    e.label = label;
    e.key = key;
    e.undo = std::move(undo);
    e.redo = std::move(redo);
    std::lock_guard<std::recursive_mutex> l(m);
    hist_.push(std::move(e), juce::Time::getMillisecondCounter());
}

void EditorModel::set_param(const Zone& z, const SampleParam& p, int v)
{
    job([this, z, p, v] {
        int old = 0;
        const bool have = current_param(z, p, old);
        set_param_now(z, p, v);
        if (have && old != v)
            record(p.label, "s:" + z.sample + ":" + z.bank + ":" + std::to_string(p.p2) + ":" + std::to_string(p.sub) + ":" + std::to_string(p.sub2) + ":" + std::to_string(p.bit),
                   [this, z, p, old] { set_param_now(z, p, old); }, [this, z, p, v] { set_param_now(z, p, v); });
        changed();
    });
}

void EditorModel::set_easy_now(const std::string& prog_no, int idx, const EasyParam& e, int v)
{
    {
        std::lock_guard<std::recursive_mutex> l(m);
        auto& es = programs[prog_no].entries;
        if (idx < 0 || idx >= int(es.size())) return;
        es[size_t(idx)].ee[size_t(e.off)] = uint8_t(v & 255);
    }
    midi(cat({obj_select(prog_no, 20), obj_edit({2, idx / 100, idx % 100, e.p4, 0}, uint32_t(v) & 255, 1)}));
    sleep_ms(30);
}

void EditorModel::set_easy(const std::string& prog_no, int idx, const EasyParam& e, int v)
{
    job([this, prog_no, idx, e, v] {
        int old = -1;
        {
            std::lock_guard<std::recursive_mutex> l(m);
            auto pit = programs.find(prog_no);
            if (pit != programs.end() && idx >= 0 && idx < int(pit->second.entries.size())) old = pit->second.entries[size_t(idx)].ee[size_t(e.off)];
        }
        set_easy_now(prog_no, idx, e, v);
        if (old >= 0 && old != (v & 255))
            record(e.label, "e:" + prog_no + ":" + std::to_string(idx) + ":" + std::to_string(e.p4),
                   [this, prog_no, idx, e, old] { set_easy_now(prog_no, idx, e, old); }, [this, prog_no, idx, e, v] { set_easy_now(prog_no, idx, e, v); });
        changed();
    });
}

void EditorModel::set_zone_range(const Zone& z, int kl, int kh, int vl, int vh, int orig)
{
    job([this, z, kl, kh, vl, vh, orig] {
        auto byP = [](int p2, int off) -> const SampleParam* {
            for (const auto& p : ed::sample_params()) if (p.p2 == p2 && p.off == off) return &p;
            return nullptr;
        };
        std::vector<std::pair<const SampleParam*, int>> edits;
        if (kl != z.raw.kl) edits.push_back({byP(11, 59), kl});
        if (kh != z.raw.kh) edits.push_back({byP(10, 58), kh});
        if (vl != z.raw.vl) edits.push_back({byP(38, 115), vl});
        if (vh != z.raw.vh) edits.push_back({byP(37, 114), vh});
        if (orig != z.orig) edits.push_back({byP(6, 46), orig});
        for (auto [p, v] : edits) if (p) set_param_now(z, *p, v);
        // a program limit narrower than the new range would hide it: widen the limit to the range
        Entry e;
        std::string pn;
        {
            std::lock_guard<std::recursive_mutex> l(m);
            pn = prog;
            const auto& es = programs[pn].entries;
            if (z.idx >= int(es.size())) { changed(); return; }
            e = es[size_t(z.idx)];
        }
        if (e.type == 16) {
            auto ez = [](int p4) { for (const auto& x : ed::easy_params()) if (x.p4 == p4) return x; return ed::easy_params()[0]; };
            if (e.ee[31] > kl) set_easy_now(pn, z.idx, ez(8), kl);
            if (e.ee[30] < kh) set_easy_now(pn, z.idx, ez(7), kh);
            if (e.ee[34] > vl) set_easy_now(pn, z.idx, ez(11), vl);
            if (e.ee[33] < vh) set_easy_now(pn, z.idx, ez(10), vh);
        }
        status("", false);
        changed();
    });
}

// ---- program-wide settings and effects: read with parameter requests (a batch at a time), changed with object edits (P1 = 1) ----
std::map<std::string, int> EditorModel::request_params(const std::string& prog_no, const std::vector<std::pair<std::vector<int>, bool>>& list)
{
    std::map<std::string, int> out;
    for (size_t i = 0; i < list.size(); i += 12) {
        const size_t n = std::min<size_t>(12, list.size() - i);
        Bytes bytes = obj_select(prog_no, 20);
        std::vector<Match> ms;
        for (size_t j = i; j < i + n; j++) {
            const std::vector<int> P = list[j].first;
            const Bytes r = cat({{0xF0, 0x43, 0x30, 0x58, 0x01}, Bytes(P.begin(), P.end()), {0xF7}});
            bytes.insert(bytes.end(), r.begin(), r.end());
            ms.push_back([P](const Bytes& m) {
                if (m.size() < 12 || m[1] != 0x43 || m[3] != 0x58 || m[4] != 1) return false;
                for (size_t k = 0; k < 6; k++) if (m[5 + k] != P[k]) return false;
                return true;
            });
        }
        midi(bytes);
        const auto got = wait_all(ms, 2500);
        for (size_t j = 0; j < n; j++) {
            const Bytes& m = got[j];
            if (m.empty()) continue;
            const size_t nb = (m.size() - 12) / 2;
            int64_t v = 0;
            for (size_t k = 0; k < nb; k++) v = v * 256 + ((m[11 + 2 * k] << 4) | (m[12 + 2 * k] & 15));
            if (list[i + j].second && nb && v >= (int64_t(1) << (8 * nb - 1))) v -= int64_t(1) << (8 * nb);
            out[pkey(list[i + j].first)] = int(v);
        }
    }
    return out;
}

std::vector<int> EditorModel::read_fx_params(const std::string& prog_no, int e, int type, std::vector<bool>* have)
{
    const FxTypeDef& t = ed::fx_type(type);
    std::vector<std::pair<std::vector<int>, bool>> list;
    for (int k = 0; k < t.count; k++) list.push_back({{1, 21, e, 5, k, 0}, true});
    const auto v = request_params(prog_no, list);
    std::vector<int> out(size_t(t.count), 0);
    if (have) have->assign(size_t(t.count), false);
    for (int k = 0; k < t.count; k++) {
        auto it = v.find(pkey({1, 21, e, 5, k, 0}));
        if (it != v.end()) { out[size_t(k)] = it->second; if (have) (*have)[size_t(k)] = true; }
    }
    return out;
}

void EditorModel::read_program_params(const std::string& prog_no)
{
    if (reading_pp_ == prog_no) return;
    reading_pp_ = prog_no;
    job([this, prog_no] { Turbo t(proc); read_program_params_job(prog_no); reading_pp_.clear(); changed(); },
        [this](const std::string& err) { reading_pp_.clear(); status(err, false); });
}

void EditorModel::read_program_params_job(const std::string& prog_no)
{
    std::vector<std::pair<std::vector<int>, bool>> list;
    for (const auto& p : ed::prog_params())
        if (!p.a5000 || a5000()) list.push_back({{1, p.p2, p.p3, p.p4, 0, 0}, p.min < 0});
    for (int e = 0; e < nfx(); e++) {
        list.push_back({{1, 21, e, 4, 0, 0}, false});
        for (const auto& c : ed::fx_common()) list.push_back({{1, 21, e, c.p4, 0, 0}, c.min < 0});
    }
    ProgParams pp;
    pp.v = request_params(prog_no, list);
    for (int e = 0; e < nfx(); e++) {
        auto it = pp.v.find(pkey({1, 21, e, 4, 0, 0}));
        std::vector<bool> have;
        pp.fx.push_back(read_fx_params(prog_no, e, it != pp.v.end() ? it->second : 0, &have));
        pp.fx_have.push_back(have);
    }
    std::lock_guard<std::recursive_mutex> l(m);
    pparams[prog_no] = std::move(pp);
}

void EditorModel::set_prog_param_now(const std::string& prog_no, const std::vector<int>& P, int value, int size)
{
    { std::lock_guard<std::recursive_mutex> l(m); auto it = pparams.find(prog_no); if (it != pparams.end()) it->second.v[pkey(P)] = value; }
    midi(cat({obj_select(prog_no, 20), obj_edit(P, uint32_t(value), size)}));
    sleep_ms(30);
}

void EditorModel::set_prog_param(const std::string& prog_no, std::vector<int> P, int value, int size)
{
    job([this, prog_no, P, value, size] {
        int old = 0;
        bool have = false;
        {
            std::lock_guard<std::recursive_mutex> l(m);
            auto it = pparams.find(prog_no);
            if (it != pparams.end()) { auto vit = it->second.v.find(pkey(P)); if (vit != it->second.v.end()) { old = vit->second; have = true; } }
        }
        set_prog_param_now(prog_no, P, value, size);
        if (have && old != value) {
            std::string label = "Program parameter";
            for (const auto& pp : ed::prog_params()) if (pkey({pp.p2, pp.p3, pp.p4}) == pkey(P) || pkey({pp.p2, pp.p3, pp.p4, 0}) == pkey(P)) { label = pp.label; break; }
            record(label, "p:" + prog_no + ":" + pkey(P),
                   [this, prog_no, P, old, size] { set_prog_param_now(prog_no, P, old, size); }, [this, prog_no, P, value, size] { set_prog_param_now(prog_no, P, value, size); });
        }
        changed();
    });
}

void EditorModel::set_fx_param_now(const std::string& prog_no, int e, int k, int value)
{
    {
        std::lock_guard<std::recursive_mutex> l(m);
        auto it = pparams.find(prog_no);
        if (it != pparams.end() && e < int(it->second.fx.size()) && k < int(it->second.fx[size_t(e)].size())) {
            it->second.fx[size_t(e)][size_t(k)] = value;
            it->second.fx_have[size_t(e)][size_t(k)] = true;
        }
    }
    midi(cat({obj_select(prog_no, 20), obj_edit({1, 21, e, 5, k, 0}, uint32_t(value), 2)}));
    sleep_ms(30);
}

void EditorModel::set_fx_param(const std::string& prog_no, int e, int k, int value)
{
    job([this, prog_no, e, k, value] {
        int old = 0;
        bool have = false;
        {
            std::lock_guard<std::recursive_mutex> l(m);
            auto it = pparams.find(prog_no);
            if (it != pparams.end() && e < int(it->second.fx.size()) && k < int(it->second.fx[size_t(e)].size()) && it->second.fx_have[size_t(e)][size_t(k)]) {
                old = it->second.fx[size_t(e)][size_t(k)];
                have = true;
            }
        }
        set_fx_param_now(prog_no, e, k, value);
        if (have && old != value)
            record("Effect " + std::to_string(e + 1) + " parameter " + std::to_string(k + 1), "f:" + prog_no + ":" + std::to_string(e) + ":" + std::to_string(k),
                   [this, prog_no, e, k, old] { set_fx_param_now(prog_no, e, k, old); }, [this, prog_no, e, k, value] { set_fx_param_now(prog_no, e, k, value); });
    });
}

void EditorModel::undo()
{
    job([this] {
        std::optional<EditHistory::Entry> e;
        { std::lock_guard<std::recursive_mutex> l(m); e = hist_.take_undo(); }
        if (!e) return;
        try { e->undo(); } catch (...) { std::lock_guard<std::recursive_mutex> l(m); hist_.give_back_undo(*e); throw; }
        const juce::String label = juce::String(e->label);
        { std::lock_guard<std::recursive_mutex> l(m); hist_.done_undo(std::move(*e)); }
        status("Undone: " + label + ".", false);
        changed();
    });
}

void EditorModel::redo()
{
    job([this] {
        std::optional<EditHistory::Entry> e;
        { std::lock_guard<std::recursive_mutex> l(m); e = hist_.take_redo(); }
        if (!e) return;
        try { e->redo(); } catch (...) { std::lock_guard<std::recursive_mutex> l(m); hist_.give_back_redo(*e); throw; }
        const juce::String label = juce::String(e->label);
        { std::lock_guard<std::recursive_mutex> l(m); hist_.done_redo(std::move(*e)); }
        status("Done again: " + label + ".", false);
        changed();
    });
}

int EditorModel::wave_state(const std::string& sample)
{
    std::lock_guard<std::recursive_mutex> l(m);
    auto it = waves_.find(sample);
    return it == waves_.end() ? 0 : it->second.state;
}

const std::vector<int16_t>* EditorModel::wave_words(const std::string& sample, bool right)
{
    auto it = waves_.find(sample);
    if (it == waves_.end() || it->second.state != 2) return nullptr;
    const auto& v = right ? it->second.r : it->second.l;
    return v.empty() ? nullptr : &v;
}

int EditorModel::sample_rate_of(const std::string& sample)
{
    auto it = samples.find(sample);
    if (it == samples.end()) return 0;
    for (const auto& p : ed::sample_params()) if (p.p2 == 7 && p.sub < 0) return read_param(p, it->second.block);
    return 0;
}

void EditorModel::load_wave(const std::string& sample, bool again)
{
    {
        std::lock_guard<std::recursive_mutex> l(m);
        if (again) waves_.erase(sample);
        auto& w = waves_[sample];
        if (w.state == 1 || w.state == 2) return;
        w.state = 1;
    }
    job([this, sample] {
        Turbo t(proc);
        try {
            std::string wl, wr;
            {
                std::lock_guard<std::recursive_mutex> l(m);
                auto it = samples.find(sample);
                if (it == samples.end()) throw Fail("no sample " + sample);
                wl = it->second.wave;
                if (it->second.stereo) wr = it->second.wave_r;
            }
            status("Reading the wave " + juce::String(wl) + "…", true);
            std::vector<int16_t> l = read_wave(wl), r;
            if (!wr.empty()) r = read_wave(wr);
            std::lock_guard<std::recursive_mutex> g(m);
            size_t total = 0;
            for (const auto& kv : waves_) total += kv.second.l.size() + kv.second.r.size();
            if (total + l.size() + r.size() > (8u << 20))   // over ~16 MB: keep only this one
                for (auto it = waves_.begin(); it != waves_.end();) { if (it->first != sample) it = waves_.erase(it); else ++it; }
            auto& w = waves_[sample];
            w.l = std::move(l);
            w.r = std::move(r);
            w.state = 2;
            status("", false);
        } catch (const std::exception& e) {
            { std::lock_guard<std::recursive_mutex> g(m); waves_[sample].state = 3; }
            status("The wave of " + juce::String(sample) + " could not be read: " + juce::String(e.what()), false);
        }
        changed();
    });
}

bool EditorModel::group_copyable(const std::string& g) { return g != "Wave" && g != "In this program"; }
bool EditorModel::param_copyable(const SampleParam& p)
{
    if (!group_copyable(p.group)) return false;
    return !(p.p2 == 10 || p.p2 == 11 || p.p2 == 37 || p.p2 == 38 || p.p2 == 6);   // key range, velocity range, original key
}

bool EditorModel::copy_zone(const Zone& z, const std::string& group)
{
    if (!group_copyable(group)) return false;
    std::vector<std::pair<int, int>> out;
    const auto& all = ed::sample_params();
    for (size_t i = 0; i < all.size(); i++) {
        if (group != all[i].group || !param_copyable(all[i])) continue;
        int v;
        if (current_param(z, all[i], v)) out.push_back({int(i), v});
    }
    if (out.empty()) return false;
    std::lock_guard<std::recursive_mutex> l(m);
    clip_ = std::move(out);
    clip_group_ = group;
    clip_from_ = z.sample;
    return true;
}

void EditorModel::paste_zone(const Zone& z, const std::string& group)
{
    std::vector<std::pair<int, int>> clip;
    {
        std::lock_guard<std::recursive_mutex> l(m);
        if (clip_group_ != group) return;
        clip = clip_;
    }
    job([this, z, clip, group] {
        const auto& all = ed::sample_params();
        // one step: the values the zone has now, to put back, and the values pasted
        std::vector<std::pair<int, int>> before, after;
        for (const auto& [i, v] : clip) {
            if (i < 0 || i >= int(all.size())) continue;
            int old;
            if (!current_param(z, all[size_t(i)], old)) continue;
            before.push_back({i, old});
            after.push_back({i, v});
        }
        if (after.empty()) return;
        status("Pasting the " + juce::String(group) + " settings on " + juce::String(z.sample) + "…", true);
        auto apply = [this, z](std::vector<std::pair<int, int>> list) {
            Turbo t(proc);
            for (const auto& [i, v] : list) set_param_now(z, ed::sample_params()[size_t(i)], v);
        };
        apply(after);
        record("Paste " + group, "", [apply, before] { apply(before); }, [apply, after] { apply(after); });
        status("The " + juce::String(group) + " settings are on " + juce::String(z.sample) + ".", false);
        changed();
    });
}

void EditorModel::set_fx_type(const std::string& prog_no, int e, int type)   // the sampler loads the type's own settings: read them back
{
    status("Loading effect " + juce::String(e + 1) + "…", true);
    job([this, prog_no, e, type] {
        midi(cat({obj_select(prog_no, 20), obj_edit({1, 21, e, 4, 0, 0}, uint32_t(type), 1)}));
        sleep_ms(300);
        std::vector<bool> have;
        auto fx = read_fx_params(prog_no, e, type, &have);
        {
            std::lock_guard<std::recursive_mutex> l(m);
            auto it = pparams.find(prog_no);
            if (it != pparams.end() && e < int(it->second.fx.size())) {
                it->second.v[pkey({1, 21, e, 4, 0, 0})] = type;
                it->second.fx[size_t(e)] = fx;
                it->second.fx_have[size_t(e)] = have;
            }
        }
        status("", false);
        changed();
    });
}

void EditorModel::link(const std::string& prog_no, const std::string& name, int type, bool on, const std::string& done)
{
    if (on) status("Adding " + juce::String(name) + "…", true);
    job([this, prog_no, name, type, on, done] {
        forget_history();
        size_t before;
        { std::lock_guard<std::recursive_mutex> l(m); before = programs[prog_no].entries.size(); }
        midi(obj_link(prog_no, 20, name, type, on));
        sleep_ms(250);
        read_program(prog_no);
        load_program_objects(prog_no);
        size_t after;
        { std::lock_guard<std::recursive_mutex> l(m); after = programs[prog_no].entries.size(); }
        if (on && after == before) {
            if (std::getenv("ASERIES_LOG")) std::fprintf(stderr, "A-Series: link %s (%d) into program %s: the program still has %zu entries\n", name.c_str(), type, prog_no.c_str(), after);
            status("The sampler did not add " + juce::String(name) + " to this program. It may be in it already, or the program is full; a sample that belongs to a bank goes in with its bank.", false);
        } else status(done, false);
        changed();
    });
}

// ==================================================================================================== WAV / AIFF in
namespace {
struct Audio { std::vector<std::vector<int16_t>> ch; int rate = 44100; bool loop = false; uint32_t loop0 = 0, loop1 = 0; uint32_t root = 60; };

Audio parse_audio(const juce::File& f)
{
    juce::AudioFormatManager fm;
    fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r(fm.createReaderFor(f));
    if (!r) throw Fail(f.getFileName().toStdString() + ": not a WAV or AIFF file");
    if (r->lengthInSamples <= 0) throw Fail(f.getFileName().toStdString() + ": no sound in the file");
    if (r->sampleRate > 65535) throw Fail(f.getFileName().toStdString() + ": sampling rate above 65,535 Hz");
    // mono stays mono; two channels or more give a stereo sample from the first two (left, right)
    const int nch = r->numChannels >= 2 ? 2 : 1;
    const int n = int(std::min<juce::int64>(r->lengthInSamples, 1 << 28));
    juce::AudioBuffer<float> buf(int(r->numChannels), n);
    r->read(&buf, 0, n, 0, true, true);
    Audio a;
    a.rate = int(std::lround(r->sampleRate));
    for (int c = 0; c < nch; c++) {
        auto v = std::vector<int16_t>(size_t(n));
        const float* s = buf.getReadPointer(c);
        for (int i = 0; i < n; i++) v[size_t(i)] = int16_t(std::clamp(std::lround(s[i] * 32767.0), -32768L, 32767L));
        a.ch.push_back(std::move(v));
    }
    const auto& md = r->metadataValues;
    if (md.getValue("NumSampleLoops", "0").getIntValue() > 0) {
        a.loop = true;
        a.loop0 = uint32_t(md.getValue("Loop0Start", "0").getLargeIntValue());
        a.loop1 = uint32_t(md.getValue("Loop0End", "0").getLargeIntValue());
    }
    return a;
}

void put16(Bytes& b, size_t o, uint32_t v) { b[o] = uint8_t(v); b[o + 1] = uint8_t(v >> 8); }
void put32(Bytes& b, size_t o, uint32_t v) { for (int k = 0; k < 4; k++) b[o + size_t(k)] = uint8_t(v >> (8 * k)); }
void tag(Bytes& b, size_t o, const char* t) { std::memcpy(&b[o], t, 4); }

Bytes wav_bytes(const Audio& a)   // a 16-bit WAV (with a smpl chunk for a loop)
{
    const uint32_t ch = uint32_t(a.ch.size()), n = uint32_t(a.ch[0].size()), smpl = a.loop ? 68 : 0;
    const size_t size = 44 + 2 * ch * n + (smpl ? smpl + 8 : 0);
    Bytes b(size, 0);
    tag(b, 0, "RIFF"); put32(b, 4, uint32_t(size - 8)); tag(b, 8, "WAVE");
    tag(b, 12, "fmt "); put32(b, 16, 16); put16(b, 20, 1); put16(b, 22, ch); put32(b, 24, uint32_t(a.rate));
    put32(b, 28, uint32_t(a.rate) * 2 * ch); put16(b, 32, 2 * ch); put16(b, 34, 16);
    size_t o = 36;
    if (smpl) {
        tag(b, o, "smpl"); put32(b, o + 4, smpl); put32(b, o + 8 + 12, uint32_t(std::lround(1e9 / a.rate))); put32(b, o + 8 + 16, a.root);
        put32(b, o + 8 + 28, 1); put32(b, o + 8 + 44, 0); put32(b, o + 8 + 48, a.loop0); put32(b, o + 8 + 52, a.loop1);
        o += 8 + smpl;
    }
    tag(b, o, "data"); put32(b, o + 4, 2 * ch * n); o += 8;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t c = 0; c < ch; c++, o += 2) put16(b, o, uint16_t(a.ch[c][i]));
    return b;
}

std::string short_name(const juce::File& f, std::set<std::string>& taken)
{
    std::string base;
    for (char c : f.getFileNameWithoutExtension().toUpperCase().toStdString())
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') base += c;
    base = base.substr(0, 8);
    if (base.empty()) base = "SAMPLE";
    std::string n = base;
    for (int k = 2; taken.count(lower(n)); k++) { const std::string suf = "_" + std::to_string(k); n = base.substr(0, 8 - suf.size()) + suf; }
    taken.insert(lower(n));
    return n;
}
}  // namespace

void EditorModel::import_files(std::vector<juce::File> files, const std::string& prog_no, int key)
{
    job([this, files, prog_no, key] {
        forget_history();
        Turbo t(proc);
        const auto t0 = std::chrono::steady_clock::now();
        import_job(files, prog_no, key);
        if (std::getenv("ASERIES_LOG"))   // (tests/vst3_host.cpp)
            std::fprintf(stderr, "A-Series: %d file(s) brought in in %.1f s\n", int(files.size()),
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        status("", false);
        changed();
    });
}

// Files in through an emulated disk: the firmware's own import (DISK, Import) reads them over SCSI in a moment, where SysEx would take
// seconds per second of sound (FINDINGS 22).  The files go as 16-bit WAVs onto a FAT16 volume on a free SCSI id, a key script mounts
// it and imports each file, and SysEx then puts the new samples into the program and maps them.  The sampler names a sample after its
// file's 8.3 name, so the names are 8 characters.
std::vector<std::string> EditorModel::import_job(const std::vector<juce::File>& files, const std::string& prog_no, int key)
{
    struct Item { std::string name; Bytes bytes; };
    std::vector<Item> items;
    std::set<std::string> taken;
    { std::lock_guard<std::recursive_mutex> l(m); for (const auto& o : objects) taken.insert(lower(o.name)); }
    for (const auto& f : files) { Item it; it.bytes = wav_bytes(parse_audio(f)); it.name = short_name(f, taken); items.push_back(std::move(it)); }
    status("Bringing in " + juce::String(int(items.size())) + (items.size() == 1 ? " file…" : " files…"), true);
    const int id = proc.ed_free_id();
    if (id < 0) throw Fail("no free SCSI id for the transfer disk (ids 2, 3, 5 and 6 are in use)");
    // the transfer disk: FAT16, 8 MB and up
    size_t bytes = 0;
    for (const auto& it : items) bytes += it.bytes.size();
    const size_t MB = 1 << 20, total = (std::max<size_t>(8 * MB, size_t(double(bytes) * 1.05) + 4 * MB) + MB - 1) / MB * MB;
    a4000fs::SectorImage img(total / 512);
    std::string err;
    a4000fs::FatVolume vol;
    if (!a4000fs::FatVolume::format(img, a4000fs::Layout::Flat, "A4K EDITOR", &err) || !vol.open(img, &err)) throw Fail("the transfer disk: " + err);
    for (const auto& it : items)
        if (!vol.write_file(it.name + ".WAV", it.bytes, std::time(nullptr), &err)) throw Fail("the transfer disk: " + err);
    proc.ed_attach_disk(id, std::make_shared<std::vector<uint8_t>>(std::move(img.data)));
    struct Off { Processor& p; ~Off() { p.ed_detach_disk(); } } off{proc};   // (only for the import: off the bus again after it)
    sleep_ms(100);
    // DISK, Disk page: the id, mount off and on (the firmware reads the new disk); Import page: the last drive (the transfer disk has
    // the highest id that is mounted), the file list from its top, then each file: knob 4 IMPORT, knob 5 YES
    std::vector<std::string> steps = {"DISK", "W400", "T:Disk:F5", "E1:-24", "W500", "E1:" + std::to_string(id), "W250", "E2:-1", "W700", "E2:1",
                                      "W1500", "T:Import:F6", "W400", "E1:8", "W500", "E3:-40", "W600", "U:ImportLabel:E3:1", "W250"};
    for (size_t i = 0; i < items.size(); i++) {
        if (i) { steps.push_back("E3:1"); steps.push_back("W250"); }
        steps.push_back("KNOB4");
        steps.push_back("C:ImportFile:KNOB5:3000");
        steps.push_back("W300");
        steps.push_back("D:1500");                     // the import reads the file: until the disk has been quiet for 1.5 s
    }
    steps.push_back("PLAY");
    steps.push_back("W400");
    proc.ed_keys(steps);
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(30000 + 8000 * int(items.size()) + int(bytes / 100));   // (10 s a MB at the most)
    std::string fail;
    int st;
    while ((st = proc.ed_keys_state(fail)) == 0) {
        if (quit_) throw Fail("closed");
        if (std::chrono::steady_clock::now() > end) throw Fail("the sampler's import did not finish");
        sleep_ms(20);
    }
    if (st < 0) throw Fail(fail == "ImportFile" ? "the sampler did not ask to import a file: is the disk mounted?" : "the sampler's " + fail + " page did not come up");
    {   // the transfer disk unmounted (it leaves the bus after this, so the sampler must not list it); a failure here is not the import's
        proc.ed_keys({"DISK", "W400", "T:Disk:F5", "W400", "E1:-24", "W500", "E1:" + std::to_string(id), "W250", "E2:-1", "W700", "PLAY", "W400"});
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        std::string f2;
        while (proc.ed_keys_state(f2) == 0 && std::chrono::steady_clock::now() < until && !quit_) sleep_ms(20);
    }
    // into the program, mapped: one file over the keyboard with its root where it was dropped, several one key each from there
    const Bytes ol = request_bulk("OL", "Object List");
    std::set<std::string> have;
    for (size_t k = 0; k + 17 <= ol.size(); k += 17) have.insert(lower(trim_name(dec(&ol[k + 1], 16))));
    std::string missing;
    for (const auto& it : items) if (!have.count(lower(it.name))) missing += (missing.empty() ? "" : ", ") + it.name;
    if (!missing.empty()) throw Fail("the sampler did not import " + missing + " (is it on a DISK page with a box open?)");
    { std::lock_guard<std::recursive_mutex> l(m); for (const auto& it : items) objects.push_back({16, it.name}); }
    // a note in a file's name (C3, F#2) is where that file goes, when every file has one; otherwise one key each from `key`
    std::vector<int> named;
    for (const auto& f : files) named.push_back(zonetemplate::note_from_name(f.getFileNameWithoutExtension().toStdString()));
    const bool by_name = !named.empty() && std::all_of(named.begin(), named.end(), [](int n) { return n >= 0; });
    for (size_t i = 0; i < items.size(); i++) {
        const int k = by_name ? named[i] : std::min(127, key + int(i)), lo = items.size() == 1 ? 0 : k, hi = items.size() == 1 ? 127 : k;
        midi(obj_link(prog_no, 20, items[i].name, 16, true));
        sleep_ms(150);
        midi(cat({obj_select(items[i].name, 16), obj_edit({2, 6, 0}, uint32_t(k), 1), obj_edit({2, 6, 1}, uint32_t(k), 1), obj_edit({2, 11}, uint32_t(lo), 1),
                  obj_edit({2, 10}, uint32_t(hi), 1)}));
        sleep_ms(60);
    }
    read_program(prog_no);
    for (const auto& it : items) read_sample(it.name, true);
    load_program_objects(prog_no);
    std::vector<std::string> names;
    for (const auto& it : items) names.push_back(it.name);
    return names;
}

// ==================================================================================================== loop remix
namespace {
// The slices of the region in another order (the first stays first, it carries the downbeat), about a quarter of them changed as the
// variation says.  Each slice is faded in and out over 32 words so that the new joins do not click.
std::vector<std::vector<int16_t>> remix(const std::vector<std::vector<int16_t>>& in, size_t r0, size_t r1, int variation, int slices, uint32_t seed)
{
    std::mt19937 rng(seed);
    const size_t len = r1 - r0, sl = len / size_t(slices);
    std::vector<int> order(static_cast<size_t>(slices));
    for (int i = 0; i < slices; i++) order[size_t(i)] = i;
    std::shuffle(order.begin() + 1, order.end(), rng);
    std::vector<int> fx(size_t(slices), 0);
    std::vector<int> pick(static_cast<size_t>(slices - 1));
    for (int i = 0; i < slices - 1; i++) pick[size_t(i)] = i + 1;
    std::shuffle(pick.begin(), pick.end(), rng);
    for (int k = 0; k < std::max(1, slices / 4); k++) fx[size_t(pick[size_t(k)])] = 1;
    std::vector<std::vector<int16_t>> out(in.size(), std::vector<int16_t>(sl * size_t(slices)));
    for (size_t c = 0; c < in.size(); c++) {
        const auto& x = in[c];
        for (int i = 0; i < slices; i++) {
            const size_t src = r0 + size_t(order[size_t(i)]) * sl, dst = size_t(i) * sl;
            std::vector<int16_t> s(x.begin() + long(src), x.begin() + long(src + sl));
            const bool f = fx[size_t(i)] != 0;
            switch (variation) {
            case 1:   // Normal2: a changed slice stutters (its first half twice)
                if (f) for (size_t k = sl / 2; k < sl; k++) s[k] = s[k - sl / 2];
                break;
            case 2: case 3:   // Reverse1 / 2: changed slices backwards (Reverse2: every other slice as well)
                if (f || (variation == 3 && i % 2 == 1)) std::reverse(s.begin(), s.end());
                break;
            case 4:   // Break: changed slices silent
                if (f) std::fill(s.begin(), s.end(), int16_t(0));
                break;
            case 5:   // LoFi: changed slices at a quarter of the rate and 6 bits
                if (f) for (size_t k = 0; k < sl; k++) s[k] = int16_t((s[k - k % 4] / 1024) * 1024);
                break;
            case 6:   // Pitch: changed slices an octave lower (the first half at half speed), and LoFi
                if (f) { std::vector<int16_t> t(sl); for (size_t k = 0; k < sl; k++) t[k] = int16_t((s[(k / 2) - (k / 2) % 2] / 1024) * 1024); s = t; }
                break;
            case 7:   // Gate: changed slices cut off after their first half
                if (f) std::fill(s.begin() + long(sl / 2), s.end(), int16_t(0));
                break;
            default:  // Normal1: only the new order
                break;
            }
            const size_t fade = std::min<size_t>(32, sl / 4);
            for (size_t k = 0; k < fade; k++) {
                const double g = 0.5 - 0.5 * std::cos(3.141592653589793 * double(k) / double(fade));
                s[k] = int16_t(s[k] * g);
                s[sl - 1 - k] = int16_t(s[sl - 1 - k] * g);
            }
            std::copy(s.begin(), s.end(), out[c].begin() + long(dst));
        }
    }
    return out;
}
}  // namespace

void EditorModel::loop_remix(const Zone& z, int variation, int slices)
{
    job([this, z, variation, slices] { Turbo t(proc); loop_remix_job(z, variation, slices); status("", false); changed(); });
}

void EditorModel::loop_remix_job(const Zone& z, int variation, int slices)
{
    forget_history();
    if (!z.bank.empty()) throw Fail("A sample of a bank: remix the sample itself.");
    const Sample s = read_sample(z.sample, true);
    const auto param = [](int p2) -> const SampleParam& {
        for (const auto& p : ed::sample_params()) if (p.p2 == p2 && p.sub < 0) return p;
        throw Fail("no parameter " + std::to_string(p2));
    };
    const int mode = read_param(param(12), s.block);
    const int rate = read_param(param(7), s.block);
    std::vector<std::vector<int16_t>> ch;
    status("Reading the wave " + juce::String(s.wave) + "…", true);
    ch.push_back(read_wave(s.wave));
    if (s.stereo && !s.wave_r.empty()) { status("Reading the wave " + juce::String(s.wave_r) + "…", true); ch.push_back(read_wave(s.wave_r)); }
    if (ch.size() == 2 && ch[1].size() != ch[0].size()) ch.resize(1);
    const size_t n = ch[0].size();
    // the loop when there is one, else the part which plays
    const bool loops = mode == 1 || mode == 2;
    size_t r0 = size_t(read_param(param(loops ? 16 : 13), s.block)), r1 = size_t(read_param(param(loops ? 18 : 15), s.block));
    r1 = std::min(r1, n);
    if (r1 <= r0 || r1 - r0 < size_t(slices) * 64) throw Fail("the loop is too short to remix (" + std::to_string(r1 > r0 ? r1 - r0 : 0) + " words)");
    const uint32_t seed = uint32_t(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto out = remix(ch, r0, r1, variation, slices, seed);
    Audio a;
    a.ch = out;
    a.rate = rate > 0 ? rate : 44100;
    a.loop = true;
    a.loop0 = 0;
    a.loop1 = uint32_t(out[0].size() - 1);
    // a file named after the sample: the import names the new sample after it (8.3)
    std::string base;
    for (char c : z.sample) if (std::isalnum(uint8_t(c))) base += char(std::toupper(uint8_t(c)));
    base = base.substr(0, 6);
    if (base.empty()) base = "LOOP";
    const juce::File f = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile(base + "RX.WAV");
    const Bytes wav = wav_bytes(a);
    if (!f.replaceWithData(wav.data(), wav.size())) throw Fail("could not write " + f.getFullPathName().toStdString());
    std::string prog_no;
    { std::lock_guard<std::recursive_mutex> l(m); prog_no = prog; }
    const auto names = import_job({f}, prog_no, z.orig);
    f.deleteFile();
    if (names.empty()) throw Fail("the remix did not come in");
    // the remix where the original was: its keys, velocities and root; the original out of the program (it stays in memory)
    const std::string& nn = names[0];
    midi(cat({obj_select(nn, 16), obj_edit({2, 6, 0}, uint32_t(z.orig), 1), obj_edit({2, 6, 1}, uint32_t(z.orig), 1), obj_edit({2, 11}, uint32_t(z.raw.kl & 127), 1),
              obj_edit({2, 10}, uint32_t(z.raw.kh), 1), obj_edit({2, 38}, uint32_t(z.raw.vl), 1), obj_edit({2, 37}, uint32_t(z.raw.vh), 1)}));
    sleep_ms(60);
    midi(obj_link(prog_no, 20, z.sample, 16, false));
    sleep_ms(150);
    read_program(prog_no);
    read_sample(nn, true);
    load_program_objects(prog_no);
    {
        std::lock_guard<std::recursive_mutex> l(m);
        const auto& es = programs[prog_no].entries;
        for (size_t i = 0; i < es.size(); i++)
            if (lower(es[i].name) == lower(nn)) { sel = {nn, int(i)}; break; }
    }
    static const char* const kVar[] = {"Normal1", "Normal2", "Reverse1", "Reverse2", "Break", "LoFi", "Pitch", "Gate"};
    status(juce::String(nn) + ": " + juce::String(kVar[std::clamp(variation, 0, 7)]) + " remix of " + juce::String(z.sample) + " in " + juce::String(slices) +
               " slices; " + juce::String(z.sample) + " is still in memory",
           false);
}

std::string EditorModel::run_keys(const std::vector<std::string>& steps, int timeout_ms)
{
    proc.ed_keys(steps);
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::string fail;
    int st;
    while ((st = proc.ed_keys_state(fail)) == 0) {
        if (quit_) throw Fail("closed");
        if (std::chrono::steady_clock::now() > end) return "time";
        sleep_ms(20);
    }
    return st < 0 ? (fail.empty() ? "?" : fail) : "";
}

bool EditorModel::save_page_file(const Zone& z, const std::string& group, const juce::File& f, std::string& err)
{
    if (!group_copyable(group)) { err = "The " + group + " page is not saved: its numbers belong to one wave."; return false; }
    zonetemplate::Page pg;
    pg.group = group;
    for (const auto& p : ed::sample_params()) {
        if (group != p.group || !param_copyable(p)) continue;
        int v;
        if (!current_param(z, p, v)) continue;
        pg.items.push_back({p.p2, p.sub, p.sub2, p.bit, v, p.label});
    }
    if (pg.items.empty()) { err = "Nothing on this page to save."; return false; }
    const std::string t = zonetemplate::write(pg);
    if (!f.replaceWithData(t.data(), t.size())) { err = "Could not write " + f.getFullPathName().toStdString(); return false; }
    return true;
}

std::string EditorModel::load_page_file(const juce::File& f, std::string& err)
{
    const auto pg = zonetemplate::read(f.loadFileAsString().toStdString(), &err);
    if (!pg) return {};
    std::vector<std::pair<int, int>> clip;
    const auto& all = ed::sample_params();
    for (const auto& it : pg->items)
        for (size_t i = 0; i < all.size(); i++) {
            const auto& p = all[i];
            if (p.p2 == it.p2 && p.sub == it.sub && p.sub2 == it.sub2 && p.bit == it.bit && pg->group == p.group && param_copyable(p)) {
                clip.push_back({int(i), std::clamp(it.value, p.min, p.max)});
                break;
            }
        }
    if (clip.empty()) { err = "No setting in this file fits a page of this version."; return {}; }
    std::lock_guard<std::recursive_mutex> l(m);
    clip_ = std::move(clip);
    clip_group_ = pg->group;
    clip_from_ = f.getFileNameWithoutExtension().toStdString();
    return pg->group;
}

void EditorModel::export_sample(const std::string& sample, const juce::File& f)
{
    job([this, sample, f] {
        Turbo t(proc);
        Audio a;
        uint32_t loop0 = 0, loop1 = 0;
        int mode = 0, orig = 60;
        std::string wl, wr;
        {
            std::lock_guard<std::recursive_mutex> l(m);
            auto it = samples.find(sample);
            if (it == samples.end()) throw Fail("no sample " + sample);
            const auto get = [&](int p2) { for (const auto& p : ed::sample_params()) if (p.p2 == p2 && p.sub < 0) return read_param(p, it->second.block); return 0; };
            a.rate = std::max(1000, get(7));
            mode = get(12);
            loop0 = uint32_t(get(16));
            loop1 = uint32_t(get(18));
            orig = get(6);
            wl = it->second.wave;
            if (it->second.stereo) wr = it->second.wave_r;
        }
        std::vector<int16_t> l, r;
        {
            std::lock_guard<std::recursive_mutex> g(m);
            auto w = waves_.find(sample);
            if (w != waves_.end() && w->second.state == 2) { l = w->second.l; r = w->second.r; }
        }
        if (l.empty()) {
            status("Reading the wave " + juce::String(wl) + "…", true);
            l = read_wave(wl);
            if (!wr.empty()) r = read_wave(wr);
        }
        if (l.empty()) throw Fail("the wave of " + sample + " is empty");
        a.ch.push_back(std::move(l));
        if (!r.empty() && r.size() == a.ch[0].size()) a.ch.push_back(std::move(r));
        a.loop = (mode == 1 || mode == 2) && loop1 > loop0 && loop1 <= a.ch[0].size();
        a.loop0 = loop0;
        a.loop1 = loop1;
        a.root = uint32_t(std::clamp(orig, 0, 127));
        const Bytes b = wav_bytes(a);
        if (!f.replaceWithData(b.data(), b.size())) throw Fail("could not write " + f.getFullPathName().toStdString());
        status("The sample " + juce::String(sample) + " is in " + f.getFileName() + " (" + juce::String(int(a.ch[0].size())) + " words at " + juce::String(a.rate) + " Hz" +
                   (a.ch.size() == 2 ? ", stereo" : "") + (a.loop ? ", with its loop" : "") + ").", false);
    });
}

void EditorModel::rename_sample(const std::string& from, const std::string& to)
{
    job([this, from, to] { Turbo t(proc); rename_sample_job(from, to); changed(); });
}

void EditorModel::rename_sample_job(const std::string& from, const std::string& to_in)
{
    forget_history();
    const std::string to = trim_name(to_in);
    if (to == from) return;
    if (!namefont::typeable(to))
        throw Fail("A sample name has 1 to 16 characters: letters, digits, spaces and punctuation (no backslash).");
    if (!namefont::typeable(from)) throw Fail(from + ": the sampler's Rename dialog cannot show this name");
    // PLAY-SmpSel lists the samples and sample banks in ASCII order: knob 2 from the top of the list down to the sample
    std::vector<std::string> list;
    auto pad = [](std::string s) { s.resize(16, ' '); return s; };
    bool found = false;
    {
        std::lock_guard<std::recursive_mutex> l(m);
        for (const auto& o : objects) {
            if (o.type != 16 && o.type != 17) continue;
            if (o.name == to) throw Fail("There is already a sample or sample bank named " + to + ".");
            if (o.type == 16 && o.name == from) found = true;
            list.push_back(pad(o.name));
        }
    }
    if (!found) throw Fail("no sample " + from + " in the sampler's memory");
    std::sort(list.begin(), list.end());
    const int idx = int(std::find(list.begin(), list.end(), pad(from)) - list.begin());
    status("Renaming the sample " + juce::String(from) + " to " + juce::String(to) + "…", true);
    // the dialog must show the sample before anything is typed, and the new name before OK; otherwise it is cancelled
    std::vector<std::string> steps = {"PLAY", "W400", "T:SmpSel:F2", "W400", "E1:-300", "W400"};
    namefont::turns(steps, 1, idx);
    for (const char* st : {"W600", "E4:8", "W500", "KNOB5"}) steps.push_back(st);
    steps.push_back("C:Name=" + namefont::hex(from) + ":W100:3000");
    for (auto& st : namefont::type_name(from, to)) steps.push_back(std::move(st));
    steps.push_back("C:Name=" + namefont::hex(to) + ":KNOB5:3000");
    for (const char* st : {"W1000", "PLAY", "W400"}) steps.push_back(st);
    const std::string fail = run_keys(steps, 60000);
    if (!fail.empty()) {
        run_keys({"C:RenameDlg:KNOB4:800", "W500", "PLAY", "W300"}, 10000);   // (CANCEL, if the dialog is open)
        if (fail == "Name=" + namefont::hex(from)) throw Fail("the sampler's Rename dialog did not show " + from + ": nothing renamed");
        if (fail == "Name=" + namefont::hex(to)) throw Fail("the new name did not come out as typed: nothing renamed");
        throw Fail(fail == "time" ? "the sampler's Rename dialog did not finish" : "the sampler's " + fail + " page did not come up");
    }
    // the object list says whether it took
    const Bytes ol = request_bulk("OL", "Object List");
    bool has_to = false, has_from = false;
    for (size_t k = 0; k + 17 <= ol.size(); k += 17) {
        if (ol[k] != 16) continue;
        const std::string n = trim_name(dec(&ol[k + 1], 16));
        has_to = has_to || n == to;
        has_from = has_from || n == from;
    }
    if (!has_to || has_from) throw Fail("the sampler did not rename " + from);
    {
        std::lock_guard<std::recursive_mutex> l(m);
        for (auto& o : objects) if (o.type == 16 && o.name == from) o.name = to;
        auto it = samples.find(from);
        if (it != samples.end()) { Sample sm = std::move(it->second); samples.erase(it); samples[to] = std::move(sm); }
        for (auto& pr : programs) for (auto& e : pr.second.entries) if (e.type == 16 && e.name == from) e.name = to;
        for (auto& b : banks) for (auto& mm : b.second.members) if (mm == from) mm = to;
        if (sel.sample == from) sel.sample = to;
    }
    status("The sample " + juce::String(from) + " is now " + juce::String(to) + ".", false);
}

void EditorModel::remove_from_bank(const std::string& bank, const std::string& sample)
{
    job([this, bank, sample] { Turbo t(proc); bank_link_job(bank, sample, false); changed(); });
}

void EditorModel::add_to_bank(const std::string& bank, const std::string& sample)
{
    job([this, bank, sample] { Turbo t(proc); bank_link_job(bank, sample, true); changed(); });
}

std::vector<std::string> EditorModel::samples_in_no_bank()
{
    std::lock_guard<std::recursive_mutex> l(m);
    std::vector<std::string> out;
    for (const auto& o : objects)
        if (o.type == 16 && !bank_of.count(o.name)) out.push_back(o.name);
    return out;
}

void EditorModel::bank_link_job(const std::string& bank, const std::string& sample, bool on)
{
    forget_history();
    // The sampler takes the link between a bank and a sample as it takes the one between a program and a sample: F0 43 1n 58 04, the upper
    // object (the bank, type 17), the lower (the sample, type 16) and 1 to link or 0 to unlink.  bZone, the old Windows editor, sent exactly
    // this for "add to bank" and "remove from bank".  Tried on the firmware: an unlinked sample stays in memory as a sample of its own and a
    // sample that is not a member is ignored; a linked one goes to the end of the bank's list, and one that belongs to another bank is ignored
    // (a sample is in one bank at most).
    size_t n_members = 0;
    {
        std::lock_guard<std::recursive_mutex> l(m);
        auto it = banks.find(bank);
        if (it == banks.end()) throw Fail("no sample bank " + bank + " in the sampler's memory");
        const auto& mem = it->second.members;
        n_members = mem.size();
        const bool member = std::find(mem.begin(), mem.end(), sample) != mem.end();
        if (!on && !member) throw Fail(sample + " is not a member of the bank " + bank);
        if (on && member) throw Fail(sample + " is a member of the bank " + bank + " already");
        if (on) {
            auto other = bank_of.find(sample);
            if (other != bank_of.end() && other->second != bank)
                throw Fail(sample + " is in the bank " + other->second + "; a sample can be in one bank only. Take it out of that bank first.");
        }
    }
    status(juce::String(on ? "Putting the sample " : "Taking the sample ") + juce::String(sample) + (on ? " into the bank " : " out of the bank ") + juce::String(bank) + "…", true);
    midi(obj_link(bank, 17, sample, 16, on));
    sleep_ms(400);
    // the sampler's own bank says whether it took
    {
        std::lock_guard<std::recursive_mutex> l(m);
        for (auto it = bank_of.begin(); it != bank_of.end();) it = it->second == bank ? bank_of.erase(it) : std::next(it);
    }
    const size_t now = read_bank(bank, true).members.size();
    if (on ? now != n_members + 1 : now + 1 != n_members)
        throw Fail(on ? "the sampler did not put " + sample + " into the bank " + bank + " (is the bank full?)" : "the sampler did not take " + sample + " out of the bank " + bank);
    status(on ? "The sample " + juce::String(sample) + " is in the bank " + juce::String(bank) + "; it plays with the bank now."
              : "The sample " + juce::String(sample) + " is out of the bank " + juce::String(bank) + "; it is a sample of its own now.", false);
}

void EditorModel::rename_program(const std::string& prog_no, const std::string& to)
{
    job([this, prog_no, to] { rename_program_job(prog_no, to); changed(); });
}

void EditorModel::rename_program_job(const std::string& prog_no, const std::string& to_in)
{
    forget_history();
    const std::string to = trim_name(to_in);
    if (!namefont::typeable(to, 8))
        throw Fail("A program name has 1 to 8 characters: letters, digits, spaces and punctuation (no backslash).");
    status("Renaming program " + juce::String(prog_no) + " to " + juce::String(to) + "…", true);
    // the name, which a parameter change cannot set: the program's own dump sent back with it
    Bytes d = request_bulk("PG", prog_no);
    if (d.size() < 408) throw Fail("program " + prog_no + ": a short dump");
    const Bytes nm = enc(to, 8);
    std::copy(nm.begin(), nm.end(), d.begin() + 64);
    send_bulk("PG", prog_no, d);
    read_program(prog_no);
    std::string now;
    {
        std::lock_guard<std::recursive_mutex> l(m);
        auto it = programs.find(prog_no);
        if (it != programs.end()) now = it->second.name;
    }
    if (now != to) throw Fail("program " + prog_no + " did not take the name (is the sampler's Bulk Protect on?)");
    status("Program " + juce::String(prog_no) + " is now " + juce::String(to) + ".", false);
}

}  // namespace aseries
