# FFmpeg's audio decoders and their demuxers, for core/src/playback/decoder.c: a library of its
# own (libkithsong-ffmpeg.so, kithsong-ffmpeg.dll), as FFmpeg's LGPL wants the people who get Kithsong to be able to put
# another build of it in its place. Compiled here rather than by FFmpeg's configure and make,
# which need a Unix shell: generate.sh writes sources.cmake and config/ from them.
#
# No GPL or nonfree parts, no assembly, no network or file access (the core hands it the file),
# and nothing that encodes.
include("${CMAKE_CURRENT_SOURCE_DIR}/sources.cmake")
list(TRANSFORM _ffmpeg_sources PREPEND "${ffmpeg_SOURCE_DIR}/")
set(_config "${CMAKE_CURRENT_SOURCE_DIR}/config")

add_library(mc_ffmpeg SHARED ${_ffmpeg_sources})
set_target_properties(mc_ffmpeg PROPERTIES
  OUTPUT_NAME kithsong-ffmpeg
  C_STANDARD 17 C_EXTENSIONS OFF
  C_VISIBILITY_PRESET default)
target_include_directories(mc_ffmpeg SYSTEM PUBLIC "${_config}" "${ffmpeg_SOURCE_DIR}")
# As FFmpeg's own build has them. The system's headers before FFmpeg's, or lib*/ would shadow some.
target_compile_definitions(mc_ffmpeg PRIVATE
  HAVE_AV_CONFIG_H _ISOC11_SOURCE _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE
  _POSIX_C_SOURCE=200112 _XOPEN_SOURCE=600 PIC
  BUILDING_avutil BUILDING_avcodec BUILDING_avformat BUILDING_swresample)
target_compile_options(mc_ffmpeg PRIVATE -w -fomit-frame-pointer -fno-math-errno -fno-signed-zeros
  "$<$<CONFIG:Debug>:-O2>")
# C23's <stdbit.h>, which FFmpeg brings for the systems without it.
include(CheckIncludeFile)
check_include_file(stdbit.h KITHSONG_HAVE_STDBIT_H)
if(NOT KITHSONG_HAVE_STDBIT_H)
  target_include_directories(mc_ffmpeg PRIVATE "${ffmpeg_SOURCE_DIR}/compat/stdbit")
endif()

# Only what decoder.c calls is exported: on Linux another FFmpeg, GStreamer's say, may be loaded too.
file(STRINGS exports.txt _exports)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS exports.txt)
if(WIN32)
  target_compile_definitions(mc_ffmpeg PRIVATE WIN32_LEAN_AND_MEAN)
  target_compile_options(mc_ffmpeg PRIVATE -U__STRICT_ANSI__)
  string(REPLACE ";" "\n" _names "${_exports}")
  file(CONFIGURE OUTPUT exports.def CONTENT "EXPORTS\n@_names@\n" @ONLY)
  target_sources(mc_ffmpeg PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/exports.def")
  target_link_libraries(mc_ffmpeg PRIVATE bcrypt)
  target_link_options(mc_ffmpeg PRIVATE -static)  # no toolchain DLLs beside it
  # Windows finds it beside each exe.
  set_target_properties(mc_ffmpeg PROPERTIES PREFIX "")
  foreach(_dir IN ITEMS desktop/windows core/tests)
    add_custom_command(TARGET mc_ffmpeg POST_BUILD VERBATIM
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${PROJECT_BINARY_DIR}/${_dir}"
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:mc_ffmpeg>" "${PROJECT_BINARY_DIR}/${_dir}")
  endforeach()
else()
  string(REPLACE ";" "; " _names "${_exports}")
  file(CONFIGURE OUTPUT exports.ver CONTENT "KITHSONG_FFMPEG { global: @_names@; local: *; };\n" @ONLY)
  target_link_options(mc_ffmpeg PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_BINARY_DIR}/exports.ver" LINKER:-Bsymbolic LINKER:-z,defs)
  target_link_libraries(mc_ffmpeg PRIVATE m)
  if(NOT ANDROID)
    find_package(Threads REQUIRED)
    target_link_libraries(mc_ffmpeg PRIVATE Threads::Threads)
  endif()
endif()
