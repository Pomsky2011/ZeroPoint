cmake_minimum_required(VERSION 3.16)
project(ZeroPoint VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Default to an optimized build. Without this a plain `cmake ..` produces an
# unoptimized (-O0) binary, which runs the cycle-accurate master clock several
# times slower than real time. Callers can still override with
# -DCMAKE_BUILD_TYPE=Debug.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
    message(STATUS "No build type specified; defaulting to Release")
endif()

# Enable link-time optimization for optimized builds. The master clock crosses
# translation units every cycle (System -> PPU/Display/DMA); LTO lets those hot
# calls inline, which roughly halves per-cycle overhead. Skipped if the
# toolchain doesn't support it (e.g. some cross builds).
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT ZP_IPO_SUPPORTED OUTPUT ZP_IPO_ERROR)
    if(ZP_IPO_SUPPORTED)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
        message(STATUS "Link-time optimization (IPO/LTO) enabled")
    else()
        message(STATUS "LTO not supported by toolchain: ${ZP_IPO_ERROR}")
    endif()
endif()

# Platform detection
# CMAKE_SYSTEM_NAME is "Windows" when cross-compiling via toolchain file
if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(PLATFORM_WINDOWS TRUE)
elseif(APPLE)
    set(PLATFORM_MACOS TRUE)
elseif(UNIX)
    set(PLATFORM_LINUX TRUE)
endif()

# When cross-compiling for Windows from Linux, CMAKE_CROSSCOMPILING is TRUE
# and CMAKE_HOST_SYSTEM_NAME is "Linux"
if(CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(CROSS_WINDOWS TRUE)
    message(STATUS "Cross-compiling for Windows (MinGW-w64)")
endif()

# Find SDL2
if(CROSS_WINDOWS)
    # AUR mingw-w64-sdl2 installs CMake config into the MinGW sysroot
    find_package(SDL2 CONFIG REQUIRED)
elseif(PLATFORM_WINDOWS)
    find_package(SDL2 CONFIG QUIET)
    if(NOT SDL2_FOUND)
        find_package(SDL2 REQUIRED)
    endif()
elseif(PLATFORM_MACOS)
    # Homebrew SDL2 (respects -DCMAKE_PREFIX_PATH=$(brew --prefix))
    find_package(SDL2 QUIET)
    if(NOT SDL2_FOUND)
        find_library(SDL2_LIBRARIES SDL2 REQUIRED)
        find_path(SDL2_INCLUDE_DIRS SDL.h PATH_SUFFIXES SDL2 REQUIRED)
    endif()
elseif(PLATFORM_LINUX)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SDL2 REQUIRED sdl2)
endif()

# Find Vulkan
if(CROSS_WINDOWS)
    # AUR mingw-w64-vulkan-headers + mingw-w64-vulkan-icd-loader
    find_package(Vulkan REQUIRED)
else()
    find_package(Vulkan REQUIRED)
endif()

# Find Qt6 (no Qt5 fallback — we require Qt6)
if(CROSS_WINDOWS)
    # mingw-w64-qt6-base installs CMake config into the MinGW sysroot.
    # QT_HOST_PATH must point to native Qt6 for moc/uic/rcc (set by toolchain file).
    find_package(Qt6 COMPONENTS Core Widgets REQUIRED)
    set(QT_VERSION_MAJOR 6)
else()
    find_package(Qt6 COMPONENTS Core Widgets QUIET)
    if(NOT Qt6_FOUND)
        find_package(Qt5 COMPONENTS Core Widgets REQUIRED)
        set(QT_VERSION_MAJOR 5)
    else()
        set(QT_VERSION_MAJOR 6)
    endif()
endif()

# Set automatic MOC, UIC, and RCC
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# Include directories
include_directories(${CMAKE_SOURCE_DIR}/include)
include_directories(${SDL2_INCLUDE_DIRS})
include_directories(${Vulkan_INCLUDE_DIRS})

# Platform-specific compile options
if(CROSS_WINDOWS)
    # MinGW cross-compile flags
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS WINVER=0x0A00 _WIN32_WINNT=0x0A00)
    add_compile_options(-Wall -Wextra)
    # Static link the MinGW runtime so the .exe doesn't need libgcc/libstdc++ DLLs
    add_link_options(-static-libgcc -static-libstdc++)
elseif(PLATFORM_WINDOWS)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
    add_compile_options(/W3)
    add_compile_definitions(WINVER=0x0A00 _WIN32_WINNT=0x0A00)
elseif(PLATFORM_LINUX OR PLATFORM_MACOS)
    add_compile_options(-Wall -Wextra)
endif()

# Core emulator library — pure emulation (CPU/PPU/APU/DMA/Display/System/ROM),
# no rendering backend. Links nothing but the standard library so it can be
# embedded by any frontend (SDL, Qt, Vulkan, or a future libretro/BizHawk-style
# host) without dragging in a graphics API it doesn't use.
set(CORE_SOURCES
    src/display.cpp
    src/rom.cpp
    src/dma.cpp
    src/ppu.cpp
    src/ppu_draw.cpp
    src/ppu_jit.cpp
    src/apu.cpp
    src/apu_hle.cpp
    src/cpu.cpp
    src/idle_detect.cpp
    src/cpu_instructions.cpp
    src/system.cpp
    src/default_boot_rom.cpp
    src/boot_hle/boot_hle.cpp
    src/movie.cpp
    src/save_file.cpp
)

set(CORE_HEADERS
    include/display.h
    include/rom.h
    include/dma.h
    include/ppu.h
    include/ppu_jit.h
    include/apu.h
    include/cpu.h
    include/movie.h
    include/save_file.h
)

add_library(zeropoint_core STATIC ${CORE_SOURCES} ${CORE_HEADERS})

# Host end of the debug serial port (stdio / file / FIFO / TCP). Separate from the core: it needs threads and sockets.
find_package(Threads REQUIRED)
add_library(zeropoint_serial_host STATIC src/serial_host.cpp include/serial_host.h)
target_include_directories(zeropoint_serial_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(zeropoint_serial_host PUBLIC Threads::Threads)
if(WIN32 OR CROSS_WINDOWS OR PLATFORM_WINDOWS)
    target_link_libraries(zeropoint_serial_host PUBLIC ws2_32)
endif()

# SDL2 rendering/input backend (Window). Leaf consumer of zeropoint_core, not
# part of it — only frontends that actually want an SDL window link this.
add_library(zeropoint_sdl_window STATIC
    src/window.cpp
    include/window.h
)
if(CROSS_WINDOWS OR PLATFORM_WINDOWS)
    target_link_libraries(zeropoint_sdl_window zeropoint_core SDL2::SDL2)
else()
    target_link_libraries(zeropoint_sdl_window zeropoint_core $<IF:$<OR:$<BOOL:${CROSS_WINDOWS}>,$<BOOL:${PLATFORM_WINDOWS}>>,SDL2::SDL2,${SDL2_LIBRARIES}>)
endif()

# Vulkan rendering backend (VulkanWindow). Same idea: a leaf consumer, not core.
add_library(zeropoint_vulkan_window STATIC
    src/vulkan_window.cpp
    include/vulkan_window.h
)
target_link_libraries(zeropoint_vulkan_window zeropoint_core Vulkan::Vulkan)

# SDL frontend (old standalone version)
add_executable(zeropoint_sdl
    src/main.cpp
)
if(CROSS_WINDOWS OR PLATFORM_WINDOWS)
    target_link_libraries(zeropoint_sdl zeropoint_sdl_window zeropoint_serial_host zeropoint_core SDL2::SDL2)
else()
    target_link_libraries(zeropoint_sdl zeropoint_sdl_window zeropoint_serial_host zeropoint_core $<IF:$<OR:$<BOOL:${CROSS_WINDOWS}>,$<BOOL:${PLATFORM_WINDOWS}>>,SDL2::SDL2,${SDL2_LIBRARIES}>)
endif()

# Qt frontend
set(QT_SOURCES
    qt/main.cpp
    qt/mainwindow.cpp
    qt/configdialog.cpp
    qt/emulatorwidget.cpp
    qt/audiooutput.cpp
    qt/keycapturebutton.cpp
    qt/serialconsole.cpp
)

set(QT_HEADERS
    qt/mainwindow.h
    qt/configdialog.h
    qt/emulatorwidget.h
    qt/audiooutput.h
    qt/keycapturebutton.h
    qt/serialconsole.h
    qt/keybindings.h
)

set(QT_UI
    qt/mainwindow.ui
    qt/configdialog.ui
)

add_executable(zeropoint_qt ${QT_SOURCES} ${QT_HEADERS} ${QT_UI})

# uic-generated ui_*.h headers #include custom-widget headers (e.g.
# keycapturebutton.h) by bare name, resolved relative to qt/ - needed since
# that's not otherwise on the include path.
target_include_directories(zeropoint_qt PRIVATE ${CMAKE_SOURCE_DIR}/qt)

# Qt never touches window.h/vulkan_window.h — it renders via QImage — so it
# links no Vulkan and no SDL window. It does link SDL2, but only for audio
# (qt/audiooutput.cpp), the same push-mode device the SDL frontend uses.
if(CROSS_WINDOWS OR PLATFORM_WINDOWS)
    set(ZP_SDL2_TARGET SDL2::SDL2)
else()
    set(ZP_SDL2_TARGET ${SDL2_LIBRARIES})
endif()
if(QT_VERSION_MAJOR EQUAL 6)
    target_link_libraries(zeropoint_qt
        zeropoint_core
        zeropoint_serial_host
        Qt6::Core
        Qt6::Widgets
        ${ZP_SDL2_TARGET}
    )
else()
    target_link_libraries(zeropoint_qt
        zeropoint_core
        zeropoint_serial_host
        Qt5::Core
        Qt5::Widgets
        ${ZP_SDL2_TARGET}
    )
endif()

# Offscreen harness for the Qt frontend's tick loop (prints the status-bar FPS)
add_executable(bench_qt_tick tools/bench_qt_tick.cpp qt/emulatorwidget.cpp qt/audiooutput.cpp qt/emulatorwidget.h qt/audiooutput.h)
target_include_directories(bench_qt_tick PRIVATE ${CMAKE_SOURCE_DIR}/qt)
set_target_properties(bench_qt_tick PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if(QT_VERSION_MAJOR EQUAL 6)
    target_link_libraries(bench_qt_tick zeropoint_core zeropoint_serial_host Qt6::Core Qt6::Widgets ${ZP_SDL2_TARGET})
else()
    target_link_libraries(bench_qt_tick zeropoint_core zeropoint_serial_host Qt5::Core Qt5::Widgets ${ZP_SDL2_TARGET})
endif()

# The Qt frontend's movie plumbing end to end, with the emulation thread running (QT_QPA_PLATFORM=offscreen)
add_executable(test_qt_movie tools/test_qt_movie.cpp qt/emulatorwidget.cpp qt/audiooutput.cpp qt/emulatorwidget.h qt/audiooutput.h)
target_include_directories(test_qt_movie PRIVATE ${CMAKE_SOURCE_DIR}/qt)
set_target_properties(test_qt_movie PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if(QT_VERSION_MAJOR EQUAL 6)
    target_link_libraries(test_qt_movie zeropoint_core zeropoint_serial_host Qt6::Core Qt6::Widgets ${ZP_SDL2_TARGET})
else()
    target_link_libraries(test_qt_movie zeropoint_core zeropoint_serial_host Qt5::Core Qt5::Widgets ${ZP_SDL2_TARGET})
endif()

# The Qt frontend's .sav handling (QT_QPA_PLATFORM=offscreen; tools/test_save_cli.sh runs it)
add_executable(test_qt_save tools/test_qt_save.cpp qt/emulatorwidget.cpp qt/audiooutput.cpp qt/emulatorwidget.h qt/audiooutput.h)
target_include_directories(test_qt_save PRIVATE ${CMAKE_SOURCE_DIR}/qt)
set_target_properties(test_qt_save PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if(QT_VERSION_MAJOR EQUAL 6)
    target_link_libraries(test_qt_save zeropoint_core zeropoint_serial_host Qt6::Core Qt6::Widgets ${ZP_SDL2_TARGET})
else()
    target_link_libraries(test_qt_save zeropoint_core zeropoint_serial_host Qt5::Core Qt5::Widgets ${ZP_SDL2_TARGET})
endif()

# The Qt frontend's debug serial port (dev unit) end to end (QT_QPA_PLATFORM=offscreen; tools/test_serial.sh runs it)
add_executable(test_qt_serial tools/test_qt_serial.cpp qt/emulatorwidget.cpp qt/audiooutput.cpp qt/emulatorwidget.h qt/audiooutput.h)
target_include_directories(test_qt_serial PRIVATE ${CMAKE_SOURCE_DIR}/qt)
set_target_properties(test_qt_serial PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if(QT_VERSION_MAJOR EQUAL 6)
    target_link_libraries(test_qt_serial zeropoint_core zeropoint_serial_host Qt6::Core Qt6::Widgets ${ZP_SDL2_TARGET})
else()
    target_link_libraries(test_qt_serial zeropoint_core zeropoint_serial_host Qt5::Core Qt5::Widgets ${ZP_SDL2_TARGET})
endif()

# Frame-skip latching must be invisible
add_executable(test_latch_skip tools/test_latch_skip.cpp)
target_link_libraries(test_latch_skip zeropoint_core)
set_target_properties(test_latch_skip PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Differential PPU fuzzer (tick vs tickMany, or one PPU version against another)
add_executable(fuzz_ppu tools/fuzz_ppu.cpp)
target_link_libraries(fuzz_ppu zeropoint_core)
set_target_properties(fuzz_ppu PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(fuzz_queue tools/fuzz_queue.cpp)
target_link_libraries(fuzz_queue zeropoint_core)
set_target_properties(fuzz_queue PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Test ROM creation tools
add_executable(make_test_rom tools/make_test_rom.cpp)

add_executable(test_rom_bare tools/test_rom_bare.cpp)
set_target_properties(test_rom_bare PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# DMA test tool
add_executable(test_dma tools/test_dma.cpp)
target_link_libraries(test_dma zeropoint_core)

# PPU test tool
add_executable(test_ppu tools/test_ppu.cpp)
target_link_libraries(test_ppu zeropoint_core)

# Demo runner (with SDL) — Linux only (dev tool)
if(PLATFORM_LINUX)
    add_executable(run_demo tools/run_demo.cpp)
    target_link_libraries(run_demo zeropoint_sdl_window zeropoint_core ${SDL2_LIBRARIES})

    # Demo runner (with Vulkan)
    add_executable(run_demo_vulkan tools/run_demo_vulkan.cpp)
    target_link_libraries(run_demo_vulkan zeropoint_vulkan_window zeropoint_core ${SDL2_LIBRARIES} Vulkan::Vulkan)
endif()

# Demo test (no SDL)
add_executable(test_demo tools/test_demo.cpp)
target_link_libraries(test_demo zeropoint_core)

# JIT test (no SDL, for Docker testing)
add_executable(test_jit tools/test_jit.cpp)
target_link_libraries(test_jit zeropoint_core)

# ARM64 JIT debug test
add_executable(test_arm64_jit_debug tools/test_arm64_jit_debug.cpp)
target_link_libraries(test_arm64_jit_debug zeropoint_core)

# APU test tool
add_executable(test_apu tools/test_apu.cpp)
target_link_libraries(test_apu zeropoint_core)

# MMP sample-playback regression test (SST sector loading, loop points, one-shots)
add_executable(test_mmp tools/test_mmp.cpp)
target_link_libraries(test_mmp zeropoint_core)

# MMP stream port regression test (stereo PCM ring: wraps, underrun, pitch, volume, mixing)
add_executable(test_stream tools/test_stream.cpp)
target_link_libraries(test_stream zeropoint_core)

# APU clock regression test (normal/fast mode rates, APUCLK, bus contention, batched-vs-step identity)
add_executable(test_apu_clock tools/test_apu_clock.cpp)
target_link_libraries(test_apu_clock zeropoint_core)

# APU ADPCM decoder harness (driven by ZPdevtools scripts/test_adpcm.py)
add_executable(test_adpcm_apu tools/test_adpcm_apu.cpp)
target_link_libraries(test_adpcm_apu zeropoint_core)

# libzp's 32-bit helpers (zp_long.asm) against host arithmetic
add_executable(test_zp_long tools/test_zp_long.cpp)
target_link_libraries(test_zp_long zeropoint_core)

# Runs a compiled C test image (ZPdevtools/tests/cc) and prints what it recorded
add_executable(zp_run_c tools/zp_run_c.cpp)
target_link_libraries(zp_run_c zeropoint_core)

# libzp zp_cop (every COP signature) against the real boot ROM
add_executable(test_zp_cop tools/test_zp_cop.cpp)
target_link_libraries(test_zp_cop zeropoint_core)

# Plays one sample from a ZPA sound pack through the mixer (see ZPdevtools/scripts/test_zpsnd.py)
add_executable(zpa_play tools/zpa_play.cpp)
target_link_libraries(zpa_play zeropoint_core)

# Runs a ZPA pack through an APU BIOS sequencer and prints its MMP writes (diffed against zpsnd.py trace)
add_executable(test_zpa_engine tools/test_zpa_engine.cpp)
target_link_libraries(test_zpa_engine zeropoint_core)

# Boots the real ZPbootROM and checks the boot jingle end to end (needs ZPbootROM/build.sh output)
add_executable(test_boot_jingle tools/test_boot_jingle.cpp)
target_link_libraries(test_boot_jingle zeropoint_core)

# Runs the Boot ROM's COP #$F0-#$F6 trig services against ZPbootROM's trig_model.py (needs build.sh output)
add_executable(test_boot_trig tools/test_boot_trig.cpp)
target_link_libraries(test_boot_trig zeropoint_core)

# Input movies: author, inspect, verify and replay (.zpm); docs/movies.md
add_executable(zp_movie tools/zp_movie.cpp)
target_link_libraries(zp_movie zeropoint_core)

# Movies end to end: record, replay differently sliced/threaded, tampering, formats, parser robustness
add_executable(test_movie tools/test_movie.cpp)
target_link_libraries(test_movie zeropoint_core)

# Cartridge slot (yank / Stop 'n' Swop), hard vs soft reset, port 2 controller (tools/test_cart_slot.sh)
add_executable(test_cart_slot tools/test_cart_slot.cpp)
target_link_libraries(test_cart_slot zeropoint_core)

# The reset button as an NMI into the cartridge, with real built carts under the HLE and the real Boot ROM (tools/test_soft_reset.sh)
add_executable(test_soft_reset tools/test_soft_reset.cpp)
target_link_libraries(test_soft_reset zeropoint_core)

# Cartridge battery SRAM: header size code, banks $C0-$C7 mirroring, dirty flag, resets/yank/swap (docs/cart-save.md)
add_executable(test_cart_save tools/test_cart_save.cpp)
target_link_libraries(test_cart_save zeropoint_core)

# A real cartridge (ZPgameTemplate) keeping its state in save RAM across power cycles, through SaveFile (tools/run_tests.sh)
add_executable(test_game_save tools/test_game_save.cpp)
target_link_libraries(test_game_save zeropoint_core)

# The dev Boot ROM's save wipe: four shoulder inputs held on a dev unit (needs ../ZPbootROM's images; tools/run_tests.sh boot)
add_executable(test_save_wipe tools/test_save_wipe.cpp)
target_link_libraries(test_save_wipe zeropoint_core)

# Debug serial port: the dev unit's UART, its host end, and serial input in movies (docs/debug-protocol.md)
add_executable(test_serial tools/test_serial.cpp)
target_link_libraries(test_serial zeropoint_core zeropoint_serial_host)
set_target_properties(test_serial PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

# The Boot ROMs' exception entries with the real images (docs/exceptions.md; tools/test_exception.sh builds what it needs)
add_executable(test_exception tools/test_exception.cpp)
target_link_libraries(test_exception zeropoint_core zeropoint_serial_host)
set_target_properties(test_exception PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

# BLAKE2s engine ($D80060): digests, timing, rejects, determinism
add_executable(test_blake2s_engine tools/test_blake2s_engine.cpp)
target_include_directories(test_blake2s_engine PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_blake2s_engine zeropoint_core)

# Whole-system determinism: same cartridge, differently-initialised/threaded/stepped Systems, identical state hashes
add_executable(test_determinism tools/test_determinism.cpp)
target_link_libraries(test_determinism zeropoint_core)

# Differential fuzzer: random guests/TAS-style event schedules must run identically however the machine is stepped
add_executable(fuzz_determinism tools/fuzz_determinism.cpp)
target_link_libraries(fuzz_determinism zeropoint_core)

# The idle-poll skip (docs/idle-poll-skip.md) must be invisible: polling-loop guests, skip on vs off vs per-cycle
add_executable(fuzz_idle_skip tools/fuzz_idle_skip.cpp)
target_link_libraries(fuzz_idle_skip zeropoint_core)

# The native (HLE) Boot ROM against the real one: signature verification, COP #$FF, COP #$F7 (tools/test_hle_cop.sh)
add_executable(test_hle_cop tools/test_hle_cop.cpp)
target_link_libraries(test_hle_cop zeropoint_core)

# Boot ROM -> cartridge PPU handoff (splash fade-out, COP #$F7 PPU load); needs ZPbootROM's build + test carts
add_executable(test_boot_handoff tools/test_boot_handoff.cpp)
target_link_libraries(test_boot_handoff zeropoint_core)

# PPU line blitter (launch port $0340, 4 async channels, 4bpp runs with transparency)
add_executable(test_line_blit tools/test_line_blit.cpp)
target_link_libraries(test_line_blit zeropoint_core)
set_target_properties(test_line_blit PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_queue_timing tools/test_queue_timing.cpp)
target_link_libraries(test_queue_timing zeropoint_core)
set_target_properties(test_queue_timing PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_tiledraw_clip tools/test_tiledraw_clip.cpp)
target_link_libraries(test_tiledraw_clip zeropoint_core)
set_target_properties(test_tiledraw_clip PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_tile_attrs tools/test_tile_attrs.cpp)
target_link_libraries(test_tile_attrs zeropoint_core)
set_target_properties(test_tile_attrs PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_tile_lut tools/test_tile_lut.cpp)
target_link_libraries(test_tile_lut zeropoint_core)
set_target_properties(test_tile_lut PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_blend_rows tools/test_blend_rows.cpp)
target_link_libraries(test_blend_rows zeropoint_core)
set_target_properties(test_blend_rows PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_tile_rowclip tools/test_tile_rowclip.cpp)
target_link_libraries(test_tile_rowclip zeropoint_core)
set_target_properties(test_tile_rowclip PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_row_queue tools/test_row_queue.cpp)
target_link_libraries(test_row_queue zeropoint_core)
set_target_properties(test_row_queue PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_ppu_math tools/test_ppu_math.cpp)
target_link_libraries(test_ppu_math zeropoint_core)
set_target_properties(test_ppu_math PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_executable(test_scale_blit tools/test_scale_blit.cpp)
target_link_libraries(test_scale_blit zeropoint_core)
set_target_properties(test_scale_blit PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_executable(test_palette_banks tools/test_palette_banks.cpp)
target_link_libraries(test_palette_banks zeropoint_core)
set_target_properties(test_palette_banks PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_executable(test_draw17 tools/test_draw17.cpp)
target_link_libraries(test_draw17 zeropoint_core)
set_target_properties(test_draw17 PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_executable(test_draw_queue tools/test_draw_queue.cpp)
target_link_libraries(test_draw_queue zeropoint_core)
set_target_properties(test_draw_queue PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_executable(test_apu_arom tools/test_apu_arom.cpp)
target_link_libraries(test_apu_arom zeropoint_core)
set_target_properties(test_apu_arom PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Needs the layers microcode's generated headers from the sibling ZPdevtools checkout (CI only checks out this repo).
if(EXISTS ${CMAKE_SOURCE_DIR}/../ZPdevtools/ucode/layers/zp_layers_window.h)
    add_executable(test_layers tools/test_layers.cpp)
    target_link_libraries(test_layers zeropoint_core)
    target_include_directories(test_layers PRIVATE ${CMAKE_SOURCE_DIR}/../ZPdevtools/ucode/layers)
    set_target_properties(test_layers PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
else()
    message(STATUS "ZPdevtools/ucode/layers not found: skipping test_layers")
endif()

add_executable(test_blit_order tools/test_blit_order.cpp)
target_link_libraries(test_blit_order zeropoint_core)
set_target_properties(test_blit_order PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Dump the APU's address space some time after the cartridge takes over (diff HLE vs real boot ROM leftovers)
add_executable(dump_apu_state tools/dump_apu_state.cpp)
target_link_libraries(dump_apu_state zeropoint_core)
set_target_properties(dump_apu_state PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Headless splash frame dumper (boot ROM + cartridge -> raw RGBA frames; tools/splash_frames.py compares/converts)
add_executable(dump_splash tools/dump_splash.cpp)
target_link_libraries(dump_splash zeropoint_core)
set_target_properties(dump_splash PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# System::runCycles (batched master clock) must be state-identical to per-cycle step()
add_executable(test_batched tools/test_batched.cpp)
target_link_libraries(test_batched zeropoint_core)

# FramePacer (console clock vs wall clock) unit test
add_executable(test_frame_pacer tools/test_frame_pacer.cpp)
target_link_libraries(test_frame_pacer zeropoint_core)

# Runs a ROM in the whole System headlessly and writes its audio to a WAV
add_executable(zpb_wav tools/zpb_wav.cpp)
target_link_libraries(zpb_wav zeropoint_core)

# APU demo runner (with SDL audio) — Linux only (dev tool)
if(PLATFORM_LINUX)
    add_executable(run_apu_demo tools/run_apu_demo.cpp)
    target_link_libraries(run_apu_demo zeropoint_core ${SDL2_LIBRARIES})
endif()

# CPU test tool
add_executable(test_cpu tools/test_cpu.cpp)
target_link_libraries(test_cpu zeropoint_core)

# Measures length/cycles/flags of all 256 CPU opcodes (feeds ZPdevtools' docs/cpu)
add_executable(dump_cpu_table tools/dump_cpu_table.cpp)
target_link_libraries(dump_cpu_table zeropoint_core)
set_target_properties(dump_cpu_table PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

# Boot ROM handoff test (System -> Boot ROM stub -> cartridge)
add_executable(test_boot_rom tools/test_boot_rom.cpp)
target_link_libraries(test_boot_rom zeropoint_core)

# Basic interactive debugger (CPU/PPU/APU register inspection, stepping,
# breakpoints, memory read/write). Headless - no SDL/Qt/Vulkan.
add_executable(debugger tools/debugger.cpp)
target_link_libraries(debugger zeropoint_core)
set_target_properties(debugger PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

# Hardware self-test Boot ROM runner (examples/boot-rom/tester/)
add_executable(test_diag_rom tools/test_diag_rom.cpp)
target_link_libraries(test_diag_rom zeropoint_core)

# Headless profiling workload: boots a two-bank Boot ROM image (e.g.
# ZPbootROM's splash) with no cartridge and runs it for a fixed number of
# frames, for use under `perf record`/gprof. Not part of the shipped test
# suite.
add_executable(profile_bootrom tools/profile_bootrom.cpp)
target_link_libraries(profile_bootrom zeropoint_core)

# White fill test (color format verification)
add_executable(test_white_fill tools/test_white_fill.cpp)
target_link_libraries(test_white_fill zeropoint_core)

# White fill demo test (PPU framebuffer verification)
add_executable(test_demo_white tools/test_demo_white.cpp)
target_link_libraries(test_demo_white zeropoint_core)

# White fill demo debug test
add_executable(test_demo_white_debug tools/test_demo_white_debug.cpp)
target_link_libraries(test_demo_white_debug zeropoint_core)

# On Windows, SDL2 sets GUI subsystem — force console for SDL frontend
if(CROSS_WINDOWS OR PLATFORM_WINDOWS)
    target_link_options(zeropoint_sdl PRIVATE -mconsole)
endif()

# Set output directories
set_target_properties(zeropoint_sdl PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(zeropoint_qt PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(make_test_rom PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_dma PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_ppu PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

if(PLATFORM_LINUX)
    set_target_properties(run_demo PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    )
    set_target_properties(run_demo_vulkan PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    )
endif()

set_target_properties(test_demo PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_jit PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_arm64_jit_debug PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_apu PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_mmp PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_stream PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_apu_clock PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_adpcm_apu PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_zp_long PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(zp_run_c PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_zp_cop PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(zpa_play PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_zpa_engine PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_boot_jingle PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_boot_trig PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(zp_movie PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_movie PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_cart_slot PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
set_target_properties(test_soft_reset PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
set_target_properties(test_cart_save PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
set_target_properties(test_game_save PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
set_target_properties(test_save_wipe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
set_target_properties(test_blake2s_engine PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_determinism PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(fuzz_determinism PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(fuzz_idle_skip PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_hle_cop PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(zpb_wav PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_frame_pacer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_batched PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_boot_handoff PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

if(PLATFORM_LINUX)
    set_target_properties(run_apu_demo PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    )
endif()

set_target_properties(test_cpu PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_boot_rom PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_diag_rom PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_white_fill PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_demo_white PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

set_target_properties(test_demo_white_debug PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

