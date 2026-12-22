// Plug-in DAW state storage policy, filename/path validation, bounded file reader, and live-instance claim registry.
// Pure standard C++20 (no JUCE, no platform headers) so core unit tests exercise it directly without the plug-in host.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace aseries {

inline constexpr int kStateThresholdNever = -1;
inline constexpr int kStateThresholdAlways = 0;
inline constexpr int kStateThresholdTiers[6] = {kStateThresholdNever, kStateThresholdAlways, 4, 36, 68, 128};
inline constexpr size_t kMaxStateFileBytes = size_t(256) << 20;   // 256 MiB cap on disk/gunzipped state blobs

inline int normalize_state_threshold(int mb) noexcept
{
    for (int tier : kStateThresholdTiers)
        if (mb == tier) return tier;
    return kStateThresholdNever;
}

inline bool should_offload_state(int threshold_mb, size_t payload_bytes, bool project_dir_exists) noexcept
{
    const int t = normalize_state_threshold(threshold_mb);
    if (t == kStateThresholdNever || !project_dir_exists || payload_bytes == 0) return false;
    if (t == kStateThresholdAlways) return true;
    return payload_bytes > (size_t(t) << 20);
}

inline bool is_valid_utf8(const std::string& s) noexcept
{
    const size_t n = s.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) { ++i; continue; }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1Fu; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0Fu; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07u; }
        else return false;
        if (i + len > n) return false;
        for (size_t k = 1; k < len; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if ((len == 2 && cp < 0x80u) || (len == 3 && cp < 0x800u) || (len == 4 && cp < 0x10000u)) return false;
        if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
        i += len;
    }
    return true;
}

// Exception-safe UTF-8 -> fs::path conversion (returns empty path on ill-formed UTF-8 or encoding errors).
inline std::filesystem::path state_u8path(const std::string& utf8)
{
    if (utf8.empty() || !is_valid_utf8(utf8)) return {};
    try {
        std::u8string u8(utf8.size(), u8'\0');
        std::memcpy(u8.data(), utf8.data(), utf8.size());
        return std::filesystem::path(u8);
    } catch (const std::system_error&) {
        return {};
    }
}

// Exception-safe fs::path -> UTF-8 conversion (returns empty string if a native path contains unpaired surrogates).
inline std::string state_path_to_utf8(const std::filesystem::path& p)
{
    if (p.empty()) return {};
    try {
        const std::u8string u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    } catch (const std::system_error&) {
        return {};
    }
}

// Single basename only, .asst suffix, valid UTF-8, no path separators, drive/wildcard chars,
// parent traversals, trailing space/dot stems, or Windows reserved device names.
inline bool is_safe_state_filename(const std::string& name) noexcept
{
    static constexpr const char kExt[] = ".asst";
    static constexpr size_t kExtLen = 5;
    if (name.size() <= kExtLen || name.size() > 128) return false;
    if (!is_valid_utf8(name)) return false;
    if (name.compare(name.size() - kExtLen, kExtLen, kExt) != 0) return false;
    if (name.find("..") != std::string::npos) return false;
    const char before_ext = name[name.size() - kExtLen - 1];
    if (before_ext == ' ' || before_ext == '.') return false;
    for (char c : name) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F || c == '/' || c == '\\' || c == ':'
            || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*')
            return false;
    }
    // Reject Windows reserved device stems (case-insensitive, up to the first dot): CON, PRN, AUX, NUL, COM1-9, LPT1-9.
    const size_t dot = name.find('.');
    if (dot == 0 || dot == std::string::npos) return false;
    std::string stem;
    stem.reserve(dot);
    for (size_t i = 0; i < dot; ++i) {
        const unsigned char u = static_cast<unsigned char>(name[i]);
        stem.push_back(u < 0x80 && u >= 'a' && u <= 'z' ? char(u - ('a' - 'A')) : name[i]);
    }
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL") return false;
    if (stem.size() == 4 && stem[3] >= '1' && stem[3] <= '9'
        && (stem.compare(0, 3, "COM") == 0 || stem.compare(0, 3, "LPT") == 0))
        return false;
    return true;
}

inline std::string make_state_filename()
{
    static std::atomic<uint64_t> seq{0};
    uint64_t r = 0;
    try {
        std::random_device rd;
        r = (uint64_t(rd()) << 32) ^ uint64_t(rd());
    } catch (...) {
        r = 0;
    }
    uint64_t z = r ^ (seq.fetch_add(1, std::memory_order_relaxed) + 1)
                   ^ uint64_t(std::chrono::steady_clock::now().time_since_epoch().count())
                   ^ uint64_t(reinterpret_cast<uintptr_t>(&seq));
    // SplitMix64 finalizer for clean distribution across all 64 bits.
    z += 0x9e3779b97f4a7c15ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    z ^= (z >> 31);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "aseries-state-%016llx.asst", static_cast<unsigned long long>(z));
    return std::string(buf);
}

inline bool read_state_file_bounded(const std::filesystem::path& path, size_t max_bytes,
                                    std::vector<uint8_t>& out, std::string* err = nullptr)
{
    out.clear();
    auto fail = [&](const std::string& why) {
        out.clear();
        if (err) *err = why;
        return false;
    };
    if (path.empty()) return fail("state file path is empty");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec)
        return fail("state file is not a regular file");
    const uintmax_t sz = std::filesystem::file_size(path, ec);
    if (ec) return fail("cannot read state file size");
    if (sz == 0) return fail("state file is empty");
    if (sz > uintmax_t(max_bytes)) return fail("state file exceeds size limit");

    std::ifstream f(path, std::ios::binary);
    if (!f) return fail("cannot open state file");
    out.resize(size_t(sz));
    f.read(reinterpret_cast<char*>(out.data()), std::streamsize(sz));
    if (!f || f.gcount() != std::streamsize(sz))
        return fail("short read from state file");
    if (f.peek() != std::ifstream::traits_type::eof())
        return fail("state file grew while reading");
    return true;
}

// Process-wide registry mapping canonical external .asst paths to their live Processor* owner.
// Prevents duplicated DAW tracks in the same host process from clobbering one another's .asst file.
class ActiveStateClaims {
public:
    static std::string normalize_key(const std::filesystem::path& path)
    {
        if (path.empty()) return {};
        std::error_code ec;
        std::filesystem::path norm = std::filesystem::weakly_canonical(path, ec);
        if (ec) norm = path.lexically_normal();
        std::string key = state_path_to_utf8(norm);
        if (key.empty()) return {};
#if defined(_WIN32) || defined(__APPLE__)
        for (char& c : key) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x80 && u >= 'A' && u <= 'Z') c = char(u + ('a' - 'A'));
        }
#endif
        return key;
    }

    // Claims `path` for `owner`. Idempotent if `owner` already owns `path`; fails if another owner holds it.
    bool claim(const void* owner, const std::filesystem::path& path)
    {
        if (!owner || path.empty()) return false;
        const std::string key = normalize_key(path);
        if (key.empty()) return false;
        std::lock_guard<std::mutex> l(m_);
        if (auto it = by_key_.find(key); it != by_key_.end()) {
            if (it->second != owner) return false;
            return true;
        }
        if (auto prev = by_owner_.find(owner); prev != by_owner_.end()) {
            if (auto kit = by_key_.find(prev->second); kit != by_key_.end() && kit->second == owner)
                by_key_.erase(kit);
            prev->second = key;
        } else {
            by_owner_.emplace(owner, key);
        }
        by_key_.emplace(key, owner);
        return true;
    }

    void release(const void* owner)
    {
        if (!owner) return;
        std::lock_guard<std::mutex> l(m_);
        auto it = by_owner_.find(owner);
        if (it == by_owner_.end()) return;
        if (auto kit = by_key_.find(it->second); kit != by_key_.end() && kit->second == owner)
            by_key_.erase(kit);
        by_owner_.erase(it);
    }

    static ActiveStateClaims& global()
    {
        static ActiveStateClaims instance;
        return instance;
    }

private:
    std::mutex m_;
    std::unordered_map<std::string, const void*> by_key_;
    std::unordered_map<const void*, std::string> by_owner_;
};

}  // namespace aseries
