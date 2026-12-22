// JUCE built with clang for Windows calls the UCRT's _get_tzname (juce::Time::getTimeZone); MinGW-w64's default C runtime
// (msvcrt) has no _get_tzname, so this supplies it from tzname.
#if defined(__MINGW32__) && !defined(_UCRT)
#include <cerrno>
#include <cstring>
#include <ctime>

extern "C" {
static errno_t aseries_get_tzname(size_t* len, char* buf, size_t size, int index)
{
    if (index < 0 || index > 1 || (buf == nullptr && size != 0)) return EINVAL;
    const char* z = _tzname[index] ? _tzname[index] : "";
    const size_t n = std::strlen(z) + 1;
    if (len) *len = n;
    if (buf == nullptr) return 0;
    if (size < n) { if (size) buf[0] = 0; return ERANGE; }
    std::memcpy(buf, z, n);
    return 0;
}
// the header declares it __declspec(dllimport): callers go through this import pointer
errno_t (*__imp__get_tzname)(size_t*, char*, size_t, int) = aseries_get_tzname;
}
#endif

// MinGW-w64 static builds with -femulated-tls (win32-thread gthr / libgcc emutls): on FreeLibrary, Windows runs PE TLS callbacks
// (__mingw_TLScallback(DLL_PROCESS_DETACH) -> __mingwthr_run_key_dtors -> emutls_destroy) BEFORE DllMainCRTStartup's atexit/static
// destructors (std::ios_base::Init::~Init -> std::uncaught_exception -> __cxa_get_globals -> __emutls_get_address).
// MinGW-w64's __mingwthr_run_key_dtors frees the emutls array without calling TlsSetValue(key, nullptr), leaving a dangling pointer
// in the TLS slot that crashes __emutls_get_address during DLL unload.  Wrapping ___w64_mingwthr_add_key_dtor clears the TLS slot
// before invoking each registered destructor (matching POSIX pthread_key destructor semantics).
#if defined(__MINGW32__) && defined(__x86_64__)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <utility>

extern "C" {
int __real____w64_mingwthr_add_key_dtor(DWORD key, void (*dtor)(void*));
int __real____w64_mingwthr_remove_key_dtor(DWORD key);
}

namespace {
constexpr size_t kMaxTlsKeys = 64;
struct TlsKeySlot {
    std::atomic<int> used;
    DWORD key;
    void (*dtor)(void*);
};
constinit TlsKeySlot g_tls_slots[kMaxTlsKeys] = {};

template <size_t I>
void __cdecl tls_dtor_trampoline(void* val) noexcept
{
    const DWORD key = g_tls_slots[I].key;
    auto fn = g_tls_slots[I].dtor;
    TlsSetValue(key, nullptr);
    if (fn) fn(val);
}

struct TlsTrampolineTable {
    void (__cdecl *fn[kMaxTlsKeys])(void*);
};

template <size_t... Is>
constexpr TlsTrampolineTable make_tls_trampolines(std::index_sequence<Is...>) noexcept
{
    return TlsTrampolineTable{{ &tls_dtor_trampoline<Is>... }};
}

constexpr TlsTrampolineTable g_tls_trampolines = make_tls_trampolines(std::make_index_sequence<kMaxTlsKeys>{});
}  // namespace

extern "C" __attribute__((used)) int __wrap____w64_mingwthr_add_key_dtor(DWORD key, void (*dtor)(void*))
{
    if (!dtor) return __real____w64_mingwthr_add_key_dtor(key, dtor);
    for (size_t i = 0; i < kMaxTlsKeys; ++i) {
        int expected = 0;
        if (g_tls_slots[i].used.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            g_tls_slots[i].key = key;
            g_tls_slots[i].dtor = dtor;
            const int rc = __real____w64_mingwthr_add_key_dtor(key, g_tls_trampolines.fn[i]);
            if (rc != 0) {
                g_tls_slots[i].dtor = nullptr;
                g_tls_slots[i].key = 0;
                g_tls_slots[i].used.store(0, std::memory_order_release);
            }
            return rc;
        }
    }
    return __real____w64_mingwthr_add_key_dtor(key, dtor);
}

extern "C" __attribute__((used)) int __wrap____w64_mingwthr_remove_key_dtor(DWORD key)
{
    const int rc = __real____w64_mingwthr_remove_key_dtor(key);
    for (size_t i = 0; i < kMaxTlsKeys; ++i) {
        if (g_tls_slots[i].used.load(std::memory_order_acquire) && g_tls_slots[i].key == key) {
            g_tls_slots[i].dtor = nullptr;
            g_tls_slots[i].key = 0;
            g_tls_slots[i].used.store(0, std::memory_order_release);
            break;
        }
    }
    return rc;
}
#endif
