#include "PluginProcessor.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <set>

#include "NameFont.h"
#include "PluginEditor.h"
#include "a4000.hpp"
#include "aieb1.hpp"

namespace fs = std::filesystem;

namespace aseries {

namespace {
constexpr double kCpuHz = 28000000.0;
constexpr double kSlice = 0.001;                       // machine time run between two looks at the inputs (1 ms)
constexpr int64_t kEepromFlushDelayMs = EepromSync::kDefaultDelayMs;   // ~2-2.5 s via the 500 ms keeper tick once not fast-loading
int64_t now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::string utf8(const juce::String& s) { return s.toStdString(); }
fs::path path_of(const juce::File& f) { return u8path(f.getFullPathName().toStdString()); }

// key codes as build/aseries's panel names them: F1..F6, COMMAND, ASSIGNABLE, AUDITION, PLAY, EDIT, REC, DISK, UTILITY, KNOB1..5
void key_pos(int code, int& row, int& bit)
{
    if (code < 8) { row = 0; bit = code; }
    else if (code < 14) { row = 1; bit = code - 8; }
    else { row = 2; bit = code - 14; }
}

int normalize_simm_mb(int mb) noexcept
{
    if (mb >= 128) return 128;
    if (mb >= 64) return 64;
    if (mb >= 32) return 32;
    if (mb >= 16) return 16;
    if (mb >= 8) return 8;
    return 0;
}

// the Bulk Protect switch of firmware V2 (0475mst1): the byte at 0x15F7236, which the code at 0x87C70 / 0x8A1E0 addresses
uint32_t protect_addr(a4000::Board& b)
{
    return b.read32(0x87CA4) == 0x015F7236u && b.read32(0x8A21C) == 0x015F7236u ? 0x15F7236u : 0;
}

// MIDI OUT bytes -> whole messages (running status, SysEx)
struct MidiParser {
    std::vector<uint8_t> msg;
    uint8_t status = 0;
    int need = 0;
    bool sysex = false;
    static int data_bytes(uint8_t s)
    {
        if (s < 0xF0) { const uint8_t h = s & 0xF0; return h == 0xC0 || h == 0xD0 ? 1 : 2; }
        if (s == 0xF1 || s == 0xF3) return 1;
        if (s == 0xF2) return 2;
        return 0;
    }
    template <class F> void feed(uint8_t b, F&& out)
    {
        if (b >= 0xF8) { out(&b, 1); return; }                     // real time: anywhere
        if (sysex) {
            msg.push_back(b);
            if (b == 0xF7) { out(msg.data(), int(msg.size())); msg.clear(); sysex = false; }
            else if (b & 0x80) { msg.clear(); sysex = false; }       // broken SysEx: drop it, take the status below
            else return;
        }
        if (b == 0xF0) { sysex = true; msg.assign(1, b); return; }
        if (b & 0x80) {
            status = b < 0xF0 ? b : 0;
            need = data_bytes(b);
            msg.assign(1, b);
            if (need == 0) { if (b != 0xF7) out(msg.data(), 1); msg.clear(); }
            return;
        }
        if (msg.empty()) { if (!status) return; msg.assign(1, status); need = data_bytes(status); }
        msg.push_back(b);
        if (int(msg.size()) == need + 1) { out(msg.data(), int(msg.size())); msg.clear(); }
    }
};
}  // namespace

struct Processor::Engine {
    std::unique_ptr<a4000::Board> board;
    double machine_s = 0;
    uint64_t disk_seen = 0;                            // Board::disk_bytes at the last look
    double disk_until = -1;                            // machine time until which a disk counts as at work
    double disk_last = -1;                             // machine time of the disk's last byte
    uint64_t disk_burst = 0;                           // bytes since the disk started (it counts as at work from 16 KB on)
    int enc_q[5] = {};
    double enc_next = 0;                               // machine time of the next encoder step (the panel task reads every ~5.7 ms)
    uint64_t knob_release[5] = {};
    std::vector<float> fifo;                           // 44.1 kHz, interleaved stereo, not yet played
    AdcIn adc;                                         // the host's audio input to the A/D converter's 44.1 kHz
    std::vector<float> in_l, in_r;                     // sanitized host Audio In scratch (pre-allocated off-RT)
    std::vector<int16_t> in_pcm;
    juce::LagrangeInterpolator interp[2];
    // Multiple Audio Out: the AIEB1 on the board, its 8 outputs (AS1..AS6, DIGITAL L/R) as the fifo has the main pair (8 a frame,
    // always in step with it: zeros without the board), resampled alike
    a4000::Aieb1 aieb1;
    bool aieb1_on = false;
    std::vector<std::pair<int, std::string>> events;  // this block's MIDI IN (sample, bytes)
    std::vector<float> fifo_aux;
    juce::LagrangeInterpolator interp_aux[a4000::Board::kAuxChannels];
    std::vector<int16_t> pcm_aux = std::vector<int16_t>(a4000::Board::kAuxChannels * 4096);
    std::vector<float> scratch;
    double last_pub_s = -1;
    uint64_t eeprom_seen = 0;                          // Board::eeprom_writes at the last capture
    MidiParser midi_out;
    bool a5000 = false;
    int simm = 128;
    uint64_t gen = 0;
    bool restored = false;
    juce::File floppy_target;                          // where the floppy in the drive writes back to (this thread's own copy)
    bool floppy_made = false;                          // a floppy made from a zip: written back whatever Settings' write-back says
    // the editor (Processor::ed_*)
    bool ed_mode = false;
    int ed_protect_saved = -1;
    std::vector<std::string> ed_keys;                  // the key script, run in machine time
    size_t ed_key_pos = 0;
    uint64_t ed_key_at = 0;
    bool ed_keys_on = false;
    struct KeyUp { uint64_t at; int row, bit; };
    std::vector<KeyUp> ed_key_up;
    int ed_step_tries = 0;
    uint64_t ed_step_since = 0;
    double ed_last_box = -1, ed_box_seen = -1, ed_box_pushed = -1;   // the bulk box: last look, since when it shows, when knob 5 went
    std::vector<int16_t> pcm = std::vector<int16_t>(2 * 4096);
    std::vector<float> ch;                             // one channel of the fifo for the resampler
};

const char* const Processor::kAuxBusNames[kAuxBuses] = {"AS1-AS2", "AS3-AS4", "AS5-AS6", "Digital Out", "AsgnOut L&R"};

juce::AudioProcessor::BusesProperties Processor::make_buses()
{
    // the A/D converter: off until the host routes something in (the instrument), on (the effect, A-Series FX: its main input)
    auto b = BusesProperties().withInput("Audio In", juce::AudioChannelSet::stereo(), !JucePlugin_IsSynth)
                 .withOutput("Output", juce::AudioChannelSet::stereo(), true);
    for (const char* n : kAuxBusNames) b = b.withOutput(n, juce::AudioChannelSet::stereo(), false);   // (off until the host turns them on)
    return b;
}

Processor::Processor()
    : AudioProcessor(make_buses())
{
    load_settings();
    const Settings s = settings();
    inst_a5000_ = s.a5000;
    inst_simm_ = normalize_simm_mb(s.simm);
    multi_out = s.multi_out;                           // (a project may say otherwise: setStateInformation)
    keeper_ = std::thread([this] { keeper_main(); });
    start_boot();
}

Processor::~Processor()
{
    alive_->store(false, std::memory_order_release);
    keeper_quit_ = true;
    if (keeper_.joinable()) keeper_.join();
    folder_writeback_now();
    stop_engine(false);
    ActiveStateClaims::global().release(this);
    { std::lock_guard<std::mutex> l(media_m_); media_.internal.reset(); }
    release_internal();
}

// The settings file's options: Windows %APPDATA%\A-Series\A-Series.settings, macOS ~/Library/Application Support/A-Series/,
// Linux ~/A-Series/ (JUCE's PropertiesFile places it); the EEPROMs and INTERNAL go beside it (settings_dir)
static juce::PropertiesFile::Options settings_options()
{
    juce::PropertiesFile::Options o;
    o.applicationName = "A-Series";
    o.filenameSuffix = "settings";
    o.folderName = "A-Series";
    o.osxLibrarySubFolder = "Application Support";
    return o;
}

// the settings file's folder; before m40 (when the project was A5005) the A5005 folder beside it: copied over once
juce::File Processor::settings_dir()
{
    if (const char* env = std::getenv("ASERIES_SETTINGS_DIR"); env && *env)
        return juce::File(juce::String::fromUTF8(env));
    const juce::File dir = settings_options().getDefaultFile().getParentDirectory(), old = dir.getSiblingFile("A5005");
    if (!dir.isDirectory() && old.isDirectory() && old.copyDirectoryTo(dir)) {
        const juce::File was = dir.getChildFile("A5005.settings");
        if (was.existsAsFile()) was.moveFileTo(dir.getChildFile("A-Series.settings"));
    }
    return dir;
}

void Processor::load_settings()
{
    const juce::File sf = settings_dir().getChildFile("A-Series.settings");   // (moved over from A5005 the first time)
    juce::PropertiesFile pf(sf, settings_options());
    Settings s;
    s.fw_folder = pf.getValue("fw_folder");
    if (pf.containsKey("library"))
        s.library = pf.getValue("library");
    else                                               // (before m47: the three folders of the FLOPPY, DRIVE / CD and FOLDER views)
        for (const char* k : {"browse_folder", "image_folder", "floppy_folder"})
            if (s.library.isEmpty()) s.library = pf.getValue(k);
    s.scsi_folder = pf.getValue("scsi_folder");
    s.scsi_id = pf.getIntValue("scsi_id", 2);
    if (s.scsi_id != 2 && s.scsi_id != 3 && s.scsi_id != 5 && s.scsi_id != 6) s.scsi_id = 2;   // (0, 1 and 4 are the image's, INTERNAL's, the CD's)
    s.scsi_mb = juce::jlimit(0, 2047, pf.getIntValue("scsi_mb", 0));
    s.a5000 = pf.getBoolValue("a5000", true);
    s.simm = pf.getIntValue("simm", 128);
    s.writeback = pf.getBoolValue("writeback", true);
    s.turbo_boot = pf.getBoolValue("turbo_boot", true);
    s.fast_load = pf.getBoolValue("fast_load", true);
    s.multi_out = pf.getBoolValue("multi_out", false);
    s.dac_model = pf.getBoolValue("dac_model", true);
    s.enc_midi = pf.getValue("enc_midi");
    enc_midi.load(s.enc_midi.toStdString());
    // the LCD and the framebuffer's look the user chose last: what a new instance starts with (a project's own look overrides it, setStateInformation)
    set_look(false, {pf.getIntValue("lcd_contrast", 50), pf.getIntValue("lcd_hue", 0), pf.getBoolValue("lcd_inv", false)});
    set_look(true, {pf.getIntValue("fb_contrast", 50), pf.getIntValue("fb_hue", 100), pf.getBoolValue("fb_inv", true)});
    // the sizes last used (a project's own, when it has them, replace these in setStateInformation)
    editor_width = pf.getIntValue("ui_width", 0);
    ed_w = pf.getIntValue("ui_ed_w", 1200);
    ed_h = pf.getIntValue("ui_ed_h", 760);
    ed_size = pf.getIntValue("ui_ed_size", 100);
    set_size = pf.getIntValue("ui_set_size", 0);
    s.floppy_lib = juce::StringArray::fromLines(pf.getValue("floppy_library"));
    s.floppy_lib.removeEmptyStrings();
    dac_model_ = s.dac_model;
    writeback_.store(s.writeback, std::memory_order_relaxed);
    fast_load_.store(s.fast_load, std::memory_order_relaxed);
    std::lock_guard<std::mutex> l(settings_m_);
    settings_ = s;
}

// the look as the settings page last set it, into the settings file (every new instance starts from it; a saved project keeps its own)
void Processor::remember_layout()
{
    juce::PropertiesFile pf(settings_dir().getChildFile("A-Series.settings"), settings_options());
    pf.setValue("ui_width", editor_width.load());
    pf.setValue("ui_ed_w", ed_w.load());
    pf.setValue("ui_ed_h", ed_h.load());
    pf.setValue("ui_ed_size", ed_size.load());
    pf.setValue("ui_set_size", set_size.load());
    pf.saveIfNeeded();
}

void Processor::remember_look()
{
    juce::PropertiesFile pf(settings_dir().getChildFile("A-Series.settings"), settings_options());
    pf.setValue("lcd_contrast", lcd_contrast.load());
    pf.setValue("lcd_hue", lcd_hue.load());
    pf.setValue("lcd_inv", lcd_inv.load());
    pf.setValue("fb_contrast", fb_contrast.load());
    pf.setValue("fb_hue", fb_hue.load());
    pf.setValue("fb_inv", fb_inv.load());
    pf.saveIfNeeded();
}

void Processor::save_settings()
{
    juce::PropertiesFile pf(settings_dir().getChildFile("A-Series.settings"), settings_options());
    const Settings s = settings();
    pf.setValue("fw_folder", s.fw_folder);
    pf.setValue("library", s.library);
    pf.setValue("scsi_folder", s.scsi_folder);
    pf.setValue("scsi_id", s.scsi_id);
    pf.setValue("scsi_mb", s.scsi_mb);
    pf.setValue("a5000", s.a5000);
    pf.setValue("simm", s.simm);
    pf.setValue("writeback", s.writeback);
    pf.setValue("turbo_boot", s.turbo_boot);
    pf.setValue("fast_load", s.fast_load);
    pf.setValue("multi_out", s.multi_out);
    pf.setValue("dac_model", s.dac_model);
    pf.setValue("enc_midi", s.enc_midi);
    pf.setValue("floppy_library", s.floppy_lib.joinIntoString("\n"));
    pf.saveIfNeeded();
}

void Processor::flush_enc_midi()
{
    if (!enc_midi.take_dirty()) return;
    { std::lock_guard<std::mutex> l(settings_m_); settings_.enc_midi = juce::String(enc_midi.save()); }
    save_settings();
}

Settings Processor::settings() const
{
    std::lock_guard<std::mutex> l(settings_m_);
    return settings_;
}

void Processor::set_settings(const Settings& s, bool reboot)
{
    Settings old;
    {
        std::lock_guard<std::mutex> l(settings_m_);
        old = settings_;
        settings_ = s;
        settings_.enc_midi = juce::String(enc_midi.save());   // (the learn is not the dialog's)
    }
    if (s.a5000 != old.a5000) inst_a5000_ = s.a5000;
    if (s.simm != old.simm) inst_simm_ = normalize_simm_mb(s.simm);
    dac_model_ = s.dac_model;                          // (the audio thread switches at its next block)
    writeback_.store(s.writeback, std::memory_order_relaxed);
    fast_load_.store(s.fast_load, std::memory_order_relaxed);
    save_settings();
    // the folder drive: (re)built when its folder or id changes (or on Apply folders and restart if previously unmounted)
    bool folder_mismatch = false;
    if (reboot) {
        std::lock_guard<std::mutex> l(media_m_);
        folder_mismatch = !media_.folder != s.scsi_folder.isEmpty();
    }
    if (s.scsi_folder != old.scsi_folder || s.scsi_id != old.scsi_id || s.scsi_mb != old.scsi_mb || folder_mismatch) {
        folder_writeback_now();
        std::shared_ptr<FolderDrive> d;
        std::string msg;
        if (s.scsi_folder.isNotEmpty()) {
            d = make_folder_drive(utf8(s.scsi_folder), msg, unsigned(s.scsi_mb));
            note(d ? "folder " + s.scsi_folder + " on SCSI id " + juce::String(s.scsi_id) + ": " + juce::String(msg) : juce::String(msg));
        }
        int old_id;
        {
            std::lock_guard<std::mutex> l(media_m_);
            old_id = media_.folder_id;
            media_.folder = d;
            media_.folder_id = d ? s.scsi_id : -1;
        }
        const int id = s.scsi_id;
        queue([this, d, id, old_id](Engine& e) {
            if (old_id >= 0) e.board->detach_scsi(old_id);
            if (d) {
                e.board->detach_scsi(id);
                e.board->attach_scsi_host(id, d->img.data.size(), [d](uint64_t o, uint8_t* dst, size_t n) {
                    std::lock_guard<std::mutex> l(d->m);
                    const size_t have = o < d->img.data.size() ? size_t(std::min<uint64_t>(n, d->img.data.size() - o)) : 0;
                    if (have) std::memcpy(dst, d->img.data.data() + o, have);
                    if (have < n) std::memset(dst + have, 0, n - have);
                }, false, [d](uint64_t o, const uint8_t* src, size_t n) {
                    std::lock_guard<std::mutex> l(d->m);
                    if (o >= d->img.data.size()) return;
                    std::memcpy(d->img.data.data() + o, src, size_t(std::min<uint64_t>(n, d->img.data.size() - o)));
                    d->dirty = true;
                    d->last_write = std::chrono::steady_clock::now();
                });
            }
        });
    }
    if (reboot) start_boot();
}

void Processor::restart()
{
    {
        std::lock_guard<std::mutex> l(state_m_);
        pending_state_.reset();
        missing_state_file_.clear();
        state_status_.missing_file_warn = false;
        if (state_file_.isEmpty()) state_status_.state_file.clear();
        if (!state_status_.missing_dir_warn) state_status_.note.clear();
    }
    start_boot();
}

void Processor::set_instance_machine(bool a5000, int simm_mb, bool save_global_default)
{
    const int norm_simm = normalize_simm_mb(simm_mb);
    const bool prev_a5 = inst_a5000_.exchange(a5000);
    const int prev_simm = inst_simm_.exchange(norm_simm);
    const bool changed = (prev_a5 != a5000) || (prev_simm != norm_simm);
    if (save_global_default) {
        {
            std::lock_guard<std::mutex> l(settings_m_);
            settings_.a5000 = a5000;
            if (norm_simm == 0 || norm_simm == 32 || norm_simm == 64 || norm_simm == 128)
                settings_.simm = norm_simm;
        }
        save_settings();
    }
    if (changed) {
        {
            std::lock_guard<std::mutex> l(state_m_);
            pending_state_.reset();
            missing_state_file_.clear();
            state_status_.missing_file_warn = false;
            if (state_file_.isEmpty()) state_status_.state_file.clear();
            if (!state_status_.missing_dir_warn) state_status_.note.clear();
        }
        ui_state_seq_++;
        start_boot();
    }
}

void Processor::set_state_threshold_mb(int mb)
{
    const int norm = normalize_state_threshold(mb);
    state_threshold_mb_ = norm;
    if (norm == kStateThresholdNever) {
        ActiveStateClaims::global().release(this);
        std::lock_guard<std::mutex> l(state_m_);
        state_file_.clear();
        missing_state_file_.clear();
        state_status_.missing_dir_warn = false;
        state_status_.missing_file_warn = false;
        state_status_.state_file.clear();
        state_status_.note.clear();
    } else {
        std::lock_guard<std::mutex> l(state_m_);
        state_status_.missing_dir_warn = false;
        if (!state_status_.missing_file_warn) state_status_.note.clear();
    }
}

juce::String Processor::project_dir() const
{
    std::lock_guard<std::mutex> l(state_m_);
    return project_dir_;
}

void Processor::set_project_dir(const juce::String& dir)
{
    std::lock_guard<std::mutex> l(state_m_);
    if (dir != project_dir_) {
        ActiveStateClaims::global().release(this);
        project_dir_ = dir;
        state_file_.clear();
        state_status_.missing_dir_warn = false;
        state_status_.state_file.clear();
    }
    if (missing_state_file_.isNotEmpty()) {
        // Keep missing_state_file_ and missing_file_warn intact across Clear / wrong-folder attempts
        // until explicitly recovered, dismissed, reset, or switched to Never.
        state_status_.missing_file_warn = true;
        state_status_.state_file = missing_state_file_;
        const std::string sf = utf8(missing_state_file_);
        const fs::path pdir = state_u8path(utf8(dir));
        std::error_code ec;
        const bool found = !pdir.empty() && is_safe_state_filename(sf)
                        && fs::is_regular_file(pdir / state_u8path(sf), ec) && !ec;
        if (found)
            state_status_.note = "Found saved state " + missing_state_file_;
        else if (dir.isEmpty())
            state_status_.note = "Project directory not set for saved state " + missing_state_file_;
        else
            state_status_.note = "Saved state \"" + missing_state_file_ + "\" not found in selected folder";
    } else {
        state_status_.state_file = state_file_;
        if (!state_status_.missing_dir_warn) state_status_.note.clear();
    }
}

bool Processor::can_recover_missing_state() const
{
    juce::String dir, sf_str;
    {
        std::lock_guard<std::mutex> l(state_m_);
        dir = project_dir_;
        sf_str = missing_state_file_;
    }
    if (dir.isEmpty() || sf_str.isEmpty()) return false;
    const std::string sf = utf8(sf_str);
    const fs::path pdir = state_u8path(utf8(dir));
    if (pdir.empty() || !is_safe_state_filename(sf)) return false;
    std::error_code ec;
    return fs::is_regular_file(pdir / state_u8path(sf), ec) && !ec;
}

juce::String Processor::missing_state_file() const
{
    std::lock_guard<std::mutex> l(state_m_);
    return missing_state_file_;
}

void Processor::dismiss_missing_state()
{
    std::lock_guard<std::mutex> l(state_m_);
    missing_state_file_.clear();
    state_status_.missing_file_warn = false;
    if (!state_status_.missing_dir_warn) state_status_.note.clear();
}

bool Processor::recover_missing_state()
{
    juce::String dir, sf_str;
    {
        std::lock_guard<std::mutex> l(state_m_);
        dir = project_dir_;
        sf_str = missing_state_file_;
    }
    const std::string sf = utf8(sf_str);
    const fs::path pdir = state_u8path(utf8(dir));
    if (pdir.empty() || !is_safe_state_filename(sf)) return false;
    const fs::path full_path = pdir / state_u8path(sf);
    std::vector<uint8_t> file_bytes;
    std::string err;
    if (!read_state_file_bounded(full_path, kMaxStateFileBytes, file_bytes, &err)) {
        dismiss_missing_state();
        note("Saved state file unreadable (" + juce::String::fromUTF8(err.c_str()) + ")");
        return false;
    }
    std::shared_ptr<const std::vector<uint8_t>> raw_ptr;
    a4000::StateInfo info;
    if (!load_validated_snapshot(file_bytes.data(), file_bytes.size(), raw_ptr, info, err)) {
        dismiss_missing_state();
        note("Saved state file invalid (" + juce::String::fromUTF8(err.c_str()) + ")");
        return false;
    }
    stop_engine();
    ActiveStateClaims::global().release(this);
    const bool claimed = ActiveStateClaims::global().claim(this, full_path);
    inst_a5000_ = info.a5000;
    inst_simm_ = int(info.sample_ram_mb);
    {
        std::lock_guard<std::mutex> l(state_m_);
        pending_state_ = std::move(raw_ptr);
        state_file_ = claimed ? sf_str : juce::String();
        missing_state_file_.clear();
        state_status_.missing_file_warn = false;
        state_status_.missing_dir_warn = false;
        state_status_.state_file = state_file_;
        state_status_.note.clear();
    }
    ui_state_seq_++;
    start_boot();
    return true;
}

Processor::StateStatus Processor::state_status() const
{
    std::lock_guard<std::mutex> l(state_m_);
    return state_status_;
}

juce::String Processor::status_text() const
{
    std::lock_guard<std::mutex> l(status_m_);
    return status_msg_;
}

void Processor::note(const juce::String& s)
{
    std::lock_guard<std::mutex> l(status_m_);
    note_ = s;
}

juce::String Processor::last_note() const
{
    std::lock_guard<std::mutex> l(status_m_);
    return note_;
}

// ---------------------------------------------------------------------------------------------------- the machine

int64_t Processor::active_window_ms() const noexcept
{
    const double r = std::max(8000.0, host_rate_.load(std::memory_order_acquire));
    const int b = std::max(1, host_block_.load(std::memory_order_acquire));
    const int64_t block_ms = int64_t(std::ceil(1000.0 * double(b) / r));
    return std::max<int64_t>(150, 2 * block_ms + 40);
}

int64_t Processor::fade_wait_ms() const noexcept
{
    const double r = std::max(8000.0, host_rate_.load(std::memory_order_acquire));
    const int b = std::max(1, host_block_.load(std::memory_order_acquire));
    const int64_t block_ms = int64_t(std::ceil(1000.0 * double(b) / r));
    return std::max<int64_t>(50, 2 * block_ms + 30);
}

Processor::RtFadeGuard::RtFadeGuard(Processor& p, bool enable) : proc(p)
{
    if (!enable) return;
    const int64_t last_au = proc.last_block_ms_.load(std::memory_order_relaxed);
    const bool rt_active = !proc.non_rt_.load(std::memory_order_acquire)
                        && proc.status_.load(std::memory_order_relaxed) == Status::Running
                        && !proc.rt_audio_quiet_.load(std::memory_order_acquire)
                        && last_au > 0 && (now_ms() - last_au) < proc.active_window_ms();
    if (!rt_active) return;
    proc.rt_fade_refs_.fetch_add(1, std::memory_order_acq_rel);
    armed = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(proc.fade_wait_ms());
    while (!proc.rt_audio_quiet_.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

Processor::RtFadeGuard::~RtFadeGuard()
{
    if (armed) proc.rt_fade_refs_.fetch_sub(1, std::memory_order_acq_rel);
}

void Processor::stop_engine(bool fade_live_audio)
{
    boot_abort_ = true;
    if (boot_.joinable()) boot_.join();
    boot_abort_ = false;
    std::unique_ptr<Engine> old;
    {
        RtFadeGuard fade_guard(*this, fade_live_audio);
        std::lock_guard<std::mutex> l(eng_m_);
        old = std::move(eng_);
    }
    { std::lock_guard<std::mutex> l(commands_m_); commands_.clear(); }
    { std::lock_guard<std::mutex> l(events_m_); events_.clear(); }
    {
        std::lock_guard<std::mutex> l(ed_m_);
        ed_in_.clear();
        if (ed_keys_state_.load(std::memory_order_relaxed) == 0) {
            ed_keys_fail_ = "restarted";
            ed_keys_state_.store(-1, std::memory_order_release);
        }
    }
    loading_ = false;
    ed_disk_id_ = -1;
    Status running_cur = Status::Running;
    status_.compare_exchange_strong(running_cur, Status::Idle);
    if (old && old->board) {
        floppy_back(*old, true, true);
        capture_eeprom(*old, true);
    }
    flush_eeprom(true);
}

void Processor::prepare_engine_buffers(Engine& e, double host_rate, int host_block)
{
    const double r = (std::isfinite(host_rate) && host_rate > 0.0) ? host_rate : 44100.0;
    const size_t hb = size_t(std::max(1, host_block));
    const size_t max_host = std::max<size_t>(4096, hb * 2);
    const size_t max_44k = size_t(std::ceil(double(max_host) * double(a4000::Board::kSampleRate) / std::max(8000.0, r))) + 256;
    e.adc.prepare(r);
    e.fifo.reserve(2 * max_44k);
    e.fifo_aux.reserve(a4000::Board::kAuxChannels * max_44k);
    e.in_pcm.reserve(2 * max_44k);
    if (e.in_l.size() < max_host) e.in_l.resize(max_host, 0.0f);
    if (e.in_r.size() < max_host) e.in_r.resize(max_host, 0.0f);
    if (e.ch.size() < 2 * max_44k) e.ch.resize(2 * max_44k, 0.0f);
    if (e.scratch.size() < max_host) e.scratch.resize(max_host, 0.0f);
    e.events.reserve(256);
}

void Processor::clear_engine_audio_queues(Engine& e)
{
    e.fifo.clear();
    e.fifo_aux.clear();
    for (auto& r : e.interp) r.reset();
    for (auto& r : e.interp_aux) r.reset();
}

void Processor::start_boot()
{
    stop_engine();
    const uint64_t gen = ++gen_;
    {
        std::lock_guard<std::mutex> l(out_m_);
        std::fill(out_.lcd.begin(), out_.lcd.end(), 0);
        out_.leds = 0;
        out_.lcd_seq++;
    }
    Settings s = settings();
    s.a5000 = active_a5000();
    s.simm = active_simm();
    {
        std::lock_guard<std::mutex> l(media_m_);   // the folder drive is built here the first time
        if (!media_.folder && s.scsi_folder.isNotEmpty()) {
            std::string msg;
            media_.folder = make_folder_drive(utf8(s.scsi_folder), msg, unsigned(s.scsi_mb));
            media_.folder_id = media_.folder ? s.scsi_id : -1;
        }
    }
    status_ = Status::Booting;
    boot_ = std::thread([this, s = std::move(s), gen] { boot_main(s, gen); });
}

void Processor::attach_media(Engine& e)
{
    std::lock_guard<std::mutex> l(media_m_);
    if (!media_.floppy.empty()) {
        e.board->insert_disk(media_.floppy);
        e.floppy_target = media_.floppy_file;
        e.floppy_made = media_.floppy_from != juce::File();
    }
    auto hd_attach = [&](int id, std::shared_ptr<ImageFile> f) {
        e.board->attach_scsi_host(id, f->size, [f](uint64_t o, uint8_t* d, size_t n) { f->read(o, d, n); }, false,
                                  [f](uint64_t o, const uint8_t* q, size_t n) { f->write(o, q, n); });
    };
    if (media_.hd) hd_attach(kHdId, media_.hd);
    if (media_.internal) hd_attach(kInternalId, media_.internal);
    if (media_.cd) e.board->attach_scsi_cd(kCdId, media_.cd);
    if (auto d = media_.folder) {
        e.board->attach_scsi_host(media_.folder_id, d->img.data.size(), [d](uint64_t o, uint8_t* dst, size_t n) {
            std::lock_guard<std::mutex> l2(d->m);
            const size_t have = o < d->img.data.size() ? size_t(std::min<uint64_t>(n, d->img.data.size() - o)) : 0;
            if (have) std::memcpy(dst, d->img.data.data() + o, have);
            if (have < n) std::memset(dst + have, 0, n - have);
        }, false, [d](uint64_t o, const uint8_t* src, size_t n) {
            std::lock_guard<std::mutex> l2(d->m);
            if (o >= d->img.data.size()) return;
            std::memcpy(d->img.data.data() + o, src, size_t(std::min<uint64_t>(n, d->img.data.size() - o)));
            d->dirty = true;
            d->last_write = std::chrono::steady_clock::now();
        });
    }
}

void Processor::boot_main(Settings s, uint64_t gen)
{
    const bool log = std::getenv("ASERIES_LOG") != nullptr;   // the boot's steps on stderr (tests/vst3_host.cpp)
    auto fail = [&](Status st, const juce::String& msg) {
        if (log) std::fprintf(stderr, "A-Series: %s\n", msg.toRawUTF8());
        { std::lock_guard<std::mutex> l(status_m_); status_msg_ = msg; }
        status_ = st;
    };
    // the firmware: the master's 0475mst1.pgm ("A4000/5000") and the slave's 0475slv1.pgm ("A5000"), or decoded images
    juce::File dir(s.fw_folder);
    if (s.fw_folder.isEmpty() || !dir.isDirectory()) { fail(Status::NeedFirmware, "Choose the firmware folder: SETTINGS"); return; }
    std::vector<uint8_t> master, slave;
    uint32_t mload = 0x40000, sload = 0x40000;
    for (const auto& f : dir.findChildFiles(juce::File::findFiles, false, "*")) {
        const juce::String x = f.getFileExtension().toLowerCase();
        if ((x != ".pgm" && x != ".bin") || f.getSize() > 16 * 1024 * 1024 || f.getSize() < 0x400) continue;
        std::vector<uint8_t> file;
        if (!read_file(path_of(f), file)) continue;
        std::vector<uint8_t> image;
        uint32_t load = 0x40000;
        std::string err;
        bool is_slave = false;
        if (std::memcmp(file.data(), "A4000/5000", 10) == 0) { if (!a4000::decode_pgm(file, image, load, err)) continue; }
        else if (std::memcmp(file.data(), "A5000", 5) == 0) { if (!a4000::decode_pgm(file, image, load, err)) continue; is_slave = true; }
        else if (x == ".bin") {
            image = file;
            static const char banner[] = "A5000 Slave V";
            is_slave = std::search(image.begin(), image.end(), banner, banner + sizeof banner - 1) != image.end();
            static const char ms[] = "A4000";
            if (!is_slave && std::search(image.begin(), image.end(), ms, ms + 5) == image.end()) continue;
        } else continue;
        if (is_slave) { if (slave.empty()) { slave = std::move(image); sload = load; } }
        else if (master.empty()) { master = std::move(image); mload = load; }
    }
    if (master.empty()) { fail(Status::NeedFirmware, "No 0475mst1.pgm in " + s.fw_folder + ": SETTINGS"); return; }

    auto e = std::make_unique<Engine>();
    prepare_engine_buffers(*e, host_rate_.load(std::memory_order_relaxed), host_block_.load(std::memory_order_relaxed));
    a4000::Options o;
    o.console_to_stdout = false;
    o.a5000 = s.a5000 && !slave.empty();
    settings_dir().createDirectory();
    o.eeprom_path = settings_dir().getChildFile(o.a5000 ? "a5000_settings.eep" : "a4000_settings.eep").getFullPathName().toStdString();
    o.sample_ram_mb = unsigned(normalize_simm_mb(s.simm));
    o.fast_floppy = true;
    e->a5000 = o.a5000;
    e->simm = int(o.sample_ram_mb);
    e->gen = gen;
    e->board = std::make_unique<a4000::Board>(o);
    if (!e->board->load_app(master, mload)) { fail(Status::Failed, "The firmware image does not fit the flash"); return; }
    if (o.a5000 && !e->board->load_slave(slave, sload)) { fail(Status::Failed, "The slave firmware does not fit its flash"); return; }
    e->board->reset();
    open_internal();                                   // (the first boot makes INTERNAL: in this thread, not the host's)
    attach_media(*e);
    { std::lock_guard<std::mutex> l(status_m_); status_msg_ = "Booting"; }

    std::shared_ptr<const std::vector<uint8_t>> local_pending;
    {
        std::lock_guard<std::mutex> l(state_m_);
        local_pending = pending_state_;
    }
    bool restored = false;
    bool skip_noted = false;
    if (local_pending && !local_pending->empty()) {
        std::string err;
        if (e->board->load_state(local_pending->data(), local_pending->size(), &err)) {
            restored = true;
            e->restored = true;
            // Flush stale host A/D audio input and unread serial/MIDI streams saved mid-session.
            e->board->clear_host_inputs();
            for (int r = 0; r < 3; ++r)
                for (int b = 0; b < 8; ++b)
                    e->board->set_key(r, b, false);
            // Release any MIDI notes or sustain pedals held when the snapshot was saved (CC 64=0, CC 123=0 on ch 1-16).
            std::string release_midi;
            release_midi.reserve(16 * 6);
            for (int ch = 0; ch < 16; ++ch) {
                release_midi.push_back(char(0xB0 | ch));
                release_midi.push_back(char(64));
                release_midi.push_back(char(0));
                release_midi.push_back(char(0xB0 | ch));
                release_midi.push_back(char(123));
                release_midi.push_back(char(0));
            }
            e->board->set_midi_speed(8);
            e->board->serial_input(release_midi, 0);
            if (o.a5000) e->board->serial_input(release_midi, 1);
            e->board->run_cycles(uint64_t(kCpuHz * 0.015));
            e->board->set_midi_speed(1);
            e->board->clear_host_inputs();
            e->board->set_output_mutes(dac_model_.load());
            while (e->board->audio_take(e->pcm.data(), 4096, e->pcm_aux.data())) {}
            e->machine_s = double(e->board->cycles()) / kCpuHz;
            e->enc_next = e->machine_s;
            e->disk_seen = e->board->disk_bytes();
            e->eeprom_seen = e->board->eeprom_writes();
            e->aieb1_on = multi_out.load();
            e->board->set_aieb1(e->aieb1_on ? &e->aieb1 : nullptr);
            e->board->set_aux_out(e->aieb1_on);
            publish(*e, true);
        } else {
            {
                std::lock_guard<std::mutex> l(state_m_);
                if (pending_state_ == local_pending) pending_state_.reset();
            }
            local_pending.reset();
            const juce::String reason = juce::String::fromUTF8(err.c_str());
            if (s.a5000 && !o.a5000)
                note("Saved A5000 state skipped (0475slv1.pgm missing; " + reason + "): cold booting as A4000");
            else
                note("Saved state skipped (" + reason + "): cold booting");
            skip_noted = true;
        }
    }

    if (!restored) {
        if (s.a5000 && !o.a5000 && !skip_noted)
            note("A5000: 0475slv1.pgm is missing from the firmware folder: running as an A4000");
        // the boot as fast as it goes (12 s of machine time), the panel shown as it comes up
        if (s.turbo_boot) {
            auto last = now_ms();
            while (e->machine_s < 12.0 && !boot_abort_ && gen == gen_) {
                run_slice(*e, 0.006, nullptr, nullptr);
                if (now_ms() - last > 33) { last = now_ms(); publish(*e, true); }
            }
        }
    }
    if (boot_abort_ || gen != gen_) return;
    if (!restored) {
        capture_eeprom(*e, false);
        while (e->board->audio_take(e->pcm.data(), 4096)) {}   // the boot's sound is not played
    }
    // Re-prepare buffers off-RT against the latest prepareToPlay() rate/block before publishing eng_.
    for (;;) {
        const double hr = host_rate_.load(std::memory_order_acquire);
        const int hb = host_block_.load(std::memory_order_acquire);
        prepare_engine_buffers(*e, hr, hb);
        std::unique_lock<std::mutex> l(eng_m_);
        if (host_rate_.load(std::memory_order_acquire) == hr && host_block_.load(std::memory_order_acquire) == hb) {
            eng_ = std::move(e);
            break;
        }
    }
    // Clear pending_state_ ONLY after eng_ is published under eng_m_ so getStateInformation() has no TOCTOU gap.
    if (local_pending) {
        std::lock_guard<std::mutex> l(state_m_);
        if (pending_state_ == local_pending) pending_state_.reset();
    }
    { std::lock_guard<std::mutex> l(status_m_); status_msg_.clear(); }
    a5000_ = o.a5000;
    if (log) std::fprintf(stderr, "A-Series: %s (%s, %d MB samples)\n", restored ? "restored" : "running", o.a5000 ? "A5000" : "A4000", s.simm);
    status_ = Status::Running;
}

void Processor::queue(Command c)
{
    std::lock_guard<std::mutex> l(commands_m_);
    commands_.push_back(std::move(c));
}

void Processor::push(const PanelEvent& ev)
{
    std::lock_guard<std::mutex> l(events_m_);
    events_.push_back(ev);
}

std::vector<PanelEvent> Processor::take_events()
{
    std::vector<PanelEvent> evs;
    std::lock_guard<std::mutex> l(events_m_);
    evs.swap(events_);
    return evs;
}

void Processor::pull(PanelOut& out, uint32_t have_seq) const
{
    std::lock_guard<std::mutex> l(out_m_);
    if (out_.lcd_seq != have_seq) { out.lcd = out_.lcd; out.lcd_seq = out_.lcd_seq; }
    out.leds = out_.leds;
    out.floppy_busy = out_.floppy_busy;
}

void Processor::apply_inputs(Engine& e)
{
    std::vector<Command> cmds;
    { std::lock_guard<std::mutex> l(commands_m_); cmds.swap(commands_); }
    for (auto& c : cmds) c(e);
    for (const auto& ev : take_events()) {
        int row, bit;
        if (ev.kind == PanelEvent::Key) { key_pos(ev.a, row, bit); e.board->set_key(row, bit, ev.b != 0); }
        else if (ev.kind == PanelEvent::Enc && ev.a >= 0 && ev.a < 5) e.enc_q[ev.a] += ev.b;
        else if (ev.kind == PanelEvent::KnobPush && ev.a >= 0 && ev.a < 5) {
            key_pos(14 + ev.a, row, bit);
            e.board->set_key(row, bit, true);
            e.knob_release[ev.a] = e.board->cycles() + uint64_t(kCpuHz * 0.15);
        }
    }
}

void Processor::run_slice(Engine& e, double seconds, std::vector<float>* audio, juce::MidiBuffer* midi_out)
{
    // encoder steps 6 ms apart, knob pushes let go after 150 ms
    if (e.machine_s >= e.enc_next)
        for (int i = 0; i < 5; i++)
            if (e.enc_q[i]) { const int d = e.enc_q[i] > 0 ? 1 : -1; e.board->encoder(i, d); e.enc_q[i] -= d; e.enc_next = e.machine_s + 0.006; }
    for (int i = 0; i < 5; i++)
        if (e.knob_release[i] && e.board->cycles() >= e.knob_release[i]) { int r, b; key_pos(14 + i, r, b); e.board->set_key(r, b, false); e.knob_release[i] = 0; }
    e.board->run_cycles(uint64_t(seconds * kCpuHz));
    e.machine_s += seconds;
    const std::string mo = e.board->take_midi_out();
    if (e.ed_mode) {                                   // the editor's replies: to the editor only
        if (!mo.empty()) { std::lock_guard<std::mutex> l(ed_m_); ed_in_.insert(ed_in_.end(), mo.begin(), mo.end()); }
    } else if (midi_out)
        for (char c : mo) e.midi_out.feed(uint8_t(c), [&](const uint8_t* d, int n) { midi_out->addEvent(d, n, 0); });
    ed_tick(e);
    if (const uint64_t d = e.board->disk_bytes(); d != e.disk_seen) {
        if (e.machine_s - e.disk_last > 0.3) e.disk_burst = 0;
        e.disk_burst += d - e.disk_seen;
        e.disk_seen = d;
        e.disk_last = e.machine_s;
        if (e.disk_burst >= 16384) e.disk_until = e.machine_s + 0.3;   // (a load: not a few sectors now and then)
    }
    while (size_t n = e.board->audio_take(e.pcm.data(), 4096, e.pcm_aux.data())) {
        if (!audio) continue;
        for (size_t i = 0; i < 2 * n; i++) audio->push_back(e.pcm[i] / 32768.0f);
        if (audio == &e.fifo)                          // (the board's outputs with the same frames; zeros without it)
            for (size_t i = 0; i < a4000::Board::kAuxChannels * n; i++) e.fifo_aux.push_back(e.pcm_aux[i] / 32768.0f);
    }
}

void Processor::publish(Engine& e, bool force)
{
    if (!force && e.machine_s - e.last_pub_s < 0.03) return;
    e.last_pub_s = e.machine_s;
    const auto f = e.board->lcd_frame();
    std::vector<uint8_t> lcd(320 * 80, 0);
    const int w = std::min(f.width, 320), h = std::min(f.height, 80);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) lcd[size_t(y * 320 + x)] = f.at(x, y) ? 1 : 0;
    const uint32_t leds = ~uint32_t(e.board->latch(0xB)) & 0x3FFFu;
    const bool busy = (e.board->fdc_control() & 0x30) == 0x20;
    std::lock_guard<std::mutex> l(out_m_);
    if (lcd != out_.lcd) { out_.lcd.swap(lcd); out_.lcd_seq++; }
    out_.leds = leds;
    out_.floppy_busy = busy;
}

void Processor::floppy_back(Engine& e, bool force, bool sync)
{
    const juce::File file = e.floppy_target;
    if (file == juce::File() || !e.board->disk_dirty() || !(writeback_.load(std::memory_order_relaxed) || e.floppy_made)) return;
    if (!force && e.board->fdc_control() & 0x30) return;      // still busy
    std::vector<uint8_t> data = e.board->disk_image();
    e.board->disk_clean();
    if (sync) {
        if (write_file(path_of(file), data)) note(file.getFileName() + ": written back");
        else note("cannot write " + file.getFullPathName());
        std::lock_guard<std::mutex> l(media_m_);
        if (media_.floppy_file == file) media_.floppy = std::move(data);
        return;
    }
    auto alive = alive_;
    juce::MessageManager::callAsync([this, alive = std::move(alive), file, data = std::move(data)] {
        const bool ok = write_file(path_of(file), data);
        if (!alive->load(std::memory_order_acquire)) return;
        if (ok) note(file.getFileName() + ": written back");
        else note("cannot write " + file.getFullPathName());
        std::lock_guard<std::mutex> l(media_m_);
        if (media_.floppy_file == file) media_.floppy = data;
    });
}

void Processor::capture_eeprom(Engine& e, bool force)
{
    static_assert(EepromSync::kMaxBytes == a4000::Board::kEepromSize);
    if (!e.board) return;
    if (!force && e.board->eeprom_busy()) return;      // wait for I2C STOP before capturing on RT/keeper slices
    const uint64_t writes = e.board->eeprom_writes();
    if (writes == e.eeprom_seen) return;
    const auto& data = e.board->eeprom_data();
    if (eeprom_sync_.capture(data.data(), data.size(), e.a5000, now_ms()))
        e.eeprom_seen = writes;
}

void Processor::flush_eeprom(bool force)
{
    juce::String failed_note;
    eeprom_sync_.flush(force, now_ms(), kEepromFlushDelayMs,
        [&](bool is_a5000, const uint8_t* data, size_t size) {
            const juce::File dir = settings_dir();
            dir.createDirectory();
            const juce::File file = dir.getChildFile(is_a5000 ? "a5000_settings.eep" : "a4000_settings.eep");
            if (a4000::write_eeprom_file(utf8(file.getFullPathName()), data, size)) {
                eeprom_write_failed_ = false;
                return true;
            }
            if (!eeprom_write_failed_) {
                eeprom_write_failed_ = true;
                failed_note = "cannot write " + file.getFileName();
            }
            return false;
        });
    if (failed_note.isNotEmpty()) note(failed_note);
}

// ---------------------------------------------------------------------------------------------------- audio

void Processor::setNonRealtime(bool isNonRealtime) noexcept
{
    juce::AudioProcessor::setNonRealtime(isNonRealtime);
    non_rt_.store(isNonRealtime, std::memory_order_release);
}

void Processor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    non_rt_.store(isNonRealtime(), std::memory_order_release);
    const double r = (std::isfinite(sampleRate) && sampleRate > 0.0) ? sampleRate : 44100.0;
    const int b = std::max(1, samplesPerBlock);
    host_rate_.store(r, std::memory_order_release);
    host_block_.store(b, std::memory_order_release);
    dac_.prepare(dacmodel::pcm1716_aseries(), a4000::Board::kSampleRate, r, kDacChannels);   // (once per rate: ~0.1 s)
    dac_.reset();
    fader_.reset_muted();
    bypass_flush_ = false;
    rt_audio_quiet_.store(true, std::memory_order_release);
    rt_midi_ring_.clear();
    const size_t max_host = std::max<size_t>(4096, size_t(b) * 2);
    const size_t max_44k = size_t(std::ceil(double(max_host) * double(a4000::Board::kSampleRate) / std::max(8000.0, r))) + 256;
    if (dac_in_.size() < max_44k * kDacChannels) dac_in_.resize(max_44k * kDacChannels, 0.0f);
    std::lock_guard<std::mutex> l(eng_m_);
    if (eng_) {
        prepare_engine_buffers(*eng_, r, b);
        clear_engine_audio_queues(*eng_);
    }
}

void Processor::releaseResources()
{
    fader_.reset_muted();
    bypass_flush_ = false;
    rt_audio_quiet_.store(true, std::memory_order_release);
    dac_.reset();
    std::lock_guard<std::mutex> l(eng_m_);
    if (eng_) clear_engine_audio_queues(*eng_);
}

bool Processor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo()) return false;
    for (int b = 1; b < layouts.outputBuses.size(); b++)     // the AIEB1's pairs: stereo, or off
        if (!layouts.outputBuses[b].isDisabled() && layouts.outputBuses[b] != juce::AudioChannelSet::stereo()) return false;
    if (layouts.inputBuses.size() > 1) return false;                // the audio input: off, mono or stereo
    if (layouts.inputBuses.isEmpty()) return true;
    const auto& in = layouts.inputBuses[0];
    return in.isDisabled() || in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo();
}

void Processor::set_multi_out(bool on)
{
    if (multi_out.load() == on) return;
    multi_out = on;                                    // (the audio thread puts the board in or takes it out before its next block)
    Settings s = settings();
    s.multi_out = on;
    set_settings(s, false);
}

void Processor::processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
#if JucePlugin_IsSynth
    buffer.clear();
#else
    const int n = buffer.getNumSamples();
    const int nch = buffer.getNumChannels();
    const bool hasIn = getBusCount(true) > 0 && getBus(true, 0)->isEnabled();
    const int ic = hasIn ? getChannelCountOfBus(true, 0) : 0;
    const int oc = getBusCount(false) > 0 ? getChannelCountOfBus(false, 0) : 0;
    if (n <= 0 || nch <= 0 || ic <= 0 || oc <= 0 || ic > nch || oc > nch) {
        buffer.clear();
    } else {
        auto ib = getBusBuffer(buffer, true, 0);
        auto ob = getBusBuffer(buffer, false, 0);
        const float* in0 = ib.getReadPointer(0);
        const float* in1 = ic > 1 ? ib.getReadPointer(1) : in0;
        float* out0 = ob.getWritePointer(0);
        float* out1 = oc > 1 ? ob.getWritePointer(1) : nullptr;
        if (out0 != in0) std::memmove(out0, in0, size_t(n) * sizeof(float));
        if (out1 && out1 != in1) std::memmove(out1, in1, size_t(n) * sizeof(float));
        for (int c = 0; c < nch; ++c) {
            float* ch = buffer.getWritePointer(c);
            if (ch != out0 && ch != out1) buffer.clear(c, 0, n);
        }
    }
#endif
    midi.clear();
    dac_.reset();
    fader_.enter_bypass();
    bypass_flush_ = true;
    rt_audio_quiet_.store(true, std::memory_order_release);
}

void Processor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals nd;
    last_block_ms_ = now_ms();
    const int n = buffer.getNumSamples();
    const int nch = buffer.getNumChannels();
    if (n <= 0 || nch <= 0) { buffer.clear(); midi.clear(); return; }
    auditionKeyboardState.processNextMidiBuffer(midi, 0, n, true);
    const double hr = host_rate_.load(std::memory_order_relaxed);
    const bool non_rt = isNonRealtime();
    non_rt_.store(non_rt, std::memory_order_release);

    auto aux_dst = [&](int c) -> float* {
        const int bus = 1 + c / 2;
        if (bus < getBusCount(false) && getBus(false, bus)->isEnabled() && (c % 2) < getChannelCountOfBus(false, bus)) {
            const int idx = getChannelIndexInProcessBlockBuffer(false, bus, c % 2);
            if (idx >= 0 && idx < nch) return buffer.getWritePointer(idx);
        }
        return nullptr;
    };
    float* out_ch[kDacChannels] = {};
    // Bind write pointers AFTER buffer.clear() so JUCE's AudioBuffer::isClear flag is reset before writing audio
    // (otherwise getMagnitude() returns 0 and VST3 hosts can treat the output bus as kSilent).
    auto bind_out_ch = [&] {
        for (int c = 0; c < kDacChannels; ++c)
            out_ch[c] = c < 2 ? (c < nch ? buffer.getWritePointer(c) : nullptr) : aux_dst(c - 2);
    };

    auto stash_midi = [&] {
        for (const auto m : midi) {
            const auto msg = m.getMessage();
            if (msg.getRawDataSize() > 0)
                rt_midi_ring_.push(msg.getRawData(), size_t(msg.getRawDataSize()));
        }
    };

    // Offline bounce / freeze: wait deterministically for an in-flight restore/boot instead of dropping bar 1.
    if (non_rt && status_.load(std::memory_order_acquire) == Status::Booting) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (status_.load(std::memory_order_acquire) == Status::Booting
               && !boot_abort_.load(std::memory_order_relaxed)
               && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        last_block_ms_ = now_ms();
    }

    std::unique_lock<std::mutex> lock = non_rt
        ? std::unique_lock<std::mutex>(eng_m_)
        : std::unique_lock<std::mutex>(eng_m_, std::try_to_lock);
    if (!lock.owns_lock() || !eng_) {
        if (!lock.owns_lock() && status_.load(std::memory_order_relaxed) == Status::Running) stash_midi();
        buffer.clear();
        midi.clear();
        bind_out_ch();
        fader_.write_silent_block(out_ch, n, hr);
        rt_audio_quiet_.store(fader_.is_quiet_for_pause(hr), std::memory_order_release);
        return;
    }

    // Graceful fade handshake: fade out real running audio over 15 ms to exact 0.0f before getStateInformation/stop_engine locks eng_m_.
    const bool fade_req = !non_rt && rt_fade_refs_.load(std::memory_order_acquire) > 0;
    if (fade_req && fader_.is_quiet_for_pause(hr)) {
        if (status_.load(std::memory_order_relaxed) == Status::Running) stash_midi();
        buffer.clear();
        midi.clear();
        bind_out_ch();
        fader_.write_silent_block(out_ch, n, hr);
        rt_audio_quiet_.store(true, std::memory_order_release);
        return;
    }

    Engine& e = *eng_;
    if (bypass_flush_) {
        clear_engine_audio_queues(e);
        bypass_flush_ = false;
    }
    const bool eng_switched = (au_eng_gen_ != 0 && au_eng_gen_ != e.gen);
    const bool eng_transition = eng_switched || (au_eng_gen_ == 0 && e.restored);
    if (au_eng_gen_ != e.gen) {
        rt_midi_ring_.clear();
        au_eng_gen_ = e.gen;
    }
    apply_inputs(e);
    // AUDIO IN: the host's input, to the board's A/D converter at 44.1 kHz.  Read before buffer.clear(): input and output share buffer.
    if (getBusCount(true) > 0 && getBus(true, 0)->isEnabled()) {
        const int ic = getChannelCountOfBus(true, 0);
        if (ic > 0 && ic <= nch) {
            auto ib = getBusBuffer(buffer, true, 0);
            if (std::fabs(e.adc.rate() - hr) > 1e-6) e.adc.prepare(hr);
            const float* l = ib.getReadPointer(0);
            const float* r = ic > 1 ? ib.getReadPointer(1) : l;
            e.in_pcm.clear();
            const double raw_rv = rec_vol.load();
            const double rv = std::isfinite(raw_rv) ? std::clamp(raw_rv, 0.0, 1.0) : 0.5;
            const float rec_gain = float(std::min(2.0, 2.0 * rv));   // REC VOL: unity at its default, 12 o'clock
            const int chunk_cap = int(std::min(e.in_l.size(), e.in_r.size()));
            if (chunk_cap > 0) {
                for (int off = 0; off < n; off += chunk_cap) {
                    const int k = std::min(chunk_cap, n - off);
                    for (int i = 0; i < k; ++i) {
                        e.in_l[size_t(i)] = std::isfinite(l[off + i]) ? l[off + i] : 0.0f;
                        e.in_r[size_t(i)] = std::isfinite(r[off + i]) ? r[off + i] : 0.0f;
                    }
                    e.adc.process(e.in_l.data(), e.in_r.data(), k, rec_gain, e.in_pcm);
                }
            } else {
                e.adc.process(l, r, n, rec_gain, e.in_pcm);
            }
            if (!e.in_pcm.empty()) e.board->audio_input(e.in_pcm.data(), e.in_pcm.size() / 2);
        }
    } else if (e.adc.rate() > 0) e.adc.reset();         // (off: starts clean when it is routed again)
    buffer.clear();
    bind_out_ch();
    // MIDI IN: drain any events buffered while eng_m_ was contended, then this block's events in sample order
    std::vector<std::pair<int, std::string>>& events = e.events;
    events.clear();
    int enc_d[EncMidi::kEnc] = {};
    auto accept_midi = [&](int pos, const uint8_t* raw, int len) {
        if (len <= 0) return;
        if (len >= 3 && (raw[0] & 0xF0) == 0xB0
            && enc_midi.process(int(raw[0] & 0x0F), int(raw[1] & 0x7F), int(raw[2] & 0x7F), enc_d))
            return;
        events.emplace_back(pos, std::string(reinterpret_cast<const char*>(raw), size_t(len)));
    };
    RtMidiRing::Msg queued_midi;
    while (rt_midi_ring_.pop(queued_midi))
        accept_midi(0, queued_midi.data, int(queued_midi.len));
    for (const auto m : midi) {
        const auto msg = m.getMessage();
        if (msg.isSysEx() || msg.getRawDataSize() > 0)
            accept_midi(m.samplePosition, msg.getRawData(), msg.getRawDataSize());
    }
    for (int i = 0; i < EncMidi::kEnc; i++) e.enc_q[i] += enc_d[i];
    midi.clear();
    const bool fast_req = !non_rt && want_fast(e);
    if (fast_req && fader_.is_quiet_for_pause(hr)) {     // already faded to silence: keeper runs the machine ahead
        if (!loading_.load(std::memory_order_relaxed)) {
            e.board->set_fast(true);
            loading_.store(true, std::memory_order_release);
        }
        for (const auto& ev : events) e.board->serial_input(ev.second, 0);
        fader_.write_silent_block(out_ch, n, hr);
        fader_.set_hold(int(std::lround(hr * 0.060)));
        rt_audio_quiet_.store(true, std::memory_order_release);
        return;
    }
    if (!fast_req && loading_.load(std::memory_order_relaxed)) {
        e.board->set_fast(false);
        loading_.store(false, std::memory_order_release);
    }
    if (non_rt) fader_.clear_hold();
    if (multi_out.load() != e.aieb1_on) {              // Multiple Audio Out turned on or off: the board in or out
        e.aieb1_on = multi_out.load();
        e.board->set_aieb1(e.aieb1_on ? &e.aieb1 : nullptr);
        e.board->set_aux_out(e.aieb1_on);              // (off: ASSIGNABLE OUT L/R is mixed into the main pair)
    }
    // Run the machine until the resampler has what this block needs, and no further (what is rendered ahead is heard that much
    // later); each MIDI event goes in when the machine has rendered up to the event's sample, so a note sounds the sampler's own
    // time after its place in the block, wherever that is (and not all at the block's start, up to a block early or late).
    const double ratio = double(a4000::Board::kSampleRate) / hr;
    auto render_to = [&](int frames) {
        while (int(e.fifo.size() / 2) < frames) {
            const int missing = frames - int(e.fifo.size() / 2);
            run_slice(e, std::min(kSlice, double(missing + 1) / a4000::Board::kSampleRate), &e.fifo, &midi);
        }
    };
    for (const auto& ev : events) {
        render_to(int(std::clamp(ev.first, 0, n) * ratio));
        e.board->serial_input(ev.second, 0);
    }
    const int need = int(std::ceil(n * ratio)) + 4;
    render_to(need);
    publish(e, false);
    floppy_back(e, false);
    capture_eeprom(e, false);
    // 44.1 kHz -> the host's rate: the output DAC model (DacModel.h, Settings::dac_model) or the plain 4-point resampler
    const double raw_v = master_vol.load();
    const double v = std::isfinite(raw_v) ? std::clamp(raw_v, 0.0, 1.0) : 0.7;
    const float gain = float(std::min(1.0, 2 * v * v));
    const int avail = int(e.fifo.size() / 2);
    std::vector<float>& ch = e.ch;
    if (ch.size() < size_t(avail)) ch.resize(size_t(avail) * 2);
    constexpr int na = a4000::Board::kAuxChannels;
    if (int(e.fifo_aux.size()) < avail * na) e.fifo_aux.resize(size_t(avail) * na, 0.0f);
    if (e.scratch.size() < size_t(n)) e.scratch.resize(size_t(n));
    // Pre-DAC sounding-start check on first 2 board frames (44.1 kHz): immune to DacModel's 30-frame FIR delay
    // while leaving idle-at-rest Bar-1 attack transients (which arrive >= 42 frames after MIDI Note-On) untouched.
    bool pre_dac_sounding = false;
    const int probe_frames = std::min(avail, 2);
    for (int f = 0; f < probe_frames && !pre_dac_sounding; ++f) {
        if (std::fabs(e.fifo[size_t(2 * f)] * gain) > AudioFader<kDacChannels>::kSignalThresh
            || std::fabs(e.fifo[size_t(2 * f + 1)] * gain) > AudioFader<kDacChannels>::kSignalThresh)
            pre_dac_sounding = true;
        for (int c = 0; c < na && !pre_dac_sounding; ++c)
            if (out_ch[2 + c] && std::fabs(e.fifo_aux[size_t(na * f + c)]) > AudioFader<kDacChannels>::kSignalThresh)
                pre_dac_sounding = true;
    }
    const bool dac = dac_model_.load();
    e.board->set_output_mutes(dac);
    int used = 0;
    if (dac) {
        if (!dac_.ready() || std::fabs(dac_.ratio() - ratio) > 1e-9)   // (a host that never called prepareToPlay with this rate)
            dac_.prepare(dacmodel::pcm1716_aseries(), a4000::Board::kSampleRate, hr, kDacChannels);
        if (!dac_was_on_ || dac_gen_ != e.gen) { dac_.reset(); dac_gen_ = e.gen; }
        if (dac_in_.size() < size_t(avail) * kDacChannels) dac_in_.resize(size_t(avail) * kDacChannels * 2);
        const float* in[kDacChannels];
        for (int c = 0; c < kDacChannels; c++) {
            float* d = dac_in_.data() + size_t(c) * size_t(avail);
            if (c < 2) for (int i = 0; i < avail; i++) d[i] = e.fifo[size_t(2 * i + c)];
            else for (int i = 0; i < avail; i++) d[i] = e.fifo_aux[size_t(na * i + c - 2)];
            in[c] = d;
        }
        used = dac_.process(in, avail, out_ch, n);
        for (int c = 0; c < 2; c++) if (out_ch[c]) juce::FloatVectorOperations::multiply(out_ch[c], gain, n);
        for (auto& r : e.interp) r.reset();            // (ready for a switch back)
        for (auto& r : e.interp_aux) r.reset();
    } else {
        for (int c = 0; c < 2; c++) {
            for (int i = 0; i < avail; i++) ch[size_t(i)] = e.fifo[size_t(2 * i + c)];
            float* out = out_ch[c] ? out_ch[c] : e.scratch.data();
            used = e.interp[c].process(ratio, ch.data(), out, n, avail, 0);
            if (out_ch[c]) juce::FloatVectorOperations::multiply(out_ch[c], gain, n);
        }
        for (int c = 0; c < na; c++) {
            float* dst = out_ch[2 + c];
            for (int i = 0; i < avail; i++) ch[size_t(i)] = e.fifo_aux[size_t(na * i + c)];
            e.interp_aux[c].process(ratio, ch.data(), dst ? dst : e.scratch.data(), n, avail, 0);
        }
    }
    dac_was_on_ = dac;
    e.fifo_aux.erase(e.fifo_aux.begin(), e.fifo_aux.begin() + na * std::min(used, avail));
    const bool want_fade_out = fade_req || fast_req;
    fader_.apply_running_block(out_ch, n, hr, want_fade_out, eng_transition, pre_dac_sounding);
    rt_audio_quiet_.store(fader_.is_quiet_for_pause(hr), std::memory_order_release);
    e.fifo.erase(e.fifo.begin(), e.fifo.begin() + 2 * std::min(used, avail));
}

bool Processor::want_fast(const Engine& e) const noexcept
{
    return fast_load_.load(std::memory_order_relaxed)
        && (e.machine_s < e.disk_until || turbo_req_.load(std::memory_order_relaxed) > 0);
}

// Fast loading (Settings::fast_load): while a disk moves data (0.3 s of machine time after its last byte) or the editor transfers,
// the machine runs as fast as the host lets it, here, and the sound pauses.  A load is mostly the firmware waiting for its next
// timer tick (the board skips those waits: Options::idle_skip), so it goes many times faster than in real time.
bool Processor::fast_now(Engine& e)
{
    const bool f = want_fast(e);
    if (f != loading_.load(std::memory_order_relaxed)) e.board->set_fast(f);   // (the effects DSP rests while the sound is dropped)
    loading_.store(f, std::memory_order_release);
    return f;
}

// While the host plays no audio, the machine runs here in real time (the sound is dropped); while it loads, as fast as it can.
void Processor::keeper_main()
{
    auto last_wb = now_ms();
    while (!keeper_quit_) {
        bool fast = false;
        // Never step the emulated machine on wall-clock time during offline bounces (keeps offline renders deterministic),
        // and let live audio finish its 15 ms fade-out before taking eng_m_ for turbo/fast loads.
        const bool rt_quiet = rt_audio_quiet_.load(std::memory_order_acquire) || (now_ms() - last_block_ms_.load() > active_window_ms());
        if (!non_rt_.load(std::memory_order_acquire) && rt_quiet && (loading_.load(std::memory_order_acquire) || turbo_req_.load(std::memory_order_relaxed) > 0)) {
            std::unique_lock<std::mutex> l(eng_m_, std::try_to_lock);
            if (l.owns_lock() && eng_ && fast_now(*eng_)) {
                fast = true;
                const double t0 = now_ms();
                apply_inputs(*eng_);
                while (now_ms() - t0 < 8 && !non_rt_.load(std::memory_order_acquire) && fast_now(*eng_)) run_slice(*eng_, 0.006, nullptr, nullptr);   // (8 ms at a time: the lock is let go)
                publish(*eng_, false);
                floppy_back(*eng_, false);
                capture_eeprom(*eng_, false);
            }
        }
        if (fast) { std::this_thread::yield(); continue; }
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        if (!non_rt_.load(std::memory_order_acquire) && now_ms() - last_block_ms_.load() > active_window_ms()) {
            std::unique_lock<std::mutex> l(eng_m_, std::try_to_lock);
            if (l.owns_lock() && eng_) {
                apply_inputs(*eng_);
                run_slice(*eng_, 0.006, nullptr, nullptr);
                fast_now(*eng_);                       // (a load starting while the host plays nothing)
                publish(*eng_, false);
                floppy_back(*eng_, false);
                capture_eeprom(*eng_, false);
            }
        }
        // the folder drive goes back into its folder 3 s after the A4000's last write
        if (now_ms() - last_wb > 500) {
            last_wb = now_ms();
            flush_eeprom(false);
            std::shared_ptr<FolderDrive> d;
            { std::lock_guard<std::mutex> l(media_m_); d = media_.folder; }
            bool due = false;
            if (d) {
                std::lock_guard<std::mutex> l(d->m);
                due = d->dirty && std::chrono::steady_clock::now() - d->last_write > std::chrono::seconds(3);
            }
            if (due) {
                const std::string r = folder_writeback(*d);
                if (!r.empty()) note(juce::String(r));
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------- disks

// ---- the floppy
// (the floppy's file goes with it to the thread running the machine: the old floppy's changes go into the old floppy's file)
juce::String Processor::insert_floppy(const juce::File& f)
{
    std::vector<uint8_t> data;
    if (!read_file(path_of(f), data)) return "cannot read " + f.getFileName();
    const size_t k = data.size() / 1024;
    if (data.size() % 1024 || (k != 1440 && k != 720 && k != 1200 && k != 1232)) return f.getFileName() + ": not a 1440 / 720 KB floppy image";
    {
        std::lock_guard<std::mutex> l(media_m_);
        media_.floppy = data;
        media_.floppy_file = f;
        media_.floppy_from = juce::File();
    }
    queue([this, data, f](Engine& e) {
        floppy_back(e, true);
        e.board->insert_disk(data);                    // (a swap: the old one out, the new one in once the firmware has seen it go)
        e.board->disk_clean();
        e.floppy_target = f;
        e.floppy_made = false;
    });
    return f.getFileName() + ": FLOPPY";
}

juce::String Processor::eject_floppy()
{
    juce::String was;
    {
        std::lock_guard<std::mutex> l(media_m_);
        was = media_.floppy.empty() ? juce::String() : (media_.floppy_from != juce::File() ? media_.floppy_from : media_.floppy_file).getFileName();
        media_.floppy.clear();
        media_.floppy_file = juce::File();
        media_.floppy_from = juce::File();
    }
    queue([this](Engine& e) {
        floppy_back(e, true);
        e.board->eject_disk();
        e.floppy_target = juce::File();
        e.floppy_made = false;
    });
    return was.isEmpty() ? juce::String("the floppy drive is empty") : was + " out";
}

juce::String Processor::add_floppy(const juce::File& f)
{
    const juce::String r = insert_floppy(f);
    if (floppy_file() != f) return r;                  // (not a floppy image)
    Settings s = settings();
    if (!s.floppy_lib.contains(f.getFullPathName())) {
        s.floppy_lib.add(f.getFullPathName());
        set_settings(s, false);
    }
    return r;
}

void Processor::clear_floppy_library()
{
    Settings s = settings();
    s.floppy_lib.clear();
    set_settings(s, false);
}

juce::String Processor::floppy_name() const
{
    std::lock_guard<std::mutex> l(media_m_);
    if (media_.floppy.empty()) return {};
    return (media_.floppy_from != juce::File() ? media_.floppy_from : media_.floppy_file).getFileName();
}

juce::File Processor::floppy_file() const
{
    std::lock_guard<std::mutex> l(media_m_);
    return media_.floppy.empty() ? juce::File() : media_.floppy_file;
}

// The firmware lists the SCSI bus once: the first time a DISK page asks (a scan of ids 0-7 and an INQUIRY of each target, about 5 s of
// machine time), after which a word at 0x16B1A88 stays 1 ("scanned") and DISK-Disk / PgmLoad / SmpLoad answer from the list it made.  A CD
// (or a disk) put on the bus after that stayed out of the list until the machine was reset.  A unit's bus is not hot-plugged, so there is
// no firmware route for it; clearing the word is what the page's own reset does (the code at 0x15D2CA), and the next time a DISK page
// is entered or redrawn the firmware scans the bus again and takes the list from what is there.  Firmware V2 (0475mst1) only: the three
// code words that address the flag are checked, as the Bulk Protect byte's are.
void scsi_rescan(a4000::Board& b)
{
    constexpr uint32_t kScanned = 0x016B1A88u;
    if (b.read32(0x15D378) != kScanned || b.read32(0x15D52C) != kScanned || b.read32(0x15D6C8) != kScanned) return;
    b.write8(kScanned, 0);
    b.write8(kScanned + 1, 0);
}

// ---- SCSI 0 (a hard-disk image) and 4 (a CD-ROM image): what the A4000 writes to a hard disk goes into its file at once
juce::String Processor::mount_hd(const juce::File& f)
{
    auto file = std::make_shared<ImageFile>();
    if (!file->open(path_of(f), true)) return "cannot open " + f.getFileName();
    {
        std::lock_guard<std::mutex> l(media_m_);
        media_.hd = file;
        media_.hd_path = f;
    }
    queue([file](Engine& e) {
        e.board->detach_scsi(kHdId);
        e.board->attach_scsi_host(kHdId, file->size, [file](uint64_t o, uint8_t* d, size_t n) { file->read(o, d, n); }, false,
                                  [file](uint64_t o, const uint8_t* q, size_t n) { file->write(o, q, n); });
        scsi_rescan(*e.board);
    });
    return f.getFileName() + ": HARD DISK, SCSI 0" + (file->writable ? juce::String() : juce::String(" (read-only file: saves are lost)"));
}

juce::String Processor::mount_cd(const juce::File& f)
{
    auto img = std::make_shared<a4000::CdImage>();
    std::string err;
    if (!open_cd(path_of(f), *img, err)) return f.getFileName() + ": " + juce::String(err);
    {
        std::lock_guard<std::mutex> l(media_m_);
        media_.cd = img;
        media_.cd_path = f;
    }
    queue([img](Engine& e) {
        e.board->detach_scsi(kCdId);
        e.board->attach_scsi_cd(kCdId, img);
        scsi_rescan(*e.board);
    });
    return f.getFileName() + ": CD-ROM, SCSI 4";
}

juce::String Processor::unmount(int id)
{
    juce::String was;
    {
        std::lock_guard<std::mutex> l(media_m_);
        if (id == kHdId) { was = media_.hd ? media_.hd_path.getFileName() : juce::String(); media_.hd.reset(); media_.hd_path = juce::File(); }
        else if (id == kCdId) { was = media_.cd ? media_.cd_path.getFileName() : juce::String(); media_.cd.reset(); media_.cd_path = juce::File(); }
        else return {};
    }
    if (was.isEmpty()) return "SCSI " + juce::String(id) + " is empty";
    queue([id](Engine& e) { e.board->detach_scsi(id); scsi_rescan(*e.board); });
    return was + " out";
}

juce::String Processor::hd_name() const
{
    std::lock_guard<std::mutex> l(media_m_);
    return media_.hd ? media_.hd_path.getFileName() : juce::String();
}

juce::String Processor::cd_name() const
{
    std::lock_guard<std::mutex> l(media_m_);
    return media_.cd ? media_.cd_path.getFileName() : juce::String();
}

juce::String Processor::folder_name() const
{
    std::lock_guard<std::mutex> l(media_m_);
    return media_.folder ? juce::File(juce::String(juce::CharPointer_UTF8(media_.folder->dir.c_str()))).getFileName() : juce::String();
}

// ---- a library file, by what it is
juce::String Processor::open_file(const juce::File& f)
{
    const fs::path p = path_of(f);
    const FileKind kind = file_kind(f.getFileName().toStdString(), uint64_t(std::max<juce::int64>(0, f.getSize())));
    if (kind == FileKind::Floppy) return insert_floppy(f);
    if (kind == FileKind::Zip) return open_made(f);
    if (kind == FileKind::CdRom || (kind != FileKind::Disk && is_cd_image(p))) return mount_cd(f);
    if (kind == FileKind::Disk) return mount_hd(f);
    return open_made(f);
}

namespace {
// what a zip (or other file) is kept as: NAME.img (a floppy; NAME-floppy.img when NAME.img is something else) or NAME.hds
juce::File made_floppy_file(const juce::File& f)
{
    const juce::File a = f.getSiblingFile(f.getFileNameWithoutExtension() + ".img");
    if (!a.existsAsFile() || file_kind(a.getFileName().toStdString(), uint64_t(a.getSize())) == FileKind::Floppy) return a;
    return f.getSiblingFile(f.getFileNameWithoutExtension() + "-floppy.img");
}
juce::File made_disk_file(const juce::File& f) { return f.getSiblingFile(f.getFileNameWithoutExtension() + ".hds"); }
}  // namespace

juce::String Processor::plan_for(const juce::File& f) const
{
    const FileKind kind = file_kind(f.getFileName().toStdString(), uint64_t(std::max<juce::int64>(0, f.getSize())));
    if (kind == FileKind::Floppy || kind == FileKind::CdRom || kind == FileKind::Disk || (kind != FileKind::Zip && is_cd_image(path_of(f)))) return {};
    const juce::File fi = made_floppy_file(f), hd = made_disk_file(f);
    if (fi.existsAsFile()) return "FLOPPY (" + fi.getFileName() + ")";
    if (hd.existsAsFile()) return "HARD DISK (" + hd.getFileName() + ")";
    Made m;
    std::string err;
    if (!plan_made(path_of(f), m, err)) return juce::String(err);
    return m == Made::Floppy ? "FLOPPY" : "HARD DISK";
}

juce::String Processor::open_made(const juce::File& f)
{
    const juce::String from = f.getFileName();
    // made before: what it was made into, with what the A4000 saved to it
    const juce::File fi = made_floppy_file(f), hd = made_disk_file(f);
    if (fi.existsAsFile()) {
        const juce::String r = insert_floppy(fi);
        if (floppy_file() != fi) return r;
        { std::lock_guard<std::mutex> l(media_m_); media_.floppy_from = f; }
        return from + " -> FLOPPY " + fi.getFileName();
    }
    if (hd.existsAsFile()) { const juce::String r = mount_hd(hd); return r.startsWith("cannot") ? r : from + " -> HARD DISK " + hd.getFileName(); }
    std::vector<uint8_t> image;
    bool floppy = false;
    std::string err, label = "FOLDER";
    if (lower_ext(f.getFileName().toStdString()) == "zip") {
        if (!zip_volume(path_of(f), image, floppy, label, err)) return from + ": " + juce::String(err);
    } else {
        std::vector<uint8_t> data;
        if (!read_file(path_of(f), data)) return "cannot read " + from;
        if (!make_volume({{f.getFileName().toStdString(), std::move(data)}}, label, image, floppy, err)) return from + ": " + juce::String(err);
    }
    if (floppy) {                                      // its changes go to NAME.img (made at the A4000's first write)
        {
            std::lock_guard<std::mutex> l(media_m_);
            media_.floppy = image;
            media_.floppy_file = fi;
            media_.floppy_from = f;
        }
        queue([this, image, fi](Engine& e) {
            floppy_back(e, true);
            e.board->insert_disk(image);
            e.board->disk_clean();
            e.floppy_target = fi;
            e.floppy_made = true;
        });
        return from + " -> FLOPPY (saves: " + fi.getFileName() + ")";
    }
    if (!write_file(path_of(hd), image)) return from + " is too big for a floppy, and " + hd.getFileName() + " cannot be written there";
    const juce::String r = mount_hd(hd);
    return r.startsWith("cannot") ? r : from + " -> HARD DISK " + hd.getFileName() + " (too big for a floppy)";
}

// ---- INTERNAL: SCSI 1, the plug-in's own hard disk (a file in the settings folder), always there and kept
// The n-th instance open at once has INTERNAL n ("INTERNAL.hds", "INTERNAL 2.hds" ...): two never write to one file.
namespace {
std::mutex g_internal_m;                               // INTERNAL n taken in this process (a named lock lets the same process in again)
std::set<int> g_internal_taken;
}  // namespace

// (with g_internal_m held) INTERNAL n for this instance, if no other instance has it
bool Processor::take_internal(int n)
{
    if (n < 1 || n >= 64 || g_internal_taken.count(n)) return false;
    auto lock = std::make_unique<juce::InterProcessLock>("A-Series INTERNAL " + juce::String(n));
    if (!lock->enter(0)) return false;
    if (internal_n_) g_internal_taken.erase(internal_n_);
    g_internal_taken.insert(n);
    internal_n_ = n;
    internal_lock_ = std::move(lock);
    return true;
}

void Processor::release_internal()
{
    std::lock_guard<std::mutex> g(g_internal_m);
    if (internal_n_) g_internal_taken.erase(internal_n_);
    internal_n_ = 0;
    internal_lock_.reset();
}

// a project's INTERNAL: claim slot n now; the file itself is opened/created on boot_main()'s background thread
void Processor::select_internal(int n)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> g(g_internal_m);
        if (n != internal_n_ && take_internal(n)) changed = true;
    }
    if (changed) {
        std::lock_guard<std::mutex> l(media_m_);
        media_.internal.reset();
        media_.internal_path = juce::File();
        media_.internal_err.clear();
    }
}

void Processor::open_internal()
{
    std::lock_guard<std::mutex> g(g_internal_m);
    for (int n = 1; n < 64 && internal_n_ == 0; n++) take_internal(n);
    if (internal_n_ == 0) {
        std::lock_guard<std::mutex> l(media_m_);
        media_.internal.reset();
        media_.internal_path = juce::File();
        media_.internal_err = "no INTERNAL disk free";
        return;
    }
    const juce::File f = settings_dir().getChildFile(internal_n_ == 1 ? "INTERNAL.hds" : "INTERNAL " + juce::String(internal_n_) + ".hds");
    {
        std::lock_guard<std::mutex> l(media_m_);
        if (media_.internal && media_.internal_path == f) return;
    }
    std::string err;
    if (!f.existsAsFile()) {
        const unsigned mb = settings().scsi_mb > 0 ? unsigned(settings().scsi_mb) : 256u;
        if (!make_internal(path_of(f), mb, err)) {
            std::lock_guard<std::mutex> l(media_m_);
            media_.internal.reset();
            media_.internal_path = juce::File();
            media_.internal_err = juce::String(err);
            return;
        }
    }
    auto file = std::make_shared<ImageFile>();
    if (!file->open(path_of(f), true) || !file->writable) {
        std::lock_guard<std::mutex> l(media_m_);
        media_.internal.reset();
        media_.internal_path = juce::File();
        media_.internal_err = "cannot open " + f.getFullPathName();
        return;
    }
    std::lock_guard<std::mutex> l(media_m_);
    media_.internal = file;
    media_.internal_path = f;
    media_.internal_err.clear();
}

juce::String Processor::internal_info() const
{
    std::lock_guard<std::mutex> l(media_m_);
    if (!media_.internal) return media_.internal_err.isNotEmpty() ? media_.internal_err : juce::String("INTERNAL: made when the sampler first starts");
    return media_.internal_path.getFileNameWithoutExtension() + "  " + juce::String(int(media_.internal->size >> 20)) + " MB";
}

juce::File Processor::internal_file() const
{
    std::lock_guard<std::mutex> l(media_m_);
    return media_.internal ? media_.internal_path : juce::File();
}

juce::File Processor::backup_dir() const
{
    const juce::File lib(settings().library);
    return settings().library.isNotEmpty() && lib.isDirectory() ? lib : settings_dir();
}

juce::String Processor::backup_internal()
{
    std::shared_ptr<ImageFile> file;
    juce::File path;
    {
        std::lock_guard<std::mutex> l(media_m_);
        file = media_.internal;
        path = media_.internal_path;
    }
    if (!file) return "no INTERNAL disk to back up";
    const juce::File dest = backup_dir().getNonexistentChildFile(
        path.getFileNameWithoutExtension() + juce::Time::getCurrentTime().formatted(" %Y-%m-%d %H%M"), ".hds", false);
    std::string err;
    if (!file->copy_to(path_of(dest), err)) return "backup: " + juce::String(err);
    return "backed up: " + dest.getFileName();
}

juce::String Processor::new_internal()
{
    const juce::String b = backup_internal();
    if (!b.startsWith("backed up")) return b;
    juce::File path;
    {
        std::lock_guard<std::mutex> l(media_m_);
        path = media_.internal_path;
        media_.internal.reset();
    }
    auto off = std::make_shared<std::promise<void>>();
    auto done = off->get_future();
    queue([off](Engine& e) { e.board->detach_scsi(kInternalId); off->set_value(); });   // (lets go of the file)
    if (running()) done.wait_for(std::chrono::seconds(2));
    std::string err;
    const juce::File tmp = path.getSiblingFile(path.getFileName() + ".old");
    if (!path.moveFileTo(tmp)) { open_internal(); return b + "; but INTERNAL is still in use: try again"; }
    const unsigned mb = settings().scsi_mb > 0 ? unsigned(settings().scsi_mb) : 256u;
    if (!make_internal(path_of(path), mb, err)) { tmp.moveFileTo(path); open_internal(); return "a new INTERNAL: " + juce::String(err); }
    tmp.deleteFile();
    open_internal();
    std::shared_ptr<ImageFile> file;
    { std::lock_guard<std::mutex> l(media_m_); file = media_.internal; }
    if (file)
        queue([file](Engine& e) {
            e.board->attach_scsi_host(kInternalId, file->size, [file](uint64_t o, uint8_t* d, size_t n) { file->read(o, d, n); }, false,
                                      [file](uint64_t o, const uint8_t* q, size_t n) { file->write(o, q, n); });
        });
    return b + "; a new, empty INTERNAL (" + juce::String(int(mb > 1024 ? 1024 : mb)) + " MB): on the A4000, DISK, F5, id 1, MOUNT off and on";
}

juce::String Processor::folder_writeback_now()
{
    std::shared_ptr<FolderDrive> d;
    { std::lock_guard<std::mutex> l(media_m_); d = media_.folder; }
    if (!d) return "no folder drive";
    bool dirty;
    { std::lock_guard<std::mutex> l(d->m); dirty = d->dirty; }
    if (!dirty) return "nothing new to write back";
    const std::string r = folder_writeback(*d);
    return r.empty() ? juce::String("nothing new to write back") : juce::String(r);
}

// ---------------------------------------------------------------------------------------------------- project state

bool Processor::is_valid_plugin_state(const a4000::StateInfo& info, std::string* err)
{
    auto fail = [&](const std::string& why) { if (err) *err = why; return false; };
    if (info.cpu_hz != 28000000u) return fail("saved with an unsupported CPU clock");
    if (info.dip != 0x0Cu) return fail("saved with unsupported DIP switch settings");
    if (info.a5000 && (!info.has_slave || info.slave_dip != 0x00u))
        return fail("saved A5000 state is missing a compatible slave configuration");
    return true;
}

bool Processor::compress_state_gzip(const uint8_t* data, size_t size, juce::MemoryBlock& out)
{
    out.reset();
    if (!data || size == 0) return false;
    bool ok = false;
    {
        juce::MemoryOutputStream mos(out, false);
        {
            juce::GZIPCompressorOutputStream gz(mos, 1, juce::GZIPCompressorOutputStream::windowBitsGZIP);
            ok = gz.write(data, size);
        }
        mos.flush();
    }
    if (!ok || out.getSize() == 0) { out.reset(); return false; }
    return true;
}

bool Processor::decompress_state_if_gzip(const uint8_t* data, size_t size, std::vector<uint8_t>& out, std::string* err)
{
    out.clear();
    auto fail = [&](const std::string& why) { out.clear(); if (err) *err = why; return false; };
    if (!data || size == 0) return fail("saved state is empty");
    if (size >= 2 && data[0] == 0x1F && data[1] == 0x8B) {
        juce::MemoryInputStream mis(data, size, false);
        juce::GZIPDecompressorInputStream gz(&mis, false, juce::GZIPDecompressorInputStream::gzipFormat);
        uint8_t buf[65536];
        while (!gz.isExhausted()) {
            const int got = gz.read(buf, int(sizeof(buf)));
            if (got < 0) return fail("corrupt compressed saved state");
            if (got == 0) break;
            if (out.size() + size_t(got) > kMaxStateFileBytes)
                return fail("decompressed saved state exceeds size limit");
            out.insert(out.end(), buf, buf + got);
        }
        if (out.empty()) return fail("corrupt or empty compressed saved state");
        return true;
    }
    if (size > kMaxStateFileBytes) return fail("saved state exceeds size limit");
    out.assign(data, data + size);
    return true;
}

bool Processor::load_validated_snapshot(const uint8_t* data, size_t size, std::shared_ptr<const std::vector<uint8_t>>& out_raw,
                                        a4000::StateInfo& out_info, std::string& err)
{
    out_raw.reset();
    std::vector<uint8_t> raw;
    if (!decompress_state_if_gzip(data, size, raw, &err)) return false;
    if (!a4000::inspect_state_header(raw.data(), raw.size(), out_info, &err, /*verify_payload=*/true)) return false;
    if (!is_valid_plugin_state(out_info, &err)) return false;
    out_raw = std::make_shared<std::vector<uint8_t>>(std::move(raw));
    return true;
}

void Processor::getStateInformation(juce::MemoryBlock& dest)
{
    flush_enc_midi();

    // Snapshot persistence config and any pending/missing fallback BEFORE locking eng_m_ (prevents TOCTOU with boot_main()).
    std::shared_ptr<const std::vector<uint8_t>> local_pending;
    juce::String local_proj_dir, local_state_file, local_missing_file;
    int local_thresh = kStateThresholdNever;
    {
        std::lock_guard<std::mutex> l(state_m_);
        local_pending = pending_state_;
        local_proj_dir = project_dir_;
        local_state_file = state_file_;
        local_missing_file = missing_state_file_;
        local_thresh = normalize_state_threshold(state_threshold_mb_.load());
    }

    // If an unresolved missing .asst reference is pending, preserve it verbatim across DAW baseline
    // snapshots / auto-saves instead of overwriting it with an empty cold-booted board.
    const bool preserve_missing_ref = local_missing_file.isNotEmpty() && local_thresh != kStateThresholdNever;

    // Brief in-memory snapshot under eng_m_; no gzip or disk I/O while holding eng_m_.
    std::vector<uint8_t> raw_state;
    bool have_live_state = false;
    bool snap_a5000 = active_a5000();
    int snap_simm = active_simm();
    juce::File dirty_floppy_file;
    std::vector<uint8_t> dirty_floppy_data;
    const bool wb = settings().writeback;
    {
        RtFadeGuard fade_guard(*this, true);
        std::lock_guard<std::mutex> l(eng_m_);
        if (eng_ && eng_->board) {
            Engine& e = *eng_;
            capture_eeprom(e, false);
            if (e.floppy_target != juce::File() && e.board->disk_dirty() && (wb || e.floppy_made)) {
                dirty_floppy_file = e.floppy_target;
                dirty_floppy_data = e.board->disk_image();
                if ((e.board->fdc_control() & 0x30) != 0x20) e.board->disk_clean();
            }
            if (!preserve_missing_ref) {
                struct EdModeGuard {
                    a4000::Board& b;
                    bool active = false;
                    uint32_t pa = 0;
                    int saved_protect = -1;
                    unsigned prev_speed = 1;
                    explicit EdModeGuard(Engine& eng) : b(*eng.board), active(eng.ed_mode)
                    {
                        if (!active) return;
                        prev_speed = b.midi_speed();
                        b.set_midi_speed(1);
                        pa = protect_addr(b);
                        saved_protect = eng.ed_protect_saved;
                        if (pa && saved_protect >= 0) b.write8(pa, uint8_t(saved_protect));
                    }
                    ~EdModeGuard()
                    {
                        if (!active) return;
                        if (pa && saved_protect >= 0) b.write8(pa, 0);
                        b.set_midi_speed(prev_speed);
                    }
                } ed_guard(e);

                if (e.board->save_state(raw_state)) {
                    have_live_state = true;
                    snap_a5000 = e.a5000;
                    snap_simm = e.simm;
                }
            }
        }
    }

    if (!dirty_floppy_data.empty() && dirty_floppy_file != juce::File()) {
        if (a4000::write_atomic_file(utf8(dirty_floppy_file.getFullPathName()), dirty_floppy_data.data(), dirty_floppy_data.size()))
            note(dirty_floppy_file.getFileName() + ": written back");
        else
            note("cannot write " + dirty_floppy_file.getFullPathName());
        std::lock_guard<std::mutex> l(media_m_);
        if (media_.floppy_file == dirty_floppy_file) media_.floppy = std::move(dirty_floppy_data);
    }
    flush_eeprom(true);
    folder_writeback_now();

    juce::ValueTree t("ASeries");
    t.setProperty("master", master_vol.load(), nullptr);
    t.setProperty("rec", rec_vol.load(), nullptr);
    t.setProperty("width", editor_width.load(), nullptr);
    t.setProperty("editor", editor_on.load(), nullptr);
    t.setProperty("ed_x", ed_x.load(), nullptr);
    t.setProperty("ed_y", ed_y.load(), nullptr);
    t.setProperty("ed_w", ed_w.load(), nullptr);
    t.setProperty("ed_h", ed_h.load(), nullptr);
    t.setProperty("ed_size", ed_size.load(), nullptr);
    t.setProperty("set_size", set_size.load(), nullptr);
    t.setProperty("lcd_contrast", lcd_contrast.load(), nullptr);
    t.setProperty("lcd_hue", lcd_hue.load(), nullptr);
    t.setProperty("lcd_inv", lcd_inv.load(), nullptr);
    t.setProperty("fb_contrast", fb_contrast.load(), nullptr);
    t.setProperty("fb_hue", fb_hue.load(), nullptr);
    t.setProperty("fb_inv", fb_inv.load(), nullptr);
    t.setProperty("multi_out", multi_out.load(), nullptr);
    t.setProperty("a5000", snap_a5000, nullptr);
    t.setProperty("simm", snap_simm, nullptr);
    t.setProperty("state_threshold_mb", local_thresh, nullptr);
    t.setProperty("project_dir", local_proj_dir, nullptr);
    {
        std::lock_guard<std::mutex> l(media_m_);
        // the floppy (the zip it was made from, if it was), the hard-disk and CD images
        t.setProperty("floppy", media_.floppy.empty() ? juce::String() : (media_.floppy_from != juce::File() ? media_.floppy_from : media_.floppy_file).getFullPathName(), nullptr);
        t.setProperty("drive", media_.hd ? media_.hd_path.getFullPathName() : juce::String(), nullptr);
        t.setProperty("cd", media_.cd ? media_.cd_path.getFullPathName() : juce::String(), nullptr);
        t.setProperty("internal", internal_n_, nullptr);
    }

    const uint8_t* raw_ptr = nullptr;
    size_t raw_size = 0;
    if (preserve_missing_ref) {
        // Unresolved missing disk state: preserve the reference verbatim until recovered, dismissed, or reset.
        t.setProperty("state_mode", "disk", nullptr);
        t.setProperty("state_encoding", "gzip", nullptr);
        t.setProperty("state_file", local_missing_file, nullptr);
    } else if (have_live_state && !raw_state.empty()) {
        raw_ptr = raw_state.data();
        raw_size = raw_state.size();
        local_pending.reset();
    } else if (local_pending && !local_pending->empty()) {
        raw_ptr = local_pending->data();
        raw_size = local_pending->size();
    }

    if (raw_ptr && raw_size > 0) {
        juce::MemoryBlock compressed;
        const bool gz_ok = compress_state_gzip(raw_ptr, raw_size, compressed);
        if (have_live_state) std::vector<uint8_t>().swap(raw_state);
        if (gz_ok) {
            const fs::path proj_path = state_u8path(utf8(local_proj_dir));
            std::error_code ec;
            const bool dir_exists = !proj_path.empty() && fs::is_directory(proj_path, ec) && !ec;
            const bool want_disk = should_offload_state(local_thresh, compressed.getSize(), true);
            const bool can_disk = should_offload_state(local_thresh, compressed.getSize(), dir_exists);
            bool saved_to_disk = false;
            juce::String warn_note;

            if (can_disk) {
                std::string fname = utf8(local_state_file);
                fs::path full_path;
                bool claimed = false;
                if (is_safe_state_filename(fname)) {
                    full_path = proj_path / state_u8path(fname);
                    claimed = ActiveStateClaims::global().claim(this, full_path);
                }
                if (!claimed) {
                    for (int attempt = 0; attempt < 8 && !claimed; ++attempt) {
                        fname = make_state_filename();
                        full_path = proj_path / state_u8path(fname);
                        std::error_code ex_ec;
                        if (fs::exists(full_path, ex_ec)) continue;
                        claimed = ActiveStateClaims::global().claim(this, full_path);
                    }
                }
                const std::string full_utf8 = state_path_to_utf8(full_path);
                if (claimed && !full_utf8.empty()
                    && a4000::write_atomic_file(full_utf8, static_cast<const uint8_t*>(compressed.getData()), compressed.getSize())) {
                    saved_to_disk = true;
                    const juce::String jf = juce::String::fromUTF8(fname.c_str());
                    t.setProperty("state_mode", "disk", nullptr);
                    t.setProperty("state_encoding", "gzip", nullptr);
                    t.setProperty("state_file", jf, nullptr);
                    bool still_same_dir = false;
                    {
                        std::lock_guard<std::mutex> l(state_m_);
                        still_same_dir = (project_dir_ == local_proj_dir);
                        if (still_same_dir) {
                            state_file_ = jf;
                            state_status_.missing_dir_warn = false;
                            state_status_.state_file = jf;
                            state_status_.note = "Saved state to " + jf;
                        }
                    }
                    if (!still_same_dir) ActiveStateClaims::global().release(this);
                } else {
                    if (claimed && fname != utf8(local_state_file)) ActiveStateClaims::global().release(this);
                    warn_note = "Could not write state file in project directory; saved inside DAW project instead";
                    note(warn_note);
                }
            } else if (want_disk && !dir_exists) {
                warn_note = local_proj_dir.isEmpty()
                    ? "Project directory is not set; saved inside DAW project instead"
                    : "Project directory not found; saved inside DAW project instead";
            }

            if (!saved_to_disk) {
                t.setProperty("state_mode", "inline", nullptr);
                t.setProperty("state_encoding", "gzip", nullptr);
                // Zero-copy transfer of the compressed buffer into ValueTree without JUCE's var(MemoryBlock) copy.
                t.setProperty("state_blob", juce::MemoryBlock{}, nullptr);
                if (auto* mb = t.getProperty("state_blob").getBinaryData())
                    mb->swapWith(compressed);
                if (local_thresh == kStateThresholdNever) {
                    ActiveStateClaims::global().release(this);
                    std::lock_guard<std::mutex> l(state_m_);
                    state_file_.clear();
                    state_status_.state_file.clear();
                }
                std::lock_guard<std::mutex> l(state_m_);
                state_status_.missing_dir_warn = warn_note.isNotEmpty();
                if (warn_note.isNotEmpty()) state_status_.note = warn_note;
                else if (!state_status_.missing_file_warn) state_status_.note.clear();
            }
        }
    }

    {
        juce::MemoryOutputStream out(dest, false);
        t.writeToStream(out);
    }
}

void Processor::setStateInformation(const void* data, int size)
{
    if (!data || size <= 0) return;
    const auto t = juce::ValueTree::readFromData(data, size_t(size));
    if (!t.isValid() || !(t.hasType("ASeries") || t.hasType("A5005"))) return;   // (A5005: projects saved before m40)

    stop_engine();
    ActiveStateClaims::global().release(this);
    {
        std::lock_guard<std::mutex> l(state_m_);
        pending_state_.reset();
        state_file_.clear();
        missing_state_file_.clear();
        state_status_ = StateStatus{};
    }

    auto finite_unit = [](double v, double def) { return std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : def; };
    master_vol = finite_unit(double(t.getProperty("master", 0.7)), 0.7);
    rec_vol = finite_unit(double(t.getProperty("rec", 0.5)), 0.5);
    editor_width = int(t.getProperty("width", editor_width.load()));   // (what a project does not say stays as it is: the sizes last used)
    editor_on = bool(t.getProperty("editor", false));
    ed_x = int(t.getProperty("ed_x", -1));
    ed_y = int(t.getProperty("ed_y", -1));
    ed_w = int(t.getProperty("ed_w", ed_w.load()));
    ed_h = int(t.getProperty("ed_h", ed_h.load()));
    ed_size = int(t.getProperty("ed_size", ed_size.load()));
    set_size = int(t.getProperty("set_size", set_size.load()));
    set_look(false, {int(t.getProperty("lcd_contrast", 50)), int(t.getProperty("lcd_hue", 0)), bool(t.getProperty("lcd_inv", false))});
    set_look(true, {int(t.getProperty("fb_contrast", 50)), int(t.getProperty("fb_hue", 100)), bool(t.getProperty("fb_inv", true))});
    multi_out = bool(t.getProperty("multi_out", false));

    const Settings global = settings();
    const bool outer_a5000 = t.hasProperty("a5000") ? bool(t.getProperty("a5000")) : global.a5000;
    const int outer_simm = normalize_simm_mb(t.hasProperty("simm") ? int(t.getProperty("simm")) : global.simm);
    const int thresh = normalize_state_threshold(int(t.getProperty("state_threshold_mb", kStateThresholdNever)));
    const juce::String proj_dir = t.getProperty("project_dir").toString();
    inst_a5000_ = outer_a5000;
    inst_simm_ = outer_simm;
    state_threshold_mb_ = thresh;
    {
        std::lock_guard<std::mutex> l(state_m_);
        project_dir_ = proj_dir;
    }

    {
        std::lock_guard<std::mutex> l(media_m_);
        media_.floppy.clear();
        media_.floppy_file = juce::File();
        media_.floppy_from = juce::File();
        media_.hd.reset();
        media_.hd_path = juce::File();
        media_.cd.reset();
        media_.cd_path = juce::File();
    }
    const juce::String fl_s = t.getProperty("floppy").toString();
    const juce::String dr_s = t.getProperty("drive").toString();
    const juce::String cd_s = t.getProperty("cd").toString();
    const juce::File fl(fl_s), dr(dr_s), cd(cd_s);
    if (fl_s.isNotEmpty() && fl.existsAsFile()) open_file(fl);
    if (dr_s.isNotEmpty() && dr.existsAsFile()) open_file(dr);   // (before m47 a CD image too)
    if (cd_s.isNotEmpty() && cd.existsAsFile()) mount_cd(cd);
    if (int(t.getProperty("internal", 0)) > 0) select_internal(int(t.getProperty("internal")));

    const juce::String mode = t.getProperty("state_mode").toString();
    if (mode == "inline") {
        const juce::var& blob_var = t.getProperty("state_blob");
        if (const auto* mb = blob_var.getBinaryData(); mb && mb->getSize() > 0) {
            std::shared_ptr<const std::vector<uint8_t>> raw_ptr;
            a4000::StateInfo info;
            std::string err;
            if (load_validated_snapshot(static_cast<const uint8_t*>(mb->getData()), mb->getSize(), raw_ptr, info, err)) {
                inst_a5000_ = info.a5000;
                inst_simm_ = int(info.sample_ram_mb);
                std::lock_guard<std::mutex> l(state_m_);
                pending_state_ = std::move(raw_ptr);
            } else {
                const juce::String msg = "Saved state ignored (" + juce::String::fromUTF8(err.c_str()) + "): cold booting";
                { std::lock_guard<std::mutex> l(state_m_); state_status_.note = msg; }
                note(msg);
            }
        }
    } else if (mode == "disk") {
        const juce::String sf_str = t.getProperty("state_file").toString();
        const std::string sf = utf8(sf_str);
        if (!is_safe_state_filename(sf)) {
            const juce::String msg = "Invalid saved state filename ignored: cold booting";
            { std::lock_guard<std::mutex> l(state_m_); state_status_.note = msg; }
            note(msg);
        } else if (proj_dir.isEmpty()) {
            const juce::String msg = "Project directory not set for saved state " + sf_str;
            {
                std::lock_guard<std::mutex> l(state_m_);
                missing_state_file_ = sf_str;
                state_status_.missing_file_warn = true;
                state_status_.state_file = sf_str;
                state_status_.note = msg;
            }
            note(msg);
        } else {
            const fs::path pdir = state_u8path(utf8(proj_dir));
            const fs::path full_path = pdir.empty() ? fs::path{} : (pdir / state_u8path(sf));
            std::error_code ec;
            if (full_path.empty() || !fs::exists(full_path, ec)) {
                const juce::String msg = "Saved state file not found: " + sf_str;
                {
                    std::lock_guard<std::mutex> l(state_m_);
                    missing_state_file_ = sf_str;
                    state_status_.missing_file_warn = true;
                    state_status_.state_file = sf_str;
                    state_status_.note = msg;
                }
                note(msg);
            } else {
                std::vector<uint8_t> file_bytes;
                std::string err;
                std::shared_ptr<const std::vector<uint8_t>> raw_ptr;
                a4000::StateInfo info;
                if (read_state_file_bounded(full_path, kMaxStateFileBytes, file_bytes, &err)
                    && load_validated_snapshot(file_bytes.data(), file_bytes.size(), raw_ptr, info, err)) {
                    inst_a5000_ = info.a5000;
                    inst_simm_ = int(info.sample_ram_mb);
                    const bool claimed = ActiveStateClaims::global().claim(this, full_path);
                    std::lock_guard<std::mutex> l(state_m_);
                    pending_state_ = std::move(raw_ptr);
                    state_file_ = claimed ? sf_str : juce::String();
                    state_status_.state_file = state_file_;
                } else {
                    const juce::String msg = "Saved state file unreadable (" + juce::String::fromUTF8(err.c_str()) + "): cold booting";
                    { std::lock_guard<std::mutex> l(state_m_); state_status_.note = msg; }
                    note(msg);
                }
            }
        }
    }

    state_gen++;                                        // (an editor that is open already takes the sizes now: Editor::timerCallback)
    ui_state_seq_++;
    start_boot();
}

// ---------------------------------------------------------------------------------------------------- the editor's link

namespace {
// a panel key by the name build/aseries's key scripts use
bool key_named(const std::string& n, int& row, int& bit)
{
    static const char* const names[] = {"F1", "F2", "F3", "F4", "F5", "F6", "COMMAND", "ASSIGNABLE", "AUDITION", "PLAY", "EDIT", "REC", "DISK",
                                        "UTILITY", "KNOB1", "KNOB2", "KNOB3", "KNOB4", "KNOB5"};
    for (int c = 0; c < 19; c++)
        if (n == names[c]) { key_pos(c, row, bit); return true; }
    return false;
}
// LCD rows (bits as hex, MSB = leftmost pixel) at (x0, y0), w wide
bool lcd_rows(const rs7000lcd::Frame& f, const char* const* rows, int n, int x0, int y0, int w)
{
    if (f.width < x0 + w || f.height < y0 + n) return false;
    for (int r = 0; r < n; r++)
        for (int x = 0; x < w; x++) {
            const char c = rows[r][x / 4];
            const int nib = std::isdigit(uint8_t(c)) ? c - '0' : c - 'a' + 10;
            if (((nib >> (3 - x % 4)) & 1) != (f.at(x0 + x, y0 + r) != 0)) return false;
        }
    return true;
}
// n characters of the Rename dialog's font at (x0, y0), 8 pixels apart; a cell that is none of them reads as '\x01'
std::string lcd_text(const rs7000lcd::Frame& f, int x0, int y0, int n)
{
    std::string s;
    if (f.width < x0 + 8 * n || f.height < y0 + 9) return s;
    for (int c = 0; c < n; c++) {
        uint8_t g[9];
        for (int y = 0; y < 9; y++) {
            g[y] = 0;
            for (int x = 0; x < 8; x++) if (f.at(x0 + 8 * c + x, y0 + y)) g[y] = uint8_t(g[y] | (0x80 >> x));
        }
        char ch = '\x01';
        for (int i = 0; i < 94; i++) if (std::memcmp(g, namefont::kNameGlyph[i], 9) == 0) { ch = namefont::kNameRing[i]; break; }
        s += ch;
    }
    return s;
}
}  // namespace

// what the key script checks on the LCD: page titles (x 26-89, y 3-11; Disk, Import, SmpSel), the Rename dialog and the name in it
// (NameFont.h), the import question (x 0-159, y 57-66) and the "4 IMPORT"
// label (a file, not a folder line, is selected), so that a key is pressed only where it does what the script means (FINDINGS 22)
bool Processor::ed_screen(Engine& e, const std::string& what)
{
    static const char* const disk[9] = {"c21c880f08020000", "2222900880020000", "2220900888020000", "2220a008887a4000", "221cc3e888828000",
                                        "2202a00888730000", "22029008880b0000", "22229008880a8000", "c21c880f08f24000"};
    static const char* const import[9] = {"c21c880200000000", "2222900200000010", "2220900200000010", "2220a00234f1cb38", "221cc3e22a8a2c90",
                                          "2202a0022a8a2810", "220290022af22810", "222290022a822810", "c21c88022a81c80c"};
    static const char* const ask[10] = {"ffffffffffffffffffffffffffffffffffffffff", "c000000000000000000000000000000000000000",
        "dfffffffffffffffffffffffffffffffffffffff", "ddf7ffffffdff0779ff8ffffffffffffffffffff", "ddf7ffffffdff7ffdff77fffffffffffffffffff",
        "ddf70c38d38ff7f7de3f7fffffffffffffffffff", "ddf755d74ddff0f7dddeffffffffffffffffffff", "ddf754375fdff7f7dc1dffffffffffffffffffff",
        "dff755f75fdff7f7ddffffffffffffffffffffff", "ddf755f8dfe7f7f7de1dffffffffffffffffffff"};
    static const char* const label[8] = {"0000000000", "fc7fffffff", "ee6dd1cc63", "cf6c96b5b7", "afed51b477", "876dd7b5b7", "ee6dd7cdb7", "fc7fffffff"};
    static const char* const box[10] = {
        "ffffffffffffffffffffffffffffffffffffffff", "c000000000000000000000000000000000000000", "dfffffffffffffffffffffffffffffffffffffff",
        "ddff7770f7fc3fe77ffffffffffffffdffffdfff", "ddff277777fddff77fffffffffffffffffffdfff", "ddff577777fdd7776ff56187f4e38e3ddd8e1fff",
        "ddff777777fc37775ff55d7ff35d75dddd75dfff", "ddff777777fdd7771ff55d8ff7c17c1ddd05dfff", "dfff777777fdd6776ff559f7f7df75fdeb7ddcff",
        "ddff7770f7fc397777fae50ff7e18e1df7861cff"};
    static const char* const smpsel[9] = {"c81c88070001c018", "2822880880022008", "2822880800020008", "2822500834f20708", "c83e23e72a89c888",
                                          "08222000aa882f88", "08222000aaf02808", "08222008aa822808", "0fa220072a81c708"};
    const rs7000lcd::Frame f = e.board->lcd_frame();
    if (what == "Disk") return lcd_rows(f, disk, 9, 26, 3, 64);
    if (what == "Import") return lcd_rows(f, import, 9, 26, 3, 64);
    if (what == "ImportFile") return lcd_rows(f, ask, 10, 0, 57, 160);
    if (what == "ImportLabel") return lcd_rows(f, label, 8, 200, 72, 40);
    if (what == "BulkBox") return lcd_rows(f, box, 10, 0, 57, 160);
    if (what == "SmpSel") return lcd_rows(f, smpsel, 9, 26, 3, 64);
    if (what == "RenameDlg") return lcd_text(f, 10, namefont::kY, 6) == "Rename";
    if (what.rfind("Name=", 0) == 0) {                 // Name=<hex>: the Rename dialog shows this name
        std::string want = namefont::unhex(what.substr(5));
        want.resize(namefont::kWidth, ' ');
        return lcd_text(f, namefont::kX, namefont::kY, namefont::kWidth) == want;
    }
    return false;
}

void Processor::ed_tick(Engine& e)
{
    a4000::Board& b = *e.board;
    const uint64_t ms = uint64_t(kCpuHz / 1000);      // machine cycles per ms
    int row, bit;
    while (e.ed_keys_on && e.ed_key_pos < e.ed_keys.size() && b.cycles() >= e.ed_key_at) {
        const std::string st = e.ed_keys[e.ed_key_pos++];
        auto fail = [&](const std::string& what) {
            { std::lock_guard<std::mutex> l(ed_m_); ed_keys_fail_ = what; }
            ed_keys_state_ = -1;
            e.ed_keys_on = false; e.ed_keys.clear(); e.ed_key_pos = 0; e.ed_step_tries = 0; e.ed_step_since = 0;
        };
        // U:screen:STEP - STEP unless the screen shows; T:page:KEY - KEY until the page is up (up to 4 times);
        // C:dialog:KEY:ms - KEY once the dialog shows (waits up to ms)
        if (st.size() > 2 && st[1] == ':' && st[0] == 'U') {
            const size_t c2 = st.find(':', 2);
            if (ed_screen(e, st.substr(2, c2 - 2))) continue;
            e.ed_keys[--e.ed_key_pos] = st.substr(c2 + 1);
            continue;
        }
        if (st.size() > 2 && st[1] == ':' && (st[0] == 'T' || st[0] == 'C')) {
            const size_t c2 = st.find(':', 2), c3 = st.find(':', c2 + 1);
            const std::string what = st.substr(2, c2 - 2), key = st.substr(c2 + 1, c3 == std::string::npos ? std::string::npos : c3 - c2 - 1);
            if (ed_screen(e, what)) {
                e.ed_step_tries = 0; e.ed_step_since = 0;
                if (st[0] == 'C') { e.ed_keys[--e.ed_key_pos] = key; e.ed_key_at = b.cycles() + ms * 250; }
                continue;
            }
            e.ed_key_pos--;                            // not yet: this step again
            bool give_up;
            if (st[0] == 'T') {
                give_up = e.ed_step_tries++ >= 4;
                if (!give_up && key_named(key, row, bit)) { b.set_key(row, bit, true); e.ed_key_up.push_back({b.cycles() + ms * 150, row, bit}); }
                e.ed_key_at = b.cycles() + ms * 800;
            } else {
                if (!e.ed_step_since) e.ed_step_since = b.cycles();
                give_up = b.cycles() - e.ed_step_since > ms * uint64_t(c3 == std::string::npos ? 3000 : std::atoi(st.c_str() + c3 + 1));
                e.ed_key_at = b.cycles() + ms * 40;
            }
            if (give_up) fail(what);
            continue;
        }
        if (st[0] == 'W') { e.ed_key_at = b.cycles() + ms * uint64_t(std::atoi(st.c_str() + 1)); continue; }
        if (st.size() > 2 && st[0] == 'D' && st[1] == ':') {   // D:ms - until no disk data has moved for ms (an import finished)
            if (e.machine_s - e.disk_last < std::atoi(st.c_str() + 2) / 1000.0) { e.ed_key_pos--; e.ed_key_at = b.cycles() + ms * 50; }
            continue;
        }
        if (st[0] == 'E' && st.find(':') != std::string::npos) {
            // an exact move goes one detent per 40 ms (quicker detents count more: the firmware's acceleration); a long one (to the
            // end of a list) may go fast
            const int i = std::atoi(st.c_str() + 1), d = std::atoi(st.c_str() + st.find(':') + 1);
            if (i >= 0 && i < 5 && std::abs(d) > 10) { e.enc_q[i] += d; e.ed_key_at = b.cycles() + ms * uint64_t(10 * std::abs(d) + 150); continue; }
            if (i >= 0 && i < 5 && d) {
                b.encoder(i, d > 0 ? 1 : -1);
                if (std::abs(d) > 1) e.ed_keys[--e.ed_key_pos] = "E" + std::to_string(i) + ":" + std::to_string(d > 0 ? d - 1 : d + 1);
            }
            e.ed_key_at = b.cycles() + ms * (std::abs(d) > 1 ? 40 : 150);
            continue;
        }
        if (st.rfind("KNOB", 0) == 0 && key_named(st, row, bit)) {
            const int k = std::atoi(st.c_str() + 4) - 1;
            b.set_key(row, bit, true);
            if (k >= 0 && k < 5) e.knob_release[k] = b.cycles() + ms * 150;
            e.ed_key_at = b.cycles() + ms * 300;
            continue;
        }
        if (key_named(st, row, bit)) { b.set_key(row, bit, true); e.ed_key_up.push_back({b.cycles() + ms * 150, row, bit}); }
        e.ed_key_at = b.cycles() + ms * 300;
    }
    for (size_t k = 0; k < e.ed_key_up.size();)
        if (b.cycles() >= e.ed_key_up[k].at) { b.set_key(e.ed_key_up[k].row, e.ed_key_up[k].bit, false); e.ed_key_up.erase(e.ed_key_up.begin() + long(k)); }
        else k++;
    if (e.ed_keys_on && e.ed_key_pos >= e.ed_keys.size() && e.ed_key_up.empty() && b.cycles() >= e.ed_key_at) {
        e.ed_keys_on = false; e.ed_keys.clear(); e.ed_key_pos = 0;
        ed_keys_state_ = 1;
    }
    // the editor's transfers: the "MIDI Bulk was received." box confirmed with knob 5, once, when it has stood for 0.3 s; a second push
    // while the firmware still stores the bulk is taken on the page under the box and leaves the firmware waiting, so the box gets another
    // only when it comes up again (or still stands 3 s after the push). Looked at every 50 ms.
    if (e.ed_mode && e.machine_s - e.ed_last_box >= 0.05) {
        e.ed_last_box = e.machine_s;
        if (!ed_screen(e, "BulkBox")) {
            if (e.ed_box_pushed >= 0) ed_boxes_done_++;
            e.ed_box_seen = e.ed_box_pushed = -1;
        }
        else {
            if (e.ed_box_seen < 0) e.ed_box_seen = e.machine_s;
            const bool due = e.ed_box_pushed < 0 ? e.machine_s - e.ed_box_seen >= 0.3 : e.machine_s - e.ed_box_pushed >= 3.0;
            if (due && !e.knob_release[4] && key_named("KNOB5", row, bit)) {
                b.set_key(row, bit, true);
                e.knob_release[4] = b.cycles() + ms * 150;
                e.ed_box_pushed = e.machine_s;
            }
        }
    }
}

void Processor::ed_mode(bool on)
{
    queue([on](Engine& e) {
        a4000::Board& b = *e.board;
        const uint32_t pa = protect_addr(b);
        if (on && !e.ed_mode) {
            e.ed_mode = true;
            b.set_midi_speed(8);                       // 16 loses bytes of a wave bulk
            if (pa) { e.ed_protect_saved = b.read8(pa); b.write8(pa, 0); }
        } else if (!on && e.ed_mode) {
            e.ed_mode = false;
            b.set_midi_speed(1);
            if (pa && e.ed_protect_saved >= 0) b.write8(pa, uint8_t(e.ed_protect_saved));
            e.ed_protect_saved = -1;
        }
    });
}

void Processor::ed_send(std::vector<uint8_t> bytes)
{
    queue([b = std::move(bytes)](Engine& e) { e.board->serial_input(std::string(b.begin(), b.end()), 0); });
}

void Processor::ed_receive(std::vector<uint8_t>& out)
{
    std::lock_guard<std::mutex> l(ed_m_);
    out.insert(out.end(), ed_in_.begin(), ed_in_.end());
    ed_in_.clear();
}

int Processor::ed_free_id() const
{
    std::vector<int> used;                              // (0 the hard-disk image's, 1 INTERNAL's, 4 the CD-ROM's)
    {
        std::lock_guard<std::mutex> l(media_m_);
        used = {kHdId, kInternalId, kCdId, media_.folder_id};
    }
    for (int k : {6, 5, 3, 2})                         // the highest free: the Import page takes the last mounted drive
        if (std::find(used.begin(), used.end(), k) == used.end()) return k;   // (the editor's own disk is replaced)
    return -1;
}

void Processor::ed_attach_disk(int id, std::shared_ptr<std::vector<uint8_t>> img)
{
    const int old = ed_disk_id_.exchange(id);
    queue([id, old, img](Engine& e) {
        if (old >= 0) e.board->detach_scsi(old);
        e.board->detach_scsi(id);
        e.board->attach_scsi_host(id, img->size(), [img](uint64_t o, uint8_t* d, size_t n) {
            const size_t have = o < img->size() ? size_t(std::min<uint64_t>(n, img->size() - o)) : 0;
            if (have) std::memcpy(d, img->data() + o, have);
            if (have < n) std::memset(d + have, 0, n - have);
        }, false, [img](uint64_t o, const uint8_t* src, size_t n) {
            if (o < img->size()) std::memcpy(img->data() + o, src, size_t(std::min<uint64_t>(n, img->size() - o)));
        });
    });
}

void Processor::ed_detach_disk()
{
    const int id = ed_disk_id_.exchange(-1);
    if (id >= 0) queue([id](Engine& e) { e.board->detach_scsi(id); });
}

void Processor::ed_keys(std::vector<std::string> steps)
{
    {
        std::lock_guard<std::mutex> l(ed_m_);
        ed_keys_fail_.clear();
    }
    ed_keys_state_ = 0;
    queue([this, st = std::move(steps)](Engine& e) {
        e.ed_keys = st; e.ed_key_pos = 0; e.ed_key_at = e.board->cycles(); e.ed_keys_on = true; e.ed_step_tries = 0; e.ed_step_since = 0;
        if (st.empty()) { e.ed_keys_on = false; ed_keys_state_ = 1; }
    });
}

int Processor::ed_keys_state(std::string& fail) const
{
    const int s = ed_keys_state_.load(std::memory_order_acquire);
    if (s < 0) { std::lock_guard<std::mutex> l(const_cast<std::mutex&>(ed_m_)); fail = ed_keys_fail_; }
    return s;
}

void Processor::set_look(bool fb, look::Look l)
{
    (fb ? fb_contrast : lcd_contrast) = std::clamp(l.contrast, 0, 100);
    (fb ? fb_hue : lcd_hue) = std::clamp(l.hue, 0, 100);
    (fb ? fb_inv : lcd_inv) = l.inv;
    look_seq++;
}

void Processor::play_note(int key, bool on)
{
    const char m[3] = {char(on ? 0x90 : 0x80), char(key & 0x7F), char(on ? 0x64 : 0)};
    queue([s = std::string(m, 3)](Engine& e) { e.board->serial_input(s, 0); });
}

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor(*this); }

}  // namespace aseries

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new aseries::Processor(); }
