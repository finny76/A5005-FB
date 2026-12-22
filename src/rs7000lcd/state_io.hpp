// StateIO: the whole machine's state written out and read back (Machine::save_state / load_state, README_VST3.md
// "Saving").  Each part has one state() function that does both directions, so the two cannot drift apart:
//
//   void Thing::state(StateIO& s) { s.tag("thing"); s.v(a_); s.vec(buf_); s.deq(fifo_); }
//
// tag() writes a marker and checks it when reading, so a reader that has gone out of step stops at the first wrong
// marker instead of loading nonsense.  What is wiring (callbacks, pointers to other parts, ROM contents, statistics)
// is not state and is left out.  The check for the whole thing: a run saved and restored halfway must go on exactly as
// the run that was never stopped (tests/machine_state_test.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <type_traits>
#include <vector>

namespace rs7000lcd {

class StateIO {
public:
    explicit StateIO(std::vector<uint8_t>& out) : out_(&out) {}           // writing
    StateIO(const uint8_t* p, size_t n) : in_(p), len_(n) {}              // reading

    bool writing() const { return out_ != nullptr; }
    bool reading() const { return out_ == nullptr; }
    bool ok() const { return ok_; }
    const std::string& error() const { return err_; }
    size_t position() const { return writing() ? out_->size() : at_; }
    void reserve(size_t extra) { if (out_) out_->reserve(out_->size() + extra); }
    void fail(const std::string& why) { if (ok_) { ok_ = false; err_ = why; } }

    void raw(void* p, size_t n) {
        if (!ok_ || n == 0) return;
        if (out_) { const uint8_t* b = static_cast<const uint8_t*>(p); out_->insert(out_->end(), b, b + n); return; }
        if (at_ + n > len_ || at_ + n < at_) { fail("the saved state ends early"); return; }
        std::memcpy(p, in_ + at_, n);
        at_ += n;
    }
    void v(bool& x) {
        uint8_t b = x ? 1u : 0u;
        raw(&b, 1);
        if (reading() && ok_) {
            if (b > 1u) { fail("invalid bool value"); return; }
            x = (b != 0);
        }
    }
    template <typename T> void v(T& x) {
        static_assert(std::is_trivially_copyable<T>::value, "not a plain value");
        raw(&x, sizeof(T));
    }
    // a vector whose size is part of the state
    template <typename T> void vec(std::vector<T>& x, uint64_t max_items = uint64_t(1) << 32) {
        static_assert(std::is_trivially_copyable<T>::value, "not a plain value");
        uint64_t n = x.size();
        v(n);
        if (!ok_) return;
        if (reading()) {
            if (n > max_items || n > (len_ - at_) / sizeof(T)) { fail("a saved block is too large"); return; }
            x.resize(size_t(n));
        }
        raw(x.data(), size_t(n) * sizeof(T));
    }
    // a vector whose size is fixed by the configuration: it must match
    template <typename T> void fixed(std::vector<T>& x, const char* what) {
        static_assert(std::is_trivially_copyable<T>::value, "not a plain value");
        uint64_t n = x.size();
        v(n);
        if (ok_ && reading() && n != x.size()) { fail(std::string(what) + ": the saved size differs from this machine's"); return; }
        raw(x.data(), x.size() * sizeof(T));
    }
    template <typename T> void deq(std::deque<T>& d, uint64_t max_items = uint64_t(1) << 24) {
        static_assert(std::is_trivially_copyable<T>::value, "not a plain value");
        uint64_t n = d.size();
        v(n);
        if (!ok_) return;
        if (writing()) { for (T e : d) v(e); return; }
        if (n > max_items || n > (len_ - at_) / sizeof(T)) { fail("a saved queue is too large"); return; }
        d.clear();
        for (uint64_t i = 0; i < n && ok_; ++i) { T e{}; v(e); d.push_back(e); }
    }
    template <typename M> void map(M& m) {                 // std::map / std::unordered_map of plain keys and values
        uint64_t n = m.size();
        v(n);
        if (!ok_) return;
        if (writing()) { for (auto& kv : m) { auto k = kv.first; auto val = kv.second; v(k); v(val); } return; }
        constexpr size_t item_sz = sizeof(typename M::key_type) + sizeof(typename M::mapped_type);
        if (n > (len_ - at_) / item_sz) { fail("a saved table is too large"); return; }
        m.clear();
        for (uint64_t i = 0; i < n && ok_; ++i) {
            typename M::key_type k{}; typename M::mapped_type val{};
            v(k); v(val);
            m[k] = val;
        }
    }
    void str(std::string& s, uint64_t max_bytes = uint64_t(1) << 24) {
        uint64_t n = s.size();
        v(n);
        if (!ok_) return;
        if (reading()) { if (n > max_bytes || n > len_ - at_) { fail("a saved text is too long"); return; } s.resize(size_t(n)); }
        raw(&s[0], size_t(n));
    }
    void tag(const char* name) {
        char want[8] = {};
        for (size_t i = 0; i < sizeof want && name[i] != '\0'; ++i) want[i] = name[i];
        char got[8];
        std::memcpy(got, want, sizeof got);
        raw(got, sizeof got);
        if (ok_ && reading() && std::memcmp(got, want, sizeof want) != 0) fail(std::string("the saved state is out of step at ") + name);
    }

private:
    std::vector<uint8_t>* out_ = nullptr;
    const uint8_t* in_ = nullptr;
    size_t len_ = 0, at_ = 0;
    bool ok_ = true;
    std::string err_;
};

}  // namespace rs7000lcd
