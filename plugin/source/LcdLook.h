// The displays' look, as the panel page has it (Settings: LCD and File Browser, each Contrast, Hue and INV) and as RS7007's panel:
// the main LCD in RS7007's colours (dots, background and the lines between the dots), the file browser in the page's LCD colours;
// Hue 0..90 turns the colours once round the colour circle at constant lightness (OKLCH), 90..100 fades to white; Contrast 0..100,
// 50 = the colours themselves; INV: light dots on the dark colour.
#pragma once

#include <juce_graphics/juce_graphics.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace aseries::look {

using Rgb = std::array<double, 3>;
inline Rgb mix(const Rgb& a, const Rgb& b, double t) { Rgb r; for (int i = 0; i < 3; ++i) r[i] = std::round(a[i] + (b[i] - a[i]) * t); return r; }
inline double lin(double c) { c /= 255; return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
inline double gam(double c) { return 255 * (c <= 0.0031308 ? 12.92 * c : 1.055 * std::pow(c, 1 / 2.4) - 0.055); }
inline void to_oklch(const Rgb& rgb, double& L, double& C, double& h) {
    const double r = lin(rgb[0]), g = lin(rgb[1]), b = lin(rgb[2]);
    const double l = std::cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b), m = std::cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b),
                 q = std::cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    L = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * q;
    const double A = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * q, B = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * q;
    C = std::hypot(A, B); h = std::atan2(B, A);
}
inline bool from_oklch(double L, double C, double h, Rgb& out) {
    const double A = C * std::cos(h), B = C * std::sin(h);
    const double l = std::pow(L + 0.3963377774 * A + 0.2158037573 * B, 3), m = std::pow(L - 0.1055613458 * A - 0.0638541728 * B, 3),
                 q = std::pow(L - 0.0894841775 * A - 1.2914855480 * B, 3);
    const double v[3] = {4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * q, -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * q,
                         -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * q};
    for (double x : v) if (x < -1e-4 || x > 1 + 1e-4) return false;
    for (int i = 0; i < 3; ++i) out[i] = std::round(gam(std::clamp(v[i], 0.0, 1.0)));
    return true;
}
inline Rgb hue_turn(const Rgb& rgb, double turn) {
    if (turn == 0) return rgb;
    double L, C, h; to_oklch(rgb, L, C, h);
    const double a = h + turn * 2 * juce::MathConstants<double>::pi;
    Rgb best; from_oklch(L, 0, 0, best);
    double lo = 0, hi = C;
    for (int i = 0; i < 18; ++i) { const double c = (lo + hi) / 2; Rgb v; if (from_oklch(L, c, a, v)) { best = v; lo = c; } else hi = c; }
    Rgb v; return from_oklch(L, hi, a, v) ? v : best;
}
struct LcdCols { Rgb bg, fg, gap; };

struct Look { int contrast = 50, hue = 0; bool inv = false; };
struct Colours { juce::Colour bg, fg, gap; };
inline juce::Colour col(const Rgb& c) { return juce::Colour(uint8_t(c[0]), uint8_t(c[1]), uint8_t(c[2])); }

// the main LCD (the page's rsColors)
inline Colours lcd(const Look& L)
{
    const Rgb BG0{0xB7, 0xBD, 0x0D}, FG0{0x18, 0x22, 0x10}, GAP0{0xA5, 0xAA, 0x0C}, WBG{0xF0, 0xF1, 0xEC}, WFG{0x1A, 0x1C, 0x1E}, WGAP{0xD8, 0xD9, 0xD4};
    const double t = L.hue <= 90 ? L.hue / 90.0 : 1, turn = std::fmod(t, 1.0);
    Rgb BG = hue_turn(BG0, turn), FG = hue_turn(FG0, turn), GAP = hue_turn(GAP0, turn);
    if (L.hue > 90) { const double w = (L.hue - 90) / 10.0; BG = mix(BG, WBG, w); FG = mix(FG, WFG, w); GAP = mix(GAP, WGAP, w); }
    const double k = std::clamp(L.contrast, 0, 100) / 100.0;
    const Rgb black{0, 0, 0};
    const Rgb fg = k <= 0.5 ? mix(BG, FG, 0.12 + 0.88 * k / 0.5) : mix(FG, black, (k - 0.5) / 0.5 * 0.6);
    const double shade = std::max(0.0, k - 0.7) / 0.3 * 0.18;   // unlit dots darken at the top of the range
    const Rgb bg = mix(BG, FG, shade), gap = mix(GAP, FG, shade);
    if (!L.inv) return {col(bg), col(fg), col(gap)};
    return {col(fg), col(bg), col(mix(fg, black, 0.18))};
}

// the file browser display (the page's lcdColors; gap: the background)
inline Colours browser(const Look& L)
{
    const Rgb BG0{183, 194, 42}, FG0{27, 34, 4}, WBG{0xF0, 0xF1, 0xEC}, WFG{0x1A, 0x1C, 0x1E};
    const double t = L.hue <= 90 ? L.hue / 90.0 : 1, turn = std::fmod(t, 1.0);
    Rgb BG = hue_turn(BG0, turn), FG = hue_turn(FG0, turn);
    if (L.hue > 90) { const double w = (L.hue - 90) / 10.0; BG = mix(BG, WBG, w); FG = mix(FG, WFG, w); }
    const double k = std::clamp(L.contrast, 0, 100) / 100.0;
    const Rgb fg = k <= 0.5 ? mix(BG, FG, 0.12 + 0.88 * k / 0.5) : mix(FG, Rgb{0, 0, 0}, (k - 0.5) / 0.5 * 0.6);
    const double shade = std::max(0.0, k - 0.7) / 0.3 * 0.18;
    const Rgb bg = mix(BG, FG, shade);
    return L.inv ? Colours{col(fg), col(bg), col(fg)} : Colours{col(bg), col(fg), col(bg)};
}

}  // namespace aseries::look
