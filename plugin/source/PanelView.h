// PanelView: the A-Series front panel in the plug-in's window, drawn with JUCE as the panel page draws it in a browser: the
// artwork (lunasvg, from the page by tools/capture_plugin_art.js), the LCD dot matrix, the LEDs, the keys going down, the
// encoders (the page's knob sprite) and the two volume knobs, and the file browser display with its VIEW / up / down / SELECT
// keys.  The same mouse and keyboard gestures as the page.  It talks to the machine through the Processor's event queue and
// published panel state.
#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <memory>

namespace aseries {

class Processor;

class PanelView : public juce::Component, private juce::Timer {
public:
    explicit PanelView(Processor& p);
    ~PanelView() override;

    static constexpr float kVbX = 108.42f, kVbY = 161.36f, kVbW = 554.93f, kVbH = 114.27f;   // the artwork's viewBox: the plate itself, no outline or margin
    std::function<void()> on_settings;                 // the SETTINGS key
    std::function<void()> on_editor;                   // the EDITOR rocker: the editor under the panel on / off

    void paint(juce::Graphics&) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseWheelMove(const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    bool keyPressed(const juce::KeyPress&) override;
    bool keyStateChanged(bool isKeyDown) override;

    void sync_from_processor();                        // pull processor state / settings (also run by the timer)
    juce::String browser_path() const;                 // FILES header path (empty when no library folder is set)
    juce::String browser_selected_label() const;       // currently highlighted browser row label
    int browser_item_count() const;

private:
    void timerCallback() override;
    struct Impl;
    std::unique_ptr<Impl> m_;
};

}  // namespace aseries
