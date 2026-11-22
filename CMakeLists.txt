cmake_minimum_required(VERSION 3.24)
project(FastRoute C CXX)   # C for the vendored denoisers

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

include(FetchContent)
set(FETCHCONTENT_QUIET ON)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "Floor for old dependencies")
set(CMAKE_SKIP_INSTALL_RULES ON)

option(FASTROUTE_APP "Build the wxWidgets application (off builds only the core and tools)" ON)

# Which commit this is, when there is one to find.
find_package(Git QUIET)
set(FASTROUTE_COMMIT "")
if (GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE FASTROUTE_COMMIT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()

# ---------------------------------------------------------------------------
# System libraries
#
# PipeWire is the audio system: devices, per-application capture and the
# virtual devices are all PipeWire nodes. FFmpeg takes Media Foundation's
# place (MP3 and AAC in both directions, and whatever a stream URL serves that
# is not Ogg); curl takes WinHTTP's. X11 is for the global hotkeys, the
# foreground window and plugin editors.
#
# Fedora: dnf install pipewire-devel libcurl-devel libX11-devel \
#             libavformat-free-devel libavcodec-free-devel \
#             libswresample-free-devel libavutil-free-devel gtk3-devel
# ---------------------------------------------------------------------------
# Headers unpacked somewhere other than /usr (from the -devel RPMs, without
# root) can be pointed at with -DFASTROUTE_DEVEL_PREFIX=<dir>/usr. Remembered
# in the cache, because a glob below re-runs configure on its own.
set(FASTROUTE_DEVEL_PREFIX "" CACHE PATH "Extra prefix holding -devel headers and .pc files")
if (FASTROUTE_DEVEL_PREFIX)
    set(ENV{PKG_CONFIG_PATH} "${FASTROUTE_DEVEL_PREFIX}/lib64/pkgconfig:${FASTROUTE_DEVEL_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(FFMPEG   REQUIRED IMPORTED_TARGET libavformat libavcodec libswresample libavutil)
pkg_check_modules(CURL     REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(X11      REQUIRED IMPORTED_TARGET x11)
find_package(Threads REQUIRED)

add_subdirectory(third_party)

# ---------------------------------------------------------------------------
# The core: the document, the audio graph and everything under it. No
# windows in here, so the tools and tests can link it without wxWidgets.
# ---------------------------------------------------------------------------
file(GLOB FR_CORE_SOURCES CONFIGURE_DEPENDS
    src/model.cpp src/json.cpp src/util.cpp
    src/audio/*.cpp
    src/plugins/*.cpp
    src/platform/*.cpp)

add_library(fastroute_core STATIC ${FR_CORE_SOURCES})
target_include_directories(fastroute_core PUBLIC src)
if (FASTROUTE_COMMIT)
    target_compile_definitions(fastroute_core PUBLIC FASTROUTE_BUILD_COMMIT="${FASTROUTE_COMMIT}")
endif()
target_compile_options(fastroute_core PRIVATE -Wall -Wno-unused-parameter -Wno-sign-compare)
target_link_libraries(fastroute_core PUBLIC
    rnnoise speexdsp signalsmith_stretch FLAC
    clap_headers vst3_pluginterfaces
    vorbis vorbisfile vorbisenc ogg opus opusfile
    PkgConfig::PIPEWIRE PkgConfig::FFMPEG PkgConfig::CURL PkgConfig::X11
    Threads::Threads ${CMAKE_DL_LIBS})

# A headless runner: loads sessions.json (or a session file) and runs a
# session with no window, for testing the audio side on its own.
file(GLOB FR_TOOL_SOURCES CONFIGURE_DEPENDS tools/*.cpp)
foreach(tool_src ${FR_TOOL_SOURCES})
    get_filename_component(tool_name ${tool_src} NAME_WE)
    add_executable(${tool_name} ${tool_src})
    target_link_libraries(${tool_name} PRIVATE fastroute_core)
endforeach()

# ---------------------------------------------------------------------------
# The application
# ---------------------------------------------------------------------------
if (FASTROUTE_APP)
    # The same 3.3-line master commit FastChat and FastPlay use, for its screen
    # reader fixes. To reuse a checkout already on disk, configure with
    # -DFETCHCONTENT_SOURCE_DIR_WXWIDGETS=<path to wxWidgets source>.
    FetchContent_Declare(wxWidgets
        GIT_REPOSITORY https://github.com/wxWidgets/wxWidgets.git
        GIT_TAG 776a9a278791fe0d1c79be337e55ab8e53f89587)
    set(wxBUILD_SHARED OFF CACHE INTERNAL "")
    set(wxBUILD_USE_STATIC_RUNTIME OFF CACHE INTERNAL "")
    set(wxBUILD_TESTS OFF CACHE INTERNAL "")
    set(wxBUILD_SAMPLES OFF CACHE INTERNAL "")
    set(wxBUILD_DEMOS OFF CACHE INTERNAL "")
    set(wxBUILD_PRECOMP ON CACHE INTERNAL "")
    set(wxUSE_STL ON CACHE INTERNAL "")
    set(wxUSE_STC OFF CACHE INTERNAL "")
    set(wxUSE_WEBVIEW OFF CACHE INTERNAL "")
    set(wxUSE_MEDIACTRL OFF CACHE INTERNAL "")
    set(wxUSE_RICHTEXT OFF CACHE INTERNAL "")
    set(wxUSE_PROPGRID OFF CACHE INTERNAL "")
    set(wxUSE_RIBBON OFF CACHE INTERNAL "")
    set(wxUSE_AUI OFF CACHE INTERNAL "")
    set(wxUSE_XRC OFF CACHE INTERNAL "")
    set(wxUSE_LIBJPEG OFF CACHE INTERNAL "")
    set(wxUSE_LIBTIFF OFF CACHE INTERNAL "")
    set(wxUSE_LIBWEBP OFF CACHE INTERNAL "")
    FetchContent_MakeAvailable(wxWidgets)

    pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)

    file(GLOB FR_APP_SOURCES CONFIGURE_DEPENDS src/main.cpp src/scheduler.cpp src/ui/*.cpp)
    add_executable(FastRoute ${FR_APP_SOURCES})
    target_compile_options(FastRoute PRIVATE -Wall -Wno-unused-parameter -Wno-sign-compare)
    target_link_libraries(FastRoute PRIVATE fastroute_core wx::core wx::base PkgConfig::GTK3)
    # The icon and the documents sit beside the executable, as on Windows.
    add_custom_command(TARGET FastRoute POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_SOURCE_DIR}/res/fastroute.png $<TARGET_FILE_DIR:FastRoute>/fastroute.png)
endif()
