#include "EditorView.h"
#include "WavePeaks.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <tuple>

#include "EditorModel.h"
#include "PluginProcessor.h"

namespace aseries {

namespace {
// the page's editor colours and type (#a4kEd): paper, ink, rules, the three marks' colours, muted text
const juce::Colour PAPER(0xFFF7F7F4), INK(0xFF141414), RULE(0xFFD9D9D3), RED(0xFFD52A1E), YELLOW(0xFFF2BF1D), BLUE(0xFF1E4FA3), MUTE(0xFF6B6B66);
juce::Font body(float h, bool bold = false) { return juce::Font("Century Gothic", h, bold ? juce::Font::bold : juce::Font::plain); }
juce::Font display(float h) { return juce::Font("Bahnschrift", h, juce::Font::plain); }   // (Staatliches on the page)

const char* const GROUPS[] = {"Mapping", "Pitch", "Filter", "Amplitude", "LFO", "Wave", "Output", "Controls", "In this program"};
const char* const PTABS[] = {"Program", "Effects", "Program LFO", "Program controls", "AD input", "MIDI"};
bool is_ptab(const juce::String& t) { for (auto* p : PTABS) if (t == p) return true; return false; }

constexpr int PAD_X = 6, PAD_T = 6, LIB_W = 260, GAP = 18,   // (the margins: a fifth of what they were in m48)
              MAP_H = 240, KEYS_H = 56, COL_MIN = 230, MAX_W = 1600;

struct LnF : juce::LookAndFeel_V4 {
    LnF()
    {
        setColour(juce::ComboBox::backgroundColourId, juce::Colours::white);
        setColour(juce::ComboBox::outlineColourId, INK);
        setColour(juce::ComboBox::textColourId, INK);
        setColour(juce::ComboBox::arrowColourId, INK);
        setColour(juce::PopupMenu::backgroundColourId, juce::Colours::white);
        setColour(juce::PopupMenu::textColourId, INK);
        setColour(juce::PopupMenu::highlightedBackgroundColourId, YELLOW);
        setColour(juce::PopupMenu::highlightedTextColourId, INK);
        setColour(juce::TextEditor::backgroundColourId, juce::Colours::white);
        setColour(juce::TextEditor::textColourId, INK);
        setColour(juce::TextEditor::outlineColourId, INK);
        setColour(juce::TextEditor::focusedOutlineColourId, BLUE);
        setColour(juce::ToggleButton::textColourId, INK);
        setColour(juce::ToggleButton::tickColourId, juce::Colours::white);
        setColour(juce::ScrollBar::thumbColourId, INK.withAlpha(0.35f));
        setColour(juce::TextButton::textColourOffId, INK);
        setColour(juce::Label::textColourId, INK);
    }
    juce::Font getComboBoxFont(juce::ComboBox&) override { return body(14); }
    juce::Font getPopupMenuFont() override { return body(14); }
    juce::Font getTextButtonFont(juce::TextButton&, int) override { return body(14, true); }
    void drawComboBox(juce::Graphics& g, int w, int h, bool, int, int, int, int, juce::ComboBox& box) override
    {
        g.setColour(juce::Colours::white);
        g.fillRect(0, 0, w, h);
        g.setColour(box.hasKeyboardFocus(true) ? BLUE : INK);
        g.drawRect(0, 0, w, h, 2);
        juce::Path a;
        const float ax = float(w) - 14, ay = float(h) * 0.5f;
        a.addTriangle(ax - 4, ay - 2, ax + 4, ay - 2, ax, ay + 3);
        g.setColour(INK);
        g.fillPath(a);
    }
    void positionComboBoxText(juce::ComboBox& box, juce::Label& l) override
    {
        l.setBounds(6, 1, box.getWidth() - 26, box.getHeight() - 2);
        l.setFont(getComboBoxFont(box));
    }
    void drawButtonBackground(juce::Graphics& g, juce::Button& b, const juce::Colour&, bool over, bool down) override
    {
        const bool primary = b.getProperties()["primary"];
        const auto r = b.getLocalBounds();
        g.setColour(over || down ? YELLOW : primary ? INK : PAPER);
        g.fillRect(r);
        g.setColour(INK);
        g.drawRect(r, 2);
    }
    void drawButtonText(juce::Graphics& g, juce::TextButton& b, bool over, bool down) override
    {
        const bool primary = b.getProperties()["primary"];
        g.setColour(primary && !(over || down) ? PAPER : INK);
        g.setFont(body(14, true));
        g.drawText(b.getButtonText(), b.getLocalBounds(), juce::Justification::centred);
    }
    void drawLinearSlider(juce::Graphics& g, int x, int y, int w, int h, float pos, float, float, juce::Slider::SliderStyle, juce::Slider& s) override
    {
        const float cy = float(y) + float(h) * 0.5f;
        g.setColour(RULE);
        g.fillRoundedRectangle(float(x), cy - 2, float(w), 4, 2);
        g.setColour(s.isEnabled() ? BLUE : MUTE);
        g.fillRoundedRectangle(float(x), cy - 2, pos - float(x), 4, 2);
        g.fillEllipse(pos - 7, cy - 7, 14, 14);
        if (s.hasKeyboardFocus(false)) { g.setColour(BLUE); g.drawEllipse(pos - 10, cy - 10, 20, 20, 2); }
    }
    void drawTickBox(juce::Graphics& g, juce::Component&, float x, float y, float w, float h, bool ticked, bool, bool, bool) override
    {
        const juce::Rectangle<float> r(x, y, w, h);
        g.setColour(ticked ? RED : juce::Colours::white);
        g.fillRoundedRectangle(r, 2);
        g.setColour(ticked ? RED : INK.withAlpha(0.6f));
        g.drawRoundedRectangle(r, 2, 1.5f);
        if (ticked) {
            juce::Path p;
            p.startNewSubPath(x + w * 0.22f, y + h * 0.52f);
            p.lineTo(x + w * 0.42f, y + h * 0.72f);
            p.lineTo(x + w * 0.78f, y + h * 0.3f);
            g.setColour(juce::Colours::white);
            g.strokePath(p, juce::PathStrokeType(2));
        }
    }
};

juce::String desc_value(const ed::Show& sh, bool note, int v)
{
    if (note) return ed::note_name(v);
    if (sh.text) return sh.text(v);
    return juce::String(v);
}

// ---------------------------------------------------------------------------------------------------- one parameter (a .row)
class ParamRow : public juce::Component, private juce::Timer {
public:
    std::function<void(int)> on_set;

    ParamRow(const juce::String& label, std::optional<int> value, int min, int max, bool note, ed::Show show, bool bank)
        : label_(label), value_(value), min_(min), max_(max), note_(note), show_(std::move(show)), bank_(bank)
    {
        if (show_.labels) {                             // a choice between names
            kind_ = Choice;
            if (!value || *value < min || *value > max) combo_.addItem(value ? juce::String(*value) : juce::String("?"), 1000000);
            for (int v = min; v <= max; v++)
                combo_.addItem(v - 0 < show_.nlabels && v >= 0 ? juce::String(juce::CharPointer_UTF8(show_.labels[v])) : juce::String(v), v - min + 1);
            combo_.setSelectedId(value && *value >= min && *value <= max ? *value - min + 1 : 1000000, juce::dontSendNotification);
            combo_.onChange = [this] { const int id = combo_.getSelectedId(); if (id > 0 && id < 1000000 && on_set) on_set(id - 1 + min_); };
            addAndMakeVisible(combo_);
        } else if (min == 0 && max == 1) {              // a switch
            kind_ = Switch;
            toggle_.setToggleState(value && *value, juce::dontSendNotification);
            toggle_.onClick = [this] { if (on_set) on_set(toggle_.getToggleState() ? 1 : 0); };
            addAndMakeVisible(toggle_);
        } else if (max - min > 100000) {                // a number to type
            kind_ = Number;
            number_.setColour(juce::TextEditor::textColourId, INK);     // before the text: text keeps the colour it was put in with
            number_.setColour(juce::TextEditor::backgroundColourId, juce::Colours::white);
            number_.setFont(body(14));
            number_.setInputRestrictions(10, "-0123456789");
            number_.setText(value ? juce::String(*value) : juce::String(), false);
            auto commit = [this] {
                const int v = juce::jlimit(min_, max_, number_.getText().getIntValue());
                number_.setText(juce::String(v), false);
                if (on_set && (!value_ || v != *value_)) { value_ = v; on_set(v); }
            };
            number_.onReturnKey = commit;
            number_.onFocusLost = commit;
            addAndMakeVisible(number_);
        } else {
            kind_ = Slide;
            slider_.setSliderStyle(juce::Slider::LinearHorizontal);
            slider_.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
            slider_.setRange(min, max, 1);
            slider_.setValue(value ? *value : min, juce::dontSendNotification);
            slider_.setScrollWheelEnabled(false);       // (the editor scrolls)
            slider_.onValueChange = [this] {
                shown_ = int(slider_.getValue());
                repaint();
                if (!slider_.isMouseButtonDown()) startTimer(350);   // keys: when they stop
            };
            slider_.onDragEnd = [this] { stopTimer(); commit_slider(); };
            addAndMakeVisible(slider_);
        }
        shown_ = value;
    }
    int preferred_height() const { return kind_ == Switch ? 36 : kind_ == Choice ? 62 : 58; }
    void resized() override
    {
        const int w = getWidth();
        if (kind_ == Choice) combo_.setBounds(0, 26, w, 28);
        else if (kind_ == Switch) toggle_.setBounds(w - 24, (getHeight() - 22) / 2, 24, 22);
        else if (kind_ == Number) number_.setBounds(0, 26, w, 26);
        else slider_.setBounds(-4, 28, w + 8, 22);
    }
    void paint(juce::Graphics& g) override
    {
        const int w = getWidth();
        g.setColour(RULE);
        g.fillRect(0, getHeight() - 1, w, 1);
        g.setFont(body(13));
        g.setColour(INK);
        const int ly = kind_ == Switch ? (getHeight() - 20) / 2 : 4;
        const int lw = kind_ == Slide ? w - 74 : w - 30;
        g.drawText(label_, 0, ly, lw, 20, juce::Justification::centredLeft, true);
        if (bank_) {
            const int tw = (body(13)).getStringWidth(label_);
            g.setColour(YELLOW.darker(0.15f));
            g.drawText("(bank)", std::min(tw + 4, lw), ly, 60, 20, juce::Justification::centredLeft, false);
        }
        if (kind_ == Slide) {
            g.setColour(INK);
            g.setFont(body(14));
            g.drawText(shown_ ? desc_value(show_, note_, *shown_) : juce::String("?"), w - 74, ly, 74, 20, juce::Justification::centredRight, false);
        }
    }

private:
    enum Kind { Slide, Choice, Switch, Number } kind_ = Slide;
    void timerCallback() override { stopTimer(); commit_slider(); }
    void commit_slider()
    {
        const int v = int(slider_.getValue());
        if (on_set && (!value_ || v != *value_)) { value_ = v; on_set(v); }
    }
    juce::String label_;
    std::optional<int> value_, shown_;
    int min_, max_;
    bool note_;
    ed::Show show_;
    bool bank_;
    juce::Slider slider_;
    juce::ComboBox combo_;
    juce::ToggleButton toggle_;
    juce::TextEditor number_;
};

// a full-width line of the Wave tab: a choice and a button which runs a tool on the selected sample (auto trim / loop, loop remix)
class ToolRow : public juce::Component {
public:
    std::function<void(int, int)> on_run;             // (choice, second choice)
    ToolRow(const juce::String& label, const juce::StringArray& choices, int& keep, const juce::StringArray& choices2, int& keep2, const juce::String& button)
        : label_(label), keep_(keep), keep2_(keep2)
    {
        for (int i = 0; i < choices.size(); i++) box_.addItem(choices[i], i + 1);
        box_.setSelectedId(keep + 1, juce::dontSendNotification);
        box_.onChange = [this] { keep_ = box_.getSelectedId() - 1; };
        addAndMakeVisible(box_);
        if (!choices2.isEmpty()) {
            for (int i = 0; i < choices2.size(); i++) box2_.addItem(choices2[i], i + 1);
            box2_.setSelectedId(keep2 + 1, juce::dontSendNotification);
            box2_.onChange = [this] { keep2_ = box2_.getSelectedId() - 1; };
            addAndMakeVisible(box2_);
        }
        run_.setButtonText(button);
        run_.onClick = [this] { if (on_run) on_run(keep_, keep2_); };
        addAndMakeVisible(run_);
        getProperties().set("full", true);
        getProperties().set("h", 62);
    }
    void resized() override
    {
        auto r = getLocalBounds().withTrimmedTop(26).withHeight(30);
        run_.setBounds(r.removeFromRight(220));
        r.removeFromRight(12);
        if (box2_.getNumItems() > 0) { box2_.setBounds(r.removeFromRight(130)); r.removeFromRight(8); }
        box_.setBounds(r);
    }
    void paint(juce::Graphics& g) override
    {
        g.setColour(RULE);
        g.fillRect(0, getHeight() - 1, getWidth(), 1);
        g.setFont(body(13));
        g.setColour(INK);
        g.drawText(label_, 0, 4, getWidth(), 20, juce::Justification::centredLeft, true);
    }

private:
    juce::String label_;
    int& keep_;
    int& keep2_;
    juce::ComboBox box_, box2_;
    juce::TextButton run_;
};

// a full-width line in the grid: a name to type and a button that renames (the sample's or the program's)
class NameRow : public juce::Component {
public:
    std::function<void(const juce::String&)> on_run;
    NameRow(const juce::String& label, const juce::String& name, int max_len, const juce::String& button) : label_(label)
    {
        // what the sampler's Rename dialog can show: printable ASCII but the backslash
        name_.setInputRestrictions(max_len, " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[]^_`abcdefghijklmnopqrstuvwxyz{|}~");
        name_.setFont(body(15));
        name_.setColour(juce::TextEditor::textColourId, INK);
        name_.setColour(juce::TextEditor::backgroundColourId, juce::Colours::white);
        name_.setText(name, false);
        name_.onReturnKey = [this] { run_.triggerClick(); };
        addAndMakeVisible(name_);
        run_.setButtonText(button);
        run_.onClick = [this] { if (on_run) on_run(name_.getText()); };
        addAndMakeVisible(run_);
        getProperties().set("full", true);
        getProperties().set("h", 62);
    }
    void resized() override
    {
        auto r = getLocalBounds().withTrimmedTop(26).withHeight(30);
        run_.setBounds(r.removeFromRight(220));
        r.removeFromRight(12);
        name_.setBounds(r.removeFromLeft(std::min(r.getWidth(), 320)));
    }
    void paint(juce::Graphics& g) override
    {
        g.setColour(RULE);
        g.fillRect(0, getHeight() - 1, getWidth(), 1);
        g.setFont(body(13));
        g.setColour(INK);
        g.drawText(label_, 0, 4, getWidth(), 20, juce::Justification::centredLeft, true);
    }

private:
    juce::String label_;
    juce::TextEditor name_;
    juce::TextButton run_;
};

// a full-width line with a note and one button
class ActionRow : public juce::Component {
public:
    std::function<void()> on_run;
    ActionRow(const juce::String& label, const juce::String& button) : label_(label)
    {
        run_.setButtonText(button);
        run_.onClick = [this] { if (on_run) on_run(); };
        addAndMakeVisible(run_);
        getProperties().set("full", true);
        getProperties().set("h", 62);
    }
    void resized() override
    {
        auto r = getLocalBounds().withTrimmedTop(26).withHeight(30);
        run_.setBounds(r.removeFromRight(220));
    }
    void paint(juce::Graphics& g) override
    {
        g.setColour(RULE);
        g.fillRect(0, getHeight() - 1, getWidth(), 1);
        g.setFont(body(13));
        g.setColour(INK);
        g.drawText(label_, 0, 4, getWidth(), 20, juce::Justification::centredLeft, true);
    }

private:
    juce::String label_;
    juce::TextButton run_;
};

// a full-width line with a note and two buttons side by side (Undo / Redo, Copy / Paste)
class PairRow : public juce::Component {
public:
    std::function<void()> on_first, on_second;
    PairRow(const juce::String& label, const juce::String& first, bool first_on, const juce::String& second, bool second_on) : label_(label)
    {
        a_.setButtonText(first);
        b_.setButtonText(second);
        a_.setEnabled(first_on);
        b_.setEnabled(second_on);
        a_.onClick = [this] { if (on_first) on_first(); };
        b_.onClick = [this] { if (on_second) on_second(); };
        addAndMakeVisible(a_);
        addAndMakeVisible(b_);
        getProperties().set("full", true);
        getProperties().set("h", 62);
    }
    void resized() override
    {
        auto r = getLocalBounds().withTrimmedTop(26).withHeight(30);
        b_.setBounds(r.removeFromRight(220));
        r.removeFromRight(12);
        a_.setBounds(r.removeFromRight(220));
    }
    void paint(juce::Graphics& g) override
    {
        g.setColour(RULE);
        g.fillRect(0, getHeight() - 1, getWidth(), 1);
        g.setFont(body(13));
        g.setColour(INK);
        g.drawText(label_, 0, 4, getWidth(), 20, juce::Justification::centredLeft, true);
    }

private:
    juce::String label_;
    juce::TextButton a_, b_;
};

// the wave of a zone's sample with its four points (start, loop start, loop end, end) as markers to drag; the wheel zooms, a drag on the wave
// moves along it, a double click shows it whole.  The words come from the model's cache, looked at under its lock when drawing.
class WaveView : public juce::Component {
public:
    enum Point { Start = 0, LoopStart = 1, LoopEnd = 2, End = 3 };
    std::function<void(int, int64_t)> on_set;              // (which point, the new position in words), when the drag ends
    using Range = std::pair<int64_t, int64_t>;             // the words shown: (0, 0) the whole wave

    WaveView(EditorModel& model, const std::string& sample, int64_t pts[4], bool looped, int rate, Range& range, bool& snap)
        : model_(model), sample_(sample), looped_(looped), rate_(rate), range_(range), snap_(snap)
    {
        for (int i = 0; i < 4; i++) pts_[i] = pts[i];
        getProperties().set("full", true);
        getProperties().set("h", 250);
        auto mk = [this](juce::TextButton& b, const char* t, std::function<void()> f) { b.setButtonText(t); b.onClick = std::move(f); addAndMakeVisible(b); };
        mk(whole_, "Whole", [this] { range_ = {0, 0}; cols_key_ = {}; repaint(); });
        mk(loop_, "Loop", [this] { if (pts_[LoopEnd] > pts_[LoopStart]) { const int64_t pad = (pts_[LoopEnd] - pts_[LoopStart]) / 8 + 1; range_ = {std::max<int64_t>(0, pts_[LoopStart] - pad), pts_[LoopEnd] + pad}; cols_key_ = {}; repaint(); } });
        mk(in_, "Zoom in", [this] { zoom(0.5, 0.5); });
        mk(out_, "Zoom out", [this] { zoom(2.0, 0.5); });
        snap_box_.setButtonText("Snap to zero crossing");
        snap_box_.setToggleState(snap_, juce::dontSendNotification);
        snap_box_.onClick = [this] { snap_ = snap_box_.getToggleState(); };
        addAndMakeVisible(snap_box_);
    }
    void resized() override
    {
        auto r = getLocalBounds().removeFromBottom(26);
        for (auto* b : {&whole_, &loop_, &in_, &out_}) { b->setBounds(r.removeFromLeft(92).reduced(2, 0)); }
        snap_box_.setBounds(r.removeFromLeft(210));
    }
    void paint(juce::Graphics& g) override
    {
        const auto area = wave_area();
        g.setColour(juce::Colours::white);
        g.fillRect(area);
        g.setColour(INK);
        g.drawRect(area, 1);
        std::lock_guard<std::recursive_mutex> l(model_.m);
        const auto* L = model_.wave_words(sample_);
        const auto* R = model_.wave_words(sample_, true);
        if (!L) {
            g.setFont(body(14));
            g.setColour(MUTE);
            const int st = model_.wave_state(sample_);
            g.drawText(st == 3 ? "The wave could not be read (see the status line)." : "Reading the wave from the sampler…", area, juce::Justification::centred);
            return;
        }
        total_ = int64_t(L->size());
        const auto [v0, v1] = view();
        // the info line
        g.setFont(body(13));
        g.setColour(INK);
        juce::String info = juce::String(total_) + " words";
        if (rate_ > 0) info << " at " << rate_ << " Hz = " << juce::String(double(total_) / rate_, 2) << " s";
        if (pts_[LoopEnd] > pts_[LoopStart]) info << "   loop " << (pts_[LoopEnd] - pts_[LoopStart]) << " words" << (rate_ > 0 ? " (" + juce::String(double(pts_[LoopEnd] - pts_[LoopStart]) / rate_, 3) + " s)" : juce::String());
        info << (R ? "   stereo" : "   mono") << "   showing " << v0 << " - " << v1;
        g.drawText(info, 0, 0, getWidth(), 20, juce::Justification::centredLeft, true);
        // the outside of start..end is greyed, the loop (when the sample loops) tinted
        auto xof = [&](int64_t pos) { return area.getX() + float(double(pos - v0) / double(std::max<int64_t>(1, v1 - v0)) * area.getWidth()); };
        // the picture
        const int lanes = R ? 2 : 1;
        const int w = std::max(1, area.getWidth() - 2);
        const auto key = std::make_tuple<const void*, size_t, int64_t, int64_t, int>(L, L->size(), int64_t(v0), int64_t(v1), int(w));
        if (cols_key_ != key) {   // columns again only when the wave, the part shown or the width changed
            cols_l_ = wavepeaks::columns(*L, size_t(v0), size_t(v1), w);
            cols_r_ = R ? wavepeaks::columns(*R, size_t(v0), size_t(v1), w) : std::vector<wavepeaks::Col>{};
            cols_key_ = key;
        }
        for (int lane = 0; lane < lanes; lane++) {
            const auto& x = lane ? *R : *L;
            const auto& cache = lane ? cols_r_ : cols_l_;
            const float top = float(area.getY()) + float(lane) * area.getHeight() / float(lanes), h = float(area.getHeight()) / float(lanes);
            const float mid = top + h * 0.5f;
            g.setColour(RULE);
            g.drawHorizontalLine(int(mid), float(area.getX()), float(area.getRight()));
            g.setColour(INK);
            if (v1 - v0 < int64_t(w) / 2) {   // fewer words than columns: a line through the words
                juce::Path p;
                for (int64_t i = v0; i < v1 && i < int64_t(x.size()); i++) {
                    const float px = xof(i), py = mid - float(x[size_t(i)]) / 32768.0f * h * 0.5f;
                    if (i == v0) p.startNewSubPath(px, py); else p.lineTo(px, py);
                }
                g.strokePath(p, juce::PathStrokeType(1.2f));
            } else {
                for (int c = 0; c < int(cache.size()); c++) {
                    const float y0 = mid - float(cache[size_t(c)].hi) / 32768.0f * h * 0.5f, y1 = mid - float(cache[size_t(c)].lo) / 32768.0f * h * 0.5f;
                    g.drawVerticalLine(area.getX() + 1 + c, y0, std::max(y1, y0 + 1.0f));
                }
            }
        }
        g.setColour(juce::Colours::black.withAlpha(0.12f));
        if (pts_[Start] > v0) g.fillRect(juce::Rectangle<float>(float(area.getX()), float(area.getY()), std::min(xof(pts_[Start]), float(area.getRight())) - float(area.getX()), float(area.getHeight())));
        if (pts_[End] < v1) g.fillRect(juce::Rectangle<float>(std::max(xof(pts_[End]), float(area.getX())), float(area.getY()), float(area.getRight()) - std::max(xof(pts_[End]), float(area.getX())), float(area.getHeight())));
        if (looped_ && pts_[LoopEnd] > pts_[LoopStart]) {
            const float a = std::max(xof(pts_[LoopStart]), float(area.getX())), b = std::min(xof(pts_[LoopEnd]), float(area.getRight()));
            if (b > a) { g.setColour(RED.withAlpha(0.10f)); g.fillRect(juce::Rectangle<float>(a, float(area.getY()), b - a, float(area.getHeight()))); }
        }
        static const char* const names[] = {"S", "LS", "LE", "E"};
        for (int i = 0; i < 4; i++) {
            if (pts_[i] < v0 || pts_[i] > v1) continue;
            const bool loop = i == LoopStart || i == LoopEnd;
            g.setColour((loop ? RED : BLUE).withAlpha(loop && !looped_ ? 0.4f : 1.0f));
            const float px = xof(pts_[i]);
            g.drawLine(px, float(area.getY()), px, float(area.getBottom()), i == drag_ ? 3.0f : 2.0f);
            g.setFont(body(12, true));
            const juce::Rectangle<float> tag(i == End || i == LoopEnd ? px - 24 : px, float(area.getY()), 24, 14);
            g.fillRect(tag);
            g.setColour(juce::Colours::white);
            g.drawText(names[i], tag.toNearestInt(), juce::Justification::centred);
        }
    }
    void mouseDown(const juce::MouseEvent& e) override
    {
        drag_ = -1;
        pan_ = false;
        if (!wave_area().contains(e.getPosition())) return;
        const auto [v0, v1] = view();
        int best = -1;
        float bd = 8;
        for (int i = 0; i < 4; i++) {
            const float px = float(wave_area().getX()) + float(double(pts_[i] - v0) / double(std::max<int64_t>(1, v1 - v0)) * wave_area().getWidth());
            const float d = std::abs(px - float(e.x));
            if (d <= bd) { bd = d; best = i; }
        }
        if (best >= 0) { drag_ = best; repaint(); }
        else { pan_ = true; pan_from_ = e.x; pan_v0_ = v0; }
    }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        const auto [v0, v1] = view();
        if (drag_ >= 0) {
            int64_t pos = int64_t(double(v0) + double(e.x - wave_area().getX()) / std::max(1, wave_area().getWidth()) * double(v1 - v0));
            if (snap_) {
                std::lock_guard<std::recursive_mutex> l(model_.m);
                if (const auto* L = model_.wave_words(sample_)) pos = int64_t(wavepeaks::snap_zero(*L, size_t(std::clamp<int64_t>(pos, 0, total_)), size_t(std::max<int64_t>(2, (v1 - v0) / std::max(1, wave_area().getWidth()) * 6))));
            }
            pts_[drag_] = clamp_point(drag_, pos);
            repaint();
        } else if (pan_) {
            const int64_t span = v1 - v0, d = int64_t(double(e.x - pan_from_) / std::max(1, wave_area().getWidth()) * double(span));
            const int64_t n0 = std::clamp<int64_t>(pan_v0_ - d, 0, std::max<int64_t>(0, total_ - span));
            range_ = {n0, n0 + span};
            repaint();
        }
    }
    void mouseUp(const juce::MouseEvent&) override
    {
        if (drag_ >= 0) { const int which = drag_; drag_ = -1; if (on_set) on_set(which, pts_[which]); }
        pan_ = false;
    }
    void mouseDoubleClick(const juce::MouseEvent&) override { range_ = {0, 0}; repaint(); }
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (!wave_area().contains(e.getPosition())) return;
        const double at = double(e.x - wave_area().getX()) / std::max(1, wave_area().getWidth());
        zoom(w.deltaY > 0 ? 0.7 : 1.0 / 0.7, std::clamp(at, 0.0, 1.0));
    }

private:
    juce::Rectangle<int> wave_area() const { return getLocalBounds().withTrimmedTop(22).withTrimmedBottom(28); }
    Range view() const
    {
        if (total_ <= 0) return {0, 1};
        if (range_.second <= range_.first) return {0, total_};
        return {std::clamp<int64_t>(range_.first, 0, total_ - 1), std::clamp<int64_t>(range_.second, 1, total_)};
    }
    void zoom(double factor, double at)
    {
        const auto [v0, v1] = view();
        const int64_t span = v1 - v0;
        const int64_t ns = std::clamp<int64_t>(int64_t(double(span) * factor), 16, std::max<int64_t>(16, total_));
        const int64_t centre = v0 + int64_t(double(span) * at);
        int64_t n0 = centre - int64_t(double(ns) * at);
        n0 = std::clamp<int64_t>(n0, 0, std::max<int64_t>(0, total_ - ns));
        range_ = ns >= total_ ? Range{0, 0} : Range{n0, n0 + ns};
        repaint();
    }
    int64_t clamp_point(int i, int64_t pos) const
    {
        const int64_t hi = std::max<int64_t>(total_, 0);
        switch (i) {
        case Start: return std::clamp<int64_t>(pos, 0, pts_[End]);
        case End: return std::clamp<int64_t>(pos, pts_[Start], hi);
        case LoopStart: return std::clamp<int64_t>(pos, pts_[Start], pts_[LoopEnd]);
        default: return std::clamp<int64_t>(pos, pts_[LoopStart], pts_[End]);
        }
    }

    EditorModel& model_;
    std::string sample_;
    int64_t pts_[4];
    bool looped_;
    int rate_;
    Range& range_;
    bool& snap_;
    int64_t total_ = 0;
    int drag_ = -1;
    bool pan_ = false;
    int pan_from_ = 0;
    int64_t pan_v0_ = 0;
    std::vector<wavepeaks::Col> cols_l_, cols_r_;
    std::tuple<const void*, size_t, int64_t, int64_t, int> cols_key_{};
    juce::TextButton whole_, loop_, in_, out_;
    juce::ToggleButton snap_box_;
};

// a full-width line in the grid: a note, an "empty" message, an effect's head
class TextRow : public juce::Component {
public:
    TextRow(juce::String t, bool empty) : t_(std::move(t)), empty_(empty) {}
    void paint(juce::Graphics& g) override
    {
        g.setColour(MUTE);
        g.setFont(body(empty_ ? 14 : 13));
        g.drawFittedText(t_, getLocalBounds(), empty_ ? juce::Justification::centred : juce::Justification::centredLeft, 2);
    }
    juce::String t_;
    bool empty_;
};

class FxHead : public juce::Component {
public:
    FxHead(int e, int type, bool on) : e_(e), on_(on)
    {
        const auto& order = ed::fx_order();
        for (size_t i = 0; i < order.size(); i++)
            box.addItem(juce::String(int(i)).paddedLeft('0', 3) + "  " + ed::fx_type(order[i]).name, order[i] + 1);
        box.setSelectedId(type + 1, juce::dontSendNotification);
        box.setTitle("Effect " + juce::String(e + 1) + " type");
        addAndMakeVisible(box);
    }
    void resized() override { box.setBounds(140, 6, std::min(320, getWidth() - 140), 30); }
    void paint(juce::Graphics& g) override
    {
        g.setColour(on_ ? RED : MUTE);
        g.fillEllipse(0, 15, 12, 12);
        g.setColour(on_ ? INK : MUTE);
        g.setFont(display(24));
        g.drawText("EFFECT " + juce::String(e_ + 1), 20, 0, 118, 42, juce::Justification::centredLeft);
    }
    void set_on(bool on) { on_ = on; repaint(); }
    juce::ComboBox box;
    int e_;
    bool on_;
};

}  // namespace

// ==================================================================================================== the view
struct EditorView::Impl {
    EditorView& view;
    Processor& proc;
    EditorModel model;
    LnF lnf;
    juce::String tab = "Mapping";
    juce::String status_text = "Read the sampler's memory to start.";
    bool busy = false;
    int pulse = 0;

    // ---- the library: samples and banks ----
    struct LibList : public juce::Component {
        Impl& m;
        int type;
        std::vector<std::pair<juce::String, juce::String>> items;   // name, note
        std::set<juce::String> member;                               // (samples) the ones that belong to a bank: the bank goes into a program, not they
        int hover = -1, press = -1, anchor = -1;
        std::set<int> sel;                                           // the selected rows (click; ctrl / cmd-click adds; shift-click a range)
        bool dragging = false;
        LibList(Impl& im, int t) : m(im), type(t) {}
        static constexpr int RH = 30;
        void paint(juce::Graphics& g) override
        {
            g.setColour(INK);
            g.fillRect(0, 0, getWidth(), 2);
            if (items.empty()) {
                g.setColour(MUTE);
                g.setFont(body(14));
                g.drawText("None in memory", 0, 2, getWidth(), 48, juce::Justification::centred);
                return;
            }
            for (int i = 0; i < int(items.size()); i++) {
                const juce::Rectangle<int> r(0, 2 + i * RH, getWidth(), RH);
                if (sel.count(i)) { g.setColour(juce::Colour(0xFFF3E3A6)); g.fillRect(r); }
                else if (i == hover) { g.setColour(juce::Colours::white); g.fillRect(r); }
                g.setColour(RULE);
                g.fillRect(r.getX(), r.getBottom() - 1, r.getWidth(), 1);
                g.setColour(member.count(items[size_t(i)].first) ? MUTE : INK);
                g.setFont(body(14));
                g.drawText(items[size_t(i)].first, r.reduced(8, 0), juce::Justification::centredLeft, true);
                g.setColour(MUTE);
                g.setFont(body(12));
                g.drawText(items[size_t(i)].second, r.reduced(8, 0), juce::Justification::centredRight, true);
            }
        }
        int row(juce::Point<int> p) const { const int i = (p.y - 2) / RH; return p.y >= 2 && i < int(items.size()) ? i : -1; }
        void mouseMove(const juce::MouseEvent& e) override { const int h = row(e.getPosition()); if (h != hover) { hover = h; repaint(); } }
        void mouseExit(const juce::MouseEvent&) override { hover = -1; repaint(); }
        void mouseDown(const juce::MouseEvent& e) override
        {
            press = row(e.getPosition());
            dragging = false;
            if (press < 0) return;
            if (e.mods.isShiftDown() && anchor >= 0) {                        // a range from the last one clicked
                if (!e.mods.isCommandDown()) sel.clear();
                for (int i = std::min(anchor, press); i <= std::max(anchor, press); i++) sel.insert(i);
            } else if (e.mods.isCommandDown() || e.mods.isCtrlDown()) {       // one more, or one less
                if (!sel.erase(press)) sel.insert(press);
                anchor = press;
            } else if (!sel.count(press)) { sel = {press}; anchor = press; }  // (a click on a selected one keeps the selection: it may be dragged)
            repaint();
        }
        // what is dragged: the selected rows only (not the whole list, which is what a drag shows of its source otherwise)
        juce::Image drag_image(const std::vector<int>& rows) const
        {
            const int n = int(rows.size()), shown = std::min(n, 6), w = getWidth();
            juce::Image img(juce::Image::ARGB, w * 2, (shown + (n > shown ? 1 : 0)) * RH * 2, true, juce::SoftwareImageType());
            juce::Graphics g(img);
            g.addTransform(juce::AffineTransform::scale(2.0f));
            for (int k = 0; k < shown + (n > shown ? 1 : 0); k++) {
                const juce::Rectangle<int> r(0, k * RH, w, RH);
                g.setColour(juce::Colours::white.withAlpha(0.92f));
                g.fillRect(r);
                g.setColour(RULE);
                g.drawRect(r);
                g.setColour(INK);
                g.setFont(body(14));
                g.drawText(k < shown ? items[size_t(rows[size_t(k)])].first : "+ " + juce::String(n - shown) + " more", r.reduced(8, 0), juce::Justification::centredLeft, true);
            }
            return img;
        }
        void mouseDrag(const juce::MouseEvent& e) override
        {
            if (press < 0 || dragging || e.getDistanceFromDragStart() < 5) return;
            dragging = true;
            std::vector<int> rows(sel.begin(), sel.end());
            if (rows.empty()) rows = {press};
            juce::String names;
            for (int i : rows) names += (names.isEmpty() ? "" : "\n") + items[size_t(i)].first;
            if (auto* c = juce::DragAndDropContainer::findParentDragContainerFor(this)) {
                const juce::Point<int> off(-e.getMouseDownPosition().x, -(e.getMouseDownPosition().y - 2 - press * RH));   // (the row that was pressed is under the pointer)
                const int k = int(std::find(rows.begin(), rows.end(), press) - rows.begin());
                const juce::Point<int> off2(off.x, off.y - std::min(k, 5) * RH);
                c->startDragging("a5k:" + juce::String(type) + ":" + names, this, juce::ScaledImage(drag_image(rows), 2.0), false, &off2);
            }
        }
        void mouseUp(const juce::MouseEvent& e) override
        {
            if (!dragging && press >= 0) {
                if (!e.mods.isShiftDown() && !e.mods.isCommandDown() && !e.mods.isCtrlDown()) {
                    sel = {press};                                                   // (a plain click: just this one, and it plays)
                    anchor = press;
                    repaint();
                    m.audition(items[size_t(press)].first.toStdString());
                }
            }
            press = -1;
        }
    };
    LibList samples{*this, 16}, banks{*this, 17};
    juce::Viewport samples_vp, banks_vp;

    // ---- the keyboard map ----
    struct MapView : public juce::Component, public juce::DragAndDropTarget, public juce::FileDragAndDropTarget {
        Impl& m;
        std::vector<EditorModel::Zone> zs;
        bool drop = false;
        // a zone being dragged: its handle and where it is going
        int drag_i = -1;
        char handle = 0;
        int k0 = 0;
        struct { int kl, kh, vl, vh, orig; } r{};
        bool moved = false;
        explicit MapView(Impl& im) : m(im) {}
        // inside the 2-pixel border (the page's .map)
        float iw() const { return float(getWidth() - 4); }
        float ih() const { return float(getHeight() - 4); }
        float kx(float k) const { return 2 + k / 128.0f * iw(); }
        float kw(float n) const { return n / 128.0f * iw(); }
        float vy(float v) const { return 2 + (1 - (v + 1) / 128.0f) * ih(); }
        int key_at(float x) const { return juce::jlimit(0, 127, int(std::floor((x - 2) / iw() * 128))); }
        int vel_at(float y) const { return juce::jlimit(0, 127, int(std::lround((1 - (y - 2) / ih()) * 127))); }
        bool is_sel(const EditorModel::Zone& z) const { return m.model.sel.sample == z.sample && m.model.sel.idx == z.idx; }
        juce::Rectangle<float> zone_rect(const EditorModel::Zone& z, int kl, int kh, int vl, int vh) const
        {
            const int a = std::max(kl, z.lim.kl), b = std::min(kh, z.lim.kh), lo = std::max(vl, z.lim.vl), hi = std::min(vh, z.lim.vh);
            return {kx(float(a)), vy(float(hi)), kw(float(b - a + 1)), float(hi - lo + 1) / 128.0f * ih()};
        }
        juce::Rectangle<float> rect_of(int i) const
        {
            const auto& z = zs[size_t(i)];
            if (i == drag_i) return zone_rect(z, r.kl, r.kh, r.vl, r.vh);
            return zone_rect(z, z.raw.kl, z.raw.kh, z.raw.vl, z.raw.vh);
        }
        void paint(juce::Graphics& g) override
        {
            const auto b = getLocalBounds().toFloat();
            g.setColour(juce::Colours::white);
            g.fillRect(b);
            g.setColour(RULE);
            for (int v = 32; v < 128; v += 32) {
                const float y = vy(float(v - 1));
                for (float x = 0; x < b.getWidth(); x += 6) g.drawHorizontalLine(int(y), x, std::min(x + 3, b.getWidth()));
            }
            for (int k = 0; k < 128; k += 12) g.drawVerticalLine(int(kx(float(k))), 0, b.getHeight());
            if (zs.empty()) {
                g.setColour(MUTE);
                g.setFont(body(14));
                g.drawText(m.model.programs.empty() ? "Read the sampler's memory, then pick a program." : "This program is empty. Drag samples or WAV files here.",
                           getLocalBounds(), juce::Justification::centred);
            }
            int sel_i = -1;
            g.saveState();
            g.reduceClipRegion(getLocalBounds().reduced(2));
            for (int pass = 0; pass < 2; pass++)
                for (int i = 0; i < int(zs.size()); i++) {
                    const auto& z = zs[size_t(i)];
                    const bool s = i == drag_i || (drag_i < 0 && is_sel(z));
                    if ((pass == 0) == s) continue;    // the selected one on top
                    if (s) sel_i = i;
                    const auto rc = rect_of(i);
                    if (rc.getWidth() <= 0 || rc.getHeight() <= 0) continue;
                    g.setColour(z.bank.empty() ? BLUE.withAlpha(0.30f) : YELLOW.withAlpha(0.45f));
                    g.fillRect(rc);
                    g.setColour(s ? RED : INK);
                    g.drawRect(rc.getIntersection(b.reduced(2)), s ? 3.0f : 2.0f);
                    g.setFont(body(12));
                    const int tw = std::min(int(rc.getWidth()) - 4, (body(12)).getStringWidth(z.sample) + 8);
                    if (tw > 6) {
                        const juce::Rectangle<float> lr(rc.getX() + 2, rc.getY() + 2, float(tw), 16);
                        g.setColour(juce::Colours::white.withAlpha(0.75f));
                        g.fillRect(lr);
                        g.setColour(INK);
                        g.drawText(z.sample, lr.reduced(4, 0), juce::Justification::centredLeft, true);
                    }
                }
            g.restoreState();
            if (sel_i >= 0) {                          // the root key
                const int orig = sel_i == drag_i ? r.orig : zs[size_t(sel_i)].orig;
                const float x = kx(float(orig) + 0.5f);
                juce::Path p;
                p.addTriangle(x - 5, b.getHeight() - 2, x + 5, b.getHeight() - 2, x, b.getHeight() - 10);
                g.setColour(RED);
                g.fillPath(p);
            }
            g.setColour(INK);
            g.drawRect(b, 2);
            if (drop) { g.setColour(YELLOW); g.drawRect(b.reduced(2), 4); }
        }
        // the zone under the mouse (the selected one first) and the edge handle
        int hit(juce::Point<float> p, char& h) const
        {
            std::vector<int> order;
            for (int i = 0; i < int(zs.size()); i++) if (is_sel(zs[size_t(i)])) order.push_back(i);
            for (int i = int(zs.size()) - 1; i >= 0; i--) if (!is_sel(zs[size_t(i)])) order.push_back(i);
            for (int i : order) {
                const auto rc = rect_of(i);
                if (rc.getWidth() <= 0 || rc.getHeight() <= 0) continue;
                if (!rc.expanded(4).contains(p)) continue;
                h = 0;
                if (is_sel(zs[size_t(i)])) {           // the handles of the selected zone
                    if (std::abs(p.x - rc.getX()) <= 5) h = 'l';
                    else if (std::abs(p.x - rc.getRight()) <= 5) h = 'r';
                    else if (std::abs(p.y - rc.getY()) <= 4) h = 't';
                    else if (std::abs(p.y - rc.getBottom()) <= 4) h = 'b';
                }
                if (!h && !rc.contains(p)) continue;
                return i;
            }
            return -1;
        }
        void mouseMove(const juce::MouseEvent& e) override
        {
            char h = 0;
            const int i = hit(e.position, h);
            setMouseCursor(i < 0 ? juce::MouseCursor::NormalCursor
                           : h == 'l' || h == 'r' ? juce::MouseCursor::LeftRightResizeCursor
                           : h == 't' || h == 'b' ? juce::MouseCursor::UpDownResizeCursor : juce::MouseCursor::DraggingHandCursor);
        }
        void mouseDown(const juce::MouseEvent& e) override
        {
            char h = 0;
            const int i = hit(e.position, h);
            if (i < 0) return;
            const auto& z = zs[size_t(i)];
            { std::lock_guard<std::recursive_mutex> l(m.model.m); m.model.sel = {z.sample, z.idx}; }
            drag_i = i;
            handle = h ? h : 'm';
            k0 = key_at(e.position.x);
            r = {z.raw.kl, z.raw.kh, z.raw.vl, z.raw.vh, z.orig};
            moved = false;
            m.render_zone();
            m.render_params();
            repaint();
        }
        void mouseDrag(const juce::MouseEvent& e) override
        {
            if (drag_i < 0) return;
            moved = true;
            const auto& z = zs[size_t(drag_i)];
            const int k = key_at(e.position.x), v = vel_at(e.position.y);
            if (handle == 'l') r.kl = std::min(k, r.kh);
            else if (handle == 'r') r.kh = std::max(k, r.kl);
            else if (handle == 't') r.vh = std::max(v, r.vl);
            else if (handle == 'b') r.vl = std::min(v, r.vh);
            else {
                const int d = std::max(-z.raw.kl, std::min(127 - z.raw.kh, k - k0));
                r.kl = z.raw.kl + d; r.kh = z.raw.kh + d; r.orig = juce::jlimit(0, 127, z.orig + d);
            }
            m.set_status(juce::String(z.sample) + ": keys " + ed::note_name(r.kl) + "–" + ed::note_name(r.kh) + ", velocity " + juce::String(r.vl) + "–" +
                         juce::String(r.vh), false);
            repaint();
        }
        void mouseUp(const juce::MouseEvent&) override
        {
            if (drag_i < 0) return;
            const auto z = zs[size_t(drag_i)];
            const auto rr = r;
            const bool mv = moved;
            drag_i = -1;
            if (!mv) return;
            // shown where it went until the sampler's answer comes back
            for (auto& zz : zs)
                if (zz.idx == z.idx && zz.sample == z.sample) {
                    zz.raw = {rr.kl, rr.kh, rr.vl, rr.vh};
                    zz.orig = rr.orig;
                }
            repaint();
            m.model.set_zone_range(z, rr.kl, rr.kh, rr.vl, rr.vh, rr.orig);
        }
        // library items and files dropped on the map
        bool isInterestedInDragSource(const SourceDetails& d) override { return d.description.toString().startsWith("a5k:"); }
        void itemDragEnter(const SourceDetails&) override { drop = true; repaint(); }
        void itemDragExit(const SourceDetails&) override { drop = false; repaint(); }
        void itemDropped(const SourceDetails& d) override
        {
            drop = false;
            repaint();
            if (m.model.programs.empty()) { m.set_status("Read the sampler's memory first.", false); return; }
            const juce::String s = d.description.toString().fromFirstOccurrenceOf("a5k:", false, false);
            const int type = s.upToFirstOccurrenceOf(":", false, false).getIntValue();
            juce::StringArray names;
            names.addLines(s.fromFirstOccurrenceOf(":", false, false));                // (one name per line: the selected ones)
            std::set<std::string> banks_done;                                           // a sample that belongs to a bank goes in as its bank (once)
            for (const auto& n : names) {
                if (n.isEmpty()) continue;
                const std::string b = type == 16 ? m.model.bank_of_sample(n.toStdString()) : std::string();
                if (b.empty()) { m.model.link(m.model.prog, n.toStdString(), type, true); continue; }
                if (!banks_done.insert(b).second) continue;
                if (m.model.in_program(m.model.prog, b, 17)) { m.set_status("Bank " + juce::String(b) + " (with " + n + ") is in this program already.", false); continue; }
                m.model.link(m.model.prog, b, 17, true, "Added bank " + b + ": " + n.toStdString() + " belongs to it, and the sampler links the bank.");
            }
        }
        static bool audio_file(const juce::String& f)
        {
            const juce::String x = juce::File(f).getFileExtension().toLowerCase();
            return x == ".wav" || x == ".wave" || x == ".aif" || x == ".aiff" || x == ".aifc";
        }
        bool isInterestedInFileDrag(const juce::StringArray& files) override { for (auto& f : files) if (audio_file(f)) return true; return false; }
        void fileDragEnter(const juce::StringArray&, int, int) override { drop = true; repaint(); }
        void fileDragExit(const juce::StringArray&) override { drop = false; repaint(); }
        void filesDropped(const juce::StringArray& files, int x, int) override
        {
            drop = false;
            repaint();
            if (m.model.programs.empty()) { m.set_status("Read the sampler's memory first.", false); return; }
            std::vector<juce::File> fs;
            for (auto& f : files) if (audio_file(f)) fs.push_back(juce::File(f));
            if (fs.empty()) { m.set_status("Drop WAV or AIFF files.", false); return; }
            m.model.import_files(fs, m.model.prog, key_at(float(x)));
        }
    };
    MapView map{*this};

    // ---- the keyboard: plays the program (MIDI channel 1 = the basic channel by default) ----
    struct Keys : public juce::Component {
        Impl& m;
        int held = -1;
        explicit Keys(Impl& im) : m(im) { setTitle("Click to play"); }
        static bool black(int k) { const int n = k % 12; return n == 1 || n == 3 || n == 6 || n == 8 || n == 10; }
        void paint(juce::Graphics& g) override
        {
            const float w = float(getWidth()) / 128, h = float(getHeight());
            g.setColour(juce::Colours::white);
            g.fillAll();
            for (int k = 0; k < 128; k++) {
                const float x = float(k) * w;
                if (black(k)) { g.setColour(k == held ? YELLOW : INK); g.fillRect(x, 0.0f, w, h * 0.6f); }
                else {
                    if (k == held) { g.setColour(YELLOW); g.fillRect(x, 0.0f, w, h); }
                    g.setColour(RULE);
                    g.fillRect(x + w - 1, 0.0f, 1.0f, h);
                }
            }
            g.setColour(INK);
            g.drawRect(getLocalBounds().toFloat(), 2);
            g.setColour(juce::Colours::white);
            g.fillRect(2, 0, getWidth() - 4, 0);
        }
        void mouseDown(const juce::MouseEvent& e) override
        {
            held = juce::jlimit(0, 127, int(e.position.x / float(getWidth()) * 128));
            m.proc.play_note(held, true);
            repaint();
        }
        void mouseUp(const juce::MouseEvent&) override
        {
            if (held >= 0) m.proc.play_note(held, false);
            held = -1;
            repaint();
        }
    };
    Keys keys{*this};

    // ---- the rest ----
    juce::TextButton read{"Read memory"}, remove;
    juce::ComboBox size_box;                           // Size: the window's scale, % of the panel's
    juce::ComboBox prog_box;
    juce::String prog_info, zone_name, zone_text;
    std::vector<std::unique_ptr<juce::TextButton>> tab_buttons;
    struct Params : public juce::Component {} params;
    std::vector<std::unique_ptr<juce::Component>> rows;
    struct Content : public juce::Component {
        Impl& m;
        explicit Content(Impl& im) : m(im) {}
        void paint(juce::Graphics& g) override { m.paint_content(g); }
    } content{*this};
    juce::Viewport vp;
    // where things are (content coordinates), set by layout()
    juce::Rectangle<int> r_header, r_status, r_lib_s, r_lib_b, r_hint, r_prog, r_axis, r_zone, r_tabs;
    std::vector<std::pair<juce::Rectangle<int>, juce::String>> tab_groups;
    int x0 = 0, w0 = 0;

    Impl(EditorView& v, Processor& p) : view(v), proc(p), model(p)
    {
        view.setLookAndFeel(&lnf);
        view.addAndMakeVisible(vp);
        vp.setViewedComponent(&content, false);
        vp.setScrollBarsShown(true, false);
        vp.setScrollBarThickness(10);
        read.getProperties().set("primary", true);
        read.onClick = [this] { model.read_all(); };
        for (int p : {75, 90, 100, 110, 125, 150, 175, 200, 250, 300}) size_box.addItem("Size " + juce::String(p) + "%", p);
        size_box.setSelectedId(100, juce::dontSendNotification);
        size_box.setTooltip("The editor's size: a percentage of the panel's scale");
        size_box.onChange = [this] { if (view.on_size && size_box.getSelectedId() > 0) view.on_size(size_box.getSelectedId()); };
        content.addAndMakeVisible(size_box);
        remove.onClick = [this] { remove_selected(); };
        prog_box.onChange = [this] {
            const int id = prog_box.getSelectedId();
            if (id > 0) model.select_program(juce::String(id).paddedLeft('0', 3).toStdString());
        };
        samples_vp.setViewedComponent(&samples, false);
        banks_vp.setViewedComponent(&banks, false);
        for (auto* vv : {&samples_vp, &banks_vp}) { vv->setScrollBarsShown(true, false); vv->setScrollBarThickness(8); }
        for (juce::Component* c : {(juce::Component*)&read, (juce::Component*)&remove, (juce::Component*)&prog_box, (juce::Component*)&samples_vp,
                                   (juce::Component*)&banks_vp, (juce::Component*)&map, (juce::Component*)&keys, (juce::Component*)&params})
            content.addAndMakeVisible(c);
        model.on_change = [this] { render(); };
        model.on_status = [this](const juce::String& t, bool b) { set_status(t, b); };
        for (auto* g : GROUPS) add_tab(g);
        for (auto* g : PTABS) add_tab(g);
        render();
    }
    ~Impl()
    {
        model.on_change = nullptr;
        model.on_status = nullptr;
        view.setLookAndFeel(nullptr);
    }

    void add_tab(const char* name)
    {
        auto b = std::make_unique<juce::TextButton>(name);
        b->setClickingTogglesState(false);
        b->onClick = [this, n = juce::String(name)] { tab = n; render_tabs(); render_params(); };
        content.addAndMakeVisible(*b);
        tab_buttons.push_back(std::move(b));
    }

    void set_status(const juce::String& t, bool b)
    {
        status_text = t;
        busy = b;
        content.repaint(r_status);
    }

    void audition(const std::string& name)
    {
        std::lock_guard<std::recursive_mutex> l(model.m);
        model.sel = {};
        for (const auto& z : model.zones(model.prog))
            if (z.sample == name || z.bank == name) { model.sel = {z.sample, z.idx}; break; }
        render();
    }

    void remove_selected()
    {
        std::string name;
        int type = 16;
        {
            std::lock_guard<std::recursive_mutex> l(model.m);
            const auto* z = current_zone();
            if (!z) return;
            const auto& e = model.programs[model.prog].entries[size_t(z->idx)];
            name = e.name;
            type = e.type;
            model.sel = {};
        }
        model.link(model.prog, name, type, false);
    }

    std::vector<EditorModel::Zone> zone_cache;
    const EditorModel::Zone* current_zone()
    {
        zone_cache = model.zones(model.prog);
        for (const auto& z : zone_cache) if (z.sample == model.sel.sample && z.idx == model.sel.idx) return &z;
        return nullptr;
    }

    // ---- render: everything again from the model ----
    void render()
    {
        std::lock_guard<std::recursive_mutex> l(model.m);
        render_library();
        render_programs();
        map.zs = model.zones(model.prog);
        map.drag_i = -1;
        map.repaint();
        render_zone();
        render_tabs();
        render_params();
    }
    void render_library()
    {
        auto fill = [&](LibList& list, int type) {
            std::set<std::string> names;
            for (const auto& o : model.objects) if (o.type == type) names.insert(o.name);
            list.member.clear();
            std::set<juce::String> kept;                                                // (the selection stays on the same names)
            for (int i : list.sel) if (i < int(list.items.size())) kept.insert(list.items[size_t(i)].first);
            list.items.clear();
            list.sel.clear();
            list.anchor = -1;
            for (const auto& n : names) {
                juce::String note;
                if (type == 17) { auto it = model.banks.find(n); if (it != model.banks.end()) note = juce::String(int(it->second.members.size())) + " samples"; }
                if (type == 16) if (const auto b = model.bank_of_sample(n); !b.empty()) { note = "in " + juce::String(b); list.member.insert(juce::String(n)); }
                list.items.push_back({n, note});
                if (kept.count(juce::String(n))) list.sel.insert(int(list.items.size()) - 1);
            }
            list.repaint();
        };
        fill(samples, 16);
        fill(banks, 17);
    }
    void render_programs()
    {
        prog_box.clear(juce::dontSendNotification);
        for (const auto& [n, p] : model.programs)
            prog_box.addItem(juce::String(n) + (!p.name.empty() ? "  " + juce::String(p.name) : p.empty ? juce::String() : juce::String("  (empty)")),
                             juce::String(n).getIntValue());
        prog_box.setSelectedId(juce::String(model.prog.empty() ? "001" : model.prog).getIntValue(), juce::dontSendNotification);
        auto it = model.programs.find(model.prog);
        prog_info = it != model.programs.end() && !it->second.empty
                        ? juce::String(int(it->second.entries.size())) + (it->second.entries.size() == 1 ? " sample or bank" : " samples and banks")
                        : juce::String();
        content.repaint(r_prog);
    }
    void render_zone()
    {
        const auto* z = current_zone();
        zone_name = z ? juce::String(z->sample) : juce::String();
        zone_text = z ? (z->bank.empty() ? juce::String() : "in bank " + juce::String(z->bank) + ", ") + "keys " + ed::note_name(z->k0) + "–" +
                            ed::note_name(z->k1) + ", velocity " + juce::String(z->v0) + "–" + juce::String(z->v1) + ", root " + ed::note_name(z->orig)
                      : juce::String();
        remove.setButtonText(z && !z->bank.empty() ? "Remove bank from program" : "Remove from program");
        remove.setVisible(z != nullptr);
        layout();
        content.repaint();
    }
    void render_tabs()
    {
        for (auto& b : tab_buttons) {
            const bool on = b->getButtonText() == tab;
            b->getProperties().set("primary", on);
            b->repaint();
        }
    }

    // ---- the parameters of the tab ----
    void add_row(std::unique_ptr<juce::Component> c)
    {
        params.addAndMakeVisible(*c);
        rows.push_back(std::move(c));
    }
    void render_params()
    {
        std::lock_guard<std::recursive_mutex> l(model.m);
        rows.clear();
        if (model.can_undo() || model.can_redo()) {
            const std::string u = model.undo_label(), r = model.redo_label();
            auto ur = std::make_unique<PairRow>(juce::String(u.empty() ? "Nothing to undo" : "Last edit: " + u) + (r.empty() ? juce::String() : juce::String("   (redo: " + r + ")")),
                                                "Undo (Ctrl/Cmd+Z)", !u.empty(), "Redo (Ctrl/Cmd+Shift+Z)", !r.empty());
            ur->on_first = [this] { model.undo(); };
            ur->on_second = [this] { model.redo(); };
            add_row(std::move(ur));
        }
        if (is_ptab(tab)) render_prog_params();
        else render_sample_params();
        layout();
    }
    // copy / paste of the page shown (sample tabs): what belongs to the zone alone stays out (key range, original key, the Wave page)
    void copy_page()
    {
        const auto* z = current_zone();
        if (z && !is_ptab(tab) && model.copy_zone(*z, tab.toStdString())) { set_status("Copied the " + tab + " settings of " + juce::String(z->sample) + ".", false); render_params(); }
    }
    std::unique_ptr<juce::FileChooser> chooser;
    void save_page_dialog()
    {
        const auto* zp = current_zone();
        if (!zp || is_ptab(tab) || !EditorModel::group_copyable(tab.toStdString())) return;
        const EditorModel::Zone z = *zp;
        const std::string group = tab.toStdString();
        chooser = std::make_unique<juce::FileChooser>("Save the " + tab + " page", juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile(juce::String(z.sample) + " " + tab + ".txt"), "*.txt");
        chooser->launchAsync(juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting, [this, z, group](const juce::FileChooser& fc) {
            const auto f = fc.getResult();
            if (f == juce::File()) return;
            std::string err;
            if (model.save_page_file(z, group, f, err)) set_status("The " + juce::String(group) + " page of " + juce::String(z.sample) + " is in " + f.getFileName() + ".", false);
            else set_status(juce::String(err), false);
        });
    }
    void load_page_dialog()
    {
        const auto* zp = current_zone();
        if (!zp) return;
        const EditorModel::Zone z = *zp;
        chooser = std::make_unique<juce::FileChooser>("Load a page of settings", juce::File::getSpecialLocation(juce::File::userDocumentsDirectory), "*.txt");
        chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [this, z](const juce::FileChooser& fc) {
            const auto f = fc.getResult();
            if (f == juce::File()) return;
            std::string err;
            const std::string group = model.load_page_file(f, err);
            if (group.empty()) { set_status(juce::String(err), false); return; }
            model.paste_zone(z, group);
        });
    }
    void export_dialog(const std::string& sample)
    {
        chooser = std::make_unique<juce::FileChooser>("Save the sample as a WAV file", juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile(juce::String(sample) + ".wav"), "*.wav");
        chooser->launchAsync(juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting, [this, sample](const juce::FileChooser& fc) {
            const auto f = fc.getResult();
            if (f != juce::File()) model.export_sample(sample, f.withFileExtension("wav"));
        });
    }
    void paste_page()
    {
        const auto* z = current_zone();
        if (z && !is_ptab(tab) && model.can_paste(tab.toStdString())) model.paste_zone(*z, tab.toStdString());
    }
    void render_sample_params()
    {
        const auto* zp = current_zone();
        if (!zp) { add_row(std::make_unique<TextRow>("Select a sample on the map to edit it.", true)); return; }
        const EditorModel::Zone z = *zp;
        if (tab == "In this program") {
            const auto& e = model.programs[model.prog].entries[size_t(z.idx)];
            const std::string pn = model.prog;
            for (const auto& p : ed::easy_params()) {
                const int raw = e.ee[size_t(p.off)], v = p.min < 0 && raw > 127 ? raw - 256 : raw;
                auto row = std::make_unique<ParamRow>(p.label, v, p.min, p.max, p.note != 0, ed::easy_show(p), false);
                row->on_set = [this, pn, idx = z.idx, p](int nv) { model.set_easy(pn, idx, p, nv); };
                add_row(std::move(row));
            }
            return;
        }
        auto sit = model.samples.find(z.sample);
        if (sit == model.samples.end()) return;
        const EditorModel::Bank* b = nullptr;
        if (!z.bank.empty()) { auto bit = model.banks.find(z.bank); if (bit != model.banks.end()) b = &bit->second; }
        if (tab == "Mapping") {
            auto nm = std::make_unique<NameRow>("Sample name (up to 16 characters); programs and banks that use the sample keep it",
                                                juce::String(z.sample), 16, "Rename sample");
            nm->on_run = [this, from = z.sample](const juce::String& t) { model.rename_sample(from, t.toStdString()); };
            add_row(std::move(nm));
            if (!z.bank.empty()) {
                auto tk = std::make_unique<ActionRow>("This sample is a member of the bank " + juce::String(z.bank) + ": taken out, it is a sample of its own; the bank keeps the others",
                                                      "Take out of bank");
                tk->on_run = [this, bank = z.bank, from = z.sample] { model.remove_from_bank(bank, from); };
                add_row(std::move(tk));
                // the picker: a sample that is in no bank goes into this one (at the end of its list)
                static int pick = 0;
                pick = 0;
                const auto free = model.samples_in_no_bank();
                if (free.empty()) {
                    add_row(std::make_unique<TextRow>("Every sample in the sampler's memory is in a bank already: take one out of its bank to put it into " + juce::String(z.bank) + ".", true));
                } else {
                    juce::StringArray names;
                    for (const auto& f : free) names.add(juce::String(f));
                    auto ad = std::make_unique<ToolRow>("Put another sample into the bank " + juce::String(z.bank) + " (these are in no bank; a sample can be in one bank only)",
                                                        names, pick, juce::StringArray{}, pick, "Add to bank");
                    ad->on_run = [this, bank = z.bank, free](int i, int) { if (i >= 0 && i < int(free.size())) model.add_to_bank(bank, free[size_t(i)]); };
                    add_row(std::move(ad));
                }
            }
        }
        if (tab == "Wave") {
            // the wave, read from the sampler the first time the tab is shown (a sample in a bank too: its points are the bank's where the bank sets them)
            const int ws = model.wave_state(z.sample);
            if (ws == 0) model.load_wave(z.sample);
            if (ws == 3) {
                auto rd = std::make_unique<ActionRow>("The wave could not be read; the numbers below still work.", "Read the wave again");
                rd->on_run = [this, name = z.sample] { model.load_wave(name, true); render_params(); };
                add_row(std::move(rd));
            } else {
                static std::map<std::string, WaveView::Range> ranges;
                static bool snap = true;
                auto find = [&](int p2) -> const SampleParam& { for (const auto& q : ed::sample_params()) if (q.p2 == p2 && q.sub < 0) return q; return ed::sample_params().front(); };
                auto cur = [&](int p2) { int v = 0; model.current_param(z, find(p2), v); return v; };
                int64_t pts[4] = {cur(13), cur(16), cur(18), cur(15)};
                auto wv = std::make_unique<WaveView>(model, z.sample, pts, cur(12) != 0, model.sample_rate_of(z.sample), ranges[z.sample], snap);
                wv->on_set = [this, z, find](int which, int64_t v) {
                    static const int p2s[4] = {13, 16, 18, 15};
                    model.set_param(z, find(p2s[which]), int(v));
                };
                add_row(std::move(wv));
            }
            auto ex = std::make_unique<ActionRow>("Save the sample as a WAV file (its sampling rate, original key and loop go with it)", "Save as WAV");
            ex->on_run = [this, name = z.sample] { export_dialog(name); };
            add_row(std::move(ex));
        }
        if (tab == "Wave" && z.bank.empty()) {
            static int trim_mode = 3, tempo = 0, remix_var = 0, remix_slices = 0;
            juce::StringArray tempos{"Tempo: find it"};
            for (int b = 60; b <= 200; b++) tempos.add(juce::String(b) + " BPM");
            auto trim = std::make_unique<ToolRow>("Auto trim & loop: reads the wave from the sampler, trims the silence and sets the loop (the tempo is for bars)",
                                                  juce::StringArray{"Trim the silence only", "Trim and loop the whole (phrases)", "Trim and find a sustain loop (tones)",
                                                                    "Trim and loop whole bars (beats)"},
                                                  trim_mode, tempos, tempo, "Auto trim & loop");
            trim->on_run = [this, z](int mode, int t) { model.auto_trim_loop(z, mode, t > 0 ? 59 + t : 0); };
            add_row(std::move(trim));
            auto rmx = std::make_unique<ToolRow>("Loop remix: the loop cut into slices in a new order, some of them changed, as a new sample in place of this one",
                                                 juce::StringArray{"Normal1", "Normal2", "Reverse1", "Reverse2", "Break", "LoFi", "Pitch", "Gate"}, remix_var,
                                                 juce::StringArray{"8 slices", "16 slices"}, remix_slices, "Remix to a new sample");
            rmx->on_run = [this, z](int var, int sl) { model.loop_remix(z, var, sl == 1 ? 16 : 8); };
            add_row(std::move(rmx));
        }
        if (EditorModel::group_copyable(tab.toStdString())) {
            const std::string g = tab.toStdString();
            const bool can = model.can_paste(g);
            auto cp = std::make_unique<PairRow>(can ? "Settings copied from " + juce::String(model.clip_from()) + " are ready for the " + tab + " page; the key range and original key stay as they are"
                                                    : "Copy this page's settings to put them on another sample (the key range and original key stay as they are)",
                                                "Copy this page (Ctrl/Cmd+C)", true, "Paste on this sample (Ctrl/Cmd+V)", can);
            cp->on_first = [this] { copy_page(); };
            cp->on_second = [this] { paste_page(); };
            add_row(std::move(cp));
            auto fr = std::make_unique<PairRow>("Keep this page in a file, or put a page from a file on this sample", "Save this page to a file", true, "Load a page from a file", true);
            fr->on_first = [this] { save_page_dialog(); };
            fr->on_second = [this] { load_page_dialog(); };
            add_row(std::move(fr));
        }
        for (const auto& p : ed::sample_params()) {
            if (tab != p.group) continue;
            const bool from_bank = b && model.bank_enabled(b, p.p2);
            const int v = EditorModel::read_param(p, from_bank ? b->block : sit->second.block);
            auto row = std::make_unique<ParamRow>(p.label, v, p.min, p.max, p.note != 0, ed::sample_show(p), from_bank);
            row->on_set = [this, z, p](int nv) { model.set_param(z, p, nv); };
            add_row(std::move(row));
        }
    }
    void render_prog_params()
    {
        auto pit = model.programs.find(model.prog);
        if (pit == model.programs.end()) { add_row(std::make_unique<TextRow>("Read the sampler's memory, then pick a program.", true)); return; }
        auto it = model.pparams.find(model.prog);
        if (it == model.pparams.end()) {
            add_row(std::make_unique<TextRow>("Reading program " + juce::String(model.prog) + "'s settings…", true));
            model.read_program_params(model.prog);
            return;
        }
        const auto& pp = it->second;
        const bool a5 = model.a5000();
        std::vector<int> fx_types;
        for (int e = 0; e < model.nfx(); e++) { auto f = pp.v.find(EditorModel::pkey({1, 21, e, 4, 0, 0})); fx_types.push_back(f != pp.v.end() ? f->second : 0); }
        const std::string pn = model.prog;
        auto value = [&](const std::vector<int>& P) -> std::optional<int> { auto f = pp.v.find(EditorModel::pkey(P)); if (f == pp.v.end()) return {}; return f->second; };
        if (tab == "Effects") {
            for (int e = 0; e < model.nfx(); e++) {
                auto on = value({1, 21, e, 0, 0, 0});
                auto head = std::make_unique<FxHead>(e, fx_types[size_t(e)], on.value_or(0) != 0);
                auto* hp = head.get();
                head->box.onChange = [this, pn, e, hp] { model.set_fx_type(pn, e, hp->box.getSelectedId() - 1); };
                head->getProperties().set("full", true);
                head->getProperties().set("fxbox", true);
                add_row(std::move(head));
                for (const auto& c : ed::fx_common()) {
                    const std::vector<int> P = {1, 21, e, c.p4, 0, 0};
                    auto row = std::make_unique<ParamRow>(c.label, value(P), c.min, c.max, false, ed::fx_common_show(c), false);
                    row->on_set = [this, pn, P, p4 = c.p4, hp](int nv) { model.set_prog_param(pn, P, nv, 1); if (p4 == 0) hp->set_on(nv != 0); };
                    add_row(std::move(row));
                }
                const FxTypeDef& t = ed::fx_type(fx_types[size_t(e)]);
                for (int k = 0; k < t.count; k++) {
                    const auto& q = ed::fx_param(t, k);
                    std::optional<int> v;
                    if (e < int(pp.fx.size()) && k < int(pp.fx[size_t(e)].size()) && pp.fx_have[size_t(e)][size_t(k)]) v = pp.fx[size_t(e)][size_t(k)];
                    auto row = std::make_unique<ParamRow>(q.name, v, q.min, q.max, false, ed::fx_show(q.name, q.min, q.max), false);
                    row->on_set = [this, pn, e, k](int nv) { model.set_fx_param(pn, e, k, nv); };
                    add_row(std::move(row));
                }
            }
            return;
        }
        if (tab == "Program") {
            auto nm = std::make_unique<NameRow>("Program name (up to 8 characters)", juce::String(pit->second.name), 8, "Rename program");
            nm->on_run = [this, pn](const juce::String& t) { model.rename_program(pn, t.toStdString()); };
            add_row(std::move(nm));
        }
        if (tab == "MIDI") {
            auto n = std::make_unique<TextRow>("Per MIDI channel: whether the program resets controllers, and whether note-ons toggle notes on and off.", false);
            n->getProperties().set("full", true);
            add_row(std::move(n));
        }
        for (const auto& q : ed::prog_params()) {
            if (tab != q.tab || (q.a5000 && !a5)) continue;
            const std::vector<int> P = {1, q.p2, q.p3, q.p4, 0, 0};
            const int max = q.pfunc ? (a5 ? 128 : 71) : q.max;
            auto row = std::make_unique<ParamRow>(q.label, value(P), q.min, max, false, ed::prog_show(q, fx_types), false);
            row->on_set = [this, pn, P](int nv) { model.set_prog_param(pn, P, nv, 1); };
            add_row(std::move(row));
        }
    }

    // ---- layout (logical pixels; the page's editor at most 1600 wide, centred) ----
    void layout()
    {
        const int W = std::max(600, vp.getWidth() - vp.getScrollBarThickness());
        w0 = std::min(W, MAX_W) - 2 * PAD_X;
        x0 = (W - std::min(W, MAX_W)) / 2 + PAD_X;
        int y = 6 + PAD_T;
        r_header = {x0, y, w0, 40};
        read.setBounds(x0 + w0 - 140, y + 4, 140, 34);
        size_box.setBounds(x0 + w0 - 140 - 12 - 130, y + 4, 130, 34);
        r_status = {x0 + 420, y, w0 - 420 - 150 - 142, 42};
        y += 40 + 10;
        // the library
        const int top = y;
        auto list_h = [](const LibList& l) { return 2 + std::max(48, std::min(260, int(l.items.size()) * LibList::RH)); };
        r_lib_s = {x0, y, LIB_W, 28};
        y += 32;
        samples.setSize(LIB_W - 8, 2 + std::max(48, int(samples.items.size()) * LibList::RH));
        samples_vp.setBounds(x0, y, LIB_W, list_h(samples));
        y += list_h(samples) + 12;
        r_lib_b = {x0, y, LIB_W, 28};
        y += 32;
        banks.setSize(LIB_W - 8, 2 + std::max(48, int(banks.items.size()) * LibList::RH));
        banks_vp.setBounds(x0, y, LIB_W, list_h(banks));
        y += list_h(banks) + 8;
        r_hint = {x0, y, LIB_W, 60};
        const int lib_bottom = y + 60;
        // the main column
        const int mx = x0 + LIB_W + GAP, mw = w0 - LIB_W - GAP;
        y = top;
        r_prog = {mx, y, mw, 36};
        prog_box.setBounds(mx + 104, y + 2, std::min(300, mw - 104), 32);
        y += 36 + 6;
        map.setBounds(mx, y, mw, MAP_H);
        y += MAP_H;
        keys.setBounds(mx, y - 2, mw, KEYS_H + 2);
        y += KEYS_H;
        r_axis = {mx, y + 4, mw, 16};
        y += 22 + 8;
        r_zone = {mx, y, mw, 34};
        if (remove.isVisible()) {
            const int nw = (display(24)).getStringWidth(zone_name.toUpperCase()) + 16;
            const int tw = (body(14)).getStringWidth(zone_text) + 16;
            const int bw = remove.getButtonText().length() > 22 ? 230 : 190;
            remove.setBounds(std::min(mx + nw + tw, mx + mw - bw), y + 2, bw, 32);
        }
        y += 34 + 14;
        // tabs: Sample [groups], Whole program [groups]
        r_tabs = {mx, y, mw, 0};
        tab_groups.clear();
        int tx = mx, ty = y;
        const int th = 36;
        size_t bi = 0;
        auto group = [&](const char* title, int n, bool p) {
            const int gw = (display(15)).getStringWidth(juce::String(title).toUpperCase()) + (p ? 22 : 12);
            if (tx + gw > mx + mw) { tx = mx; ty += th; }
            tab_groups.push_back({{tx, ty, gw, th}, title});
            tx += gw;
            for (int i = 0; i < n; i++, bi++) {
                auto& b = *tab_buttons[bi];
                const int bw = (body(14, true)).getStringWidth(b.getButtonText()) + 32;
                if (tx + bw > mx + mw) { tx = mx; ty += th; }
                b.setBounds(tx, ty, bw, th);
                tx += bw;
            }
        };
        group("Sample", int(std::size(GROUPS)), false);
        tx = mx; ty += th;
        group("Whole program", int(std::size(PTABS)), true);
        ty += th;
        r_tabs = {mx, y, mw, ty - y};
        y = ty + 10;
        // the parameters: a grid of rows, columns at least 230 wide
        const int cols = std::max(1, (mw + GAP) / (COL_MIN + GAP)), cw = (mw - GAP * (cols - 1)) / cols;
        int py = 0, col = 0, row_h = 0;
        auto end_row = [&] { if (col) { py += row_h + 2; col = 0; row_h = 0; } };
        for (auto& c : rows) {
            const bool full = c->getProperties()["full"] || dynamic_cast<TextRow*>(c.get());
            if (full) {
                end_row();
                if (c->getProperties()["fxbox"]) py += py ? 24 : 0;
                const int h = c->getProperties().contains("h") ? int(c->getProperties()["h"])
                            : dynamic_cast<FxHead*>(c.get()) ? 46 : dynamic_cast<TextRow*>(c.get()) && static_cast<TextRow*>(c.get())->empty_ ? 120 : 26;
                c->setBounds(0, py, mw, h);
                py += h + 4;
                continue;
            }
            auto* pr = static_cast<ParamRow*>(c.get());
            const int h = pr->preferred_height();
            c->setBounds(col * (cw + GAP), py, cw, h);
            row_h = std::max(row_h, h);
            if (++col == cols) end_row();
        }
        end_row();
        params.setBounds(mx, y, mw, py + 8);
        const int main_bottom = y + py + 8;
        content.setSize(W, std::max(lib_bottom, main_bottom) + 12);
    }

    void paint_content(juce::Graphics& g)
    {
        g.fillAll(PAPER);
        g.setColour(INK);
        g.fillRect(x0 - PAD_X, 0, w0 + 2 * PAD_X, 6);
        // header: the three marks and the title
        const int hy = r_header.getY();
        g.setColour(RED);
        g.fillEllipse(float(x0), float(hy + 13), 14, 14);
        g.setColour(BLUE);
        g.fillRect(x0 + 19, hy + 13, 14, 14);
        juce::Path tri;
        tri.addTriangle(float(x0 + 38), float(hy + 27), float(x0 + 54), float(hy + 27), float(x0 + 46), float(hy + 13));
        g.setColour(YELLOW);
        g.fillPath(tri);
        g.setColour(INK);
        g.setFont(display(34));
        g.drawText("PROGRAMS AND SAMPLES", x0 + 68, hy, 420, 40, juce::Justification::centredLeft);
        // status
        g.setFont(body(14));
        const auto sr = r_status;
        if (busy) {
            g.setColour(RED.withAlpha(pulse % 2 ? 0.25f : 1.0f));
            const int tw = (body(14)).getStringWidth(status_text);
            g.fillEllipse(float(sr.getRight() - tw - 18), float(sr.getCentreY() - 4), 9, 9);
        }
        g.setColour(MUTE);
        g.drawFittedText(status_text, sr.withTrimmedRight(4), juce::Justification::centredRight, 2);
        // the library's headings and hint
        auto h3 = [&](juce::Rectangle<int> r, const char* t, juce::Colour c) {
            g.setColour(c);
            g.fillRect(r.getX(), r.getCentreY() - 5, 10, 10);
            g.setColour(INK);
            g.setFont(display(20));
            g.drawText(t, r.withTrimmedLeft(18), juce::Justification::centredLeft);
        };
        h3(r_lib_s, "SAMPLES", BLUE);
        h3(r_lib_b, "SAMPLE BANKS", YELLOW);
        g.setColour(MUTE);
        g.setFont(body(13));
        g.drawFittedText("Drag a sample or a bank onto the keyboard map to put it in the program; click to select, ctrl / cmd or shift-click for several. Drop WAV or AIFF files there to bring them in.", r_hint,
                         juce::Justification::topLeft, 4);
        // the program line
        g.setColour(INK);
        g.setFont(display(20));
        g.drawText("PROGRAM", r_prog.withWidth(100), juce::Justification::centredLeft);
        g.setColour(MUTE);
        g.setFont(body(14));
        g.drawText(prog_info, r_prog.withTrimmedLeft(104 + std::min(300, r_prog.getWidth() - 104) + 10), juce::Justification::centredLeft);
        // the axis under the keys
        g.setFont(body(12));
        g.drawText("C-2", r_axis, juce::Justification::centredLeft);
        g.drawText("velocity up, keys across", r_axis, juce::Justification::centred);
        g.drawText("G8", r_axis, juce::Justification::centredRight);
        // the zone
        if (zone_name.isNotEmpty()) {
            g.setColour(INK);
            g.setFont(display(24));
            const int nw = (display(24)).getStringWidth(zone_name.toUpperCase());
            g.drawText(zone_name.toUpperCase(), r_zone.withWidth(nw + 4), juce::Justification::centredLeft);
            g.setFont(body(14));
            g.drawText(zone_text, r_zone.withTrimmedLeft(nw + 16), juce::Justification::centredLeft, true);
        }
        // tabs: the group titles and the rule under them
        for (const auto& [r, t] : tab_groups) {
            const bool p = t == "Whole program";
            if (p) { g.setColour(RED); g.fillRect(r.getX(), r.getY(), 6, r.getHeight()); }
            g.setColour(MUTE);
            g.setFont(display(15));
            g.drawText(t.toUpperCase(), r.withTrimmedLeft(p ? 12 : 0), juce::Justification::centredLeft);
        }
        g.setColour(INK);
        g.fillRect(r_tabs.getX(), r_tabs.getBottom(), r_tabs.getWidth(), 2);
        // the effects' boxes: a rule above each but the first
        for (auto& c : rows)
            if (c->getProperties()["fxbox"] && c->getY() > 0) g.fillRect(params.getX(), params.getY() + c->getY() - 14, params.getWidth(), 2);
    }
};

EditorView::EditorView(Processor& p) : m_(std::make_unique<Impl>(*this, p))
{
    setWantsKeyboardFocus(true);
    // the busy dot pulses
    struct Pulse : juce::Timer {
        Impl& m;
        explicit Pulse(Impl& im) : m(im) { startTimer(500); }
        void timerCallback() override { if (m.busy) { m.pulse++; m.content.repaint(m.r_status); } }
    };
    static_assert(sizeof(Pulse) > 0);
    pulse_ = std::make_unique<Pulse>(*m_);
}

EditorView::~EditorView() { pulse_.reset(); m_.reset(); }

void EditorView::paint(juce::Graphics& g) { g.fillAll(PAPER); }

void EditorView::set_size_pct(int pct) { m_->size_box.setSelectedId(pct, juce::dontSendNotification); }

void EditorView::resized()
{
    m_->vp.setBounds(getLocalBounds());
    m_->layout();
}

bool EditorView::keyPressed(const juce::KeyPress& k)
{
    const auto mods = k.getModifiers();
    if (mods.isCommandDown() || mods.isCtrlDown()) {
        const int c = k.getKeyCode();
        if (c == 'Z' || c == 'z') { if (mods.isShiftDown()) m_->model.redo(); else m_->model.undo(); return true; }
        if (c == 'Y' || c == 'y') { m_->model.redo(); return true; }
        if (c == 'C' || c == 'c') { m_->copy_page(); return true; }
        if (c == 'V' || c == 'v') { m_->paste_page(); return true; }
    }
    if ((k.getKeyCode() == juce::KeyPress::deleteKey || k.getKeyCode() == juce::KeyPress::backspaceKey) && !m_->model.sel.sample.empty()) {
        m_->remove_selected();
        return true;
    }
    return false;
}

}  // namespace aseries
