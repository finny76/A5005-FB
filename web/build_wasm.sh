#!/bin/sh
# Builds web/aseries.wasm with plain clang + a WASI sysroot (no Emscripten needed).
#   Ubuntu 24.04: apt install clang lld wasi-libc libc++-18-dev-wasm32 libc++abi-18-dev-wasm32 libclang-rt-18-dev-wasm32
#   Others: point WASI_SYSROOT at a wasi-sdk sysroot (wasi-sdk-*/share/wasi-sysroot) and CXX at its clang++.
set -e
cd "$(dirname "$0")/.."
CXX=${CXX:-clang++}
SYSROOT=${WASI_SYSROOT:+--sysroot=$WASI_SYSROOT}
SMU=third_party/s-mu2000/src
OUT=web/aseries.wasm
SRCS="$SMU/compat/compat.cpp $SMU/mame/cpu/sh.cpp $SMU/mame/cpu/sh2.cpp $SMU/mame/cpu/sh2_jit.cpp $SMU/mame/cpu/sh7042.cpp
 $SMU/mame/cpu/sh_adc.cpp $SMU/mame/cpu/sh_bsc.cpp $SMU/mame/cpu/sh_cmt.cpp $SMU/mame/cpu/sh_dmac.cpp $SMU/mame/cpu/sh_intc.cpp
 $SMU/mame/cpu/sh_mtu.cpp $SMU/mame/cpu/sh_port.cpp $SMU/mame/cpu/sh_sci.cpp
 $SMU/mame/sound/swp30.cpp $SMU/mame/sound/swp30_jit.cpp
 src/a4000.cpp src/board_state.cpp src/aieb1.cpp src/rs7000lcd/sed1335.cpp web/aseries_wasm.cpp"
mkdir -p build-wasm
OBJS=""
for s in $SRCS; do
  o=build-wasm/$(echo "$s" | tr '/' '_').o
  $CXX --target=wasm32-wasi $SYSROOT -std=c++20 -O2 -fno-exceptions -DNDEBUG -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_MMAN \
       -I$SMU -I$SMU/compat -I$SMU/mame/sound -Isrc -c "$s" -o "$o" &
  OBJS="$OBJS $o"
done
wait
$CXX --target=wasm32-wasi $SYSROOT -O2 -mexec-model=reactor $OBJS -o $OUT \
  -Wl,--export-dynamic -Wl,-z,stack-size=1048576 -Wl,--initial-memory=67108864 -Wl,--max-memory=2147483648 \
  -lwasi-emulated-signal -lwasi-emulated-mman
echo "built $OUT ($(wc -c < $OUT) bytes)"
