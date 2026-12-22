#include "PanelView.h"

#include "LcdLook.h"

#include <lunasvg.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>

#include "BinaryData.h"
#include "PluginProcessor.h"

namespace aseries {

namespace {
// ---- where things are on the artwork (its own units: the page's constants)
struct RectU { float x, y, w, h; };
struct Key { int code; bool round; RectU r; float cx, cy, rad; float lx, ly, lr; };   // lx/ly/lr: the LED
const float F_X[6] = {449.32f, 477.19f, 505.38f, 533.41f, 561.6f, 589.87f};
const float LEDX[6] = {450.21f, 478.08f, 506.43f, 534.14f, 562.33f, 590.45f};
const float MODE_CY[5] = {183.29f, 197.98f, 212.58f, 227.18f, 241.95f};
const float ENC_CX[5] = {183.88f, 233.48f, 283.23f, 332.94f, 382.82f};
constexpr float ENC_CY = 251.82f, ENC_KS = 39.3f;
constexpr RectU LCD{178.95f, 171.87f, 222.56f, 57.19f};
constexpr RectU ROCKER{626.88f, 173.4f, 25.51f, 34.44f};
constexpr RectU SETKEY{126.23f, 253.45f, 18.37f, 12.11f};
constexpr RectU FB{521.39f, 220.71f, 131.13f, 50.69f};
constexpr float FBK_W = 18.4f, FBK_H = 8.6f, FBK_GAP = 2.4f;
constexpr RectU LCD2{FB.x + FBK_GAP, FB.y + FBK_GAP, FB.w - FBK_W - 3 * FBK_GAP, FB.h - 2 * FBK_GAP};
struct Pot { float cx, cy; const char* svg; int size; };
std::vector<Key> keys()
{
    std::vector<Key> k;
    for (int i = 0; i < 6; i++) k.push_back({i, false, {F_X[i], 174.04f, 18.37f, 12.12f}, 0, 0, 0, LEDX[i], 169.58f, 2.4f});
    const float cx[3] = {449.32f, 472.3f, 495.27f}, lx[3] = {450.21f, 473.19f, 496.17f};
    for (int i = 0; i < 3; i++) k.push_back({6 + i, false, {cx[i], 253.56f, 18.37f, 12.12f}, 0, 0, 0, lx[i], 248.88f, 2.4f});
    for (int i = 0; i < 5; i++) k.push_back({9 + i, true, {}, 429.17f, MODE_CY[i], 5.0f, 429.17f, MODE_CY[i], 2.26f});
    return k;
}
// the LCDs' colours (the page's defaults: main LCD contrast .5 hue 0; the browser display inverted)
constexpr int LCD_W = 320, LCD_H = 80;
constexpr float LCD_LINE = 1.0f / 8;

juce::Image to_image(const lunasvg::Bitmap& bm)
{
    juce::Image img(juce::Image::ARGB, bm.width(), bm.height(), true, juce::SoftwareImageType());
    juce::Image::BitmapData bd(img, juce::Image::BitmapData::writeOnly);
    for (int y = 0; y < bm.height(); ++y) std::memcpy(bd.getLinePointer(y), bm.data() + size_t(y) * size_t(bm.stride()), size_t(bm.width()) * 4);
    return img;
}

// the coverage of one output pixel by the LCD's dots along an axis (the page's lcdAxis)
struct Axis { std::vector<std::vector<int>> idx; std::vector<std::vector<float>> w; };
Axis lcd_axis(int px, int dots)
{
    Axis a;
    const float s = float(dots) / float(px), inner = 1 - LCD_LINE;
    for (int p = 0; p < px; p++) {
        const float lo = p * s, hi = lo + s;
        std::vector<int> i;
        std::vector<float> v;
        for (int d = int(std::floor(lo)); d < std::min(dots, int(std::ceil(hi))); d++) {
            const float len = std::min(hi, d + inner) - std::max(lo, float(d));
            if (len > 0) { i.push_back(d); v.push_back(len / s); }
        }
        a.idx.push_back(std::move(i));
        a.w.push_back(std::move(v));
    }
    return a;
}
}  // namespace

struct PanelView::Impl {
    look::Colours lc = look::lcd({}), fc = look::browser({50, 100, true});   // the displays' colours (Settings)
    uint32_t look_seen = ~0u;
    int learn_seen = -1;                                // the encoder in MIDI learn that was last drawn
    Processor& proc;
    PanelView& view;
    std::unique_ptr<lunasvg::Document> art;
    std::unique_ptr<lunasvg::Document> pot_doc[2];
    juce::Image base, pot_img[2], strip;
    juce::Rectangle<int> pot_box[2];                   // where the pot images sit (physical pixels)
    float s = 1;                                       // (logical) pixels per artwork unit
    int lw = 0, lh = 0;                                // the component's size (logical pixels)
    // The pictures are drawn at the screen's own resolution, as RS7007's panel is: logical size x the physical pixel scale
    // (1.5 at 150 % display scaling, 2 at 200 %), and drawn back into the logical size, so nothing is stretched.
    float ps = 0;                                      // the scale the pictures were made at (0: none yet)
    float want_ps = 1;
    int want_w = 0;
    juce::int64 want_since = 0;                        // a size wanted since (while resizing: the old pictures, stretched)
    std::vector<Key> ks = keys();
    PanelOut out;
    uint32_t lcd_seq = ~0u;
    juce::Image lcd_img;
    Axis ax, ay;
    std::array<bool, 14> down{};                        // keys held by the mouse
    int fb_down = -1;                                   // a browser key held
    bool set_down = false, rocker_down = false;
    float enc_ang[5] = {};
    // dragging
    static constexpr float kDragThresholdPx = 3.0f;
    static constexpr float kEncStepPx = 8.0f;
    enum class Drag { None, Key, Enc, Pot, FbKey, SetKey, Rocker, List } drag = Drag::None;
    int drag_i = -1;
    juce::Point<float> drag_start{};
    float drag_y = 0, drag_acc = 0;
    bool dragged = false;
    juce::String status;                                // the processor's status text (not running)
    juce::String note;                                  // the browser footer's message
    juce::int64 note_t = 0;
    Processor::Status st = Processor::Status::Idle;

    // ---- the file browser display
    enum class View { Files, Drives } fb_view = View::Files;
    struct Item {
        juce::String label;
        juce::File file;
        enum Act { File, Dir, Up, Recent, Choose, Eject, Unmount0, Unmount4, Info, Backup, WriteBack } act = File;
        juce::String tag;                              // FD ZIP CD HD WAV AIF FILE DIR; DRIVES: FD HD0 HD1 CD4 ...
    };
    juce::File fold_dir;                               // FILES: where it is (within the library folder)
    bool in_recent = false;                            // FILES: in RECENT (the Floppy Manager's floppies from anywhere)
    juce::String fold_focus;                           // the folder just left, the cursor's place in its parent
    std::map<juce::String, std::pair<juce::int64, std::pair<juce::String, juce::uint32>>> plans;   // FILES: SELECT's plan per file
    std::vector<Item> items;
    int cur = 0, top = 0;
    juce::int64 list_t = 0;
    juce::String list_dir;
    juce::int64 repeat_at = 0;                          // the up / down keys repeat while held

    juce::String lib_dir_seen;                         // the library folder the list was made with
    juce::StringArray lib_seen;                        // the floppy library the list was made with
    juce::String shown_note;                           // last processor note already shown in the footer
    int art_model = -1;                                // the artwork shown: 1 the A5005 (black), 0 the A4004 (blue)

    Impl(Processor& p, PanelView& v) : proc(p), view(v)
    {
        pot_doc[0] = lunasvg::Document::loadFromData(BinaryData::pot_master_svg, size_t(BinaryData::pot_master_svgSize));
        pot_doc[1] = lunasvg::Document::loadFromData(BinaryData::pot_rec_svg, size_t(BinaryData::pot_rec_svgSize));
        load_art(proc.active_a5000());
        lib_dir_seen = proc.settings().library;
    }
    // Settings' Select A4004 / A5005: the A5000 shows the A5005 panel, the A4000 the A4004's (tools/capture_plugin_art.js)
    void load_art(bool a5)
    {
        art_model = a5 ? 1 : 0;
        art = a5 ? lunasvg::Document::loadFromData(BinaryData::panel_svg, size_t(BinaryData::panel_svgSize))
                 : lunasvg::Document::loadFromData(BinaryData::panel_a4004_svg, size_t(BinaryData::panel_a4004_svgSize));
        strip = a5 ? juce::ImageFileFormat::loadFrom(BinaryData::knob_strip_png, size_t(BinaryData::knob_strip_pngSize))
                   : juce::ImageFileFormat::loadFrom(BinaryData::knob_strip_a4004_png, size_t(BinaryData::knob_strip_a4004_pngSize));
        base = {};                                     // (made again at the next paint)
    }

    juce::Point<float> px(float x, float y) const { return {(x - kVbX) * s, (y - kVbY) * s}; }
    juce::Rectangle<float> rect(const RectU& r) const { return {(r.x - kVbX) * s, (r.y - kVbY) * s, r.w * s, r.h * s}; }
    juce::Point<float> unit(juce::Point<float> p) const { return {p.x / s + kVbX, p.y / s + kVbY}; }

    void layout(int w, int h)
    {
        if (w <= 0 || h <= 0) return;
        lw = w;
        lh = h;
        s = float(w) / kVbW;
    }

    // the LCD's place in physical pixels
    juce::Rectangle<int> lcd_px() const { return (rect(LCD) * ps).toNearestInt(); }

    // the pictures, at physical scale k
    void raster(float k)
    {
        ps = k;
        const float sp = s * k;                        // physical pixels per artwork unit
        if (art) {
            lunasvg::Bitmap bm(std::max(1, int(std::lround(lw * k))), std::max(1, int(std::lround(lh * k))));
            bm.clear(0);
            art->render(bm, lunasvg::Matrix(sp, 0, 0, sp, 0, 0));   // (the document maps its viewBox itself)
            base = to_image(bm);
        }
        // the volume knobs, each drawn once unturned and turned when painted
        const float cx[2] = {135.20f, 135.31f}, cy[2] = {199.71f, 231.71f};
        for (int i = 0; i < 2; i++) {
            if (!pot_doc[i]) continue;
            const int half = int(std::ceil(11 * sp));
            const auto c = px(cx[i], cy[i]) * k;
            pot_box[i] = {int(std::round(c.x)) - half, int(std::round(c.y)) - half, 2 * half, 2 * half};
            lunasvg::Bitmap bm(2 * half, 2 * half);
            bm.clear(0);
            pot_doc[i]->render(bm, lunasvg::Matrix(sp, 0, 0, sp, -float(pot_box[i].getX()), -float(pot_box[i].getY())));
            pot_img[i] = to_image(bm);
        }
        const auto lr = lcd_px();
        ax = lcd_axis(std::max(1, lr.getWidth()), LCD_W);
        ay = lcd_axis(std::max(1, lr.getHeight()), LCD_H);
        lcd_img = {};
        render_lcd();
    }

    // made again for a new size or scale: at once the first time, else once the size has held for 120 ms (a resize drag)
    bool raster_due(float k)
    {
        const int pw = int(std::lround(lw * k));
        if (base.isValid() && ps == k && base.getWidth() == pw) return false;
        if (pw != want_w || k != want_ps) { want_w = pw; want_ps = k; want_since = juce::Time::currentTimeMillis(); }
        return !base.isValid() || juce::Time::currentTimeMillis() - want_since >= 120;
    }

    // the pictures are from another size (resizing): painted again until they are made anew
    bool stale() const { return base.isValid() && base.getWidth() != int(std::lround(lw * want_ps)); }

    void render_lcd()
    {
        if (ps <= 0) return;
        const auto lr = lcd_px();
        const int W = lr.getWidth(), H = lr.getHeight();
        if (W <= 0 || H <= 0 || int(ax.idx.size()) != W || int(ay.idx.size()) != H) return;
        if (!lcd_img.isValid() || lcd_img.getWidth() != W || lcd_img.getHeight() != H) lcd_img = juce::Image(juce::Image::ARGB, W, H, false, juce::SoftwareImageType());   // (32-bit software: a 24-bit native image came out sheared on macOS 27)
        juce::Image::BitmapData bd(lcd_img, juce::Image::BitmapData::writeOnly);
        const bool on = st == Processor::Status::Running || st == Processor::Status::Booting;
        for (int y = 0; y < H; y++) {
            uint8_t* row = bd.getLinePointer(y);
            for (int x = 0; x < W; x++) {
                float lit = 0, dark = 0;
                for (size_t j = 0; j < ay.idx[size_t(y)].size(); j++) {
                    const int r = ay.idx[size_t(y)][j] * LCD_W;
                    const float wy = ay.w[size_t(y)][j];
                    for (size_t i = 0; i < ax.idx[size_t(x)].size(); i++) {
                        const float a = wy * ax.w[size_t(x)][i];
                        if (on && out.lcd[size_t(r + ax.idx[size_t(x)][i])]) lit += a; else dark += a;
                    }
                }
                const float g = std::max(0.0f, 1 - lit - dark);
                auto ch = [&](uint8_t f, uint8_t b, uint8_t gp) { return uint8_t(std::lround(f * lit + b * dark + gp * g)); };
                uint8_t* d = row + x * bd.pixelStride;
                d[0] = ch(lc.fg.getBlue(), lc.bg.getBlue(), lc.gap.getBlue());
                d[1] = ch(lc.fg.getGreen(), lc.bg.getGreen(), lc.gap.getGreen());
                d[2] = ch(lc.fg.getRed(), lc.bg.getRed(), lc.gap.getRed());
                d[3] = 255;
            }
        }
    }

    // ---- the file browser: FILES (the library folder, its subfolders, everything the sampler can load) and DRIVES (what is in the
    // floppy drive and on each SCSI id); VIEW switches
    juce::File folder() const
    {
        const juce::String r = proc.settings().library;
        return r.isEmpty() ? juce::File() : juce::File(r);
    }
    // FILES: where it is, kept inside the library (a library that changed starts at its top)
    juce::File fold_here()
    {
        const juce::File root = folder();
        if (root == juce::File()) { fold_dir = juce::File(); return {}; }
        if (fold_dir == juce::File() || !(fold_dir == root || fold_dir.isAChildOf(root)) || !fold_dir.isDirectory()) fold_dir = root;
        return fold_dir;
    }
    static int nat_cmp(const juce::String& a, const juce::String& b) { return a.compareNatural(b); }
    static juce::String tag_of(const juce::File& f)
    {
        switch (file_kind(f.getFileName().toStdString(), uint64_t(std::max<juce::int64>(0, f.getSize())))) {
        case FileKind::Floppy: return "FD";
        case FileKind::Zip: return "ZIP";
        case FileKind::CdRom: return "CD";
        case FileKind::Disk: return "HD";
        default: break;
        }
        if (is_cd_image(path_of_file(f))) return "CD";
        const juce::String x = f.getFileExtension().substring(1).toUpperCase();
        return x == "WAV" || x == "AIF" || x == "AIFF" ? x.substring(0, 3) : juce::String("FILE");
    }
    static std::filesystem::path path_of_file(const juce::File& f) { return u8path(f.getFullPathName().toStdString()); }
    void files_list()
    {
        const juce::File root = folder(), here = fold_here();
        if (root == juce::File() || !root.isDirectory()) { items.push_back({"+ Choose the library folder...", {}, Item::Choose}); return; }
        if (in_recent) {
            items.push_back({"..", root, Item::Up});
            for (const auto& path : proc.settings().floppy_lib) {
                const juce::File f(path);
                if (f.existsAsFile()) items.push_back({f.getFileName(), f, Item::File, tag_of(f)});
            }
            return;
        }
        if (here != root) items.push_back({"..", here.getParentDirectory(), Item::Up});
        else if (!proc.settings().floppy_lib.isEmpty()) items.push_back({"RECENT", {}, Item::Recent, "DIR"});
        auto dirs = here.findChildFiles(juce::File::findDirectories, false, "*");
        auto files = here.findChildFiles(juce::File::findFiles, false, "*");
        auto by_name = [](const juce::File& a, const juce::File& b) { return nat_cmp(a.getFileName(), b.getFileName()) < 0; };
        std::sort(dirs.begin(), dirs.end(), by_name);
        std::sort(files.begin(), files.end(), by_name);
        for (const auto& d : dirs) if (!d.getFileName().startsWith(".") && !d.isHidden()) items.push_back({d.getFileName(), d, Item::Dir, "DIR"});
        for (const auto& f : files) if (!f.getFileName().startsWith(".") && !f.isHidden()) items.push_back({f.getFileName(), f, Item::File, tag_of(f)});
        items.push_back({"+ Library folder...", {}, Item::Choose});
    }
    void drives_list()
    {
        const juce::String fl = proc.floppy_name(), hd = proc.hd_name(), cd = proc.cd_name(), fo = proc.folder_name();
        const juce::String none = "(empty)";
        items.push_back({fl.isEmpty() ? none : fl, proc.floppy_file(), Item::Eject, "FD"});
        items.push_back({hd.isEmpty() ? none : hd, {}, Item::Unmount0, "HD0"});
        items.push_back({proc.internal_info(), proc.internal_file(), Item::Info, "HD1"});
        items.push_back({"Back up INTERNAL", {}, Item::Backup, ""});
        if (fo.isNotEmpty()) items.push_back({"folder " + fo, {}, Item::WriteBack, "HD" + juce::String(proc.settings().scsi_id)});
        items.push_back({cd.isEmpty() ? none : cd, {}, Item::Unmount4, "CD4"});
    }
    juce::String fold_path() const   // "/LIBRARY/sub/sub" as the page shows it
    {
        const juce::File root = folder();
        if (root == juce::File()) return {};
        if (in_recent) return "/" + root.getFileName() + "/RECENT";
        const bool at_root = fold_dir == juce::File() || fold_dir == root || !fold_dir.isAChildOf(root);
        return "/" + root.getFileName() + (at_root ? juce::String() : "/" + fold_dir.getRelativePathFrom(root).replaceCharacter('\\', '/'));
    }
    void reset_library_view(const juce::String& lib)
    {
        lib_dir_seen = lib;
        fold_dir = folder();
        in_recent = false;
        fold_focus.clear();
        items.clear();
        plans.clear();
        if (fb_view == View::Files) cur = top = 0;
        refresh_list(true);
    }
    void refresh_list(bool force)
    {
        const juce::File dir = fold_here();
        const bool drives = fb_view == View::Drives;
        const juce::String where = drives ? juce::String("|drives") : dir.getFullPathName() + (in_recent ? "|recent" : "");
        if (!force && !drives && where == list_dir && juce::Time::getMillisecondCounter() - list_t < 2000) return;
        list_dir = where;
        list_t = juce::Time::getMillisecondCounter();
        const juce::String keep = fold_focus.isNotEmpty() ? fold_focus : cur < int(items.size()) ? items[size_t(cur)].label : juce::String();
        const int keep_i = cur;
        fold_focus.clear();
        items.clear();
        if (drives) { drives_list(); cur = std::clamp(keep_i, 0, int(items.size()) - 1); return; }
        files_list();
        cur = std::clamp(cur, 0, int(items.size()) - 1);
        for (size_t i = 0; i < items.size(); i++) if (items[i].label == keep) cur = int(i);
    }
    int rows() const
    {
        const int H = int(std::lround(512.0 * LCD2.h / LCD2.w));
        return std::max(1, (H - 28 - 26) / 30);
    }
    void move(int d)
    {
        cur = std::clamp(cur + d, 0, int(items.size()) - 1);
        view.repaint();
    }
    void show(const juce::String& n) { note = n; note_t = juce::Time::getMillisecondCounter(); view.repaint(); }
    // FILES: what SELECT would do with a zip (or another file): FLOPPY / HARD DISK (cached by file and date)
    juce::String plan(const juce::File& f)
    {
        const juce::String k = f.getFullPathName();
        const juce::int64 t = f.getLastModificationTime().toMilliseconds();
        auto it = plans.find(k);
        if (it != plans.end() && it->second.first == t && juce::Time::getMillisecondCounter() - it->second.second.second < 3000) return it->second.second.first;
        const juce::String p = proc.plan_for(f);
        plans[k] = {t, {p, juce::Time::getMillisecondCounter()}};
        return p;
    }
    void select()
    {
        if (cur < 0 || cur >= int(items.size())) return;
        const Item it = items[size_t(cur)];
        switch (it.act) {
        case Item::Choose: {
            auto chooser = std::make_shared<juce::FileChooser>("The library folder: floppies, zips, CD and disk images, samples", folder());
            juce::Component::SafePointer<PanelView> sp(&view);
            chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories, [sp, chooser](const juce::FileChooser& c) {
                if (!sp) return;
                const juce::File d = c.getResult();
                if (d == juce::File()) return;
                auto& im = *sp->m_;
                Settings set = im.proc.settings();
                set.library = d.getFullPathName();
                im.proc.set_settings(set, false);
                im.reset_library_view(set.library);
                sp->repaint();
            });
            return;
        }
        case Item::Up:
            fold_focus = in_recent ? juce::String("RECENT") : fold_dir.getFileName();
            if (!in_recent) fold_dir = it.file;
            in_recent = false;
            refresh_list(true); view.repaint(); return;
        case Item::Dir: fold_dir = it.file; cur = top = 0; refresh_list(true); view.repaint(); return;
        case Item::Recent: in_recent = true; cur = top = 0; refresh_list(true); view.repaint(); return;
        case Item::File:
            if (is_in(it.file)) {                       // the floppy in the drive, or an image on the bus: out
                if (it.file == mounted_floppy()) show(proc.eject_floppy());
                else show(proc.unmount(it.file.getFileName() == proc.cd_name() ? Processor::kCdId : Processor::kHdId));
            } else show(proc.open_file(it.file));
            plans.clear();
            refresh_list(true);
            return;
        case Item::Eject: show(proc.eject_floppy()); break;
        case Item::Unmount0: show(proc.unmount(Processor::kHdId)); break;
        case Item::Unmount4: show(proc.unmount(Processor::kCdId)); break;
        case Item::Info: show("INTERNAL: " + proc.internal_file().getFullPathName()); return;
        case Item::Backup: show(proc.backup_internal()); break;
        case Item::WriteBack: show(proc.folder_writeback_now()); break;
        }
        refresh_list(true);
    }
    // FILES: the file the floppy in the drive came from (an image, or the zip of a floppy made from one), the images on the bus
    juce::File mounted_floppy() const
    {
        const juce::File f = proc.floppy_file();
        const juce::String n = proc.floppy_name();
        if (f != juce::File() && f.getFileName() == n) return f;
        return f == juce::File() ? juce::File() : f.getSiblingFile(n);   // (a zip's floppy: the zip beside NAME.img)
    }
    bool is_in(const juce::File& f) const
    {
        if (f == juce::File()) return false;
        if (f == mounted_floppy()) return true;
        const juce::String n = f.getFileName();
        return (n == proc.hd_name() || n == proc.cd_name()) && n.isNotEmpty();
    }
    void cycle()
    {
        fb_view = fb_view == View::Files ? View::Drives : View::Files;
        cur = top = 0;
        refresh_list(true);
        view.repaint();
    }

    void paint_browser(juce::Graphics& g)
    {
        const juce::Colour FB_BG = fc.bg, FB_FG = fc.fg;
        const auto r = rect(LCD2);
        const bool on = st == Processor::Status::Running || st == Processor::Status::Booting;
        g.setColour(on ? FB_BG : FB_BG.darker(0.6f));
        g.fillRect(r);
        if (!on) return;
        const float k = r.getWidth() / 512.0f;
        const float HH = 28 * k, LH = 30 * k, FH = 26 * k;
        const int nr = rows();
        const bool drives = fb_view == View::Drives;
        juce::Graphics::ScopedSaveState ss(g);
        g.reduceClipRegion(r.toNearestInt());
        g.setFont(juce::Font(juce::Font::getDefaultMonospacedFontName(), 23 * k, juce::Font::plain));
        // header
        g.setColour(FB_FG);
        g.fillRect(r.getX(), r.getY(), r.getWidth(), HH - k);
        g.setColour(FB_BG);
        g.drawText(drives ? "DRIVES" : "FILES  " + fold_path(), juce::Rectangle<float>(r.getX() + 8 * k, r.getY(), r.getWidth() - 110 * k, HH),
                   juce::Justification::centredLeft, true);
        const int real = int(items.size()) - (drives ? 0 : 1);
        juce::String pos = drives ? juce::String() : (cur < real ? juce::String(cur + 1).paddedLeft('0', 3) : juce::String("---")) + "/" + juce::String(real).paddedLeft('0', 3);
        pos << " " << juce::String::charToString(out.floppy_busy ? 0x25CF : 0x25CB);
        g.drawText(pos, juce::Rectangle<float>(r.getX(), r.getY(), r.getWidth() - 8 * k, HH), juce::Justification::centredRight, false);
        // list
        if (cur < top) top = cur;
        if (cur >= top + nr) top = cur - nr + 1;
        top = std::clamp(top, 0, std::max(0, int(items.size()) - nr));
        for (int i = 0; i < nr; i++) {
            const int n = top + i;
            if (n >= int(items.size())) break;
            const juce::Rectangle<float> row(r.getX(), r.getY() + HH + LH * i, r.getWidth(), LH);
            const bool sel = n == cur;
            if (sel) { g.setColour(FB_FG); g.fillRect(row); }
            g.setColour(sel ? FB_BG : FB_FG);
            const auto& it = items[size_t(n)];
            const bool mark = !drives && it.act == Item::File && is_in(it.file);
            g.drawText((mark ? "*" : " ") + it.tag.paddedRight(' ', 4) + " " + it.label, row.withTrimmedLeft(4 * k).withTrimmedRight(10 * k),
                       juce::Justification::centredLeft, true);
        }
        if (int(items.size()) > nr) {                   // scroll bar
            const float bh = std::max(10 * k, LH * nr * nr / float(items.size()));
            const float by = r.getY() + HH + (LH * nr - bh) * (float(top) / float(int(items.size()) - nr));
            g.setColour(FB_BG); g.fillRect(r.getRight() - 6 * k, by - k, 5 * k, bh + 2 * k);
            g.setColour(FB_FG); g.fillRect(r.getRight() - 5 * k, by, 3 * k, bh);
        }
        // footer: a message for 6 s, else what the line is (and, for a zip or another file, what SELECT makes of it)
        const float fy = r.getY() + HH + LH * nr;
        g.setColour(FB_FG);
        g.fillRect(r.getX(), fy, r.getWidth(), k);
        juce::String left, right;
        if (note.isNotEmpty() && juce::Time::getMillisecondCounter() - note_t < 6000) left = note;
        else if (cur >= 0 && cur < int(items.size())) {
            const auto& it = items[size_t(cur)];
            switch (it.act) {
            case Item::File: {
                const juce::int64 sz = it.file.getSize();
                left = sz >= 1024 * 1024 ? juce::String(sz / (1024.0 * 1024.0), 1) + " MB" : juce::String(sz / 1024) + " KB";
                if (is_in(it.file)) { left << "  SELECT: out"; right = "IN"; break; }
                const juce::String p = it.tag == "FD" ? juce::String("FLOPPY") : it.tag == "CD" ? juce::String("CD-ROM, SCSI 4")
                                     : it.tag == "HD" ? juce::String("HARD DISK, SCSI 0") : plan(it.file);
                left << "  -> " << p;
                break;
            }
            case Item::Dir: case Item::Up: left = it.file.getFullPathName(); break;
            case Item::Recent: left = "floppies inserted from anywhere"; break;
            case Item::Choose: left = folder().getFullPathName().isEmpty() ? "SELECT picks a folder" : folder().getFullPathName(); break;
            case Item::Eject: left = it.label == "(empty)" ? "" : "SELECT: eject"; break;
            case Item::Unmount0: case Item::Unmount4: left = it.label == "(empty)" ? "load one in FILES" : "SELECT: out"; break;
            case Item::Info: left = "kept in " + it.file.getParentDirectory().getFullPathName(); break;
            case Item::Backup: left = "SELECT: a copy into " + proc.backup_dir_name(); break;
            case Item::WriteBack: left = "SELECT: write back into the folder now"; break;
            }
        }
        const juce::Rectangle<float> foot(r.getX() + 8 * k, fy + k, r.getWidth() - 20 * k, FH);
        if (right.isNotEmpty()) g.drawText(right, foot, juce::Justification::centredRight, false);
        g.drawText(left, foot.withTrimmedRight(right.isNotEmpty() ? 40 * k : 0), juce::Justification::centredLeft, true);
    }

    juce::Rectangle<float> fb_key(int i) const
    {
        const float y = LCD2.y + i * (LCD2.h - FBK_H) / 3;
        return rect({FB.x + FB.w - FBK_GAP - FBK_W, y, FBK_W, FBK_H});
    }

    // ---- hit tests (artwork units)
    int hit_key(juce::Point<float> u) const
    {
        for (size_t i = 0; i < ks.size(); i++) {
            const Key& k = ks[i];
            if (k.round ? u.getDistanceFrom({k.cx, k.cy}) <= k.rad + 0.5f
                        : u.x >= k.r.x && u.x <= k.r.x + k.r.w && u.y >= k.r.y && u.y <= k.r.y + k.r.h) return int(i);
        }
        return -1;
    }
    int hit_enc(juce::Point<float> u) const
    {
        for (int i = 0; i < 5; i++) if (u.getDistanceFrom({ENC_CX[i], ENC_CY}) <= 10.5f) return i;
        return -1;
    }
    int hit_pot(juce::Point<float> u) const
    {
        if (u.getDistanceFrom({135.20f, 199.71f}) <= 8) return 0;
        if (u.getDistanceFrom({135.31f, 231.71f}) <= 8) return 1;
        return -1;
    }
    static bool in(const RectU& r, juce::Point<float> u) { return u.x >= r.x && u.x <= r.x + r.w && u.y >= r.y && u.y <= r.y + r.h; }
    int hit_fbkey(juce::Point<float> u) const
    {
        for (int i = 0; i < 4; i++) {
            const float y = LCD2.y + i * (LCD2.h - FBK_H) / 3;
            if (in({FB.x + FB.w - FBK_GAP - FBK_W, y, FBK_W, FBK_H}, u)) return i;
        }
        return -1;
    }
    void fb_key_act(int i)
    {
        if (i == 0) cycle();
        else if (i == 1) move(-1);
        else if (i == 2) move(1);
        else select();
    }
    void key(int i, bool d)
    {
        if (i < 0 || i >= int(ks.size()) || down[size_t(i)] == d) return;
        down[size_t(i)] = d;
        proc.push({PanelEvent::Key, ks[size_t(i)].code, d ? 1 : 0});
        view.repaint();
    }
    void enc(int i, int d)
    {
        if (drag == Drag::Enc) dragged = true;
        proc.push({PanelEvent::Enc, i, d});
        enc_ang[i] += 22.5f * float(d);
        view.repaint();
    }
};

PanelView::PanelView(Processor& p) : m_(std::make_unique<Impl>(p, *this))
{
    setWantsKeyboardFocus(true);
    setOpaque(true);
    m_->refresh_list(true);
    startTimerHz(30);
}

PanelView::~PanelView() = default;

void PanelView::resized() { m_->layout(getWidth(), getHeight()); }

void PanelView::timerCallback() { sync_from_processor(); }

void PanelView::sync_from_processor()
{
    Impl& m = *m_;
    const auto st = m.proc.status();
    const auto status = m.proc.status_text();
    const uint32_t old_leds = m.out.leds;
    const bool old_busy = m.out.floppy_busy;
    m.proc.pull(m.out, m.lcd_seq);
    bool dirty = st != m.st || status != m.status || m.out.leds != old_leds || m.out.floppy_busy != old_busy;
    if (m.out.lcd_seq != m.lcd_seq || st != m.st) { m.st = st; m.lcd_seq = m.out.lcd_seq; m.render_lcd(); dirty = true; }
    m.status = status;
    if (m.stale()) dirty = true;
    m.proc.flush_enc_midi();
    if (const int le = m.proc.enc_midi.learning(); le != m.learn_seen || le >= 0) { m.learn_seen = le; dirty = true; }   // (the ring blinks)
    const bool want_a5 = m.proc.active_a5000();
    if (const Settings set = m.proc.settings(); int(want_a5) != m.art_model || set.floppy_lib != m.lib_seen || set.library != m.lib_dir_seen) {
        if (int(want_a5) != m.art_model) m.load_art(want_a5);
        if (set.library != m.lib_dir_seen)
            m.reset_library_view(set.library);
        else if (set.floppy_lib != m.lib_seen)
            m.refresh_list(true);
        m.lib_seen = set.floppy_lib;
        dirty = true;
    }
    if (const uint32_t ls = m.proc.look_seq.load(); ls != m.look_seen) {   // Settings: the displays' contrast, hue, INV
        m.look_seen = ls;
        m.lc = look::lcd(m.proc.lcd_look());
        m.fc = look::browser(m.proc.fb_look());
        m.render_lcd();
        dirty = true;
    }
    const juce::String n = m.proc.last_note();
    if (n.isNotEmpty() && n != m.shown_note) { m.shown_note = n; m.show(n); }
    if ((m.fb_down == 1 || m.fb_down == 2) && juce::Time::getMillisecondCounter() > uint32_t(m.repeat_at)) {
        m.move(m.fb_down == 1 ? -1 : 1);
        m.repeat_at = juce::Time::getMillisecondCounter() + 90;
    }
    m.refresh_list(false);
    if (dirty || juce::Time::getMillisecondCounter() - m.note_t < 5100) repaint();
}

juce::String PanelView::browser_path() const { return m_->fold_path(); }

juce::String PanelView::browser_selected_label() const
{
    const auto& items = m_->items;
    return m_->cur >= 0 && m_->cur < int(items.size()) ? items[size_t(m_->cur)].label : juce::String();
}

int PanelView::browser_item_count() const { return int(m_->items.size()); }

void PanelView::paint(juce::Graphics& g)
{
    Impl& m = *m_;
    g.fillAll(juce::Colour(0xFFB3A9AC));
    const float ps = std::max(1.0f, g.getInternalContext().getPhysicalPixelScaleFactor());
    if (m.raster_due(ps)) m.raster(ps);
    g.setImageResamplingQuality(juce::Graphics::highResamplingQuality);
    if (m.base.isValid()) g.drawImage(m.base, juce::Rectangle<float>(0, 0, float(m.lw), float(m.lh)));
    {                                                  // the browser keys' labels (text, not in the artwork)
        g.setColour(juce::Colour(38, 38, 42));
        g.setFont(juce::Font("Arial", 10.0f, juce::Font::bold).withPointHeight(3.7f * m.s));   // font-size 3.7 (the em)
        const auto v = m.px(640.92f, 228.66f), sl = m.px(640.92f, 265.95f);
        g.drawSingleLineText("VIEW", juce::roundToInt(v.x), juce::roundToInt(v.y), juce::Justification::horizontallyCentred);
        g.drawSingleLineText("SELECT", juce::roundToInt(sl.x), juce::roundToInt(sl.y), juce::Justification::horizontallyCentred);
    }
    // the main LCD
    const auto lr = m.rect(LCD);
    if (m.lcd_img.isValid()) {
        const auto lp = m.lcd_px().toFloat() / m.ps;    // its physical pixels, one for one
        g.drawImage(m.lcd_img, lp);
    }
    if (m.st != Processor::Status::Running && m.status.isNotEmpty()) {
        g.setColour(m.lc.fg);
        g.setFont(juce::Font(juce::Font::getDefaultMonospacedFontName(), lr.getHeight() * 0.13f, juce::Font::bold));
        g.drawFittedText(m.status, lr.reduced(lr.getWidth() * 0.05f).toNearestInt(), juce::Justification::centred, 3);
    }
    // the browser display and its keys
    m.paint_browser(g);
    for (int i = 0; i < 4; i++) if (m.fb_down == i) { g.setColour(juce::Colours::black.withAlpha(0.28f)); g.fillRoundedRectangle(m.fb_key(i), 1 * m.s); }
    // keys held, LEDs
    for (size_t i = 0; i < m.ks.size(); i++) {
        const Key& k = m.ks[i];
        if (m.down[i]) {
            g.setColour(juce::Colours::black.withAlpha(0.28f));
            if (k.round) { const auto c = m.px(k.cx, k.cy); const float r = (k.rad - 1.2f) * m.s; g.fillEllipse(c.x - r, c.y - r, 2 * r, 2 * r); }
            else g.fillRoundedRectangle(m.rect(k.r), 1 * m.s);
        }
        const bool on = (m.out.leds >> k.code) & 1 && m.st == Processor::Status::Running;
        const auto c = m.px(k.lx, k.ly);
        const float r = k.lr * m.s;
        if (k.round) g.setColour(on ? juce::Colour(0xFF83F600) : juce::Colour(0xFFDAD7D8));
        else {
            if (on) {
                const float gr = r * 3.13f;
                juce::ColourGradient glow(juce::Colour(0xFFFF462A).withAlpha(0.75f * 0.5f), c.x, c.y, juce::Colour(0xFFFF462A).withAlpha(0.0f), c.x + gr, c.y, true);
                glow.addColour(0.45, juce::Colour(0xFFFF462A).withAlpha(0.28f * 0.5f));
                g.setGradientFill(glow);
                g.fillEllipse(c.x - gr, c.y - gr, 2 * gr, 2 * gr);
            }
            g.setColour(on ? juce::Colour(0xFFFF462A) : juce::Colour(0xFF2A0D0D));
        }
        g.fillEllipse(c.x - r, c.y - r, 2 * r, 2 * r);
    }
    if (m.set_down) { g.setColour(juce::Colours::black.withAlpha(0.28f)); g.fillRoundedRectangle(m.rect(SETKEY), 1 * m.s); }
    if (m.rocker_down) { g.setColour(juce::Colours::black.withAlpha(0.3f)); g.fillRoundedRectangle(m.rect(ROCKER).reduced(3 * m.s), 1 * m.s); }
    // encoders: the knob sprite (16 frames) and the mark
    for (int i = 0; i < 5; i++) {
        const auto c = m.px(ENC_CX[i], ENC_CY);
        const float ks = ENC_KS * m.s;
        if (m.strip.isValid()) {
            const float a = std::fmod(std::fmod(m.enc_ang[i], 22.5f) + 22.5f, 22.5f);
            const int f = int(std::lround(a / 22.5f * 16)) % 16;
            const int fw = m.strip.getHeight();         // square frames side by side
            const juce::Image frame = m.strip.getClippedImage({f * fw, 0, fw, fw});
            g.drawImage(frame, juce::Rectangle<float>(c.x - ks / 2, c.y - ks / 2, ks, ks));
        }
        const float ang = m.enc_ang[i] * juce::MathConstants<float>::pi / 180;
        const auto rot = juce::AffineTransform::rotation(ang, c.x, c.y);
        juce::Path line;
        line.startNewSubPath(c.x, c.y - 10.3f * m.s);
        line.lineTo(c.x, c.y - 13.2f * m.s);
        g.setColour(juce::Colour(0xFF444444));
        g.strokePath(line, juce::PathStrokeType(1.0f * m.s, juce::PathStrokeType::curved, juce::PathStrokeType::rounded), rot);
        auto dot = juce::Point<float>(c.x, c.y - 11.75f * m.s).transformedBy(rot);
        g.setColour(juce::Colour(0xFFCC3333));
        g.fillEllipse(dot.x - 0.5f * m.s, dot.y - 0.5f * m.s, 1.0f * m.s, 1.0f * m.s);
        if (m.proc.enc_midi.learning() == i && (juce::Time::getMillisecondCounter() / 350) % 2 == 0) {   // MIDI learn: waiting for a controller
            g.setColour(juce::Colour(0xFFFFB000));
            g.drawEllipse(c.x - ks * 0.5f, c.y - ks * 0.5f, ks, ks, 1.6f * m.s);
        }
    }
    // the volume knobs: 0..300 degrees
    const double v[2] = {m.proc.master_vol.load(), m.proc.rec_vol.load()};
    const float cx[2] = {135.20f, 135.31f}, cy[2] = {199.71f, 231.71f};
    for (int i = 0; i < 2; i++) {
        if (!m.pot_img[i].isValid()) continue;
        const auto c = m.px(cx[i], cy[i]);
        const float ang = float(v[i] * 300.0) * juce::MathConstants<float>::pi / 180;
        g.drawImageTransformed(m.pot_img[i], juce::AffineTransform::translation(float(m.pot_box[i].getX()), float(m.pot_box[i].getY()))
                                                 .scaled(1.0f / m.ps).rotated(ang, c.x, c.y));
    }
}

void PanelView::mouseDown(const juce::MouseEvent& e)
{
    Impl& m = *m_;
    if (isShowing()) grabKeyboardFocus();
    const auto u = m.unit(e.position);
    m.drag = Impl::Drag::None;
    m.drag_i = -1;
    m.dragged = false;
    m.drag_start = e.position;
    m.drag_y = e.position.y;
    m.drag_acc = 0;
    if (int i = m.hit_key(u); i >= 0) { m.drag = Impl::Drag::Key; m.drag_i = i; m.key(i, true); return; }
    if (int i = m.hit_enc(u); i >= 0) {
        if (e.mods.isPopupMenu()) {                       // right-click: MIDI learn (shift: forget the assignment)
            if (e.mods.isShiftDown()) m.proc.enc_midi.clear(i); else m.proc.enc_midi.toggle_learn(i);
            repaint();
            return;
        }
        if (!e.mods.isLeftButtonDown()) return;
        m.drag = Impl::Drag::Enc; m.drag_i = i; return;
    }
    if (int i = m.hit_pot(u); i >= 0) { m.drag = Impl::Drag::Pot; m.drag_i = i; return; }
    if (int i = m.hit_fbkey(u); i >= 0) {
        m.drag = Impl::Drag::FbKey; m.drag_i = i; m.fb_down = i;
        m.fb_key_act(i);
        m.repeat_at = juce::Time::getMillisecondCounter() + 380;
        repaint();
        return;
    }
    if (Impl::in(SETKEY, u)) { m.drag = Impl::Drag::SetKey; m.set_down = true; repaint(); return; }
    if (Impl::in(ROCKER, u)) { m.drag = Impl::Drag::Rocker; m.rocker_down = true; repaint(); return; }
    if (Impl::in(LCD2, u)) {
        const float k = (LCD2.w) / 512.0f;
        const float y = (u.y - LCD2.y) / k;                // canvas units
        if (y < 28) { m.cycle(); return; }
        const int row = int((y - 28) / 30);
        if (row < m.rows()) {
            const int n = m.top + row;
            if (n < int(m.items.size())) { m.cur = n; m.select(); repaint(); }
        }
        return;
    }
    m.drag = Impl::Drag::None;
}

void PanelView::mouseDrag(const juce::MouseEvent& e)
{
    Impl& m = *m_;
    if (e.position.getDistanceFrom(m.drag_start) > Impl::kDragThresholdPx) m.dragged = true;
    if (m.drag == Impl::Drag::Enc) {
        m.drag_acc += m.drag_y - e.position.y;
        m.drag_y = e.position.y;
        while (m.drag_acc >= Impl::kEncStepPx) { m.enc(m.drag_i, 1); m.drag_acc -= Impl::kEncStepPx; }
        while (m.drag_acc <= -Impl::kEncStepPx) { m.enc(m.drag_i, -1); m.drag_acc += Impl::kEncStepPx; }
    } else if (m.drag == Impl::Drag::Pot) {
        auto& pot = m.drag_i == 0 ? m.proc.master_vol : m.proc.rec_vol;
        pot = std::clamp(pot.load() + double(m.drag_y - e.position.y) / 120.0, 0.0, 1.0);
        m.drag_y = e.position.y;
        repaint();
    }
}

void PanelView::mouseUp(const juce::MouseEvent& e)
{
    Impl& m = *m_;
    const auto u = m.unit(e.position);
    switch (m.drag) {
    case Impl::Drag::Key: m.key(m.drag_i, false); break;
    case Impl::Drag::Enc:
        if (!m.dragged && e.position.getDistanceFrom(m.drag_start) <= Impl::kDragThresholdPx)
            m.proc.push({PanelEvent::KnobPush, m.drag_i, 0});   // a direct click: the encoder's push
        break;
    case Impl::Drag::FbKey: m.fb_down = -1; repaint(); break;
    case Impl::Drag::SetKey:
        m.set_down = false; repaint();
        if (Impl::in(SETKEY, u) && on_settings) on_settings();
        break;
    case Impl::Drag::Rocker:
        m.rocker_down = false; repaint();
        if (on_editor) on_editor();
        break;
    default: break;
    }
    m.drag = Impl::Drag::None;
    m.drag_i = -1;
}

void PanelView::mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    Impl& m = *m_;
    const auto u = m.unit(e.position);
    const int d = w.deltaY > 0 ? 1 : w.deltaY < 0 ? -1 : 0;
    if (!d) return;
    if (int i = m.hit_enc(u); i >= 0) { m.enc(i, d); return; }
    if (int i = m.hit_pot(u); i >= 0) {
        auto& pot = i == 0 ? m.proc.master_vol : m.proc.rec_vol;
        pot = std::clamp(pot.load() + 0.03 * d, 0.0, 1.0);
        repaint();
        return;
    }
    if (Impl::in(LCD2, u)) m.move(-d);                  // wheel down = down the list
}

bool PanelView::keyPressed(const juce::KeyPress& k)
{
    Impl& m = *m_;
    if (k.getModifiers().isCommandDown() || k.getModifiers().isAltDown()) return false;
    const juce::juce_wchar c = juce::CharacterFunctions::toLowerCase(k.getTextCharacter());
    if (k.getKeyCode() == juce::KeyPress::upKey) { m.move(-1); return true; }
    if (k.getKeyCode() == juce::KeyPress::downKey) { m.move(1); return true; }
    if (k.getKeyCode() == juce::KeyPress::returnKey) { m.select(); return true; }
    static const char* map = "123456cas" "perdu";
    const char* p = c ? std::strchr(map, char(c)) : nullptr;
    if (!p) return false;
    const int code = int(p - map);                      // 0-5 F1-F6, 6-8 COMMAND/ASSIGNABLE/AUDITION, 9-13 PLAY..UTILITY
    for (size_t i = 0; i < m.ks.size(); i++) if (m.ks[i].code == code) m.key(int(i), true);
    return true;
}

bool PanelView::keyStateChanged(bool isKeyDown)
{
    Impl& m = *m_;
    if (isKeyDown) return false;
    static const char* map = "123456CASPERDU";
    for (size_t i = 0; i < m.ks.size(); i++)
        if (m.down[i] && !(m.drag == Impl::Drag::Key && m.drag_i == int(i))) {
            const int code = m.ks[i].code;
            if (!juce::KeyPress::isKeyCurrentlyDown(map[code])) m.key(int(i), false);
        }
    return false;
}

}  // namespace aseries
