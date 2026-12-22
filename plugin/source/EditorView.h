// EditorView: the editor under the panel (the EDITOR rocker), drawn with JUCE as the page's editor (web/aseries_editor.js) draws it in
// HTML: a program's samples and sample banks on a keyboard map (keys across, velocity up), every sample parameter, the program's own
// settings and effects, samples and banks dragged from the library onto the map, and WAV / AIFF files dropped there.
#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <memory>

namespace aseries {

class Processor;

class EditorView : public juce::Component, public juce::DragAndDropContainer {
public:
    explicit EditorView(Processor& p);
    ~EditorView() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    bool keyPressed(const juce::KeyPress&) override;
    void set_size_pct(int pct);                        // the Size menu (% of the panel's scale), as RS7007's Piano Roll
    std::function<void(int)> on_size;

    struct Impl;

private:
    std::unique_ptr<Impl> m_;
    std::unique_ptr<juce::Timer> pulse_;
};

}  // namespace aseries
