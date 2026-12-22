# Cross-compiles for 64-bit Windows from Linux / WSL with clang (LLVM) and MinGW-w64's headers and libraries:
#   sudo apt install clang lld llvm mingw-w64
#   cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/clang-mingw-w64-x86_64.cmake -DCMAKE_BUILD_TYPE=Release
# clang targets x86_64-w64-mingw32 and uses MinGW-w64's GCC runtime (libstdc++, the "-posix" thread model) and lld to link.
# Everything is linked statically: the .exe / .vst3 needs no MinGW DLLs.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(TRIPLE x86_64-w64-mingw32)
find_program(CMAKE_C_COMPILER NAMES clang REQUIRED)
find_program(CMAKE_CXX_COMPILER NAMES clang++ REQUIRED)
find_program(CMAKE_RC_COMPILER NAMES llvm-windres ${TRIPLE}-windres)
find_program(CMAKE_AR NAMES llvm-ar ${TRIPLE}-ar)
find_program(CMAKE_RANLIB NAMES llvm-ranlib ${TRIPLE}-ranlib)
set(CMAKE_C_COMPILER_TARGET ${TRIPLE})
set(CMAKE_CXX_COMPILER_TARGET ${TRIPLE})
# MinGW-w64's libstdc++ keeps its thread_local data (std::call_once's) in emulated TLS, as GCC does
set(CMAKE_C_FLAGS_INIT "-femulated-tls")
set(CMAKE_CXX_FLAGS_INIT "-femulated-tls")
set(CMAKE_FIND_ROOT_PATH /usr/${TRIPLE})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld -static -static-libgcc -static-libstdc++")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld -static -static-libgcc -static-libstdc++")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld -static -static-libgcc -static-libstdc++")
# run the test programs under Wine when ctest is used on Linux
find_program(WINE_EXE NAMES wine wine64)
if(WINE_EXE)
  set(CMAKE_CROSSCOMPILING_EMULATOR ${WINE_EXE})
endif()
