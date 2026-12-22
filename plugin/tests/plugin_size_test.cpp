// plugin_size_test: the window width comes back with a DAW project: (A) the project's width reaches an editor made after the state, (B) an
// editor that is open already takes a state that comes after it (Reaper does that), (C) a host that folds the view up while closing it
// does not leave a tiny width in the saved state.
#include <juce_events/juce_events.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#define private public   // (the timer is called by hand: there is no message loop to run here)
#include "PluginEditor.h"
#undef private
#include "PluginProcessor.h"

namespace {
int fails = 0;
void check(bool ok, const std::string& what) { std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str()); if (!ok) ++fails; }
void pump(aseries::Editor& e, int ms)   // what the message loop would do: the editor's timer
{
    for (int i = 0; i < ms / 20; i++) { juce::Thread::sleep(20); e.timerCallback(); }
}
juce::MemoryBlock state_with_width(int width)
{
    aseries::Processor p;
    p.editor_width = width;
    juce::MemoryBlock b;
    p.getStateInformation(b);
    return b;
}
}  // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    const juce::File tmp = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("aseries_size_test");
    tmp.deleteRecursively();
    tmp.createDirectory();
    setenv("ASERIES_SETTINGS_DIR", tmp.getFullPathName().toRawUTF8(), 1);

    const juce::MemoryBlock st = state_with_width(1800);
    {   // A
        aseries::Processor p;
        p.setStateInformation(st.getData(), int(st.getSize()));
        check(p.editor_width.load() == 1800, "A: the project's width is loaded");
        aseries::Editor e(p);
        check(e.getWidth() == 1800, "A: an editor made after the state has the width (" + std::to_string(e.getWidth()) + ")");
    }
    {   // B
        aseries::Processor p;
        p.editor_width = 1400;
        aseries::Editor e(p);
        const int before = e.getWidth();
        p.setStateInformation(st.getData(), int(st.getSize()));
        pump(e, 200);
        check(before != 1800 && e.getWidth() == 1800, "B: an editor open before the state takes the width (" + std::to_string(before) + " -> " + std::to_string(e.getWidth()) + ")");
    }
    {   // C: a view that is not on the screen (a host closing it, folding it up as it does) is not remembered
        aseries::Processor p;
        p.editor_width = 1700;
        aseries::Editor e(p);
        check(p.editor_width.load() == 1700, "C: making the editor keeps the width");
        e.setSize(320, 66);
        check(p.editor_width.load() == 1700, "C: a fold-up of a view that is not showing is not remembered (" + std::to_string(p.editor_width.load()) + ")");
    }
    tmp.deleteRecursively();
    std::printf(fails ? "plugin_size: %d failure(s)\n" : "plugin_size: ok\n", fails);
    return fails ? 1 : 0;
}
