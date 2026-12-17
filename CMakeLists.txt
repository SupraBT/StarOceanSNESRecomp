cmake_minimum_required(VERSION 3.20)
project(Star_Ocean_JapanRecomp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Build type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Platform detection
if(WIN32)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS _WINSOCK_DEPRECATED_NO_WARNINGS)
    add_compile_definitions(NOMINMAX)
endif()

# SNESRecomp framework root
set(SNESRECOMP_ROOT "${CMAKE_SOURCE_DIR}/snesrecomp" CACHE PATH "Path to SNESRecomp")
set(SNESRECOMP_SDL_BACKEND SDL2 CACHE STRING "Desktop SDL backend")
include(${SNESRECOMP_ROOT}/runner/runner.cmake)

# Enable launcher (built-in console launcher)
option(SNESRECOMP_ENABLE_LAUNCHER "Build with SNES launcher" ON)
if(SNESRECOMP_ENABLE_LAUNCHER)
    add_compile_definitions(SNES_LAUNCHER=1)
    message(STATUS "SNES launcher: enabled (built-in console launcher)")
else()
    add_compile_definitions(SNES_LAUNCHER=0)
endif()

# Enable mods (optional)
option(SNESRECOMP_ENABLE_MODS "Enable mod support" OFF)
if(SNESRECOMP_ENABLE_MODS)
    add_compile_definitions(SNESRECOMP_ENABLE_MODS=1)
endif()

# Enable trace/debug (optional)
option(SNESRECOMP_ENABLE_TRACE "Enable TCP debug server" OFF)
if(SNESRECOMP_ENABLE_TRACE)
    add_compile_definitions(SNESRECOMP_TRACE=1)
endif()

# Traza DENSA por instruccion del estado del invitado (SO_BLOCKTRACE). Es
# instrumentacion de cosim: escribe el estado de la CPU antes de cada opcode
# para alinearlo contra el oraculo de Mesen (snesrecomp/cosim/align_regs.py).
# DESACTIVADA por defecto porque su punto de enganche esta dentro del bucle de
# opcodes del interprete; activa solo para medir, nunca para produccion.
option(SNESRECOMP_BLOCKTRACE "Enable per-instruction CPU state trace (cosim only)" OFF)
if(SNESRECOMP_BLOCKTRACE)
    add_compile_definitions(SNESRECOMP_BLOCKTRACE=1)
    message(STATUS "Block trace: ON (per-instruction cosim trace enabled)")
endif()

set(STAROCEAN_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated"
    CACHE PATH "Directory containing generated Star Ocean AOT C sources")

# Clean production build: compile out all dev monitoring (pad markers,
# phase/slow/exit loggers, C2/C086 watches, SPCFF/spcffx logs, APU port diag,
# IBRWATCH/dtrace/xce traces). Default OFF keeps the instrumented dev build.
option(SNESRECOMP_CLEAN_BUILD "Compile out dev monitoring instrumentation" OFF)
if(SNESRECOMP_CLEAN_BUILD)
    add_compile_definitions(SNESRECOMP_CLEAN_BUILD=1)
    message(STATUS "Clean production build: dev monitors compiled out")
else()
    message(STATUS "Dev build: monitoring instrumentation enabled (env-gated)")
endif()

# Generated sources from snesrecomp
file(GLOB GENERATED_SOURCES CONFIGURE_DEPENDS
    "${STAROCEAN_GENERATED_DIR}/*.c")

# Game sources
set(GAME_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/main.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/so_rtl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/so_cpu_infra.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/so_spc_player.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/state_file.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/evlog.c
    ${CMAKE_CURRENT_SOURCE_DIR}/snesrecomp/runner/src/desktop/mmx_config.c
)

# Main executable
add_executable(StarOcean
    ${SNESRECOMP_RUNNER_SOURCES}
    ${GAME_SOURCES}
    ${GENERATED_SOURCES}
)

target_include_directories(StarOcean PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${SNESRECOMP_RUNNER_INCLUDE_DIRS}
    ${SNESRECOMP_ROOT}/runner/src/desktop
    ${STAROCEAN_GENERATED_DIR}
)

target_compile_definitions(StarOcean PRIVATE
    SNESRECOMP_REVERSE_DEBUG=0        # raw WRAM stores; matches non-debug generated C
    SO_DEBUG_PORT=13308
    SNESRECOMP_BUILD_VERSION="dev"
)
# The TCP debug server is off by default; SNESRECOMP_ENABLE_TRACE above
# turns it on. Keep the production define explicit so the flag is visible
# in build logs either way.
if(NOT SNESRECOMP_ENABLE_TRACE)
    target_compile_definitions(StarOcean PRIVATE SNESRECOMP_TRACE=0)
endif()

snesrecomp_target_post_mortem(StarOcean TIER2)

# SDL integration
snesrecomp_target_sdl(StarOcean)

# Shared recomp-ui pre-boot launcher (ROM picker, Play, settings, hotkeys).
set(RECOMP_UI_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/recomp-ui" CACHE PATH
    "Path to recomp-ui")
include(${RECOMP_UI_ROOT}/recomp_ui.cmake)
# Star Ocean custom skin: golden theme (theme_game.ini), wordmark logo staged
# as the brand mark, and Cover.png as the box art. stb_image sniffs PNG/JPEG by
# content, so the .tga staging names load fine. Missing files are skipped.
# The brand is drawn INVISIBLE (kSoHeaderBrandingBakedInBg): it only reserves
# its layout space — the visible branding is baked into the background image.
recomp_target_launcher_ui(StarOcean CONSOLE snes
    BOXART    "${CMAKE_CURRENT_SOURCE_DIR}/StarOceanGUI/Cover.png"
    BRAND     "${CMAKE_CURRENT_SOURCE_DIR}/StarOceanGUI/Star_Ocean_Up_Logo.png"
    THEME     "${CMAKE_CURRENT_SOURCE_DIR}/StarOceanGUI/theme_game.ini")

# Star Ocean button skin: trimmed button artwork staged as btn_*.tga next to
# the exe. The launcher backend draws each staged image over its widget (the
# PLAY CTA consumes btn_play.tga for now); a missing file keeps the stock
# button, so this is safe on any machine that lacks the assets.
set(SO_GUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/StarOceanGUI")
add_custom_command(TARGET StarOcean POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:StarOcean>/assets/img
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/btn_play.png"      $<TARGET_FILE_DIR:StarOcean>/assets/img/btn_play.tga
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/btn_settings.png"  $<TARGET_FILE_DIR:StarOcean>/assets/img/btn_settings.tga
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/btn_browse.png"    $<TARGET_FILE_DIR:StarOcean>/assets/img/btn_browse.tga
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/btn_import.png"    $<TARGET_FILE_DIR:StarOcean>/assets/img/btn_import.tga
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/btn_clear.png"     $<TARGET_FILE_DIR:StarOcean>/assets/img/btn_clear.tga
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/btn_configure.png" $<TARGET_FILE_DIR:StarOcean>/assets/img/btn_configure.tga
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/Background4.jpg"  $<TARGET_FILE_DIR:StarOcean>/assets/img/background.jpg
    # StarOcean fork: ROM-selection card background (drawn by draw_game_panel
    # over a transparent ChildBg; stb sniffs the PNG content despite the name).
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/Border_Select_Rom2.png" $<TARGET_FILE_DIR:StarOcean>/assets/img/panel_rom.tga
    # StarOcean fork: controller (pad-configuration) card background, drawn by
    # draw_player_panel over a transparent ChildBg.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SO_GUI_DIR}/Border_Configure_Pad.png" $<TARGET_FILE_DIR:StarOcean>/assets/img/panel_pad.tga
    VERBATIM)

# Link libraries
target_link_libraries(StarOcean PRIVATE ${SNESRECOMP_RUNNER_LIBRARIES})
if(NOT WIN32)
    target_link_libraries(StarOcean PRIVATE m dl pthread)
endif()

# Windows resources
if(WIN32)
    target_link_libraries(StarOcean PRIVATE dbghelp)
endif()

# Install
install(TARGETS StarOcean
    RUNTIME DESTINATION .
    BUNDLE DESTINATION .
)

# CPack for release packaging
set(CPACK_PACKAGE_NAME "StarOceanRecomp")
set(CPACK_PACKAGE_VERSION "1.0.0")
set(CPACK_PACKAGE_DESCRIPTION "Star Ocean SNES Recompilation")
set(CPACK_GENERATOR "ZIP")
include(CPack)
