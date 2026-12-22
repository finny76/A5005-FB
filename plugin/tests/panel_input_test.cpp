// panel_input_test: headless regression test for PanelView rotary encoder (knobs 1-5) click vs. drag behavior.
#include <juce_events/juce_events.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "PanelView.h"
#include "PluginProcessor.h"

namespace {

int fails = 0;
void check(bool ok, const std::string& what)
{
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++fails;
}

void set_env(const char* k, const char* v)
{
#if JUCE_WINDOWS
    _putenv_s(k, v ? v : "");
#else
    if (v && *v) setenv(k, v, 1);
    else unsetenv(k);
#endif
}

struct EventSummary {
    int encCount = 0;
    int encDelta = 0;
    int pushCount = 0;
    int lastPushKnob = -1;
    int lastEncKnob = -1;
};

EventSummary summarize(const std::vector<aseries::PanelEvent>& evs)
{
    EventSummary s;
    for (const auto& ev : evs) {
        if (ev.kind == aseries::PanelEvent::Enc) {
            ++s.encCount;
            s.encDelta += ev.b;
            s.lastEncKnob = ev.a;
        } else if (ev.kind == aseries::PanelEvent::KnobPush) {
            ++s.pushCount;
            s.lastPushKnob = ev.a;
        }
    }
    return s;
}

juce::Point<float> knob_center(int idx, int panelW)
{
    static constexpr float kEncCx[5] = {183.88f, 233.48f, 283.23f, 332.94f, 382.82f};
    static constexpr float kEncCy = 251.82f;
    const float scale = float(panelW) / aseries::PanelView::kVbW;
    return {(kEncCx[idx] - aseries::PanelView::kVbX) * scale,
            (kEncCy - aseries::PanelView::kVbY) * scale};
}

juce::MouseEvent make_mouse(aseries::PanelView& panel, juce::Point<float> pos, juce::Point<float> downPos,
                            juce::ModifierKeys mods = juce::ModifierKeys::leftButtonModifier)
{
    const auto now = juce::Time::getCurrentTime();
    return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
                            pos, mods, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                            &panel, &panel, now, downPos, now, 1, false);
}

void run_knob_suite(aseries::Processor& proc, aseries::PanelView& panel, int w, int h)
{
    panel.setSize(w, h);
    const std::string tag = "[" + std::to_string(w) + "x" + std::to_string(h) + "] ";

    // 1. Direct left-click (0 px movement) on each knob 1-5 -> 1 KnobPush, 0 Enc
    bool directOk = true;
    for (int i = 0; i < 5; ++i) {
        const auto c = knob_center(i, w);
        panel.mouseDown(make_mouse(panel, c, c));
        panel.mouseUp(make_mouse(panel, c, c));
        const auto s = summarize(proc.take_events());
        if (s.pushCount != 1 || s.lastPushKnob != i || s.encCount != 0) directOk = false;
    }
    check(directOk, tag + "direct left-click on knobs 1-5 emits KnobPush without Enc");

    // 2. Direct click with interior micro-jitter (+1.5, -2.0; dist = 2.5 <= 3.0) -> 1 KnobPush, 0 Enc
    bool jitterOk = true;
    for (int i = 0; i < 5; ++i) {
        const auto c = knob_center(i, w);
        const auto p = c + juce::Point<float>(1.5f, -2.0f);
        panel.mouseDown(make_mouse(panel, c, c));
        panel.mouseDrag(make_mouse(panel, p, c));
        panel.mouseUp(make_mouse(panel, p, c));
        const auto s = summarize(proc.take_events());
        if (s.pushCount != 1 || s.lastPushKnob != i || s.encCount != 0) jitterOk = false;
    }
    check(jitterOk, tag + "direct click with <=3 px jitter still emits KnobPush");

    // 3. Smooth slow upward drag (1 px per event x 24 = 3 detents) on each knob 1-5 -> 3 Enc(+1), 0 KnobPush
    bool slowUpOk = true;
    for (int i = 0; i < 5; ++i) {
        const auto c = knob_center(i, w);
        panel.mouseDown(make_mouse(panel, c, c));
        juce::Point<float> p = c;
        for (int step = 1; step <= 24; ++step) {
            p.y = c.y - float(step);
            panel.mouseDrag(make_mouse(panel, p, c));
        }
        panel.mouseUp(make_mouse(panel, p, c));
        const auto s = summarize(proc.take_events());
        if (s.encCount != 3 || s.encDelta != 3 || s.lastEncKnob != i || s.pushCount != 0) slowUpOk = false;
    }
    check(slowUpOk, tag + "smooth 1 px/event upward drag on knobs 1-5 turns encoder with 0 KnobPush");

    // 4. Smooth downward drag (2 px per event x 8 = 16 px = 2 detents) on each knob 1-5 -> 2 Enc(-1), 0 KnobPush
    bool slowDownOk = true;
    for (int i = 0; i < 5; ++i) {
        const auto c = knob_center(i, w);
        panel.mouseDown(make_mouse(panel, c, c));
        juce::Point<float> p = c;
        for (int step = 1; step <= 8; ++step) {
            p.y = c.y + float(2 * step);
            panel.mouseDrag(make_mouse(panel, p, c));
        }
        panel.mouseUp(make_mouse(panel, p, c));
        const auto s = summarize(proc.take_events());
        if (s.encCount != 2 || s.encDelta != -2 || s.lastEncKnob != i || s.pushCount != 0) slowDownOk = false;
    }
    check(slowDownOk, tag + "smooth 2 px/event downward drag on knobs 1-5 turns encoder with 0 KnobPush");

    // 5. Drag up 16 px then back down 16 px to exact start before release -> sticky dragged suppresses KnobPush
    {
        const auto c = knob_center(2, w);
        panel.mouseDown(make_mouse(panel, c, c));
        juce::Point<float> p = c;
        for (int step = 1; step <= 8; ++step) { p.y = c.y - float(2 * step); panel.mouseDrag(make_mouse(panel, p, c)); }
        for (int step = 7; step >= 0; --step) { p.y = c.y - float(2 * step); panel.mouseDrag(make_mouse(panel, p, c)); }
        panel.mouseUp(make_mouse(panel, c, c));
        const auto s = summarize(proc.take_events());
        check(s.encCount == 4 && s.encDelta == 0 && s.pushCount == 0,
              tag + "drag away and back to exact start point suppresses KnobPush");
    }

    // 6. Sub-detent vertical drag (1 px x 5 = 5 px: > 3 px threshold, < 8 px step) -> 0 Enc, 0 KnobPush
    {
        const auto c = knob_center(0, w);
        panel.mouseDown(make_mouse(panel, c, c));
        juce::Point<float> p = c;
        for (int step = 1; step <= 5; ++step) { p.y = c.y - float(step); panel.mouseDrag(make_mouse(panel, p, c)); }
        panel.mouseUp(make_mouse(panel, p, c));
        const auto s = summarize(proc.take_events());
        check(s.encCount == 0 && s.pushCount == 0, tag + "sub-detent 5 px vertical drag emits 0 KnobPush");
    }

    // 7. Horizontal drag (2 px x 10 = 20 px X, 0 px Y) -> 0 Enc, 0 KnobPush
    {
        const auto c = knob_center(1, w);
        panel.mouseDown(make_mouse(panel, c, c));
        juce::Point<float> p = c;
        for (int step = 1; step <= 10; ++step) { p.x = c.x + float(2 * step); panel.mouseDrag(make_mouse(panel, p, c)); }
        panel.mouseUp(make_mouse(panel, p, c));
        const auto s = summarize(proc.take_events());
        check(s.encCount == 0 && s.pushCount == 0, tag + "horizontal drag off knob emits 0 KnobPush");
    }

    // 8. Release jump without mouseDrag (+20 px X) -> 0 Enc, 0 KnobPush
    {
        const auto c = knob_center(3, w);
        const auto p = c + juce::Point<float>(20.0f, 0.0f);
        panel.mouseDown(make_mouse(panel, c, c));
        panel.mouseUp(make_mouse(panel, p, c));
        const auto s = summarize(proc.take_events());
        check(s.encCount == 0 && s.pushCount == 0, tag + "release 20 px away without mouseDrag emits 0 KnobPush");
    }

    // 9. Mouse wheel turn while left button held on knob -> Enc(+1), 0 KnobPush on release
    {
        const auto c = knob_center(4, w);
        panel.mouseDown(make_mouse(panel, c, c));
        juce::MouseWheelDetails wheel{};
        wheel.deltaY = 1.0f;
        panel.mouseWheelMove(make_mouse(panel, c, c), wheel);
        panel.mouseUp(make_mouse(panel, c, c));
        const auto s = summarize(proc.take_events());
        check(s.encCount == 1 && s.encDelta == 1 && s.lastEncKnob == 4 && s.pushCount == 0,
              tag + "wheel turn while holding knob emits Enc with 0 KnobPush on release");
    }

    // 10. Middle-click on knob -> 0 Enc, 0 KnobPush
    {
        const auto c = knob_center(0, w);
        panel.mouseDown(make_mouse(panel, c, c, juce::ModifierKeys::middleButtonModifier));
        panel.mouseUp(make_mouse(panel, c, c, juce::ModifierKeys::middleButtonModifier));
        const auto s = summarize(proc.take_events());
        check(s.encCount == 0 && s.pushCount == 0, tag + "middle-click on knob emits 0 KnobPush");
    }

    // 11. Right-click (MIDI learn) -> 0 Enc, 0 KnobPush (then Shift+right-click clears learn)
    {
        const auto c = knob_center(0, w);
        panel.mouseDown(make_mouse(panel, c, c, juce::ModifierKeys::rightButtonModifier));
        panel.mouseUp(make_mouse(panel, c, c, juce::ModifierKeys::rightButtonModifier));
        panel.mouseDown(make_mouse(panel, c, c, juce::ModifierKeys::rightButtonModifier | juce::ModifierKeys::shiftModifier));
        panel.mouseUp(make_mouse(panel, c, c, juce::ModifierKeys::rightButtonModifier | juce::ModifierKeys::shiftModifier));
        const auto s = summarize(proc.take_events());
        check(s.encCount == 0 && s.pushCount == 0, tag + "right-click MIDI learn on knob emits 0 KnobPush");
    }

    // 12. Direct click immediately after a smooth drag -> state resets cleanly, emits KnobPush
    {
        const auto c = knob_center(4, w);
        panel.mouseDown(make_mouse(panel, c, c));
        for (int step = 1; step <= 10; ++step)
            panel.mouseDrag(make_mouse(panel, {c.x, c.y - float(step)}, c));
        panel.mouseUp(make_mouse(panel, {c.x, c.y - 10.0f}, c));
        (void)proc.take_events();

        panel.mouseDown(make_mouse(panel, c, c));
        panel.mouseUp(make_mouse(panel, c, c));
        const auto s = summarize(proc.take_events());
        check(s.pushCount == 1 && s.lastPushKnob == 4 && s.encCount == 0,
              tag + "direct click immediately following drag emits KnobPush cleanly");
    }

    // 13. Clicking knob 1 must not leave F1 keyboard shortcut ('1') stuck on release
    if (!juce::KeyPress::isKeyCurrentlyDown('1')) {
        const auto c = knob_center(0, w);
        panel.mouseDown(make_mouse(panel, c, c));
        panel.mouseUp(make_mouse(panel, c, c));
        (void)proc.take_events();

        panel.keyPressed(juce::KeyPress('1', juce::ModifierKeys(), '1'));
        panel.keyStateChanged(false);
        const auto evs = proc.take_events();
        bool sawDown = false, sawUp = false;
        for (const auto& ev : evs) {
            if (ev.kind == aseries::PanelEvent::Key && ev.a == 0 && ev.b == 1) sawDown = true;
            if (ev.kind == aseries::PanelEvent::Key && ev.a == 0 && ev.b == 0) sawUp = true;
        }
        check(sawDown && sawUp, tag + "clicking knob 1 does not stick F1 keyboard shortcut ('1') down");
    }
}

}  // namespace

int main()
{
    const juce::File tempSettings = juce::File::getSpecialLocation(juce::File::tempDirectory)
        .getChildFile("aseries_panel_input_test_" + juce::String(juce::Random::getSystemRandom().nextInt64()));
    tempSettings.createDirectory();
    const juce::String prevSettingsDir = juce::SystemStats::getEnvironmentVariable("ASERIES_SETTINGS_DIR", {});
    set_env("ASERIES_SETTINGS_DIR", tempSettings.getFullPathName().toRawUTF8());

    {
        juce::ScopedJuceInitialiser_GUI juceInit;
        {
            aseries::Processor proc;
            check(proc.settings().fw_folder.isEmpty(), "isolated test settings leave fw_folder empty (no keeper race)");
            aseries::PanelView panel(proc);
            run_knob_suite(proc, panel, 1400, 288);
            run_knob_suite(proc, panel, 900, 185);
        }
    }

    set_env("ASERIES_SETTINGS_DIR", prevSettingsDir.isNotEmpty() ? prevSettingsDir.toRawUTF8() : nullptr);
    tempSettings.deleteRecursively();

    if (fails) { std::fprintf(stderr, "panel_input: %d FAILED\n", fails); return 1; }
    std::printf("panel_input: ok\n");
    return 0;
}
