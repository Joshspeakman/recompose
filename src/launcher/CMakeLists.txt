# The launcher a recompiled title ships beside its game.
#
# Not a library and not built here: each title makes its own, because the
# executable it starts is the title's. A title's CMakeLists calls
#
#     recomp_add_launcher(timesplitters2_launcher timesplitters2_recomp.exe)
#
# or, the same on every host, with the game's own target:
#
#     recomp_add_launcher(gladius_launcher $<TARGET_FILE_NAME:gladius_recomp>)
#
# (add NO_WIDESCREEN for a title where widescreen must not be offered; see
# below. What the one Widescreen switch does for a title that does offer it
# is said with recomp_title_widescreen, src/config/CMakeLists.txt)
#
# and gets the launcher beside the game, reading the game's own XBE for the
# name it shows and the settings file it writes.
#
# Windows, macOS and Linux. launcher.c is the launcher and is the same on
# all three; the window is launcher_win32.c, or launcher_sdl.c (SDL3)
# putting its frames up through launcher_cocoa.m on macOS and an SDL
# renderer on Linux; the text is GDI (launcher_theme_gdi.c), CoreText
# (launcher_theme_coretext.c) or FreeType with fontconfig
# (launcher_theme_freetype.c). Elsewhere, or on a Linux without FreeType's
# or fontconfig's headers, the call is accepted and makes nothing, so a
# title's CMakeLists need not ask which host it is on.

function(recomp_add_launcher TARGET GAME_EXE)
    cmake_parse_arguments(_launcher "NO_WIDESCREEN;COOP;SHOWCASE;HERO" "DEFAULTS;BRAND;ICON;THEME;LOGO;GAMES" "" ${ARGN})
    set(_dir ${CMAKE_CURRENT_FUNCTION_LIST_DIR})

    if(WIN32)
        add_executable(${TARGET} WIN32
            ${_dir}/launcher.c
            ${_dir}/launcher_win32.c
            ${_dir}/launcher_theme.c
            ${_dir}/launcher_theme_gdi.c
            ${_dir}/launcher_bindings.c
            ${_dir}/launcher_art.c
            ${_dir}/launcher_edgegap.c
            ${_dir}/launcher_image.c
            ${_dir}/launcher_extras.c
        )
        if(COMMAND xboxrecomp_icon_rc)
            # ICON <file.ico>: the title's own; else XBOXRECOMP_TITLE_ICON, else
            # the toolkit's (cmake/title_icon.cmake).
            if(_launcher_ICON)
                set(XBOXRECOMP_TITLE_ICON "${_launcher_ICON}")
            endif()
            xboxrecomp_icon_rc(_icon_rc)
            target_sources(${TARGET} PRIVATE "${_icon_rc}")
        endif()
    elseif(APPLE)
        add_executable(${TARGET}
            ${_dir}/launcher.c
            ${_dir}/launcher_sdl.c
            ${_dir}/launcher_cocoa.m
            ${_dir}/launcher_theme.c
            ${_dir}/launcher_theme_coretext.c
            ${_dir}/launcher_bindings.c
            ${_dir}/launcher_art.c
            ${_dir}/launcher_edgegap.c
            ${_dir}/launcher_image.c
            ${_dir}/launcher_extras.c
        )
        # Objective-C, compiled by the C compiler (clang on any Mac) so a
        # title need not enable another language for one small file.
        set_source_files_properties(${_dir}/launcher_cocoa.m PROPERTIES
            LANGUAGE C COMPILE_OPTIONS "-xobjective-c;-fobjc-arc")
    elseif(UNIX)
        find_package(Freetype QUIET)
        find_package(Fontconfig QUIET)
        if(NOT Freetype_FOUND OR NOT Fontconfig_FOUND)
            message(STATUS "recomp_add_launcher(${TARGET}): no launcher: it needs "
                           "FreeType and fontconfig with their headers")
            return()
        endif()
        add_executable(${TARGET}
            ${_dir}/launcher.c
            ${_dir}/launcher_sdl.c
            ${_dir}/launcher_theme.c
            ${_dir}/launcher_theme_freetype.c
            ${_dir}/launcher_bindings.c
            ${_dir}/launcher_art.c
            ${_dir}/launcher_edgegap.c
            ${_dir}/launcher_image.c
            ${_dir}/launcher_extras.c
        )
        target_link_libraries(${TARGET} PRIVATE Freetype::Freetype Fontconfig::Fontconfig m)
    else()
        message(STATUS "recomp_add_launcher(${TARGET}): no launcher on this host")
        return()
    endif()

    # A title written when this was Windows only names its game <name>.exe;
    # off Windows that executable is <name>.
    if(NOT WIN32)
        string(REGEX REPLACE "\\.exe$" "" GAME_EXE "${GAME_EXE}")
    endif()

    # third_party/stb: stb_image, for a title's artwork (launcher_image.c).
    target_include_directories(${TARGET} PRIVATE ${_dir} ${_dir}/../../third_party/stb)
    target_compile_definitions(${TARGET} PRIVATE
        LAUNCHER_GAME_EXE="${GAME_EXE}"
    )
    # The launcher has to find the game's XBE where the game does, or it
    # names the wrong settings file and every choice made in it is lost.
    # The game looks beside itself in game/, then in YOUR_GAME_DIR from
    # its main.c, for YOUR_GAME_XBE_NAME; read those defines rather than
    # repeat them here, so the two cannot drift. They are C string
    # literals, so separators are doubled backslashes: made forward
    # slashes, which Windows accepts.
    set(_main_c "${CMAKE_CURRENT_SOURCE_DIR}/src/main.c")
    if(EXISTS "${_main_c}")
        file(STRINGS "${_main_c}" _dir_line
             REGEX "^#define[ \t]+YOUR_GAME_DIR[ \t]+\"")
        if(_dir_line MATCHES "\"([^\"]*)\"")
            string(REPLACE "\\\\" "/" _game_dir "${CMAKE_MATCH_1}")
            target_compile_definitions(${TARGET} PRIVATE
                LAUNCHER_GAME_DIR="${_game_dir}")
        endif()
        # The image the game boots: default.xbe unless main.c names one, as
        # a disc whose default.xbe only picks a language does. That one has
        # the title's id but not its name.
        file(STRINGS "${_main_c}" _xbe_line
             REGEX "^#define[ \t]+YOUR_GAME_XBE_NAME[ \t]+\"")
        if(_xbe_line MATCHES "\"([^\"]*)\"")
            target_compile_definitions(${TARGET} PRIVATE
                LAUNCHER_GAME_XBE="${CMAKE_MATCH_1}")
        endif()
        # Re-configure when main.c changes, e.g. after regen_title_main.py.
        set_property(DIRECTORY APPEND PROPERTY
            CMAKE_CONFIGURE_DEPENDS "${_main_c}")
    endif()

    # xbox_config carries the settings file's format, so the launcher
    # and the runtime cannot disagree about what they are writing and
    # reading. xbox_input is the pads (recomp_pad.h: SDL3, or XInput),
    # the same code the game reads them with, and brings platform
    # (host_main.h: where this executable is). xbox_net finds the
    # addresses the System Link tab tells a host to give out.
    target_link_libraries(${TARGET} PRIVATE xbox_config xbox_input xbox_net)
    if(WIN32)
        # The rest is in every Windows.
        # ole32 for the open dialog a self-building release asks with;
        # shell32 for files dropped on the window and the command line.
        target_link_libraries(${TARGET} PRIVATE user32 gdi32 ole32 shell32)
    elseif(APPLE)
        target_link_libraries(${TARGET} PRIVATE SDL3::SDL3
            "-framework CoreText" "-framework CoreGraphics"
            "-framework CoreFoundation" "-framework Cocoa"
            "-framework QuartzCore")
    else()
        target_link_libraries(${TARGET} PRIVATE SDL3::SDL3)
    endif()

    # recomp_add_launcher(<target> <exe> NO_WIDESCREEN): a title where
    # widescreen cannot be right hides the Widescreen row, and the
    # launcher writes it off. A 2D fighter is the case: its stage
    # bounds and walls are built for 4:3, so a wider view shows space the
    # fighters cannot reach.
    if(_launcher_NO_WIDESCREEN)
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_NO_WIDESCREEN=1)
    endif()
    # SHOWCASE: the other native ports' launch window (launcher_showcase.inc):
    # the game's art and logo, renderer cards, tiles that open the settings.
    if(_launcher_SHOWCASE OR _launcher_HERO)
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_SHOWCASE=1)
    endif()
    # HERO: the showcase's settings and screens in another layout
    # (launcher_hero.inc): the picked game's own front end across the whole
    # window, going from picture to picture, its menu at the right, and
    # Extras (manuals, videos, pictures and links the player adds).
    if(_launcher_HERO)
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_HERO=1)
    endif()
    # BRAND <name>: what the window is called -- the project's name rather
    # than the toolkit's. Without it, "Recompose - <the game's name>".
    if(_launcher_BRAND)
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_BRAND="${_launcher_BRAND}")
    endif()
    # THEME <header>: the title's colours and where its artwork is fetched
    # from (launcher_theme.h, launcher_art.c). Without it, the toolkit's look.
    if(_launcher_THEME)
        get_filename_component(_theme "${_launcher_THEME}" ABSOLUTE)
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_THEME_HEADER="${_theme}")
    endif()
    # LOGO <png>: the title's own mark, compiled in, shown where the game's
    # name would be written when no other logo is found (launcher_art.c).
    if(_launcher_LOGO)
        get_filename_component(_logo "${_launcher_LOGO}" ABSOLUTE)
        set(_logo_h "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_logo.h")
        file(READ "${_logo}" _hex HEX)
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _bytes "${_hex}")
        file(WRITE "${_logo_h}"
             "/* ${_launcher_LOGO}, written by recomp_add_launcher. */\n"
             "static const unsigned char launcher_logo_png[] = {${_bytes}};\n")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_logo}")
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_LOGO_HEADER="${_logo_h}")
    endif()
    # GAMES <file>: one launcher for a collection of games (launcher_games.h).
    # The file lists them -- where each one's program is, its card, its own
    # defaults -- and the launcher picks among them: its cards are the games,
    # and the renderer moves into the Graphics panel's Advanced part. The
    # file brings each game's defaults itself, so DEFAULTS is not given with
    # it. <exe> is then only the program the build is beside.
    if(_launcher_GAMES)
        get_filename_component(_games "${_launcher_GAMES}" ABSOLUTE)
        target_sources(${TARGET} PRIVATE "${_games}")
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_GAMES=1)
    endif()
    # COOP: the title's build supports online co-op (it hooks its frame for
    # src/kernel/recomp_lockstep.h), so the System Link tab offers hosting
    # and joining one, which saves coop = host|join.
    if(_launcher_COOP)
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_COOP=1)
    endif()
    # DEFAULTS <file>: the title's own defaults (recomp_title_defaults_install
    # in recomp_config.h), the same C file the game is built with, so the
    # launcher shows and writes what the game uses: it defines
    # recomp_title_bindings[] and recomp_title_settings[].
    if(_launcher_DEFAULTS)
        get_filename_component(_defaults "${_launcher_DEFAULTS}" ABSOLUTE)
        target_sources(${TARGET} PRIVATE "${_defaults}")
        target_compile_definitions(${TARGET} PRIVATE LAUNCHER_TITLE_DEFAULTS=1)
    endif()
    if(MSVC)
        target_compile_options(${TARGET} PRIVATE
            /W4 $<$<NOT:$<CONFIG:Debug>>:/O2>)
    else()
        target_compile_options(${TARGET} PRIVATE
            -Wall -Wextra -Wno-unused-parameter $<$<NOT:$<CONFIG:Debug>>:-O2>)
    endif()
endfunction()
