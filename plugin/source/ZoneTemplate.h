// A page of a zone's sample settings as a text file (version 1), to keep or to put on another sample, and the two things the import
// needs that do not touch the sampler: reading such a file back, and the note named in a file's name.  tests/zone_template_test.cpp
// runs them without a sampler.
#pragma once

#include <cctype>
#include <cstdlib>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace aseries::zonetemplate {

struct Item { int p2 = 0, sub = -1, sub2 = -1, bit = -1; int value = 0; std::string label; };
struct Page { std::string group; std::vector<Item> items; };

// "A-Series zone settings 1", "page: Filter", then one line a setting: "p2 sub sub2 bit = value  # label"
inline std::string write(const Page& pg)
{
    std::ostringstream o;
    o << "A-Series zone settings 1\n" << "page: " << pg.group << "\n";
    for (const auto& i : pg.items) o << i.p2 << ' ' << i.sub << ' ' << i.sub2 << ' ' << i.bit << " = " << i.value << "  # " << i.label << "\n";
    return o.str();
}

inline std::optional<Page> read(const std::string& text, std::string* err = nullptr)
{
    auto fail = [&](const std::string& m) { if (err) *err = m; return std::optional<Page>(); };
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || line.rfind("A-Series zone settings", 0) != 0) return fail("not an A-Series zone settings file");
    if (line != "A-Series zone settings 1") return fail("a settings file of another version (" + line + ")");
    Page pg;
    if (!std::getline(in, line) || line.rfind("page: ", 0) != 0) return fail("the page name is missing");
    pg.group = line.substr(6);
    while (!pg.group.empty() && (pg.group.back() == '\r' || pg.group.back() == ' ')) pg.group.pop_back();
    while (std::getline(in, line)) {
        if (line.empty() || line == "\r") continue;
        const auto hash = line.find('#');
        std::string body = hash == std::string::npos ? line : line.substr(0, hash);
        Item it;
        if (hash != std::string::npos) { it.label = line.substr(hash + 1); while (!it.label.empty() && (it.label.front() == ' ')) it.label.erase(0, 1); while (!it.label.empty() && (it.label.back() == '\r')) it.label.pop_back(); }
        std::istringstream b(body);
        std::string eq;
        if (!(b >> it.p2 >> it.sub >> it.sub2 >> it.bit >> eq >> it.value) || eq != "=") return fail("a line that is not a setting: " + line);
        pg.items.push_back(std::move(it));
    }
    if (pg.items.empty()) return fail("no settings in the file");
    return pg;
}

// The note a file's name gives (Yamaha numbering, C3 = 60), or -1: a whole word of the name that is a note letter, an optional # or b,
// and an octave -2 to 8 ("kick_C3.wav", "Piano F#2 v1").  A word that is only a letter and a digit ("A1") counts; "D12" does not.
inline int note_from_name(const std::string& stem)
{
    static const int semi[7] = {9, 11, 0, 2, 4, 5, 7};   // A B C D E F G
    std::vector<std::string> words;
    std::string w;
    for (size_t k = 0; k < stem.size(); k++) {
        const char c = stem[k];
        const bool minus_octave = c == '-' && (w.size() == 1 || (w.size() == 2 && (w[1] == '#' || w[1] == 'b'))) && std::toupper(static_cast<unsigned char>(w[0])) >= 'A' &&
                                  std::toupper(static_cast<unsigned char>(w[0])) <= 'G' && k + 1 < stem.size() && std::isdigit(static_cast<unsigned char>(stem[k + 1]));
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '#' || minus_octave) w += c;
        else { if (!w.empty()) words.push_back(w); w.clear(); }
    }
    if (!w.empty()) words.push_back(w);
    for (const auto& s : words) {
        size_t i = 0;
        const char c = char(std::toupper(static_cast<unsigned char>(s[i++])));
        if (c < 'A' || c > 'G') continue;
        int n = semi[c - 'A'];
        if (i < s.size() && s[i] == '#') { n++; i++; }
        else if (i < s.size() && s[i] == 'b' && i + 1 < s.size()) { n--; i++; }
        bool neg = false;
        if (i < s.size() && s[i] == '-') { neg = true; i++; }
        if (i >= s.size() || i + 1 != s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) continue;
        const int oct = (neg ? -1 : 1) * (s[i] - '0');
        if (oct < -2 || oct > 8) continue;
        const int k = 12 * (oct + 2) + n;
        if (k >= 0 && k <= 127) return k;
    }
    return -1;
}

}  // namespace aseries::zonetemplate
