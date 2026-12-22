// The editor's undo / redo list (plugin/source/EditHistory.h) on its own: no sampler, no ROM.
#include <cstdio>
#include <cstdlib>

#include "EditHistory.h"

using aseries::EditHistory;

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static EditHistory::Entry edit(int* cell, int from, int to, const char* key, const char* label = "x")
{
    EditHistory::Entry e;
    e.label = label;
    e.key = key;
    e.undo = [cell, from] { *cell = from; };
    e.redo = [cell, to] { *cell = to; };
    return e;
}

int main()
{
    int v = 0;
    EditHistory h;
    CHECK(!h.can_undo() && !h.can_redo());

    // two separate edits
    v = 1; h.push(edit(&v, 0, 1, "a", "first"), 0);
    v = 2; h.push(edit(&v, 1, 2, "b", "second"), 100);
    CHECK(h.undo_label() == "second");
    { auto e = h.take_undo(); CHECK(e); e->undo(); h.done_undo(std::move(*e)); }
    CHECK(v == 1 && h.can_redo() && h.redo_label() == "second");
    { auto e = h.take_redo(); CHECK(e); e->redo(); h.done_redo(std::move(*e)); }
    CHECK(v == 2 && !h.can_redo());

    // a drag: the same key soon after is one step that goes back to where it started
    h.clear();
    v = 10;
    h.push(edit(&v, 0, 10, "knob"), 1000);
    v = 20; h.push(edit(&v, 10, 20, "knob"), 1200);
    v = 30; h.push(edit(&v, 20, 30, "knob"), 1500);
    { auto e = h.take_undo(); e->undo(); h.done_undo(std::move(*e)); }
    CHECK(v == 0 && !h.can_undo());
    { auto e = h.take_redo(); e->redo(); h.done_redo(std::move(*e)); }
    CHECK(v == 30);

    // the same key a long time after is a new step
    h.clear();
    h.push(edit(&v, 0, 1, "k"), 0);
    h.push(edit(&v, 1, 2, "k"), 5000);
    { auto e = h.take_undo(); e->undo(); h.done_undo(std::move(*e)); }
    CHECK(v == 1 && h.can_undo());

    // a new edit drops what could be redone
    h.push(edit(&v, 1, 7, "z"), 6000);
    CHECK(!h.can_redo());

    // an edit that fails to run is given back
    h.clear();
    h.push(edit(&v, 0, 1, "q"), 0);
    { auto e = h.take_undo(); CHECK(!h.can_undo()); h.give_back_undo(std::move(*e)); CHECK(h.can_undo()); }

    // the list is bounded
    h.clear();
    for (int i = 0; i < 500; i++) h.push(edit(&v, i, i + 1, ""), i * 10000LL);
    int n = 0;
    while (auto e = h.take_undo()) n++;
    CHECK(n == 200);

    std::printf(fails ? "edit_history: %d failure(s)\n" : "edit_history: ok\n", fails);
    return fails ? 1 : 0;
}
