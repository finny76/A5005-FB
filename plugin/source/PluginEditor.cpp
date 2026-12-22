#include "PluginEditor.h"

#include <algorithm>
#include <cmath>

#include "PluginProcessor.h"

#ifndef ASERIES_VERSION
#define ASERIES_VERSION "dev"                            // (plugin/CMakeLists.txt sets both)
#endif
#ifndef ASERIES_HOMEPAGE
#define ASERIES_HOMEPAGE "https://github.com/sneak-thief/A-Series"
#endif

namespace aseries {

namespace {
const juce::Colour kBg(0xF0262A33), kText(0xFFE8E8E8), kDim(0xFF9AA0AA), kAmber(0xFFE0A84B);
const char* kRowNames[3] = {"Firmware folder", "Library folder", "Folder as SCSI drive"};
const char* kRowHints[3] = {"0475mst1.pgm (and 0475slv1.pgm for the A5000)", "the file browser's FILES: floppies, zips, CD and disk images, samples",
                            "a hard disk the sampler reads and saves to"};
const char* kStateThreshLabels[6] = {"Never (keep in DAW)", "Always (save to disk)", "Above 4 MB", "Above 36 MB", "Above 68 MB", "Above 128 MB"};
}  // namespace

// ---------------------------------------------------------------------------------------------------- a display's look
LookRow::LookRow(Processor& p, bool f) : proc(p), fb(f)
{
    name.setText(fb ? "File Browser" : "LCD", juce::dontSendNotification);
    name.setFont(juce::Font(14.0f));
    for (juce::Label* l : {&name, &c_label, &h_label}) { l->setColour(juce::Label::textColourId, kText); addAndMakeVisible(*l); }
    for (juce::Slider* s : {&contrast, &hue}) {
        s->setSliderStyle(juce::Slider::LinearHorizontal);
        s->setTextBoxStyle(juce::Slider::TextBoxRight, false, 40, 22);
        s->setRange(0, 100, 1);
        s->onValueChange = [this] { apply(); };
        s->setDoubleClickReturnValue(true, s == &contrast ? 50 : fb ? 100 : 0);
        addAndMakeVisible(*s);
    }
    contrast.setTitle(name.getText() + " contrast");
    hue.setTitle(name.getText() + " hue");
    hue.setTooltip("0-90: once round the colour circle; 90-100: to white");
    inv.setColour(juce::ToggleButton::textColourId, kText);
    inv.setTooltip("Light dots on the dark colour");
    inv.onClick = [this] { apply(); };
    reset.setTooltip("Back to the default contrast, colour and polarity");
    reset.onClick = [this] { proc.set_look(fb, fb ? look::Look{50, 100, true} : look::Look{50, 0, false}); proc.remember_look(); refresh(); };
    addAndMakeVisible(inv);
    addAndMakeVisible(reset);
    refresh();
}

void LookRow::refresh()
{
    const look::Look l = fb ? proc.fb_look() : proc.lcd_look();
    contrast.setValue(l.contrast, juce::dontSendNotification);
    hue.setValue(l.hue, juce::dontSendNotification);
    inv.setToggleState(l.inv, juce::dontSendNotification);
    repaint();
}

void LookRow::apply()
{
    proc.set_look(fb, {int(contrast.getValue()), int(hue.getValue()), inv.getToggleState()});
    proc.remember_look();
    repaint();
}

void LookRow::resized()
{
    const int h = getHeight(), w = getWidth();
    name.setBounds(0, 0, 104, h);
    swatch = {104, 4, 40, h - 8};
    int x = 156;
    const int sw = std::max(100, (w - x - 62 - 34 - 56 - 64 - 12) / 2);
    c_label.setBounds(x, 0, 62, h); x += 62;
    contrast.setBounds(x, 0, sw, h); x += sw + 6;
    h_label.setBounds(x, 0, 34, h); x += 34;
    hue.setBounds(x, 0, sw, h); x += sw + 6;
    inv.setBounds(x, 0, 56, h); x += 56;
    reset.setBounds(w - 64, 3, 64, h - 6);
}

void LookRow::paint(juce::Graphics& g)   // the swatch: dots on the display's colours
{
    const look::Colours c = fb ? look::browser(proc.fb_look()) : look::lcd(proc.lcd_look());
    g.setColour(c.gap);
    g.fillRect(swatch);
    const int d = 4;
    for (int y = swatch.getY() + 2; y + d <= swatch.getBottom() - 1; y += d + 1)
        for (int x = swatch.getX() + 2; x + d <= swatch.getRight() - 1; x += d + 1) {
            const int i = (x - swatch.getX()) / (d + 1), j = (y - swatch.getY()) / (d + 1);
            g.setColour(((i / 2 + j) % 3 == 0) ? c.fg : c.bg);
            g.fillRect(x, y, d, d);
        }
    g.setColour(juce::Colour(0xFF454C5A));
    g.drawRect(swatch);
}

// ---------------------------------------------------------------------------------------------------- Settings
void Heading::paint(juce::Graphics& g)
{
    g.setColour(kText);
    g.setFont(juce::Font(15.0f, juce::Font::bold));
    g.drawText(title, getLocalBounds().withTrimmedBottom(4), juce::Justification::bottomLeft, false);
    g.setColour(juce::Colour(0xFF454C5A));
    g.fillRect(0, getHeight() - 1, getWidth(), 1);
}

SettingsPanel::SettingsPanel(Processor& p) : proc(p), lcd_look(p, false), fb_look(p, true)
{
    addAndMakeVisible(viewport);
    viewport.setViewedComponent(&content, false);
    viewport.setScrollBarsShown(true, false);
    for (int i = 0; i < 3; i++) {
        Row& r = rows[i];
        r.name.setText(kRowNames[i], juce::dontSendNotification);
        r.path.setColour(juce::Label::backgroundColourId, juce::Colour(0xFF1B1E25));
        r.path.setColour(juce::Label::outlineColourId, juce::Colour(0xFF454C5A));
        r.path.setMinimumHorizontalScale(1.0f);
        r.choose.onClick = [this, i] { choose(i); };
        r.clear.onClick = [this, i] { apply_folder_choice(i, {}); };
        for (juce::Component* c : {(juce::Component*)&r.name, (juce::Component*)&r.path, (juce::Component*)&r.choose, (juce::Component*)&r.clear})
            content.addAndMakeVisible(c);
    }
    rows[0].clear.setVisible(false);
    for (int i : {2, 3, 5, 6}) scsi_id.addItem(juce::String(i), i + 1);   // (0: the hard-disk image, 1: INTERNAL, 4: the CD-ROM)
    // a new disk's size: INTERNAL when it is made (New INTERNAL), the folder drive (Apply folders and restart)
    scsi_size.addItem("Auto", 1);
    scsi_size.addItem("128 MB", 2);
    scsi_size.addItem("256 MB", 3);
    scsi_size.addItem("512 MB", 4);
    scsi_size.addItem("1 GB", 5);
    scsi_size.addItem("2 GB", 6);
    scsi_size.setTooltip("The size of a new disk: INTERNAL when it is made (New INTERNAL; Auto = 256 MB, 1 GB at most, the A4000's "
                         "largest partition), the folder drive when it is made (Apply folders and restart; Auto = its files + 256 MB; it is "
                         "held in memory, so a 2 GB drive takes 2 GB of RAM).");
    internal_info.setColour(juce::Label::backgroundColourId, juce::Colour(0xFF1B1E25));
    internal_info.setColour(juce::Label::outlineColourId, juce::Colour(0xFF454C5A));
    backup.setTooltip("A copy of INTERNAL into the library folder, named with the date (it loads from there as a hard disk on SCSI 0)");
    renew.setTooltip("INTERNAL backed up into the library folder, then made again, empty, at the New disk size");
    backup.onClick = [this] { say(proc.backup_internal()); };
    renew.onClick = [this] {
        juce::Component::SafePointer<SettingsPanel> sp(this);
        juce::AlertWindow::showAsync(juce::MessageBoxOptions().withIconType(juce::MessageBoxIconType::QuestionIcon).withTitle("New INTERNAL")
                                         .withMessage("INTERNAL is backed up into the library folder, then made again, empty.").withButton("New INTERNAL").withButton("Cancel"),
                                     [sp](int r) { if (sp && r == 1) sp->say(sp->proc.new_internal()); });
    };
    size_label.setTooltip(scsi_size.getTooltip());
    machine.addItem("A5005 (the A5000: 0475mst1.pgm + 0475slv1.pgm)", 1);
    machine.addItem("A4004 (the A4000: 0475mst1.pgm)", 2);
    simm.addItem("4 MB (on the board)", 1);            // item id = sample_ram_mb + 1
    simm.addItem("36 MB", 33);
    simm.addItem("68 MB", 65);
    simm.addItem("128 MB", 129);
    machine.setTooltip("The sampler restarts");
    simm.setTooltip("The sampler restarts");
    machine.onChange = [this] { apply_machine(); };
    simm.onChange = [this] { apply_machine(); };
    for (int i = 0; i < 6; i++) state_thresh.addItem(kStateThreshLabels[i], i + 1);
    state_thresh.setTooltip("When this instance's compressed state exceeds this size, save it as an .asst file in Project directory instead of inside the DAW project.");
    state_thresh_label.setTooltip(state_thresh.getTooltip());
    state_thresh.onChange = [this] {
        const int id = state_thresh.getSelectedId();
        if (id >= 1 && id <= 6) proc.set_state_threshold_mb(kStateThresholdTiers[id - 1]);
        refresh_state_controls(true);
    };
    project_dir_label.setTooltip("Folder for this project's .asst state files (saved per plug-in instance).");
    project_dir_path.setColour(juce::Label::backgroundColourId, juce::Colour(0xFF1B1E25));
    project_dir_path.setColour(juce::Label::outlineColourId, juce::Colour(0xFF454C5A));
    project_dir_path.setMinimumHorizontalScale(1.0f);
    project_dir_choose.setTooltip("Choose the folder where this instance saves or locates external .asst state files.");
    project_dir_clear.setTooltip("Clear this instance's project directory.");
    project_dir_choose.onClick = [this] { choose_project_dir(); };
    project_dir_clear.onClick = [this] { proc.set_project_dir({}); refresh_state_controls(true); };
    machine.setComponentID("machine");
    simm_label.setComponentID("simm_label");
    simm.setComponentID("simm");
    state_thresh_label.setComponentID("state_thresh_label");
    state_thresh.setComponentID("state_thresh");
    project_dir_label.setComponentID("project_dir_label");
    project_dir_path.setComponentID("project_dir_path");
    project_dir_choose.setComponentID("project_dir_choose");
    project_dir_clear.setComponentID("project_dir_clear");
    dac_model.setComponentID("dac_model");
    rows[1].path.setComponentID("library_folder_path");
    rows[1].clear.setComponentID("library_folder_clear");
    rows[2].path.setComponentID("scsi_folder_path");
    for (juce::ToggleButton* t : {&writeback, &turbo, &fast_load, &dac_model}) { t->setColour(juce::ToggleButton::textColourId, kText); t->onClick = [this] { apply_options(); }; }
    turbo.setTooltip("The first 12 s of machine time after a restart");
    dac_model.setTooltip("On: the sound reaches the host's rate as the unit's DACs and output stage shape it (no aliasing, a slight roll-off "
                         "above 10 kHz, the unit's own 0.7 ms filter delay), and the outputs mute when the firmware or a reset mutes them. "
                         "Off: a plain resampler, no mutes");
    // Multiple Audio Out: the AIEB1 board's outputs and ASSIGNABLE OUT L/R on the plug-in's outputs 2-6 (at once)
    multi.addItem("Disable", 1);
    multi.addItem("Enable", 2);
    multi.onChange = [this] { proc.set_multi_out(multi.getSelectedId() == 2); };
    multi_note.setText("AS1-AS6, DIGITAL OUT, ASSIGNABLE OUT L/R on outputs 2-6", juce::dontSendNotification);
    multi_note.setFont(juce::Font(12.5f));
    for (juce::Label* l : {&machine_label, &simm_label, &state_thresh_label, &project_dir_label, &id_label, &size_label, &internal_label, &internal_info, &floppy_state, &status, &note, &kept, &multi_label}) l->setColour(juce::Label::textColourId, kText);
    multi_note.setColour(juce::Label::textColourId, kDim);
    for (int i = 0; i < 3; i++) rows[i].name.setColour(juce::Label::textColourId, kText);
    for (juce::Label* l : {&note, &kept}) { l->setColour(juce::Label::textColourId, kDim); l->setFont(juce::Font(12.5f)); }
    floppy_state.setColour(juce::Label::backgroundColourId, juce::Colour(0xFF1B1E25));
    floppy_state.setColour(juce::Label::outlineColourId, juce::Colour(0xFF454C5A));
    kept.setText("Kept for every instance and project in " + Processor::settings_dir().getChildFile("A-Series.settings").getFullPathName(), juce::dontSendNotification);
    insert.onClick = [this] { insert_floppy(); };
    eject.onClick = [this] { say(proc.eject_floppy()); };
    clear_lib.setTooltip("The images inserted from anywhere leave the file browser's RECENT (the files stay)");
    clear_lib.onClick = [this] { proc.clear_floppy_library(); say("floppy library cleared"); };
    apply.onClick = [this] { proc.set_settings(edited(), true); say("restarting..."); };
    reset.onClick = [this] { proc.restart(); say("reset"); };
    // as RS7007's menu: the project page, then the format and version this instance is (the CLAP wrapper leaves the wrapper type unset)
    home.setButtonText("A-Series on GitHub");
    home.setURL(juce::URL(ASERIES_HOMEPAGE));
    home.setFont(juce::Font(16.0f), false, juce::Justification::centredLeft);
    home.setColour(juce::HyperlinkButton::textColourId, kText);
    home.setTooltip(ASERIES_HOMEPAGE);
    const char* format = proc.wrapperType == juce::AudioProcessor::wrapperType_VST3        ? "VST3"
                       : proc.wrapperType == juce::AudioProcessor::wrapperType_AudioUnit   ? "AU"
                       : proc.wrapperType == juce::AudioProcessor::wrapperType_Standalone  ? "Standalone"
                                                                                           : "CLAP";
    version.setText(juce::String("A-Series ") + format + " " ASERIES_VERSION, juce::dontSendNotification);
    version.setFont(juce::Font(14.0f));
    version.setColour(juce::Label::textColourId, kDim);
    for (int p : {75, 90, 100, 110, 125, 150, 175, 200, 250, 300}) size_box.addItem("Size " + juce::String(p) + "%", p);
    show_size(100);
    size_box.setTooltip("How big Settings is drawn (its own, not the panel's); dragging the window's width zooms it too");
    size_box.onChange = [this] { if (size_box.getSelectedId() > 0 && on_size) on_size(size_box.getSelectedId()); };
    for (juce::Component* c : {(juce::Component*)&size_box, (juce::Component*)&h_displays, (juce::Component*)&lcd_look, (juce::Component*)&fb_look,
                               (juce::Component*)&h_machine, (juce::Component*)&machine_label, (juce::Component*)&machine, (juce::Component*)&simm_label, (juce::Component*)&simm,
                               (juce::Component*)&state_thresh_label, (juce::Component*)&state_thresh,
                               (juce::Component*)&project_dir_label, (juce::Component*)&project_dir_path, (juce::Component*)&project_dir_choose, (juce::Component*)&project_dir_clear,
                               (juce::Component*)&h_floppy, (juce::Component*)&floppy_state, (juce::Component*)&insert, (juce::Component*)&eject, (juce::Component*)&clear_lib,
                               (juce::Component*)&h_options, (juce::Component*)&writeback, (juce::Component*)&turbo, (juce::Component*)&fast_load, (juce::Component*)&dac_model,
                               (juce::Component*)&multi_label, (juce::Component*)&multi, (juce::Component*)&multi_note,
                               (juce::Component*)&h_folders, (juce::Component*)&id_label, (juce::Component*)&scsi_id, (juce::Component*)&size_label, (juce::Component*)&scsi_size, (juce::Component*)&apply, (juce::Component*)&kept,
                               (juce::Component*)&internal_label, (juce::Component*)&internal_info, (juce::Component*)&backup, (juce::Component*)&renew,
                               (juce::Component*)&reset, (juce::Component*)&status, (juce::Component*)&note, (juce::Component*)&home, (juce::Component*)&version})
        content.addAndMakeVisible(c);
    load();
    startTimerHz(4);
}

Settings SettingsPanel::edited() const
{
    Settings s = proc.settings();
    s.fw_folder = paths[0];
    s.scsi_folder = paths[2];
    s.scsi_id = scsi_id.getSelectedId() - 1;
    s.scsi_mb = kScsiMb[juce::jlimit(0, 5, scsi_size.getSelectedId() - 1)];
    return s;
}

void SettingsPanel::apply_library()
{
    Settings s = proc.settings();
    if (s.library == paths[1]) return;
    s.library = paths[1];
    proc.set_settings(s, false);
}

void SettingsPanel::apply_options()
{
    Settings s = proc.settings();
    s.writeback = writeback.getToggleState();
    s.turbo_boot = turbo.getToggleState();
    s.fast_load = fast_load.getToggleState();
    s.dac_model = dac_model.getToggleState();
    proc.set_settings(s, false);
}

void SettingsPanel::apply_machine()
{
    const bool a5 = machine.getSelectedId() == 1;
    const int sel_id = simm.getSelectedId();
    const int mb = sel_id > 0 ? (sel_id - 1) : proc.active_simm();
    const bool changed = a5 != proc.active_a5000() || mb != proc.active_simm();
    proc.set_instance_machine(a5, mb, true);
    ui_seq_seen_ = proc.ui_state_seq();
    if (changed) say(juce::String(a5 ? "A5005" : "A4004") + ": restarting...");
}

void SettingsPanel::sync_machine_and_state()
{
    machine.setSelectedId(proc.active_a5000() ? 1 : 2, juce::dontSendNotification);
    const int active_mb = proc.active_simm();
    if (active_mb == 0 || active_mb == 32 || active_mb == 64 || active_mb == 128)
        simm.setSelectedId(active_mb + 1, juce::dontSendNotification);
    else {
        simm.setSelectedId(0, juce::dontSendNotification);
        simm.setText(juce::String(active_mb + 4) + " MB (" + juce::String(active_mb) + " MB SIMM)", juce::dontSendNotification);
    }
    multi.setSelectedId(proc.multi_out.load() ? 2 : 1, juce::dontSendNotification);
    lcd_look.refresh();
    fb_look.refresh();
    refresh_state_controls(true);
}

void SettingsPanel::refresh_state_controls(bool recheck_dir)
{
    const int th = proc.state_threshold_mb();
    int tid = 1;
    for (int i = 0; i < 6; i++) if (kStateThresholdTiers[i] == th) tid = i + 1;
    state_thresh.setSelectedId(tid, juce::dontSendNotification);

    const juce::String dir = proc.project_dir();
    if (recheck_dir || dir != checked_proj_dir_) {
        checked_proj_dir_ = dir;
        checked_proj_dir_ok_ = dir.isNotEmpty() && juce::File(dir).isDirectory();
    }
    const Processor::StateStatus st = proc.state_status();
    const bool dir_needed = th != kStateThresholdNever;
    const bool dir_missing = dir.isNotEmpty() && !checked_proj_dir_ok_;
    const bool amber = st.missing_dir_warn || st.missing_file_warn || (dir_needed && (dir.isEmpty() || dir_missing));

    if (dir.isNotEmpty()) {
        project_dir_path.setText(dir, juce::dontSendNotification);
        project_dir_path.setColour(juce::Label::textColourId, amber ? kAmber : kText);
    } else if (st.missing_file_warn && st.state_file.isNotEmpty()) {
        project_dir_path.setText("(missing: " + st.state_file + ")", juce::dontSendNotification);
        project_dir_path.setColour(juce::Label::textColourId, kAmber);
    } else if (dir_needed) {
        project_dir_path.setText(juce::String::fromUTF8("(choose a folder \xe2\x80\x94 saves in DAW until set)"), juce::dontSendNotification);
        project_dir_path.setColour(juce::Label::textColourId, kAmber);
    } else {
        project_dir_path.setText(juce::String::fromUTF8("(optional \xe2\x80\x94 needed when saving state to disk)"), juce::dontSendNotification);
        project_dir_path.setColour(juce::Label::textColourId, kDim);
    }
    project_dir_path.setColour(juce::Label::outlineColourId, amber ? kAmber : juce::Colour(0xFF454C5A));
    if (st.note.isNotEmpty()) project_dir_path.setTooltip(st.note);
    else if (dir_needed && dir_missing) project_dir_path.setTooltip("Folder does not exist; saves will stay inside the DAW project until fixed.");
    else if (dir_needed && dir.isEmpty()) project_dir_path.setTooltip("No project directory chosen; saves will stay inside the DAW project until set.");
    else if (dir.isNotEmpty()) project_dir_path.setTooltip(dir);
    else project_dir_path.setTooltip(project_dir_label.getTooltip());

    juce::String warn;
    if ((st.missing_dir_warn || st.missing_file_warn) && st.note.isNotEmpty())
        warn = st.note;
    else if (dir_needed && dir_missing)
        warn = "Project directory does not exist; saves stay inside DAW project until fixed.";

    if (warn != active_state_warn_) {
        active_state_warn_ = warn;
        if (warn.isNotEmpty()) {
            note_is_transient_ = false;
            update_note_display();
        } else if (!note_is_transient_) {
            update_note_display();
        }
    } else if (!note_is_transient_) {
        update_note_display();
    }

    project_dir_choose.setEnabled(true);
    project_dir_clear.setEnabled(dir.isNotEmpty());
}

void SettingsPanel::say(const juce::String& t)
{
    note_is_transient_ = t.isNotEmpty();
    note.setColour(juce::Label::textColourId, kDim);
    note.setText(t, juce::dontSendNotification);
    note_at = juce::Time::getMillisecondCounter();
    if (!note_is_transient_) update_note_display();
}

void SettingsPanel::update_note_display()
{
    if (note_is_transient_) return;
    if (active_state_warn_.isNotEmpty()) {
        note.setColour(juce::Label::textColourId, kAmber);
        note.setText(active_state_warn_, juce::dontSendNotification);
    } else {
        note.setColour(juce::Label::textColourId, kDim);
        note.setText({}, juce::dontSendNotification);
    }
}

void SettingsPanel::load()
{
    const Settings s = proc.settings();
    paths[0] = s.fw_folder; paths[1] = s.library; paths[2] = s.scsi_folder;
    scsi_id.setSelectedId(s.scsi_id + 1, juce::dontSendNotification);
    {
        int k = 1;
        for (int i = 0; i < 6; i++) if (kScsiMb[i] == s.scsi_mb) k = i + 1;
        scsi_size.setSelectedId(k, juce::dontSendNotification);
    }
    writeback.setToggleState(s.writeback, juce::dontSendNotification);
    turbo.setToggleState(s.turbo_boot, juce::dontSendNotification);
    fast_load.setToggleState(s.fast_load, juce::dontSendNotification);
    dac_model.setToggleState(s.dac_model, juce::dontSendNotification);
    note_is_transient_ = false;
    active_state_warn_.clear();
    sync_machine_and_state();
    ui_seq_seen_ = proc.ui_state_seq();
    refresh(false);
    timerCallback();
}

void SettingsPanel::refresh_row(int row)
{
    if (row < 0 || row >= 3) return;
    rows[row].path.setText(paths[row].isEmpty() ? juce::String("(") + kRowHints[row] + ")" : paths[row], juce::dontSendNotification);
    rows[row].path.setColour(juce::Label::textColourId, paths[row].isEmpty() ? kDim : kText);
}

void SettingsPanel::refresh(bool include_state)
{
    lcd_look.refresh();
    fb_look.refresh();
    for (int i = 0; i < 3; i++) refresh_row(i);
    if (include_state) refresh_state_controls(true);
}

void SettingsPanel::choose_project_dir()
{
    const juce::String cur = proc.project_dir();
    const juce::File start = cur.isNotEmpty() ? juce::File(cur) : juce::File(proc.settings().library);
    const juce::String missing = proc.missing_state_file();
    const juce::String title = missing.isNotEmpty() ? ("Locate folder containing " + missing) : juce::String("Project directory");
    chooser = std::make_unique<juce::FileChooser>(title, start);
    juce::Component::SafePointer<SettingsPanel> sp(this);
    chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories, [sp](const juce::FileChooser& c) {
        if (!sp) return;
        const juce::File f = c.getResult();
        if (f == juce::File()) return;
        sp->proc.set_project_dir(f.getFullPathName());
        sp->refresh_state_controls(true);
        if (!sp->proc.can_recover_missing_state()) {
            const juce::String still_missing = sp->proc.missing_state_file();
            if (still_missing.isNotEmpty()) {
                juce::AlertWindow::showAsync(
                    juce::MessageBoxOptions()
                        .withIconType(juce::MessageBoxIconType::WarningIcon)
                        .withTitle("Saved State Not Found")
                        .withMessage("Saved state \"" + still_missing + "\" was not found in this folder. Keep looking for it, or start saving the sampler's current memory here instead?")
                        .withButton("Save current memory")
                        .withButton("Keep looking")
                        .withAssociatedComponent(sp.getComponent()),
                    [sp](int r) {
                        if (!sp) return;
                        if (r == 1) {
                            sp->proc.dismiss_missing_state();
                            sp->refresh_state_controls(true);
                            sp->say("Future saves will store current sampler memory in this folder");
                        }
                    });
            }
            return;
        }
        if (sp->proc.status() == Processor::Status::NeedFirmware) {
            if (sp->proc.recover_missing_state()) {
                sp->sync_machine_and_state();
                sp->ui_seq_seen_ = sp->proc.ui_state_seq();
                sp->say("Found saved state; will restore once firmware is set");
            } else {
                sp->refresh_state_controls(true);
                sp->say(sp->proc.last_note().isNotEmpty() ? sp->proc.last_note() : "Could not restore saved state");
            }
            return;
        }
        const juce::String fname = sp->proc.missing_state_file();
        juce::AlertWindow::showAsync(
            juce::MessageBoxOptions()
                .withIconType(juce::MessageBoxIconType::QuestionIcon)
                .withTitle("Restore Saved State")
                .withMessage("Found saved state \"" + fname + "\" in this folder. Restore it now? This restarts the sampler and replaces its current memory.")
                .withButton("Restore")
                .withButton("Keep current")
                .withAssociatedComponent(sp.getComponent()),
            [sp](int r) {
                if (!sp) return;
                if (r == 1) {
                    if (sp->proc.recover_missing_state()) {
                        sp->sync_machine_and_state();
                        sp->ui_seq_seen_ = sp->proc.ui_state_seq();
                        sp->say("Restoring saved state...");
                    } else {
                        sp->refresh_state_controls(true);
                        sp->say(sp->proc.last_note().isNotEmpty() ? sp->proc.last_note() : "Could not restore saved state");
                    }
                } else {
                    sp->proc.dismiss_missing_state();
                    sp->refresh_state_controls(true);
                }
            });
    });
}

void SettingsPanel::apply_folder_choice(int row, const juce::String& next)
{
    if (row < 0 || row >= 3) return;
    if (row == 0 && next.isEmpty()) return;
    const bool changed = next != paths[row];
    paths[row] = next;
    refresh_row(row);
    if (row == 0 && (changed || proc.status() == Processor::Status::NeedFirmware)) {
        proc.set_settings(edited(), true);
        say("restarting...");
    } else if (row == 1) {
        apply_library();
    }
}

void SettingsPanel::choose(int row)
{
    chooser = std::make_unique<juce::FileChooser>(kRowNames[row], juce::File(paths[row]));
    juce::Component::SafePointer<SettingsPanel> sp(this);
    chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories, [sp, row](const juce::FileChooser& c) {
        if (!sp) return;
        const juce::File f = c.getResult();
        if (f == juce::File()) return;
        sp->apply_folder_choice(row, f.getFullPathName());
    });
}

void SettingsPanel::insert_floppy()
{
    const Settings s = proc.settings();
    chooser = std::make_unique<juce::FileChooser>("Insert floppy image", juce::File(s.library), "*.img;*.ima;*.dsk;*.xdf;*.vfd;*.flp");
    juce::Component::SafePointer<SettingsPanel> sp(this);
    chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [sp](const juce::FileChooser& c) {
        if (!sp) return;
        const juce::File f = c.getResult();
        if (f == juce::File()) return;
        sp->say(sp->proc.add_floppy(f));
    });
}

void SettingsPanel::timerCallback() { sync_from_processor(); }

void SettingsPanel::sync_from_processor()
{
    if (const uint32_t seq = proc.ui_state_seq(); seq != ui_seq_seen_) {
        ui_seq_seen_ = seq;
        sync_machine_and_state();
    } else {
        refresh_state_controls(false);
    }
    juce::String s;
    switch (proc.status()) {
    case Processor::Status::Running: s = proc.is_a5000() ? "A5005 running." : "A4004 running."; break;
    case Processor::Status::Booting: s = "Starting..."; break;
    default: s = proc.status_text(); break;
    }
    if (proc.hd_name().isNotEmpty()) s << "  SCSI 0: " << proc.hd_name() << ".";
    if (proc.cd_name().isNotEmpty()) s << "  CD-ROM: " << proc.cd_name() << ".";
    internal_info.setText(proc.internal_info() + "   " + proc.internal_file().getParentDirectory().getFullPathName(), juce::dontSendNotification);
    status.setText(s, juce::dontSendNotification);
    const Settings cur = proc.settings();
    if (cur.library != paths[1]) {
        paths[1] = cur.library;
        refresh_row(1);
    }
    const int n = cur.floppy_lib.size();
    const juce::String fl = proc.floppy_name();
    floppy_state.setText((fl.isEmpty() ? juce::String("The drive is empty") : "In the drive: " + fl) +
                             (n ? "    Library: " + juce::String(n) + (n == 1 ? " image" : " images") : juce::String()),
                         juce::dontSendNotification);
    eject.setEnabled(fl.isNotEmpty());
    clear_lib.setEnabled(n > 0);
    if (note_is_transient_ && juce::Time::getMillisecondCounter() - note_at > 8000) {
        note_is_transient_ = false;
        update_note_display();
    }
}

void SettingsPanel::resized()
{
    viewport.setBounds(getLocalBounds());
    const int W = std::max(560, viewport.getMaximumVisibleWidth()), L = 16, R = W - 16, rh = 26, gap = 6, hh = 30;
    int y = 2;
    auto heading = [&](Heading& h) { h.setBounds(L, y, R - L, hh); y += hh + 8; };
    size_box.setBounds(R - 140, y + 2, 140, hh - 4);    // (on the Displays heading's line)
    heading(h_displays);
    h_displays.setBounds(L, h_displays.getY(), R - L - 150, hh);
    lcd_look.setBounds(L, y, R - L, 30); y += 34;
    fb_look.setBounds(L, y, R - L, 30); y += 30 + 10;
    const int avail = R - L;
    heading(h_machine);
    machine_label.setBounds(L, y, 156, rh);
    machine.setBounds(L + 156, y, avail - 156, rh); y += rh + gap;
    simm_label.setBounds(L, y, 156, rh);
    if (avail >= 660) {
        simm.setBounds(L + 156, y, 182, rh);
        state_thresh_label.setJustificationType(juce::Justification::centredRight);
        state_thresh_label.setBounds(L + 156 + 182 + 6, y, 118, rh);
        state_thresh.setBounds(L + 468, y, avail - 468, rh);
        y += rh + gap;
    } else {
        simm.setBounds(L + 156, y, std::min(200, avail - 156), rh);
        y += rh + gap;
        state_thresh_label.setJustificationType(juce::Justification::centredLeft);
        state_thresh_label.setBounds(L, y, 156, rh);
        state_thresh.setBounds(L + 156, y, avail - 156, rh);
        y += rh + gap;
    }
    project_dir_label.setBounds(L, y, 156, rh);
    project_dir_clear.setBounds(R - 60, y, 60, rh);
    project_dir_choose.setBounds(R - 60 - 6 - 84, y, 84, rh);
    project_dir_path.setBounds(L + 156, y, R - 60 - 12 - 84 - (L + 156), rh);
    y += rh + 10;
    heading(h_floppy);
    floppy_state.setBounds(L, y, R - L, rh); y += rh + gap;
    insert.setBounds(L, y, 170, rh);
    eject.setBounds(L + 178, y, 90, rh);
    clear_lib.setBounds(L + 276, y, 120, rh); y += rh + 10;
    heading(h_options);
    for (juce::ToggleButton* t : {&writeback, &turbo, &fast_load, &dac_model}) { t->setBounds(L, y, R - L, 24); y += 24; }
    y += 4;
    multi_label.setBounds(L, y, 156, rh);
    multi.setBounds(L + 156, y, 130, rh);
    multi_note.setBounds(L + 296, y, R - L - 296, rh); y += rh;
    y += 10;
    heading(h_folders);
    const int nameW = 168, btnW = 84;
    for (int i = 0; i < 3; i++) {
        Row& r = rows[i];
        r.name.setBounds(L, y, nameW, rh);
        r.clear.setBounds(R - 60, y, 60, rh);
        r.choose.setBounds(R - 60 - 6 - btnW, y, btnW, rh);
        r.path.setBounds(L + nameW, y, R - 60 - 12 - btnW - (L + nameW), rh);
        y += rh + gap;
    }
    id_label.setBounds(L + nameW - 64, y, 60, rh);    // (the SCSI drive's id, under its row)
    id_label.setJustificationType(juce::Justification::centredRight);
    scsi_id.setBounds(L + nameW, y, 70, rh);
    size_label.setBounds(L + nameW + 76, y, 76, rh);
    size_label.setJustificationType(juce::Justification::centredRight);
    scsi_size.setBounds(L + nameW + 156, y, R - 190 - 8 - (L + nameW + 156), rh);
    apply.setBounds(R - 190, y, 190, rh); y += rh + gap;
    internal_label.setBounds(L, y, nameW, rh);
    renew.setBounds(R - 120, y, 120, rh);
    backup.setBounds(R - 120 - 6 - 84, y, 84, rh);
    internal_info.setBounds(L + nameW, y, R - 120 - 12 - 84 - (L + nameW), rh); y += rh + 4;
    kept.setBounds(L, y, R - L, 20); y += 20 + 14;
    reset.setBounds(L, y, 130, rh);
    status.setBounds(L + 142, y, R - L - 142, rh); y += rh + 2;
    note.setBounds(L, y, R - L, 20); y += 20 + 8;
    home.setBounds(L - 2, y, juce::Font(16.0f).getStringWidth(home.getButtonText()) + 12, 28); y += 28;   // (only the words are the link)
    version.setBounds(L - 4, y, R - L, 24); y += 24 + 10;
    content_h = y;
    content.setSize(W, y);
}

// ---------------------------------------------------------------------------------------------------- the editor

Editor::Editor(Processor& p) : AudioProcessorEditor(p), proc(p), panel(p), fastBrowse(p), keyboard(p.auditionKeyboardState, juce::MidiKeyboardComponent::horizontalKeyboard)
{
    state_gen_ = proc.state_gen.load();
    lnf.setColourScheme(juce::LookAndFeel_V4::getDarkColourScheme());
    setLookAndFeel(&lnf);
    addAndMakeVisible(panel);
    addAndMakeVisible(fastBrowse);
    addAndMakeVisible(keyboard);
    addAndMakeVisible(keyboardTitle);
    addAndMakeVisible(keyboardChannel);
    addAndMakeVisible(keyboardVelocity);
    addAndMakeVisible(octaveDown);
    addAndMakeVisible(octaveUp);
    keyboard.setAvailableRange(48, 84);
    keyboard.setKeyPressBaseOctave(4);
    keyboard.setWantsKeyboardFocus(true);
    keyboard.setMidiChannel(1);
    keyboard.setVelocity(100.0f / 127.0f, false);
    for (int ch = 1; ch <= 16; ++ch) keyboardChannel.addItem("Ch " + juce::String(ch), ch);
    keyboardChannel.setSelectedId(1, juce::dontSendNotification);
    keyboardChannel.onChange = [this] { keyboard.setMidiChannel(keyboardChannel.getSelectedId()); };
    keyboardVelocity.setRange(1, 127, 1);
    keyboardVelocity.setValue(100, juce::dontSendNotification);
    keyboardVelocity.setSliderStyle(juce::Slider::LinearHorizontal);
    keyboardVelocity.setTextBoxStyle(juce::Slider::TextBoxRight, false, 44, 22);
    keyboardVelocity.setTooltip("Audition velocity");
    keyboardVelocity.onValueChange = [this] { keyboard.setVelocity(float(keyboardVelocity.getValue()) / 127.0f, false); };
    octaveDown.onClick = [this] { shiftKeyboard(-12); };
    octaveUp.onClick = [this] { shiftKeyboard(12); };

    panel.on_settings = [this] { settings_show(!(settings_win && settings_win->isVisible())); };
    // the panel fills the window: its width sets the height (the artwork's aspect ratio)
    const double aspect = double(PanelView::kVbW) / double(PanelView::kVbH);
    const int w = proc.editor_width.load() >= 900 ? proc.editor_width.load() : 1400;   // (before the limits resize it)
    setResizable(true, true);
    getConstrainer()->setFixedAspectRatio(0.0);
    setResizeLimits(900, int(900 / aspect)+250, 3200, int(3200 / aspect)+250);
    setSize(w, int(std::lround(w / aspect))+250);
    // the EDITOR rocker: the editor's own window on / off
    panel.on_editor = [this] { proc.editor_on = !proc.editor_on.load(); editor_show(proc.editor_on.load()); };
    if (proc.editor_on.load()) editor_show(true);
    if (proc.status() == Processor::Status::NeedFirmware)   // (once the window is on the screen: Settings opens over it)
        juce::MessageManager::callAsync([sp = juce::Component::SafePointer<Editor>(this)] { if (sp) sp->settings_show(true); });
    startTimerHz(30);
}

// What was repainted is painted now, from this timer: some hosts' windows never get to it on their own (under Wine, as
// with yabridge, when the display gives no v-blank to paint on).
void Editor::timerCallback()
{
    if (state_gen_ != proc.state_gen.load()) {   // a project's state came after this window was made (Reaper does that): its width now
        state_gen_ = proc.state_gen.load();
        const int w = proc.editor_width.load();
        const double aspect = double(PanelView::kVbW) / double(PanelView::kVbH);
        if (w >= 900 && w <= 3200 && std::abs(w - panel.getWidth()) > 1) setSize(w, int(std::lround(w / aspect))+250);
        editor_rescale();
    }
    if (auto* peer = getPeer()) peer->performAnyPendingRepaintsNow();
    for (EditorWindow* w : {editor_win.get(), settings_win.get()})   // (the editor's and Settings' own windows too)
        if (w && w->isVisible())
            if (auto* peer = w->getPeer()) peer->performAnyPendingRepaintsNow();
}

Editor::~Editor()
{
    editor_keep_geometry();
    proc.remember_layout();
    settings_win.reset();
    settings_holder.reset();
    settings.reset();
    editor_win.reset();                                 // (the window first: it shows the holder, which shows the editor)
    editor_holder.reset();
    editor.reset();
    setLookAndFeel(nullptr);
}

void Editor::paint(juce::Graphics& g) { g.fillAll(juce::Colour(0xFFB3A9AC)); }

// ---------------------------------------------------------------------------------------------------- the editor's window
// As RS7007's Piano Roll: its own resizable window over the host, drawn at the panel's scale (its width / 1400) times the Size
// menu; it keeps what it shows (its size in the editor's own units), so it grows and shrinks with the panel and with Size.

void EditorHolder::set_scale(float s)
{
    s = std::clamp(s, 0.25f, 8.0f);
    if (std::fabs(s - scale_) < 1e-4f) return;
    scale_ = s;
    resized();
}

void EditorHolder::resized()
{
    view_.setTransform(juce::AffineTransform::scale(scale_));
    view_.setBounds(0, 0, int(std::ceil(float(getWidth()) / scale_)), int(std::ceil(float(getHeight()) / scale_)));
}

EditorWindow::EditorWindow(const juce::String& title, juce::Component& content, juce::Colour bg)
    : DocumentWindow(title, bg, DocumentWindow::closeButton | DocumentWindow::minimiseButton)
{
    setUsingNativeTitleBar(true);
    setContentNonOwned(&content, false);
    setResizable(true, false);
    setAlwaysOnTop(true);                               // (over the host's windows, as a plug-in's tool window)
}

namespace {
constexpr int kEdMinW = 760, kEdMinH = 480;             // the editor's smallest window (its own units)
}

void Editor::editor_show(bool on)
{
    if (!on) { editor_keep_geometry(); if (editor_win) editor_win->setVisible(false); return; }
    if (!editor) {
        editor = std::make_unique<EditorView>(proc);
        editor->set_size_pct(std::clamp(proc.ed_size.load(), 50, 300));
        editor->on_size = [this](int pct) { proc.ed_size = pct; editor_rescale(); proc.remember_layout(); };
        editor_holder = std::make_unique<EditorHolder>(*editor);
    }
    editor_rescale();
    if (!editor_win) {
        editor_win = std::make_unique<EditorWindow>("A-Series Editor", *editor_holder, juce::Colour(0xFFF7F7F4));
        editor_win->on_close = [this] { proc.editor_on = false; editor_show(false); panel.repaint(); };
        const float s = editor_holder->scale();
        editor_win->setResizeLimits(int(kEdMinW * s), int(kEdMinH * s), 16000, 12000);
        editor_win->setContentComponentSize(int(std::round(std::max(kEdMinW, proc.ed_w.load()) * s)),
                                            int(std::round(std::max(kEdMinH, proc.ed_h.load()) * s)));
        if (proc.ed_x.load() >= 0 && proc.ed_y.load() >= 0) editor_win->setTopLeftPosition(proc.ed_x.load(), proc.ed_y.load());
        else editor_win->centreWithSize(editor_win->getWidth(), editor_win->getHeight());
        if (auto* d = juce::Desktop::getInstance().getDisplays().getDisplayForRect(editor_win->getBounds()))
            editor_win->setBounds(editor_win->getBounds().constrainedWithin(d->userArea));   // (a screen that is gone)
        editor_win->on_geometry = [this] { editor_keep_geometry(); };
    }
    editor_win->setVisible(true);
    editor_win->toFront(true);
}

void Editor::editor_keep_geometry()
{
    if (!editor_win || !editor_win->isVisible() || editor_rescaling) return;
    const auto r = editor_win->getBounds();
    const float s = editor_holder->scale();             // (the size is kept in the editor's units: it survives a rescale)
    proc.ed_x = r.getX();
    proc.ed_y = r.getY();
    proc.ed_w = int(std::round(editor_holder->getWidth() / s));
    proc.ed_h = int(std::round(editor_holder->getHeight() / s));
}

// At the panel's default width (1400) and Size 100 % the editor is drawn at its own size; at twice that width, twice as big.
void Editor::editor_rescale()
{
    if (!editor_holder) return;
    const float s = float(std::max(0.5, panel.getWidth() / 1400.0) * std::clamp(proc.ed_size.load(), 50, 300) / 100.0);
    if (std::fabs(s - editor_holder->scale()) < 1e-3f) return;
    editor_holder->set_scale(s);
    if (!editor_win) return;
    editor_rescaling = true;
    editor_win->setResizeLimits(int(kEdMinW * s), int(kEdMinH * s), 16000, 12000);
    editor_win->setContentComponentSize(int(std::round(std::max(kEdMinW, proc.ed_w.load()) * s)), int(std::round(std::max(kEdMinH, proc.ed_h.load()) * s)));
    if (auto* d = juce::Desktop::getInstance().getDisplays().getDisplayForRect(editor_win->getBounds()))
        editor_win->setBounds(editor_win->getBounds().constrainedWithin(d->userArea));
    editor_rescaling = false;
}

void Editor::shiftKeyboard(int delta)
{
    keyboardLow = juce::jlimit(0, 84, keyboardLow + delta);
    keyboard.setAvailableRange(keyboardLow, keyboardLow + 36);
    keyboard.setKeyPressBaseOctave(keyboardLow / 12);
}

void Editor::resized()
{
    const bool real = isShowing() && getWidth() >= 900;   // (a host that folds the view up as it closes it must not be remembered)
    // The panel keeps the artwork's proportions and sits at the top; if the host gives the window another shape (it can: a window size kept
    // from an earlier session, another display scale) the rest is this editor's own colour, not the host's white.
    const double aspect = double(PanelView::kVbW) / double(PanelView::kVbH);
    fastBrowse.setBounds(0, 0, getWidth(), 130);
    const int panelHeight = std::max(1, getHeight()-250);
    const bool fits = panelHeight + 1 >= int(std::lround(getWidth() / aspect));   // (a pixel of rounding is no mismatch)
    const int w = std::max(1, fits ? getWidth() : int(std::floor(panelHeight * aspect)));
    panel.setBounds(0, 130, w, std::min(panelHeight, int(std::lround(w / aspect))));
    auto keys = getLocalBounds().removeFromBottom(120).reduced(8, 4);
    auto controls = keys.removeFromTop(28);
    keyboardTitle.setBounds(controls.removeFromLeft(160));
    octaveDown.setBounds(controls.removeFromLeft(65).reduced(2));
    octaveUp.setBounds(controls.removeFromLeft(65).reduced(2));
    keyboardChannel.setBounds(controls.removeFromLeft(85).reduced(2));
    keyboardVelocity.setBounds(controls.removeFromLeft(180).reduced(2));
    keyboard.setKeyWidth(float(keys.getWidth()) / 22.0f);
    keyboard.setBounds(keys);
    if (real) proc.editor_width = w;
    editor_rescale();
}

// ---------------------------------------------------------------------------------------------------- Settings' window
// As the editor's: its own window over the host, drawn at the panel's scale (its width / 1400), as tall as Settings or the screen.

void SettingsPanel::show_size(int pct)
{
    if (size_box.indexOfItemId(pct) >= 0) size_box.setSelectedId(pct, juce::dontSendNotification);
    else size_box.setText("Size " + juce::String(pct) + "%", juce::dontSendNotification);
}

void Editor::settings_show(bool on)
{
    if (!on) { if (settings_win) settings_win->setVisible(false); panel.grabKeyboardFocus(); return; }
    if (proc.set_size.load() <= 0)                      // (the first time: as big as the panel draws it)
        proc.set_size = int(std::lround(std::clamp(panel.getWidth() / 1400.0, 0.75, 3.0) * 100));
    if (!settings) {
        settings = std::make_unique<SettingsPanel>(proc);
        settings_holder = std::make_unique<EditorHolder>(*settings);
        settings_win = std::make_unique<EditorWindow>("Settings", *settings_holder, kBg.withAlpha(1.0f));
        settings_win->on_close = [this] { settings_show(false); };
        settings_win->on_geometry = [this] { settings_dragged(); };
        settings->on_size = [this](int pct) {
            const float was = settings_holder->scale();
            proc.set_size = pct;
            proc.remember_layout();
            settings_rescaling = true;                  // (the window keeps what it shows: both sides grow with Size)
            const float s = pct / 100.0f;
            settings_holder->set_scale(s);
            settings_win->setResizeLimits(int(SettingsPanel::kWidth * 0.75f), 160, int(SettingsPanel::kWidth * 3), 16000);
            settings_win->setContentComponentSize(int(std::round(SettingsPanel::kWidth * s)), int(std::round(settings_holder->getHeight() / was * s)));
            if (auto* d = juce::Desktop::getInstance().getDisplays().getDisplayForRect(settings_win->getBounds()))
                settings_win->setBounds(settings_win->getBounds().constrainedWithin(d->userArea));
            settings_rescaling = false;
        };
    }
    settings->load();
    const bool first = !settings_win->isVisible();
    if (first) settings_rescale();
    if (first && isShowing()) {                       // over the panel, near its top
        const auto pb = getScreenBounds();
        settings_win->setTopLeftPosition(pb.getCentreX() - settings_win->getWidth() / 2, pb.getY() + 40);
    }
    if (auto* d = juce::Desktop::getInstance().getDisplays().getDisplayForRect(settings_win->getBounds()))
        settings_win->setBounds(settings_win->getBounds().constrainedWithin(d->userArea));
    settings_win->setVisible(true);
    settings_win->toFront(true);
}

// Opened: at Size, as tall as Settings or the screen.  Not tied to the panel: resizing the panel leaves it be.
void Editor::settings_rescale()
{
    if (!settings_holder || !settings_win) return;
    const int pct = std::clamp(proc.set_size.load(), 75, 300);
    const float s = pct / 100.0f;
    settings_rescaling = true;
    settings_holder->set_scale(s);
    settings->show_size(pct);
    settings->setSize(SettingsPanel::kWidth, 2000);   // (laid out once at its width, for its height)
    int h = settings->content_height();
    if (auto* d = juce::Desktop::getInstance().getDisplays().getDisplayForRect(settings_win->getBounds()))
        h = std::min(h, int((d->userArea.getHeight() - 60) / s));
    settings_win->setResizeLimits(int(SettingsPanel::kWidth * 0.75f), 160, int(SettingsPanel::kWidth * 3), 16000);
    settings_win->setContentComponentSize(int(std::round(SettingsPanel::kWidth * s)), int(std::round(h * s)));
    settings_rescaling = false;
}

// The window dragged: its width is Size (Settings zooms with it), its height whatever it is (Settings scrolls when it is shorter).
void Editor::settings_dragged()
{
    if (settings_rescaling || !settings_holder || !settings_win || !settings_win->isVisible()) return;
    const int pct = std::clamp(int(std::lround(settings_holder->getWidth() * 100.0 / SettingsPanel::kWidth)), 75, 300);
    if (pct == proc.set_size.load() && std::fabs(settings_holder->scale() - pct / 100.0f) < 1e-3f) return;
    proc.set_size = pct;
    proc.remember_layout();
    settings_holder->set_scale(settings_holder->getWidth() / float(SettingsPanel::kWidth));
    settings->show_size(pct);
}

}  // namespace aseries
