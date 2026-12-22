// RS7000: stand-in for S-MU2000's dsp/fx_native.h.
//
// S-MU2000 can replace the chip's MEG effects DSP with hand-written C++ effects
// (MU2000/XG specific).  That layer is not vendored here: the MEG interpreter
// (and its JIT) run the effect microcode the RS7000 firmware loads, exactly as
// the chip does.  swp30.cpp has the native-effects blocks wrapped in
// `#if SWP30_NATIVE_FX`; they are off.
#pragma once

#ifndef SWP30_NATIVE_FX
#define SWP30_NATIVE_FX 0
#endif

namespace smu2000::dsp {
class native_fx;     // never instantiated; swp30_device only keeps a null pointer to it
}
