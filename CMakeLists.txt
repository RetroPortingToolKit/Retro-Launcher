# Retro Launcher — multi-title hub for recomp/decomp projects.
#
#   cmake -G Ninja -S . -B build
#   cmake --build build -j
#   ./build/retcomm list
#   ./build/retro-hub

cmake_minimum_required(VERSION 3.24)
project(retcomm_launcher C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# macOS: leave room in Mach-O load commands so packaging can rewrite Homebrew
# install names to @rpath / @loader_path without install_name_tool failing.
if(APPLE)
    add_link_options(-Wl,-headerpad_max_install_names)
endif()

# Embedded in binaries for Update Retro / about text.
set(RETCOMM_VERSION "0.1.1" CACHE STRING "Retro Launcher semantic version")
# Reported by `retro-hub --version`; the release workflow passes GITHUB_SHA.
set(RETCOMM_COMMIT "" CACHE STRING "Git commit the build is from (empty: unknown)")
# ON only in .github/workflows/release.yml: a CI release. Every other build is a
# local one, which offers Direct mode's Developer page and developer paths
# (`build local|release` in `retro-hub --version`).
option(RETCOMM_RELEASE_BUILD "A CI release build (hides Direct mode's developer tools)" OFF)
set(RETCOMM_GITHUB_SLUG "RetroPortingToolKit/Retro-Launcher" CACHE STRING
    "GitHub owner/repo used for self-update")
set(RETCOMM_CATALOG_GITHUB_REPO "RetroPortingToolKit/Retro-Catalog" CACHE STRING
    "GitHub owner/repo for the title catalog")
set(RETCOMM_CATALOG_DOWNLOAD_URL
    "https://github.com/RetroPortingToolKit/Retro-Catalog/releases/latest/download/catalog.zip"
    CACHE STRING "Default catalog.zip download URL")

# Portable installs: look next to the binary first; baked path is a dev fallback.
find_package(CURL REQUIRED)
if(ANDROID)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

set(RETCOMM_CORE_SOURCES
    src/paths/paths.cpp
    src/paths/data_root.cpp
    src/paths/data_root_migrate.cpp
    src/paths/process_env.cpp
    src/paths/toolchain_env.cpp
    src/paths/fs_util.cpp
    src/core/hash.cpp
    src/core/core_titles.cpp
    src/core/config.cpp
    src/core/app_state.cpp
    src/core/texture_packs.cpp
    src/core/mods.cpp
    src/core/romhacks.cpp
    src/catalog/catalog.cpp
    src/catalog/catalog_sync.cpp
    src/romscan/romscan.cpp
    src/library/library_index.cpp
    src/library/chd_reader.cpp
    src/bios/bios_index.cpp
    src/install/http.cpp
    src/install/install.cpp
    src/install/release_tags.cpp
    src/build/build.cpp
    src/build/cache_gc.cpp
    src/build/disc_stage.cpp
    src/update/self_update.cpp
    src/update/runtime_update.cpp
    src/update/netplay_module.cpp
    src/update/manifest_util.cpp
    src/launch/launch.cpp
    src/core/image_compose.cpp
    src/steam/steam_shortcut.cpp
    src/platform/psx_platform_settings.cpp
    src/platform/psx_input_profiles.cpp
    src/platform/snes_platform_settings.cpp
    src/platform/platform_settings.cpp
    src/romm/romm.cpp
    src/romm/romm_fetch.cpp
    src/romm/romm_saves.cpp
    src/netplay/netplay_ws.cpp
    src/netplay/netplay_client.cpp
    src/netplay/netplay_account.cpp
    src/netplay/netplay_lan.cpp
    src/netplay/netplay_nat.cpp
    src/netplay/netplay_handoff.cpp
)

# --- miniz (vendored) -------------------------------------------------------
# In-process zip reading for retcomm_core (downloaded archives) and for the
# Windows portable stub (its appended payload). The stub cannot use a shared
# zlib -- the DLLs it would link against are inside the payload it is
# unpacking -- so this is static and dependency-free.
#
# The defines are PUBLIC, not PRIVATE: include/retcomm/zip_extract.hpp includes
# miniz.h in every consumer, and a consumer that saw a different configuration
# than miniz.c was built with would be an ODR violation. Compression and the
# zlib-style API are off; MINIZ_NO_ZLIB_COMPATIBLE_NAMES keeps miniz from
# defining compress()/crc32()/inflate() and colliding with the real zlib that
# libcurl already pulls in.
add_library(retcomm_miniz STATIC third_party/miniz/miniz.c)
target_include_directories(retcomm_miniz PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz)
target_compile_definitions(retcomm_miniz PUBLIC
    MINIZ_NO_DEFLATE_APIS
    MINIZ_NO_ZLIB_APIS
    MINIZ_NO_ZLIB_COMPATIBLE_NAMES
    MINIZ_NO_STDIO
)
set_target_properties(retcomm_miniz PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- libchdr (vendored) -----------------------------------------------------
# CHD disc images (third_party/libchdr/README.md): the commit psxrecomp builds,
# so the launcher and the generator decode a disc alike. One translation unit
# (src/library/chdr_unity.c) with libchdr's miniz renamed to chdr_* names, so
# the link holds one miniz under mz_* names: retcomm_miniz. Options as
# psxrecomp sets them (runtime/chd_dependency.cmake): raw sectors, subcode,
# block CRC checked.
add_library(retcomm_chdr STATIC src/library/chdr_unity.c)
target_include_directories(retcomm_chdr PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libchdr/include)
target_compile_definitions(retcomm_chdr PRIVATE
    WANT_RAW_DATA_SECTOR=1
    WANT_SUBCODE=1
    VERIFY_BLOCK_CRC=1
    $<$<C_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>
)
# Third-party code, built as published: its warnings are not ours to fix.
target_compile_options(retcomm_chdr PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
set_target_properties(retcomm_chdr PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(retcomm_core STATIC ${RETCOMM_CORE_SOURCES})
target_include_directories(retcomm_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    # stb_image/stb_image_write: implemented once in src/core/image_compose.cpp,
    # included for declarations by the hub's boxart cache. PUBLIC so both see
    # the same header.
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
)
target_compile_definitions(retcomm_core PUBLIC
    "RETCOMM_VERSION=\"${RETCOMM_VERSION}\""
    "RETCOMM_GITHUB_SLUG=\"${RETCOMM_GITHUB_SLUG}\""
    "RETCOMM_CATALOG_GITHUB_REPO=\"${RETCOMM_CATALOG_GITHUB_REPO}\""
    "RETCOMM_CATALOG_DOWNLOAD_URL=\"${RETCOMM_CATALOG_DOWNLOAD_URL}\""
)
# retro_corelink: runtime_update.cpp probes runners and checks the link major.
target_link_libraries(retcomm_core PUBLIC CURL::libcurl retcomm_miniz retro_core_support
                      retro_corelink)
target_link_libraries(retcomm_core PRIVATE retcomm_chdr)
if(NOT WIN32)
    # netplay_module.cpp opens the module it verifies (dlopen).
    target_link_libraries(retcomm_core PUBLIC ${CMAKE_DL_LIBS})
endif()
if(WIN32)
    # ws2_32 for WSAPoll in src/netplay/netplay_ws.cpp. PUBLIC because the
    # symbol is in this library, so every consumer needs it — retro-hub only
    # linked without it by accident, SDL3 happening to drag winsock in, while
    # retcomm.exe (no SDL) failed with an unresolved __imp_WSAPoll.
    target_link_libraries(retcomm_core PUBLIC shell32 ws2_32 iphlpapi)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
    target_link_libraries(retcomm_core PUBLIC stdc++fs)
endif()

# --- Windows resources (icon + VERSIONINFO) ---------------------------------
# Each exe gets its own .rc so InternalName / OriginalFilename / FileDescription
# name that specific binary. Version metadata matters beyond tidiness: a file
# carrying none gives SmartScreen nothing to attribute a download to and scores
# higher in Defender's ML heuristics. See packaging/windows/retcomm.rc.in.
set(RETCOMM_RC_COMPANY "TechnicallyComputers")
set(RETCOMM_RC_PRODUCT "RetComM Launcher")
set(RETCOMM_RC_COPYRIGHT "Copyright (C) TechnicallyComputers. MIT licensed.")

# FILEVERSION wants four comma-separated integers; RETCOMM_VERSION may carry a
# prerelease suffix (0.6.4-rc1), so take only the leading x.y.z.
if(RETCOMM_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
    set(RETCOMM_VERSION_COMMA "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0")
else()
    message(WARNING "RETCOMM_VERSION '${RETCOMM_VERSION}' is not x.y.z; "
                    "Windows FILEVERSION falls back to 0,0,0,0")
    set(RETCOMM_VERSION_COMMA "0,0,0,0")
endif()

# retcomm_add_windows_rc(<out_var> <internal_name> <original_filename> <description>)
# Sets <out_var> to the generated .rc, or to "" off Windows / with no icon, so
# callers can splice it into add_executable() unconditionally.
function(retcomm_add_windows_rc out_var internal_name original_filename description)
    set(${out_var} "" PARENT_SCOPE)
    if(NOT WIN32 OR NOT EXISTS "${CMAKE_SOURCE_DIR}/assets/retcomm.ico")
        return()
    endif()
    string(REPLACE "\\" "/" RETCOMM_ICO_PATH "${CMAKE_SOURCE_DIR}/assets/retcomm.ico")
    set(RETCOMM_RC_INTERNAL_NAME "${internal_name}")
    set(RETCOMM_RC_ORIGINAL_FILENAME "${original_filename}")
    set(RETCOMM_RC_DESCRIPTION "${description}")
    set(rc_path "${CMAKE_BINARY_DIR}/rc/${internal_name}.rc")
    configure_file("${CMAKE_SOURCE_DIR}/packaging/windows/retcomm.rc.in" "${rc_path}" @ONLY)
    set(${out_var} "${rc_path}" PARENT_SCOPE)
endfunction()

# OriginalFilename is the name each file actually ships under: package.ps1
# renames the portable stub to "RetComM Launcher.exe".
retcomm_add_windows_rc(RETCOMM_RC_CLI "retcomm" "retcomm.exe"
    "RetComM Launcher command line")
retcomm_add_windows_rc(RETCOMM_RC_PORTABLE "retcomm-portable" "RetComM Launcher.exe"
    "RetComM Launcher (portable)")
retcomm_add_windows_rc(RETCOMM_RC_HUB "retro-hub" "retro-hub.exe"
    "Retro Launcher")

add_executable(retcomm src/main.cpp ${RETCOMM_RC_CLI})
target_link_libraries(retcomm PRIVATE retcomm_core)
if(UNIX AND NOT APPLE)
    set_target_properties(retcomm PROPERTIES INSTALL_RPATH "$ORIGIN/../lib;$ORIGIN")
endif()

# Windows portable stub (payload appended at package time).
if(WIN32)
    add_executable(retcomm-portable WIN32
        src/portable/win_portable_main.cpp
        ${RETCOMM_RC_PORTABLE}
    )
    # Unpacks its payload with the shared reader in include/retcomm/zip_extract.hpp;
    # retcomm_miniz supplies the include dir and defines. Nothing else from core is
    # linked: the stub runs before the payload DLLs exist on disk.
    target_include_directories(retcomm-portable PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(retcomm-portable PRIVATE
        "RETCOMM_VERSION=\"${RETCOMM_VERSION}\""
    )
    # The stub's entry point is wWinMain. MSVC picks it up from the WIN32
    # subsystem; mingw's GUI startup calls WinMain unless -municode selects the
    # wide one (cross builds: cmake/toolchain-mingw-w64-x86_64.cmake).
    if(MINGW)
        target_compile_options(retcomm-portable PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:-municode>)
        # The stub starts before its payload DLLs have been extracted. Keep
        # the compiler runtimes inside it as well as miniz.
        target_link_options(retcomm-portable PRIVATE -municode -static)
    endif()
    target_link_libraries(retcomm-portable PRIVATE shell32 retcomm_miniz)
    install(TARGETS retcomm-portable RUNTIME DESTINATION bin)
endif()

# ---------------------------------------------------------------------------
# Hub UI (SDL3 + OpenGL + Dear ImGui)
# ---------------------------------------------------------------------------
# Prefer a sibling recomp-ui checkout; otherwise FetchContent ocornut/imgui.
set(RETCOMM_IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../recomp-ui/src/third_party/imgui"
    CACHE PATH "Path to Dear ImGui sources")

find_package(SDL3 QUIET)

# GL for the ImGui SDL3+GL3 backend. Re-running find_package cannot conjure
# OpenGL::GL: FindOpenGL only defines it when a legacy libGL was found, or when
# BOTH OpenGL::OpenGL and OpenGL::GLX exist (GLX needs glx.h). A GLVND host with
# libOpenGL.so but no legacy libGL.so / glx.h — Steam Deck, SteamOS — reports
# OpenGL as *found* with no OpenGL::GL, so REQUIRED passes and the link fails at
# generate time instead. Resolve to whatever the host actually has.
# Canonical version of this logic: recomp-ui/cmake/recomp_gl.cmake (duplicated
# because the launcher must configure without a recomp-ui checkout).
if(ANDROID)
    find_library(RETCOMM_GLES_LIBRARY GLESv3 REQUIRED)
    set(RETCOMM_GL_TARGET ${RETCOMM_GLES_LIBRARY})
else()
    find_package(OpenGL REQUIRED)
    if(TARGET OpenGL::GL)
        set(RETCOMM_GL_TARGET OpenGL::GL)
    elseif(TARGET OpenGL::OpenGL)
        message(STATUS "retro-hub: OpenGL::GL unavailable (GLVND host) — linking OpenGL::OpenGL")
        set(RETCOMM_GL_TARGET OpenGL::OpenGL)
    elseif(OPENGL_gl_LIBRARY)
        set(RETCOMM_GL_TARGET "${OPENGL_gl_LIBRARY}")
    elseif(OPENGL_opengl_LIBRARY)
        set(RETCOMM_GL_TARGET "${OPENGL_opengl_LIBRARY}")
    else()
        message(FATAL_ERROR
            "retro-hub: OpenGL found but no usable GL library resolved "
            "(OPENGL_gl_LIBRARY='${OPENGL_gl_LIBRARY}', "
            "OPENGL_opengl_LIBRARY='${OPENGL_opengl_LIBRARY}'). "
            "Install the GL development files (libgl-dev / libglvnd-dev / libglvnd).")
    endif()
endif()

if(NOT SDL3_FOUND AND NOT TARGET SDL3::SDL3)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SDL3 IMPORTED_TARGET sdl3)
    endif()
endif()

set(RETCOMM_HAVE_SDL3 FALSE)
set(RETCOMM_HUB_SDL_TARGET "")
if(TARGET SDL3::SDL3)
    set(RETCOMM_HAVE_SDL3 TRUE)
    set(RETCOMM_HUB_SDL_TARGET SDL3::SDL3)
elseif(TARGET PkgConfig::SDL3)
    set(RETCOMM_HAVE_SDL3 TRUE)
    set(RETCOMM_HUB_SDL_TARGET PkgConfig::SDL3)
endif()

set(RETCOMM_IMGUI_READY FALSE)
if(EXISTS "${RETCOMM_IMGUI_DIR}/imgui.cpp"
   AND EXISTS "${RETCOMM_IMGUI_DIR}/backends/imgui_impl_sdl3.cpp")
    set(RETCOMM_IMGUI_READY TRUE)
elseif(RETCOMM_HAVE_SDL3)
    include(FetchContent)
    message(STATUS "retro-hub: fetching Dear ImGui (SDL3 backend)")
    FetchContent_Declare(retcomm_imgui_src
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG v1.91.9-docking
        GIT_SHALLOW TRUE
    )
    # Populate only — do not add imgui's own CMake project.
    FetchContent_GetProperties(retcomm_imgui_src)
    if(NOT retcomm_imgui_src_POPULATED)
        FetchContent_Populate(retcomm_imgui_src)
    endif()
    set(RETCOMM_IMGUI_DIR "${retcomm_imgui_src_SOURCE_DIR}" CACHE PATH
        "Path to Dear ImGui sources" FORCE)
    if(EXISTS "${RETCOMM_IMGUI_DIR}/backends/imgui_impl_sdl3.cpp")
        set(RETCOMM_IMGUI_READY TRUE)
    endif()
endif()

# --- Retro-Runtime (third_party/Retro-Runtime, a submodule) ---------------------
# The rcore contract, the hub <-> runner link and retro-core-runner, shared
# with standalone releases. retcomm_core links retro_core_support (sidecar
# reader); the hub links retro_corelink; the runner is built and installed
# beside the hub. It lends GL through the hub's own SDL3.
set(RETCOMM_RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/Retro-Runtime"
    CACHE PATH "Retro-Runtime source checkout (CI may resolve a newer commit)")
if(NOT EXISTS "${RETCOMM_RUNTIME_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "third_party/Retro-Runtime is empty: run `git submodule update --init`")
endif()
set(RETRO_RUNTIME_SDL3_TARGET "${RETCOMM_HUB_SDL_TARGET}")
# The bundled runner reports the Retro-Runtime release the submodule is pinned
# at, so the runtime updater (src/update/runtime_update.cpp) can tell whether a
# published runner is newer. Off a release tag it stays "dev", which the
# updater counts as older than any release.
if(NOT DEFINED CACHE{RETRO_RUNTIME_VERSION})
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(COMMAND ${GIT_EXECUTABLE} describe --tags --exact-match --match "v[0-9]*"
                        WORKING_DIRECTORY ${RETCOMM_RUNTIME_DIR}
                        OUTPUT_VARIABLE _rr_tag OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(_rr_tag MATCHES "^v([0-9].*)$")
            set(RETRO_RUNTIME_VERSION "${CMAKE_MATCH_1}" CACHE STRING
                "Version compiled into retro-core-runner (from the submodule's tag)")
        endif()
    endif()
endif()
# Netplay in the runner (Retro-Runtime runner/net_session.hpp) needs a
# recomp-net checkout. A local build finds one beside this repository; a build
# without it gets a runner that answers `netplay 0` (docs/NETPLAY_DIRECT.md).
if(NOT DEFINED CACHE{RETRO_RUNTIME_RECOMP_NET_DIR} AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../recomp-net/include/recomp_net/rb_driver.h")
    get_filename_component(_rnet "${CMAKE_CURRENT_SOURCE_DIR}/../recomp-net" ABSOLUTE)
    set(RETRO_RUNTIME_RECOMP_NET_DIR "${_rnet}" CACHE PATH
        "recomp-net checkout: build retro-core-runner with netplay")
endif()
add_subdirectory("${RETCOMM_RUNTIME_DIR}" third_party/Retro-Runtime)
# Accessory data (link 2.1, rcore rev 7): the VRU Microphone's channel. The
# hub's seam (src/hub/hub_accessory_link.hpp) is live only when the vendored
# link carries the messages; an older submodule builds a hub whose VRU panel
# says the link predates accessory data.
file(STRINGS "${RETCOMM_RUNTIME_DIR}/corelink/link_protocol.hpp" _rr_accessory
     REGEX "AccessoryData = 69")
if(_rr_accessory)
    set(RETCOMM_LINK_ACCESSORY_DATA TRUE)
    target_compile_definitions(retcomm_core PUBLIC RETCOMM_LINK_ACCESSORY_DATA=1)
    message(STATUS "retro-hub: Retro-Runtime link carries accessory data (2.1)")
else()
    set(RETCOMM_LINK_ACCESSORY_DATA FALSE)
    message(STATUS "retro-hub: Retro-Runtime link predates accessory data; the VRU is off")
endif()
# Older Runtime checkouts still build; newer ones negotiate the wire tail.
file(STRINGS "${RETCOMM_RUNTIME_DIR}/corelink/link_protocol.hpp" _rr_presentation
     REGEX "link_has_presentation_size")
if(_rr_presentation)
    target_compile_definitions(retcomm_core PUBLIC RETCOMM_LINK_PRESENTATION_SIZE=1)
endif()
# The hub starts the runner from its own directory, so in the build tree the
# runner must land there too, not under third_party/ (where, until this line, a
# stale pre-split copy beside the hub was being run instead).
if(TARGET retro-core-runner)
    set_target_properties(retro-core-runner PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                          ${CMAKE_CURRENT_BINARY_DIR})
    if(ANDROID)
        # The standalone child has no Java Activity. SDL's Android video
        # driver cannot lend it a desktop GL context. Software cores still
        # present through the hub's GLES window over the normal core link.
        get_target_property(_runner_defines retro-core-runner COMPILE_DEFINITIONS)
        list(FILTER _runner_defines EXCLUDE REGEX "^RETRO_RUNNER_HAVE_SDL3=")
        set_property(TARGET retro-core-runner PROPERTY COMPILE_DEFINITIONS "${_runner_defines}")
        set_target_properties(retro-core-runner PROPERTIES
            OUTPUT_NAME libretro-core-runner SUFFIX .so)
    endif()
endif()

if(RETCOMM_HAVE_SDL3 AND RETCOMM_IMGUI_READY)
    # FreeType enables CBDT/CBLC color emoji (Noto Color Emoji) via LoadColor.
    set(RETCOMM_IMGUI_FREETYPE FALSE)
    set(RETCOMM_IMGUI_FREETYPE_TARGET "")
    if(NOT ANDROID)
        find_package(Freetype QUIET)
        if(TARGET Freetype::Freetype)
            set(RETCOMM_IMGUI_FREETYPE TRUE)
            set(RETCOMM_IMGUI_FREETYPE_TARGET Freetype::Freetype)
        else()
            find_package(PkgConfig QUIET)
            if(PkgConfig_FOUND)
                pkg_check_modules(RETCOMM_FT2 IMPORTED_TARGET freetype2)
                if(TARGET PkgConfig::RETCOMM_FT2)
                    set(RETCOMM_IMGUI_FREETYPE TRUE)
                    set(RETCOMM_IMGUI_FREETYPE_TARGET PkgConfig::RETCOMM_FT2)
                endif()
            endif()
        endif()

    endif()

    set(RETCOMM_IMGUI_SOURCES
        ${RETCOMM_IMGUI_DIR}/imgui.cpp
        ${RETCOMM_IMGUI_DIR}/imgui_draw.cpp
        ${RETCOMM_IMGUI_DIR}/imgui_tables.cpp
        ${RETCOMM_IMGUI_DIR}/imgui_widgets.cpp
        ${RETCOMM_IMGUI_DIR}/backends/imgui_impl_sdl3.cpp
        ${RETCOMM_IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
    )
    # Layout matches upstream imgui: "misc/freetype/imgui_freetype.h" (see imgui_draw.cpp).
    set(RETCOMM_IMGUI_FREETYPE_SRC
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/misc/freetype/imgui_freetype.cpp")
    if(RETCOMM_IMGUI_FREETYPE AND EXISTS "${RETCOMM_IMGUI_FREETYPE_SRC}")
        list(APPEND RETCOMM_IMGUI_SOURCES ${RETCOMM_IMGUI_FREETYPE_SRC})
    else()
        set(RETCOMM_IMGUI_FREETYPE FALSE)
    endif()

    add_library(retcomm_imgui STATIC ${RETCOMM_IMGUI_SOURCES})
    target_include_directories(retcomm_imgui PUBLIC
        ${RETCOMM_IMGUI_DIR}
        ${RETCOMM_IMGUI_DIR}/backends
    )
    target_link_libraries(retcomm_imgui PUBLIC ${RETCOMM_HUB_SDL_TARGET} ${RETCOMM_GL_TARGET})
    if(ANDROID)
        target_compile_definitions(retcomm_imgui PUBLIC IMGUI_IMPL_OPENGL_ES3)
    endif()
    if(RETCOMM_IMGUI_FREETYPE)
        # Prefer our vendored misc/ over a trimmed imgui tree that lacks it.
        # third_party → "misc/freetype/…"; misc/freetype → "imgui_freetype.h" in .cpp.
        target_include_directories(retcomm_imgui PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/misc/freetype)
        target_compile_definitions(retcomm_imgui PUBLIC IMGUI_ENABLE_FREETYPE)
        target_link_libraries(retcomm_imgui PUBLIC ${RETCOMM_IMGUI_FREETYPE_TARGET})
        message(STATUS "retro-hub: ImGui FreeType color-emoji support enabled")
    else()
        message(STATUS "retro-hub: ImGui FreeType not found — color emoji disabled")
    endif()

    # WIN32 → /SUBSYSTEM:WINDOWS so the hub has no console window on Windows.
    # CLI stays console (retcomm.exe). Portable stub is already WIN32.
    if(WIN32)
        add_executable(retro-hub WIN32
            src/hub/hub_main.cpp
            src/hub/hub_model.cpp
            src/hub/hub_boxart.cpp
            src/hub/hub_osk.cpp
            src/hub/hub_touch.cpp
            src/hub/hub_netplay.cpp
            ${RETCOMM_RC_HUB}
        )
        # Hub uses int main(); MSVC Windows subsystem defaults to WinMain.
        if(MSVC)
            target_link_options(retro-hub PRIVATE "/ENTRY:mainCRTStartup")
        elseif(MINGW)
            # mingw's -mwindows swaps in a startup object that calls WinMain, so
            # keep the console startup (main) and mark the image GUI at link time.
            set_target_properties(retro-hub PROPERTIES WIN32_EXECUTABLE FALSE)
            target_link_options(retro-hub PRIVATE "-Wl,--subsystem,windows")
        endif()
    elseif(ANDROID)
        add_library(retro-hub SHARED
            src/hub/hub_main.cpp
            src/hub/hub_model.cpp
            src/hub/hub_boxart.cpp
            src/hub/hub_osk.cpp
            src/hub/hub_touch.cpp
            src/hub/hub_netplay.cpp
            src/hub/hub_android.cpp
        )
        set_target_properties(retro-hub PROPERTIES OUTPUT_NAME main)
    else()
        add_executable(retro-hub
            src/hub/hub_main.cpp
            src/hub/hub_model.cpp
            src/hub/hub_boxart.cpp
            src/hub/hub_osk.cpp
            src/hub/hub_touch.cpp
            src/hub/hub_netplay.cpp
        )
    endif()
    # Picked files and title bundles into the hub's storage (content:// on Android).
    target_sources(retro-hub PRIVATE src/hub/hub_import.cpp src/hub/hub_overlay.cpp src/hub/hub_batch.cpp)
    target_include_directories(retro-hub PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
    )
    # Optional: stb also available from a sibling recomp-ui tree.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../recomp-ui/src/third_party/stb_image.h")
        target_include_directories(retro-hub PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../recomp-ui/src/third_party)
    endif()
    target_link_libraries(retro-hub PRIVATE retcomm_core retcomm_imgui)
    if(ANDROID)
        target_link_libraries(retro-hub PRIVATE log)  # the activity log, mirrored to logcat
    endif()
    target_compile_definitions(retro-hub PRIVATE "RETCOMM_COMMIT=\"${RETCOMM_COMMIT}\"")
    if(RETCOMM_RELEASE_BUILD)
        target_compile_definitions(retro-hub PRIVATE RETCOMM_RELEASE_BUILD=1)
    endif()
    if(UNIX AND NOT APPLE)
        set_target_properties(retro-hub PROPERTIES INSTALL_RPATH "$ORIGIN/../lib;$ORIGIN")
    endif()
    # A core running in the hub's window (Retro-Runtime docs/CORE_LINK.md), on
    # every OS the link has a transport for: Linux, macOS, Windows.
    target_sources(retro-hub PRIVATE src/hub/hub_play.cpp src/hub/hub_game_control_socket.cpp src/hub/hub_states.cpp src/hub/hub_replay_info.cpp src/hub/hub_picture.cpp
                   src/hub/hub_gpu_frames.cpp
                   src/hub/hub_core_settings.cpp src/hub/hub_title.cpp src/hub/hub_update.cpp
                   src/hub/hub_vru.cpp src/hub/hub_vru_mic.cpp)
    # The VRU Microphone's recognizer, Vosk (third_party/vosk/NOTICE.md): never
    # linked, loaded at runtime from beside the hub, from RETCOMM_VOSK_DIR, or
    # from the system. RETCOMM_VOSK_DIR names an unpacked vosk release
    # (vosk-linux-x86_64-<v>, vosk-osx-<v>, vosk-win64-<v>); its library is
    # copied beside the hub in the build tree and installed with it.
    set(RETCOMM_VOSK_DIR "" CACHE PATH
        "An unpacked vosk-api release holding libvosk (optional; loaded at runtime)")
    target_link_libraries(retro-hub PRIVATE ${CMAKE_DL_LIBS})
    if(RETCOMM_VOSK_DIR)
        get_filename_component(_vosk_dir "${RETCOMM_VOSK_DIR}" ABSOLUTE)
        target_compile_definitions(retro-hub PRIVATE "RETCOMM_VOSK_DIR=\"${_vosk_dir}\"")
        if(WIN32)
            file(GLOB _vosk_libs "${_vosk_dir}/*.dll" "${_vosk_dir}/*/*.dll")
        elseif(APPLE)
            file(GLOB _vosk_libs "${_vosk_dir}/libvosk.dylib" "${_vosk_dir}/*/libvosk.dylib")
        else()
            file(GLOB _vosk_libs "${_vosk_dir}/libvosk.so" "${_vosk_dir}/*/libvosk.so")
        endif()
        if(_vosk_libs)
            foreach(_lib ${_vosk_libs})
                add_custom_command(TARGET retro-hub POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_lib}" $<TARGET_FILE_DIR:retro-hub>)
            endforeach()
            install(FILES ${_vosk_libs} DESTINATION bin)
            message(STATUS "retro-hub: libvosk from ${_vosk_dir}")
        else()
            message(WARNING "RETCOMM_VOSK_DIR=${_vosk_dir} holds no libvosk; the hub will say so at runtime")
        endif()
    endif()
    # retro_overlay: the FPS / TURBO / volume / save-state overlay every core
    # gets (Retro-Runtime docs/OVERLAY.md).
    target_link_libraries(retro-hub PRIVATE retro_corelink retro_overlay retro_state)
    target_compile_definitions(retro-hub PRIVATE RETCOMM_HUB_HAVE_PLAY=1)
    # The pieces of it that need no window: --describe parsing, bindings and
    # option files, and the pad table they produce.
    include(CTest)
    if(BUILD_TESTING)
        add_executable(retro-hub-replays-test tests/hub_replays_test.cpp src/hub/hub_replay_info.cpp)
        target_include_directories(retro-hub-replays-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(retro-hub-replays-test PRIVATE retcomm_core retro_corelink retro_state)
        add_test(NAME hub_replays COMMAND retro-hub-replays-test ${CMAKE_CURRENT_BINARY_DIR}/hub_replays_test.d
            $<TARGET_FILE:retro-core-runner> $<TARGET_FILE:rcore_fake_core>)
        add_executable(retro-hub-settings-test tests/hub_core_settings_test.cpp
            src/hub/hub_core_settings.cpp)
        target_include_directories(retro-hub-settings-test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(retro-hub-settings-test PRIVATE retcomm_core retro_corelink
            ${RETCOMM_HUB_SDL_TARGET})
        add_test(NAME hub_core_settings COMMAND retro-hub-settings-test
            ${CMAKE_CURRENT_BINARY_DIR}/hub_core_settings_test.d)
        # Per-system game and BIOS folders: config round trip, scan coverage,
        # row origin, folder removal, and the removal job's queue rule.
        add_executable(retcomm-library-folders-test tests/library_folders_test.cpp)
        target_include_directories(retcomm-library-folders-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(retcomm-library-folders-test PRIVATE retcomm_core)
        add_test(NAME library_folders COMMAND retcomm-library-folders-test
            ${CMAKE_CURRENT_BINARY_DIR}/library_folders_test.d)
        add_executable(retro-hub-netplay-options-test tests/netplay_options_test.cpp)
        target_include_directories(retro-hub-netplay-options-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(retro-hub-netplay-options-test PRIVATE retcomm_core retro_corelink
            ${RETCOMM_HUB_SDL_TARGET})
        add_test(NAME netplay_options COMMAND retro-hub-netplay-options-test)
        # Install batches (hub_batch.hpp): membership, cancel, outcomes.
        add_executable(retro-hub-batch-test tests/hub_batch_test.cpp src/hub/hub_batch.cpp)
        target_include_directories(retro-hub-batch-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        add_test(NAME hub_batch COMMAND retro-hub-batch-test)
        # Settings → Build jobs (AppConfig::build_jobs, effective_build_jobs).
        add_executable(retcomm-config-build-jobs-test tests/config_build_jobs_test.cpp)
        target_link_libraries(retcomm-config-build-jobs-test PRIVATE retcomm_core)
        add_test(NAME config_build_jobs COMMAND retcomm-config-build-jobs-test
            ${CMAKE_CURRENT_BINARY_DIR}/config_build_jobs_test.d)
        # Harvested SDK cache folder (build.hpp harvested_sdk_slot_name): tag + engine pin.
        add_executable(retcomm-sdk-slot-test tests/sdk_slot_test.cpp)
        target_link_libraries(retcomm-sdk-slot-test PRIVATE retcomm_core)
        add_test(NAME sdk_slot COMMAND retcomm-sdk-slot-test)
        # Program sets (catalog launch.programs, build.hpp is_program_set_config).
        add_executable(retcomm-program-set-test tests/program_set_test.cpp)
        target_link_libraries(retcomm-program-set-test PRIVATE retcomm_core)
        add_test(NAME program_set COMMAND retcomm-program-set-test
            ${CMAKE_CURRENT_BINARY_DIR}/program_set_test.d)
        # Libretro box-art hosts (hub_boxart_urls.hpp): primary, then GitHub.
        add_executable(retro-hub-boxart-urls-test tests/hub_boxart_urls_test.cpp)
        target_include_directories(retro-hub-boxart-urls-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        add_test(NAME hub_boxart_urls COMMAND retro-hub-boxart-urls-test)
        # Library search box (hub_search.hpp): case-insensitive words over name, id, author.
        add_executable(retro-hub-search-test tests/hub_search_test.cpp)
        target_include_directories(retro-hub-search-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        add_test(NAME hub_search COMMAND retro-hub-search-test)
        # parallel_for_index (hub_parallel.hpp): parallel cover fetch workers.
        add_executable(retro-hub-parallel-test tests/hub_parallel_test.cpp)
        target_include_directories(retro-hub-parallel-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        find_package(Threads REQUIRED)
        target_link_libraries(retro-hub-parallel-test PRIVATE Threads::Threads)
        add_test(NAME hub_parallel COMMAND retro-hub-parallel-test)
        # Romhack bases (romhacks.hpp): what the Base picker lists, a base's save
        # dir, and a mod's standing on a base.
        add_executable(retro-hub-romhack-test tests/hub_romhack_test.cpp)
        target_link_libraries(retro-hub-romhack-test PRIVATE retcomm_core)
        add_test(NAME hub_romhack COMMAND retro-hub-romhack-test
            ${CMAKE_CURRENT_BINARY_DIR}/hub_romhack_test.d)
        # The picture's scaling (hub_picture.hpp), rendered through ImGui's GL3
        # backend into an offscreen framebuffer and read back; the PNGs stay in
        # the output directory. Needs a GL 3.2 context: skipped without one.
        add_executable(retro-hub-picture-test tests/hub_picture_render_test.cpp
            src/hub/hub_picture.cpp)
        target_include_directories(retro-hub-picture-test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb)
        target_link_libraries(retro-hub-picture-test PRIVATE retcomm_imgui retro_corelink
            ${RETCOMM_HUB_SDL_TARGET})
        add_test(NAME hub_picture COMMAND retro-hub-picture-test
            ${CMAKE_CURRENT_BINARY_DIR}/hub_picture_test.d)
        set_tests_properties(hub_picture PROPERTIES SKIP_RETURN_CODE 77)
        # The VRU Microphone's windowless half: the vocabulary, the core's
        # dictionary, phrase matching, the speech state machine against
        # scripted sequences, and the link's accessory message layout.
        add_executable(retro-hub-vru-test tests/hub_vru_test.cpp src/hub/hub_vru.cpp)
        target_include_directories(retro-hub-vru-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(retro-hub-vru-test PRIVATE retcomm_core retro_corelink)
        add_test(NAME hub_vru COMMAND retro-hub-vru-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/vru_vocabulary.json
            ${CMAKE_CURRENT_BINARY_DIR}/hub_vru_test.d)
        # Title-app mode's windowless half: title.json, the data dir beside
        # the app, the ROM checks, mods.toml in the state dir.
        add_executable(retcomm-catalog-author-test tests/catalog_author_test.cpp)
        target_link_libraries(retcomm-catalog-author-test PRIVATE retcomm_core)
        add_test(NAME catalog_author COMMAND retcomm-catalog-author-test
            ${CMAKE_CURRENT_BINARY_DIR}/catalog_author_test.d)
        add_executable(retro-hub-title-test tests/hub_title_test.cpp src/hub/hub_title.cpp)
        target_include_directories(retro-hub-title-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(retro-hub-title-test PRIVATE retcomm_core retro_corelink)
        add_test(NAME hub_title COMMAND retro-hub-title-test
            ${CMAKE_CURRENT_BINARY_DIR}/hub_title_test.d)
        # The host relay's reachability: UPnP / NAT-PMP / STUN encoders,
        # and a host port answering a probe over loopback.
        add_executable(retcomm-netplay-nat-test tests/netplay_nat_test.cpp)
        target_link_libraries(retcomm-netplay-nat-test PRIVATE retcomm_core)
        add_test(NAME netplay_nat COMMAND retcomm-netplay-nat-test)
        # The CHD reader against generated fixtures (tests/fixtures/chd). It
        # also reads a zip, so libchdr's miniz and the launcher's share a link.
        add_executable(retcomm-chd-reader-test tests/chd_reader_test.cpp)
        target_link_libraries(retcomm-chd-reader-test PRIVATE retcomm_core)
        add_test(NAME chd_reader COMMAND retcomm-chd-reader-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/chd)
        # A .chd as a PS1 disc: scan, bind, launch media, and the build's
        # lock, disc attempt and recovery, on the same fixtures.
        add_executable(retcomm-chd-psx-disc-test tests/chd_psx_disc_test.cpp)
        target_link_libraries(retcomm-chd-psx-disc-test PRIVATE retcomm_core)
        add_test(NAME chd_psx_disc COMMAND retcomm-chd-psx-disc-test
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/chd)
        # The Update page's windowless half: file:// manifests, tar.gz
        # archives, and a real install of the hub just built.
        if(NOT WIN32)
            add_executable(retro-hub-update-test tests/hub_update_test.cpp
                src/hub/hub_update.cpp src/hub/hub_title.cpp)
            target_include_directories(retro-hub-update-test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/src)
            target_link_libraries(retro-hub-update-test PRIVATE retcomm_core retro_corelink
                ${CMAKE_DL_LIBS})
            add_test(NAME hub_update COMMAND retro-hub-update-test
                ${CMAKE_CURRENT_BINARY_DIR}/hub_update_test.d $<TARGET_FILE:retro-hub>)
            # Netplay LAN discovery: both beacons, over loopback.
            add_executable(retcomm-netplay-lan-test tests/netplay_lan_test.cpp)
            target_link_libraries(retcomm-netplay-lan-test PRIVATE retcomm_core)
            add_test(NAME netplay_lan COMMAND retcomm-netplay-lan-test)
            # NETPLAY_HANDOFF.md: the launch record, the game's status, and
            # the build probe that decides whether Retro can start a game.
            add_executable(retcomm-netplay-handoff-test tests/netplay_handoff_test.cpp)
            target_link_libraries(retcomm-netplay-handoff-test PRIVATE retcomm_core)
            add_test(NAME netplay_handoff COMMAND retcomm-netplay-handoff-test
                ${CMAKE_CURRENT_BINARY_DIR}/netplay_handoff_test.d)
            # The two-seat, two-game run behind NETPLAY_HANDOFF.md's evidence
            # (needs a local lobby server and two game builds; not a ctest).
            add_executable(retcomm-netplay-handoff-drive tools/netplay_handoff_drive.cpp)
            target_link_libraries(retcomm-netplay-handoff-drive PRIVATE retcomm_core)
        endif()
    endif()
    install(TARGETS retro-hub RUNTIME DESTINATION bin LIBRARY DESTINATION lib)
    # The hub's old name, retcomm-hub (until 2026-09-25), keeps working:
    # shortcuts, Steam entries and older self-updaters relaunch it by name.
    # Windows gets a forwarder exe (symlinks are not dependable there);
    # everywhere else a symlink, in the build tree and in the install.
    if(WIN32)
        retcomm_add_windows_rc(RETCOMM_RC_HUB_COMPAT "retcomm-hub" "retcomm-hub.exe"
            "Retro Launcher (starts retro-hub)")
        add_executable(retcomm-hub WIN32 src/compat/retcomm_hub_forwarder_win.cpp
                       ${RETCOMM_RC_HUB_COMPAT})
        install(TARGETS retcomm-hub RUNTIME DESTINATION bin)
    elseif(NOT ANDROID)
        add_custom_command(TARGET retro-hub POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E create_symlink retro-hub
                    $<TARGET_FILE_DIR:retro-hub>/retcomm-hub)
        install(CODE "execute_process(COMMAND \${CMAKE_COMMAND} -E create_symlink retro-hub
            \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/retcomm-hub\")")
    endif()
    message(STATUS "retro-hub: enabled (ImGui=${RETCOMM_IMGUI_DIR})")
else()
    message(STATUS "retro-hub: skipped (need SDL3 + ImGui with imgui_impl_sdl3)")
endif()



install(TARGETS retcomm RUNTIME DESTINATION bin)
install(FILES assets/retcomm.svg DESTINATION share/icons/hicolor/scalable/apps
        RENAME retcomm.svg)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/retcomm.png")
    install(FILES assets/retcomm.png DESTINATION share/icons/hicolor/512x512/apps
            RENAME retcomm.png)
    install(FILES assets/retcomm.png DESTINATION share/retcomm)
endif()
# Hub UI fonts (Lato Latin — same face as recomp-ui). Required when hub is built.
set(RETCOMM_FONT_REGULAR "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/LatoLatin-Regular.ttf")
if(TARGET retro-hub AND NOT EXISTS "${RETCOMM_FONT_REGULAR}")
    message(FATAL_ERROR
        "retro-hub needs ${RETCOMM_FONT_REGULAR} (and LatoLatin-Bold.ttf). "
        "Commit assets/fonts/ so AppImage/DMG/Windows packages ship the UI face.")
endif()
if(EXISTS "${RETCOMM_FONT_REGULAR}")
    install(FILES
        assets/fonts/LatoLatin-Regular.ttf
        assets/fonts/LatoLatin-Bold.ttf
        assets/fonts/NOTICE.md
        DESTINATION share/retcomm/fonts)
endif()
# Hub platform controller icons (library platform cards).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/platforms/psx.png")
    install(DIRECTORY assets/platforms/
            DESTINATION share/retcomm/platforms
            FILES_MATCHING PATTERN "*.png")
endif()
# PSX DualShock art for the Gamepads configure mapper.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/controllers/pad_analog.png")
    install(DIRECTORY assets/controllers/
            DESTINATION share/retcomm/controllers
            FILES_MATCHING PATTERN "*.png" PATTERN "*.tga")
endif()
# First-run setup path cards (Easy / Advanced).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/setup/setup_easy_rocket.png")
    install(DIRECTORY assets/setup/
            DESTINATION share/retcomm/setup
            FILES_MATCHING PATTERN "*.png")
endif()

# The title-app packaging kit (packaging/title/, docs/RELEASES.md) and the
# scripts it shares with the launcher's own packaging (packaging/common/).
# A flat hub prefix carries them at <hub dir>/packaging/ (the bare hub
# archive, scripts/build-local.*); an install prefix keeps them here, where
# those scripts take them from.
install(DIRECTORY packaging/title/ DESTINATION share/retcomm/packaging/title
        USE_SOURCE_PERMISSIONS)
install(DIRECTORY packaging/common/ DESTINATION share/retcomm/packaging/common
        USE_SOURCE_PERMISSIONS)

# Windows: ship vcpkg/shared runtime DLLs next to the installed exes.
if(WIN32)
    install(FILES $<TARGET_RUNTIME_DLLS:retcomm> DESTINATION bin COMPONENT Runtime)
    if(TARGET retro-hub)
        install(FILES $<TARGET_RUNTIME_DLLS:retro-hub> DESTINATION bin COMPONENT Runtime)
    endif()
endif()
