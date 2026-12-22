// The editor's undo / redo list.  An edit is a pair of actions (put the old value back, put the new one again); the list knows nothing
// of the sampler, so it can be tested alone (tests/edit_history_test.cpp).  Not thread safe: the model calls it with its lock held.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace aseries {

class EditHistory {
public:
    struct Entry {
        std::string label;                   // what the status line says ("Filter cutoff")
        std::string key;                     // the same key within `merge_ms` joins one step (a knob dragged)
        std::function<void()> undo, redo;
        long long t = 0;                     // ms
    };

    // a new edit; it clears what could be redone.  An edit with the key of the last one, soon enough after it, keeps that one's undo and
    // takes the new redo, so a drag is one step.
    void push(Entry e, long long now_ms, int merge_ms = 800)
    {
        redo_.clear();
        if (!undo_.empty() && !e.key.empty() && undo_.back().key == e.key && now_ms - undo_.back().t <= merge_ms) {
            undo_.back().redo = std::move(e.redo);
            undo_.back().t = now_ms;
            return;
        }
        e.t = now_ms;
        undo_.push_back(std::move(e));
        if (undo_.size() > kMax) undo_.erase(undo_.begin());
    }
    bool can_undo() const { return !undo_.empty(); }
    bool can_redo() const { return !redo_.empty(); }
    std::string undo_label() const { return undo_.empty() ? std::string() : undo_.back().label; }
    std::string redo_label() const { return redo_.empty() ? std::string() : redo_.back().label; }

    // take the last edit to undo (or redo); the caller runs it, then calls done_*.  Nothing is lost if it fails to run: give it back.
    std::optional<Entry> take_undo() { return take(undo_); }
    std::optional<Entry> take_redo() { return take(redo_); }
    void done_undo(Entry e) { redo_.push_back(std::move(e)); }
    void done_redo(Entry e) { undo_.push_back(std::move(e)); }
    void give_back_undo(Entry e) { undo_.push_back(std::move(e)); }
    void give_back_redo(Entry e) { redo_.push_back(std::move(e)); }
    void clear() { undo_.clear(); redo_.clear(); }

private:
    static constexpr size_t kMax = 200;
    static std::optional<Entry> take(std::vector<Entry>& v)
    {
        if (v.empty()) return std::nullopt;
        Entry e = std::move(v.back());
        v.pop_back();
        return e;
    }
    std::vector<Entry> undo_, redo_;
};

}  // namespace aseries
