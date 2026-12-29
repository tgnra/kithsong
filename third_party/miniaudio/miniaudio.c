/* miniaudio's implementation. Only device output and format conversion are used:
 * FFmpeg decodes (core/src/playback/decoder.c).
 * The configuration macros come from third_party/CMakeLists.txt. */
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
