// plugin/source/ZoneTemplate.h: the settings file round trip and the note in a file name.
#include <cstdio>

#include "ZoneTemplate.h"

using namespace aseries::zonetemplate;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main()
{
    Page p;
    p.group = "Filter";
    p.items = {{20, -1, -1, -1, 64, "Cutoff"}, {21, 0, 1, 2, -3, "Resonance, odd"}, {22, -1, -1, 3, 1, "Switch"}};
    const std::string t = write(p);
    std::string err;
    auto q = read(t, &err);
    CHECK(q && err.empty());
    CHECK(q && q->group == "Filter" && q->items.size() == 3);
    CHECK(q && q->items[1].p2 == 21 && q->items[1].sub == 0 && q->items[1].sub2 == 1 && q->items[1].bit == 2 && q->items[1].value == -3);
    CHECK(q && q->items[1].label == "Resonance, odd");
    CHECK(q && write(*q) == t);                            // the round trip is exact
    CHECK(!read("hello\n", &err) && !err.empty());
    CHECK(!read("A-Series zone settings 2\npage: X\n1 -1 -1 -1 = 1\n", &err));
    CHECK(!read("A-Series zone settings 1\npage: X\n", &err));
    CHECK(!read("A-Series zone settings 1\npage: X\nnonsense\n", &err));
    CHECK(read("A-Series zone settings 1\r\npage: Pitch\r\n6 -1 -1 -1 = 5  # a\r\n", &err) == std::nullopt);   // a CR in the version line is not accepted

    CHECK(note_from_name("kick_C3") == 60);
    CHECK(note_from_name("Piano F#2 v1") == 54);
    CHECK(note_from_name("bass-Db4") == 73);
    CHECK(note_from_name("A1_loop") == 45);
    CHECK(note_from_name("C-2") == 0);
    CHECK(note_from_name("G8") == 127);
    CHECK(note_from_name("D12") == -1);
    CHECK(note_from_name("Dub3") == -1);
    CHECK(note_from_name("snare") == -1);
    CHECK(note_from_name("") == -1);
    std::printf(fails ? "zone_template: %d failure(s)\n" : "zone_template: ok\n", fails);
    return fails ? 1 : 0;
}
