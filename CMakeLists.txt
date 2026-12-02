cmake_minimum_required(VERSION 3.28)

# The one version for every platform; the Android builds and the release workflow read it too.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" KITHSONG_VERSION LIMIT_COUNT 1)

project(kithsong
  VERSION ${KITHSONG_VERSION}
  DESCRIPTION "Cross-platform music library, player and LAN sync"
  LANGUAGES C CXX)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# The static core is linked into a shared JNI library on Android.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Everything is linked statically into the core so the app ships as few files as possible.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(Warnings)

# Frontend selection defaults to whatever the host platform supports.
if(WIN32)
  set(_default_windows ON)
  set(_default_gtk OFF)
elseif(UNIX AND NOT ANDROID AND NOT APPLE)
  set(_default_windows OFF)
  set(_default_gtk ON)
else()
  set(_default_windows OFF)
  set(_default_gtk OFF)
endif()

option(KITHSONG_BUILD_WINDOWS "Build the Win32 desktop frontend" ${_default_windows})
option(KITHSONG_BUILD_GTK     "Build the GTK4/libadwaita desktop frontend" ${_default_gtk})
option(KITHSONG_BUILD_TESTS   "Build core unit tests" ${PROJECT_IS_TOP_LEVEL})
set(KITHSONG_LASTFM_KEY "" CACHE STRING "Last.fm API key, for scrobbling (never commit this)")
set(KITHSONG_LASTFM_SECRET "" CACHE STRING "Last.fm API shared secret (never commit this)")
set(KITHSONG_LASTFM_FILE "${CMAKE_CURRENT_SOURCE_DIR}/last.fm.api" CACHE FILEPATH
  "Where to read the Last.fm key and secret when neither -D nor the environment sets them")

# Which build of the version this is: the 4th field of the Windows file version and shown in
# the app. CI sets it to the release workflow's run number; local builds are 0.
set(KITHSONG_BUILD_NUMBER 0 CACHE STRING "Build number, 0-65535")
if(NOT KITHSONG_BUILD_NUMBER MATCHES "^[0-9]+$" OR KITHSONG_BUILD_NUMBER GREATER 65535)
  message(FATAL_ERROR "KITHSONG_BUILD_NUMBER must be a whole number from 0 to 65535, not '${KITHSONG_BUILD_NUMBER}'")
endif()

# Settings' Testing section on the desktops: stress test libraries, the profiler and the scroll
# test. Left out of Release builds, the ones that are published; -DKITHSONG_TESTING_TOOLS=ON puts
# it back in one (cached, so changing the build type of a configured folder leaves it as it was).
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(_default_testing OFF)
else()
  set(_default_testing ON)
endif()
option(KITHSONG_TESTING_TOOLS "Settings' Testing section: stress libraries, the profiler" ${_default_testing})

# Visual Studio's debugger reads only CodeView, from a .pdb, and clang writes DWARF for MinGW
# targets. This writes both: the DWARF stays in each exe for GDB and LLDB, and lld writes a
# .pdb beside it. Only the windows-*-vs presets turn it on: the .pdbs about double the size of a
# debug build folder, and even without -g the link would add a debug directory to the exe, so
# the exe that ships stays as it was.
option(KITHSONG_CODEVIEW "Windows: CodeView debug info and a .pdb beside each exe, for Visual Studio" OFF)
if(KITHSONG_CODEVIEW)
  if(NOT (MINGW AND CMAKE_C_COMPILER_ID MATCHES "Clang"))
    message(FATAL_ERROR "KITHSONG_CODEVIEW needs llvm-mingw (clang and lld targeting MinGW).")
  endif()
  add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-gcodeview;-gdwarf>")
  add_link_options("LINKER:--pdb=")
endif()

if(KITHSONG_BUILD_TESTS)
  enable_testing()
endif()

add_subdirectory(third_party)
add_subdirectory(core)

if(KITHSONG_BUILD_WINDOWS)
  add_subdirectory(desktop/windows)
endif()
if(KITHSONG_BUILD_GTK)
  add_subdirectory(desktop/linux)
endif()
