// gmtime_r / localtime_r / timegm for Windows (MinGW has the _s forms and _mkgmtime instead).
#pragma once

#include <ctime>

#if defined(_WIN32)
inline std::tm* gmtime_r(const std::time_t* t, std::tm* out) { return gmtime_s(out, t) == 0 ? out : nullptr; }
inline std::tm* localtime_r(const std::time_t* t, std::tm* out) { return localtime_s(out, t) == 0 ? out : nullptr; }
inline std::time_t timegm(std::tm* tm) { return _mkgmtime(tm); }
#endif
