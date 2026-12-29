cmake_minimum_required(VERSION 3.28)
project(kithsong_android C CXX)

# Build the shared core from the repo root. On Android the root project only builds the
# core (no desktop frontends, no tests).
set(KITHSONG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../..")
add_subdirectory("${KITHSONG_ROOT}" kithsong)

add_library(kithsong_jni SHARED jni_bridge.c jni_browse.c jni_scrobbler.c)
target_link_libraries(kithsong_jni PRIVATE kithcore log)

# Playlist and album group editing (PlaylistNatives, AlbumGroupNatives), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_playlist_edit.c)

# Making, editing and describing smart lists (SmartNatives), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_smart.c)

# The core's settings.json (CoreSettings), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_settings.c)

# Exporting the library as a zip and restoring one (LibraryArchive), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_archive.c)

# Moving the library to another folder (LibraryMove), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_move.c)

# Deleting albums, artists and tracks (DeleteNatives), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_delete.c)

# Editing tags and album flags, and searching for another release (EditNatives), apart from
# jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_edit.c)

# Removing an album or artist from this phone only (SyncHereNatives), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_sync_here.c)

# The profiler and stress test libraries (CoreTesting), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_testing.c)
# The Home page's rows (HomeNatives), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_home.c)

# The player's up next (CorePlayer), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_up_next.c)

# Sync issues, notices, network changes and archive takeover (CoreSync), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_sync_issues.c)

# Artists' photos from Wikimedia Commons (CoreArtistPhotos), apart from jni_bridge.c.
target_sources(kithsong_jni PRIVATE jni_artist_photo.c)

# The native libraries' license texts, for the apps' licence screens (build.gradle.kts).
if(KITHSONG_LICENSES_DIR)
  include("${KITHSONG_ROOT}/cmake/Licenses.cmake")
  kithsong_copy_licenses("${KITHSONG_LICENSES_DIR}/${ANDROID_ABI}")
endif()
