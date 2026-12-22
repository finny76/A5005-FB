# A-Series as a plug-in (JUCE 7), as RS7007's: VST3 and CLAP for Windows and Linux; AU, VST3 and CLAP for macOS.  Built when the
# top-level CMakeLists.txt is configured with -DASERIES_PLUGIN=ON (-DASERIES_CLAP=ON adds CLAP).  .github/workflows/plugins.yml
# builds and packs all three platforms (scripts/package_plugins.sh); by hand:
#
#   Windows, cross-built from Linux / WSL with clang and MinGW-w64's libraries:
#   cmake -S . -B build-win -G Ninja -DASERIES_PLUGIN=ON -DASERIES_CLAP=ON -DCMAKE_TOOLCHAIN_FILE=cmake/clang-mingw-w64-x86_64.cmake -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-win --target ASeries_VST3 ASeries_CLAP
#   Linux (clang; JUCE's link-time optimisation needs LLVM's ar and lld):
#   cmake -S . -B build-linux -G Ninja -DASERIES_PLUGIN=ON -DASERIES_CLAP=ON -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang
#         -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_AR=/usr/bin/llvm-ar -DCMAKE_RANLIB=/usr/bin/llvm-ranlib -DCMAKE_MODULE_LINKER_FLAGS=-fuse-ld=lld
#   cmake --build build-linux --target ASeries_VST3 ASeries_CLAP
#   macOS (universal: Apple silicon and Intel):
#   cmake -S . -B build-mac -G Xcode -DASERIES_PLUGIN=ON -DASERIES_CLAP=ON "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
#   cmake --build build-mac --config Release --target ASeries_AU ASeries_VST3 ASeries_CLAP
#   -> <build>/plugin/ASeries_artefacts/Release/{VST3/A-Series.vst3, CLAP/A-Series.clap, AU/A-Series.component}
#
# JUCE: -DASERIES_JUCE_DIR=<a JUCE 7 checkout>, or it is downloaded (JUCE 7.0.12) at configure time.  JUCE is GPLv3 / commercial:
# A-Series itself is GPLv3 as well (LICENSE, NOTICE.md).
#
# MinGW details (as RS7007's): <cstring> / <cstdlib> are included first (juce_core leaves them to platform headers MinGW does not
# pull in), and the VST3 moduleinfo.json step is off (it runs a Windows program at build time).
cmake_minimum_required(VERSION 3.22)
if(APPLE)
  set(ASERIES_FORMATS VST3 AU)                       # (C / OBJC / OBJCXX: enabled by the top-level CMakeLists.txt)
  # JUCE builds its helper tool juceaide at configure time in a CMake run of its own, which only sees the environment:
  # without this it targets the Mac's own macOS, and on macOS 15 SDKs JUCE 7's CGWindowListCreateImage no longer compiles
  if(NOT DEFINED ENV{MACOSX_DEPLOYMENT_TARGET})
    set(ENV{MACOSX_DEPLOYMENT_TARGET} ${CMAKE_OSX_DEPLOYMENT_TARGET})
  endif()
else()
  set(ASERIES_FORMATS VST3)
endif()

set(ASERIES_JUCE_DIR "" CACHE PATH "A JUCE 7 checkout (empty: download JUCE 7.0.12)")
if(ASERIES_JUCE_DIR)
  add_subdirectory(${ASERIES_JUCE_DIR} ${CMAKE_BINARY_DIR}/JUCE)
else()
  include(FetchContent)
  FetchContent_Declare(juce GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 7.0.12 GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(juce)
endif()

set(ASERIES_VERSION 0.7.6)                          # (a release tag v0.7.6 sets it: .github/workflows/plugins.yml)
set(ASERIES_HOMEPAGE "https://github.com/sneak-thief/A-Series" CACHE STRING "the page Settings links to (A-Series on GitHub)")

# -DASERIES_EFFECT=ON: the same plug-in listed as an audio EFFECT (a music effect for AU, "Fx" for VST3, audio-effect for CLAP) under the
# name "A-Series FX" and its own plug-in code, so that hosts that only hand audio inputs to effects (Ableton Live, Logic, FL Studio, ...)
# route a track's audio to the board's A/D input.  MIDI still reaches it.  Both builds can be installed side by side.
option(ASERIES_EFFECT "Build as an audio effect (A-Series FX) instead of an instrument" OFF)
if(ASERIES_EFFECT)
  set(ASERIES_NAME "A-Series FX")
  set(ASERIES_CODE A5k6)
  set(ASERIES_BUNDLE_ID net.aseries.plugin.fx)
  set(ASERIES_CLAP_ID io.github.sneak-thief.a-series-fx)
  set(ASERIES_IS_SYNTH FALSE)
  set(ASERIES_AU_TYPE kAudioUnitType_MusicEffect)
  set(ASERIES_VST3_CAT Fx)
  set(ASERIES_CLAP_FEAT audio-effect stereo)
else()
  set(ASERIES_NAME "A5005-FastBrowse")
  set(ASERIES_CODE F5b1)
  set(ASERIES_BUNDLE_ID net.aseries.fastbrowse)
  set(ASERIES_CLAP_ID net.aseries.fastbrowse)
  set(ASERIES_IS_SYNTH TRUE)
  set(ASERIES_AU_TYPE kAudioUnitType_MusicDevice)
  set(ASERIES_VST3_CAT Instrument Sampler)
  set(ASERIES_CLAP_FEAT instrument sampler stereo)
endif()

juce_add_plugin(ASeries
  PRODUCT_NAME "${ASERIES_NAME}"
  VERSION ${ASERIES_VERSION}
  COMPANY_NAME "A-Series"
  BUNDLE_ID "${ASERIES_BUNDLE_ID}"
  PLUGIN_MANUFACTURER_CODE A5k5
  PLUGIN_CODE ${ASERIES_CODE}
  FORMATS ${ASERIES_FORMATS}
  AU_MAIN_TYPE ${ASERIES_AU_TYPE}
  IS_SYNTH ${ASERIES_IS_SYNTH}
  NEEDS_MIDI_INPUT TRUE
  NEEDS_MIDI_OUTPUT TRUE
  IS_MIDI_EFFECT FALSE
  EDITOR_WANTS_KEYBOARD_FOCUS TRUE
  VST3_CATEGORIES ${ASERIES_VST3_CAT}
  COPY_PLUGIN_AFTER_BUILD FALSE
  VST3_AUTO_MANIFEST FALSE)

# the panel's artwork (tools/capture_plugin_art.js makes it from the panel page)
juce_add_binary_data(ASeriesArt SOURCES assets/panel.svg assets/pot_master.svg assets/pot_rec.svg assets/knob_strip.png
                                       assets/panel_a4004.svg assets/knob_strip_a4004.png)
set_target_properties(ASeriesArt PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_sources(ASeries PRIVATE
  source/PluginProcessor.cpp
  source/PluginEditor.cpp
  source/PanelView.cpp
  source/Media.cpp
  source/MingwCompat.cpp
  source/EditorModel.cpp
  source/EditorView.cpp)
target_include_directories(ASeries PRIVATE source)
target_compile_features(ASeries PRIVATE cxx_std_20)
target_compile_definitions(ASeries PUBLIC
  JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0 JUCE_DISPLAY_SPLASH_SCREEN=0
  JUCE_REPORT_APP_USAGE=0 JUCE_USE_FLAC=0 JUCE_USE_OGGVORBIS=0
  "ASERIES_VERSION=\"${ASERIES_VERSION}\"" "ASERIES_HOMEPAGE=\"${ASERIES_HOMEPAGE}\"")
# CLAP (https://cleveraudio.org): JUCE 7 has no CLAP format; free-audio's clap-juce-extensions adds an ASeries_CLAP target that
# wraps the same processor and editor.  -DASERIES_CLAP_EXT_DIR=<a checkout with its submodules>, or it is downloaded.
option(ASERIES_CLAP "Also build the plug-in as CLAP (clap-juce-extensions)" OFF)
set(ASERIES_CLAP_EXT_DIR "" CACHE PATH "A clap-juce-extensions checkout (empty: download it)")
if(ASERIES_CLAP)
  if(ASERIES_CLAP_EXT_DIR)
    add_subdirectory(${ASERIES_CLAP_EXT_DIR} ${CMAKE_BINARY_DIR}/clap-juce-extensions EXCLUDE_FROM_ALL)
  else()
    include(FetchContent)
    FetchContent_Declare(clap_juce_extensions
      GIT_REPOSITORY https://github.com/free-audio/clap-juce-extensions.git
      GIT_TAG 7adee3a1bd4684d4caa5601100e364abccff4b4d   # 2026-10-06 (CLAP 1.2.7), as RS7007's
      GIT_SUBMODULES_RECURSE TRUE)
    FetchContent_MakeAvailable(clap_juce_extensions)
  endif()
  clap_juce_extensions_plugin(TARGET ASeries
    CLAP_ID "${ASERIES_CLAP_ID}"
    CLAP_FEATURES ${ASERIES_CLAP_FEAT})
endif()

if(UNIX AND NOT APPLE)
  # Linux: libstdc++ and libgcc linked in, so the plug-in does not depend on the host's C++ runtime
  foreach(t ASeries_VST3 ASeries_CLAP)
    if(TARGET ${t})
      target_link_options(${t} PRIVATE -static-libgcc -static-libstdc++)
    endif()
  endforeach()
endif()

if(MINGW)
  target_compile_options(ASeries PRIVATE "SHELL:-include cstring" "SHELL:-include cstdlib")
  if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    # Keep MingwCompat.cpp out of LTO so --wrap on libmingw32's TLS destructor registration binds reliably in both GNU ld and lld
    set_source_files_properties(source/MingwCompat.cpp PROPERTIES COMPILE_OPTIONS "-fno-lto")
  endif()
  # one DLL with nothing beside it: libstdc++, libgcc and winpthread linked in
  foreach(t ASeries ASeries_VST3 ASeries_CLAP)
    if(TARGET ${t})
      target_link_options(${t} PRIVATE -static -static-libgcc -static-libstdc++)
    endif()
  endforeach()
  if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    foreach(t ASeries_VST3 ASeries_CLAP)
      if(TARGET ${t})
        target_link_options(${t} PRIVATE
          -Wl,-u,__wrap____w64_mingwthr_add_key_dtor
          -Wl,-u,__wrap____w64_mingwthr_remove_key_dtor
          -Wl,--wrap=___w64_mingwthr_add_key_dtor
          -Wl,--wrap=___w64_mingwthr_remove_key_dtor)
      endif()
    endforeach()
  endif()
endif()
target_link_libraries(ASeries
  PRIVATE a4000board aseriessvg ASeriesArt juce::juce_audio_utils
  PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags)

# Tests: a host that loads A-Series.vst3 and plays it into a WAV file, and the editor drawn to a PNG file.
option(ASERIES_PLUGIN_TESTS "Build the plug-in's test programs" OFF)
if(ASERIES_PLUGIN_TESTS)
  juce_add_console_app(aseries_vst3_host PRODUCT_NAME "aseries_vst3_host" VERSION 0.1.0)
  target_sources(aseries_vst3_host PRIVATE tests/vst3_host.cpp source/MingwCompat.cpp)
  target_link_libraries(aseries_vst3_host PRIVATE juce::juce_audio_processors juce::juce_audio_formats juce::juce_audio_utils
                        juce::juce_recommended_config_flags)
  if(MINGW)
    target_compile_options(aseries_vst3_host PRIVATE "SHELL:-include cstring" "SHELL:-include cstdlib")
    target_link_options(aseries_vst3_host PRIVATE -static -static-libgcc -static-libstdc++)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
      target_link_options(aseries_vst3_host PRIVATE
        -Wl,-u,__wrap____w64_mingwthr_add_key_dtor
        -Wl,-u,__wrap____w64_mingwthr_remove_key_dtor
        -Wl,--wrap=___w64_mingwthr_add_key_dtor
        -Wl,--wrap=___w64_mingwthr_remove_key_dtor)
    endif()
  endif()
  if(ASERIES_CLAP AND UNIX AND NOT APPLE)
    # a CLAP host with only the CLAP headers: loads A-Series.clap and checks it (tests/clap_host.cpp, from RS7007's)
    add_executable(aseries_clap_host tests/clap_host.cpp)
    target_include_directories(aseries_clap_host PRIVATE ${clap_juce_extensions_SOURCE_DIR}/clap-libs/clap/include
                               ${ASERIES_CLAP_EXT_DIR}/clap-libs/clap/include)
    target_link_libraries(aseries_clap_host PRIVATE X11 ${CMAKE_DL_LIBS})
  endif()

  if(ASERIES_JUCE_DIR)
    set(ASERIES_JUCE_MODS "${ASERIES_JUCE_DIR}/modules")
  else()
    set(ASERIES_JUCE_MODS "${juce_SOURCE_DIR}/modules")
  endif()
  add_executable(aseries_plugin_audio_in_test tests/plugin_audio_in_test.cpp)
  target_compile_features(aseries_plugin_audio_in_test PRIVATE cxx_std_20)
  target_include_directories(aseries_plugin_audio_in_test PRIVATE source ../src
    ${ASERIES_JUCE_MODS}
    ${ASERIES_JUCE_MODS}/juce_audio_processors/format_types/VST3_SDK)
  target_link_libraries(aseries_plugin_audio_in_test PRIVATE ASeries)

  add_executable(aseries_plugin_size_test tests/plugin_size_test.cpp)
  target_compile_features(aseries_plugin_size_test PRIVATE cxx_std_20)
  target_include_directories(aseries_plugin_size_test PRIVATE source ../src ${ASERIES_JUCE_MODS})
  target_link_libraries(aseries_plugin_size_test PRIVATE ASeries)

  add_executable(aseries_panel_input_test tests/panel_input_test.cpp)
  target_compile_features(aseries_panel_input_test PRIVATE cxx_std_20)
  target_include_directories(aseries_panel_input_test PRIVATE source ../src ${ASERIES_JUCE_MODS})
  target_link_libraries(aseries_panel_input_test PRIVATE ASeries)

  add_executable(aseries_plugin_state_test tests/plugin_state_test.cpp)
  target_compile_features(aseries_plugin_state_test PRIVATE cxx_std_20)
  target_include_directories(aseries_plugin_state_test PRIVATE source ../src ${ASERIES_JUCE_MODS})
  target_link_libraries(aseries_plugin_state_test PRIVATE ASeries)

  if(MINGW)
    foreach(t aseries_plugin_audio_in_test aseries_panel_input_test aseries_plugin_state_test aseries_plugin_size_test)
      target_compile_options(${t} PRIVATE "SHELL:-include cstring" "SHELL:-include cstdlib")
      target_link_options(${t} PRIVATE -static -static-libgcc -static-libstdc++)
      if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        target_link_options(${t} PRIVATE
          -Wl,-u,__wrap____w64_mingwthr_add_key_dtor
          -Wl,-u,__wrap____w64_mingwthr_remove_key_dtor
          -Wl,--wrap=___w64_mingwthr_add_key_dtor
          -Wl,--wrap=___w64_mingwthr_remove_key_dtor)
      endif()
    endforeach()
  endif()
  if(ASERIES_CLAP)
    add_dependencies(aseries_plugin_audio_in_test ASeries_VST3 ASeries_CLAP)
    add_test(NAME plugin_audio_in COMMAND aseries_plugin_audio_in_test $<TARGET_FILE:ASeries_VST3> $<TARGET_FILE:ASeries_CLAP>)
  else()
    add_dependencies(aseries_plugin_audio_in_test ASeries_VST3)
    add_test(NAME plugin_audio_in COMMAND aseries_plugin_audio_in_test $<TARGET_FILE:ASeries_VST3>)
  endif()
  add_test(NAME panel_input COMMAND aseries_panel_input_test)
  add_test(NAME plugin_size COMMAND aseries_plugin_size_test)
  add_test(NAME plugin_state COMMAND aseries_plugin_state_test)
endif()
