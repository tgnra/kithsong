# Third-party licenses

Kithsong itself is under the MIT license (`LICENSE`). This is about what it's built with.

Everything below is in what we ship: linked into the app, or for FFmpeg, a library beside it.
Check this list again whenever a dependency is added.

| Dependency | Version | License | How it's included |
|------------|---------|---------|-------------------|
| SQLite | 3.47.2 | Public domain | fetched, static |
| yyjson | 0.10.0 | MIT | fetched, static |
| miniaudio | 0.11.21 | Public domain / MIT-0 | fetched, static |
| FFmpeg (libavcodec, libavformat, libavutil, libswresample) | 9.1 | LGPL-2.1-or-later | fetched, **shared**: a library of its own beside the app, audio decoding only (see below) |
| stb_image, stb_image_write | 2.30 / 1.16 (commit `f58f558`) | Public domain / MIT | fetched, static |
| miniz | 3.0.2 | MIT | fetched, static |
| mjansson/mdns | 1.4.3 | Public domain (Unlicense) | fetched, header-only |
| Mozilla CA bundle | curl.se 2026-10-20 | MPL-2.0 | fetched, embedded |
| TagLib | 2.0.2 | LGPL-2.1 **or** MPL-1.1 | fetched, static |
| utfcpp | 4.0.6 | BSL-1.0 | fetched, header-only (TagLib dependency) |
| curl | 8.11.1 | curl (MIT-style) | fetched, static |
| Mbed TLS | 3.6.2 | Apache-2.0 | fetched, static |
| libopus | 1.5.2 | BSD-3-Clause (plus royalty-free patent grants) | fetched, static |
| libopusenc | 0.2.1 | BSD-3-Clause | fetched, static (includes the Speex resampler, BSD-3-Clause) |
| Miller Shuffle (`MillerShuffle_Large`) | Jan 2026 update ([RondeSC/Miller_Shuffle_Algo](https://github.com/RondeSC/Miller_Shuffle_Algo)) | Apache-2.0 | reimplemented in `core/src/playback/shuffle.c` (one function, adapted) |
| material-color-utilities (HCT on CAM16, the Wu and WSMeans quantizers, Score) | Java sources, as Android reaches them through MaterialKolor 5.0.1 ([material-foundation/material-color-utilities](https://github.com/material-foundation/material-color-utilities)) | Apache-2.0 | reimplemented in `core/src/art/art_colors.c` (ported to C, adapted) |

## Obligations

- **FFmpeg** is used under the LGPL, version 2.1 or later. It's built without its GPL and
  nonfree parts, from unmodified sources, by `third_party/ffmpeg` (`generate.sh` there has the
  configure options). The LGPL asks that people can replace it with a build of their own, so it's
  a shared library and never linked into the app: `libkithsong-ffmpeg.so` on Linux
  (`lib/kithsong/`) and Android, `kithsong-ffmpeg.dll` on Windows. It also asks that its licence
  text ships with it, that the app says it uses FFmpeg (each app's About, or the phone's licence
  list), and that people can get its source: FFmpeg is at <https://ffmpeg.org>, and the version we
  build at <https://code.ffmpeg.org/FFmpeg/FFmpeg/src/tag/n9.1>. What builds it is in Kithsong's
  own repository. Moving to another version means changing that link here and
  `ffmpeg_source_url` in `strings/en.json`.
- **TagLib** is statically linked under its **MPL-1.1** option. MPL only requires the
  source of TagLib's own files (including any modifications) to stay available, so static
  linking into a closed or open app is fine. If the LGPL option is used instead, static
  linking requires shipping relinkable object files.
- **Apache-2.0 (Mbed TLS, Miller Shuffle, material-color-utilities), MIT (yyjson), curl, BSL (utfcpp), MPL (CA bundle),
  BSD-3-Clause (libopus, libopusenc)**: include their license texts in an
  "About / Licenses" screen or a `LICENSES` folder in each distributed package.
- **Miller Shuffle** (Copyright 2022 Ronald R. Miller): the repository's LICENSE is
  Apache-2.0, and so is the link in `MillerShuffle.c`'s header, though that header's
  "license:" line still reads "Attribution-NonCommercial-ShareAlike" from an earlier
  version. We go by the LICENSE file. Apache-2.0 asks that changed files say so:
  `shuffle.c` credits the original and lists the changes (its static state worked out per
  call, so it's thread-safe; n = 0 for 2^32 items dropped). The project has no NOTICE file.
- **material-color-utilities** (Copyright 2021-2022 Google LLC): Apache-2.0, with no NOTICE
  file. `art_colors.c` credits it and lists the changes (one C file; WSMeans compares each
  point with every cluster; pixels that aren't opaque left out; a bisection for HCT's
  solver).

## Where the texts ship

- **Desktop packages**: a `LICENSES` folder (Windows) or `share/licenses/` (Linux) with this
  file and each library's own license file, from `cmake/Licenses.cmake`.
- **Android**: the same files as assets, plus the Android libraries' licences. The
  phone shows them under Settings > Open source licences. The Android libraries (AndroidX,
  Kotlin, Media3, Coil, MaterialKolor, ...) aren't listed here: the build reads them off the
  app's dependencies and their POMs (`GenerateMavenLicenses` in `android/build.gradle.kts`),
  with the texts in `android/licenses/`. A library under a licence it doesn't know, or an MIT
  one without its copyright notice there, fails the build. The phone's Google Cast support
  comes with Google Play services, which is under the Android Software Development Kit
  License Agreement rather than an open source licence; its text ships the same way
  (`android/licenses/Android-SDK.txt`).
