// The editor: the front panel (PanelView) filling the whole window; Settings (the panel's SETTINGS key) and the editor
// (EditorView, the EDITOR rocker) each in its own window.
#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_utils/juce_audio_utils.h>

#include "EditorView.h"
#include "FastBrowse.h"
#include "PanelView.h"
#include "PluginProcessor.h"

namespace aseries {

class Processor;

// One display's look in Settings (as the page's Settings and RS7007's LCD Contrast): Contrast, Hue, INV, a swatch and Reset, live.
class LookRow : public juce::Component {
public:
    LookRow(Processor& p, bool fb);
    void refresh();                                     // from the processor
    void resized() override;
    void paint(juce::Graphics&) override;

private:
    void apply();
    Processor& proc;
    bool fb;
    juce::Label name, c_label{{}, "Contrast"}, h_label{{}, "Hue"};
    juce::Slider contrast, hue;
    juce::ToggleButton inv{"INV"};
    juce::TextButton reset{"Reset"};
    juce::Rectangle<int> swatch;
};

// A heading in Settings: its title and a rule under it.
class Heading : public juce::Component {
public:
    explicit Heading(const juce::String& t) : title(t) {}
    void paint(juce::Graphics&) override;

private:
    juce::String title;
};

// Settings (the panel's SETTINGS key), in its own window: the displays' look, the machine, the Floppy Manager, options, and the
// folders.  Everything but the SCSI folder drive applies at once (the machine, memory and firmware folder restart the sampler).
class SettingsPanel : public juce::Component, private juce::Timer {
public:
    explicit SettingsPanel(Processor& p);
    void resized() override;
    void load();                                       // all of it from the processor's settings (when the window opens)
    void refresh(bool include_state = true);           // the paths and the looks
    void sync_from_processor();                        // pull processor status / settings (also run by the timer)
    void apply_folder_choice(int row, const juce::String& path);   // apply a directory picked for rows[0..2]
    int content_height() const { return content_h; }
    static constexpr int kWidth = 720;                 // (its own units: the window draws it at Size)
    void show_size(int pct);                           // the Size box shows pct (a dragged window: any %)
    std::function<void(int)> on_size;                  // the Size box picked pct

private:
    struct Row { juce::Label name, path; juce::TextButton choose{"Choose..."}, clear{"Clear"}; };
    void timerCallback() override;
    void choose(int row);
    void refresh_row(int row);
    void apply_library();                              // Library folder (global, live, no restart)
    void choose_project_dir();
    void insert_floppy();
    void apply_options();                              // writeback, turbo boot, fast load, DAC model (global)
    void apply_machine();                              // A4004/A5005 and sample memory (instance + global default)
    void sync_machine_and_state();                     // refresh per-instance controls without wiping folder edits or notes
    void refresh_state_controls(bool recheck_dir = false);   // Save state to disk threshold & Project directory row
    Settings edited() const;

    Processor& proc;
    juce::String paths[3];                             // firmware, library, SCSI folder (being edited)
    Row rows[3];
    Heading h_displays{"Displays"}, h_machine{"Machine"}, h_floppy{"Floppy Manager"}, h_options{"Options"}, h_folders{"Folders and disks"};
    LookRow lcd_look, fb_look;
    juce::Label machine_label{{}, "Select A4004 / A5005"}, simm_label{{}, "Sample memory"},
        state_thresh_label{{}, "Save state to disk"}, project_dir_label{{}, "Project directory"}, project_dir_path,
        id_label{{}, "SCSI id"}, size_label{{}, "New disk"}, internal_label{{}, "INTERNAL (SCSI 1)"}, internal_info;
    juce::TextButton project_dir_choose{"Choose..."}, project_dir_clear{"Clear"};
    juce::TextButton backup{"Back up"}, renew{"New INTERNAL..."};
    juce::ComboBox machine, simm, state_thresh, scsi_id, scsi_size;
    static constexpr int kScsiMb[] = {0, 128, 256, 512, 1024, 2047};   // scsi_size's items: Auto, then MB
    juce::Label floppy_state;
    juce::TextButton insert{"Insert floppy image..."}, eject{"Eject"}, clear_lib{"Clear library"};
    juce::ToggleButton writeback{"Write the sampler's changes back into floppy image files"};
    juce::ToggleButton turbo{"Boot as fast as possible"};
    juce::ToggleButton fast_load{"Load from disks as fast as possible (the sound pauses meanwhile)"};
    juce::ToggleButton dac_model{"Model the output DACs (the PCM1716's filter, the analogue stage and the output mutes)"};
    juce::Label multi_label{{}, "Multiple Audio Out"};
    juce::ComboBox multi;
    juce::Label multi_note;
    juce::TextButton apply{"Apply folders and restart"}, reset{"Reset Emulator"};
    juce::HyperlinkButton home;                        // "A-Series on GitHub" and the version line under it, as RS7007's menu
    juce::Label version;
    juce::Label kept, status, note;
    juce::Component content;
    juce::Viewport viewport;
    juce::ComboBox size_box;                           // Size: the window's scale (75-300 %), its own, not the panel's
    std::unique_ptr<juce::FileChooser> chooser;
    juce::TooltipWindow tooltips{this, 500};
    int content_h = 600;
    uint32_t ui_seq_seen_ = 0;
    juce::String checked_proj_dir_;
    bool checked_proj_dir_ok_ = false;
    juce::String active_state_warn_;
    bool note_is_transient_ = false;
    juce::uint32 note_at = 0;                          // transient notes fade after 8 s; unresolved state warnings persist in amber
    void say(const juce::String& t);
    void update_note_display();
};

// The editor's (and Settings') window content: drawn at a scale, so everything in it grows with the panel; the editor works in its own
// unscaled units (JUCE maps the mouse).
class EditorHolder : public juce::Component {
public:
    explicit EditorHolder(juce::Component& v) : view_(v) { addAndMakeVisible(view_); }
    void set_scale(float s);
    float scale() const { return scale_; }
    void resized() override;

private:
    juce::Component& view_;
    float scale_ = 1;
};

// The window the editor (or Settings) lives in: its own resizable window, over the host.
class EditorWindow : public juce::DocumentWindow {
public:
    EditorWindow(const juce::String& title, juce::Component& content, juce::Colour bg);
    void closeButtonPressed() override { if (on_close) on_close(); }
    void moved() override { DocumentWindow::moved(); if (on_geometry) on_geometry(); }
    void resized() override { DocumentWindow::resized(); if (on_geometry) on_geometry(); }
    std::function<void()> on_close, on_geometry;
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer {
public:
    explicit Editor(Processor& p);
    ~Editor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    PanelView& panel_view() { return panel; }

private:
    void timerCallback() override;
    int state_gen_ = 0;                                 // the Processor's state_gen this window has taken
    // the editor in its own window, as RS7007's Piano Roll: drawn at the panel's scale times Size, its size kept in its own units
    void editor_show(bool on);
    void editor_keep_geometry();
    void editor_rescale();
    // Settings in its own window, drawn at its own Size (75-300 %; dragging the window's width zooms it, its height is free)
    void settings_show(bool on);
    void settings_rescale();
    void settings_dragged();
    bool settings_rescaling = false;
    Processor& proc;
    PanelView panel;
    FastBrowse fastBrowse;
    juce::MidiKeyboardComponent keyboard;
    juce::Label keyboardTitle{{}, "AUDITION KEYBOARD"};
    juce::ComboBox keyboardChannel;
    juce::Slider keyboardVelocity;
    juce::TextButton octaveDown{"Oct -"}, octaveUp{"Oct +"};
    int keyboardLow = 48;
    void shiftKeyboard(int delta);
    std::unique_ptr<EditorView> editor;                 // (made when first shown)
    std::unique_ptr<EditorHolder> editor_holder;
    std::unique_ptr<EditorWindow> editor_win;
    bool editor_rescaling = false;
    juce::LookAndFeel_V4 lnf;
    std::unique_ptr<SettingsPanel> settings;
    std::unique_ptr<EditorHolder> settings_holder;
    std::unique_ptr<EditorWindow> settings_win;
};

}  // namespace aseries
