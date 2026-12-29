#!/usr/bin/env bash
# Writes the files beside this script from FFmpeg's own configure: what CMakeLists.txt compiles
# (sources.cmake) and how (config/). Only needed to move to another FFmpeg version or to change the
# formats below; the results are committed, so building Kithsong takes neither a shell nor make.
#
#   third_party/ffmpeg/generate.sh <unpacked FFmpeg source> <empty work folder>
#
# Run on x86-64 Linux with ANDROID_NDK and LLVM_MINGW set to those toolchains' folders. The
# assembly is left out (--disable-asm), so one config does for every architecture: what still
# differs is by system, and merge-config.py puts that behind #if.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="$(realpath -e -- "$1")"
work="$(realpath -m -- "$2")"
ndk="${ANDROID_NDK:?}/toolchains/llvm/prebuilt/linux-x86_64/bin"
mingw="${LLVM_MINGW:?}/bin"

decoders=flac,mp3float,mp2float,mp1float,opus,vorbis,aac,alac,wavpack,ape,mpc7,mpc8,tta,wmav1,wmav2,wmapro,wmalossless
decoders+=,dst,dsd_lsbf,dsd_msbf,dsd_lsbf_planar,dsd_msbf_planar
decoders+=,pcm_u8,pcm_s8,pcm_s16le,pcm_s16be,pcm_s24le,pcm_s24be,pcm_s32le,pcm_s32be
decoders+=,pcm_f32le,pcm_f32be,pcm_f64le,pcm_f64be,pcm_alaw,pcm_mulaw,adpcm_ms,adpcm_ima_wav,adpcm_ima_qt
options=(
    --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-network
    --disable-avdevice --disable-avfilter --disable-swscale --disable-debug --disable-asm
    --enable-pic --enable-static --disable-shared --disable-iamf --disable-error-resilience
    --enable-decoder="$decoders"
    --enable-demuxer=flac,mp3,wav,w64,aiff,ogg,mov,aac,wv,ape,mpc,mpc8,tta,asf,dsf,iff
    --enable-parser=flac,mpegaudio,opus,vorbis,aac)

configure() {
    local name="$1"
    shift
    mkdir -p "$work/$name"
    (cd "$work/$name" && "$src/configure" "${options[@]}" "$@" >configure.log)
}
android() {
    configure "$1" --enable-cross-compile --target-os=android --arch="$2" --cc="$ndk/${3}24-clang" \
        --ar="$ndk/llvm-ar" --nm="$ndk/llvm-nm" --ranlib="$ndk/llvm-ranlib" --strip="$ndk/llvm-strip"
}
configure linux
android android-arm64 aarch64 aarch64-linux-android
android android-x64 x86_64 x86_64-linux-android
configure windows --enable-cross-compile --target-os=mingw32 --arch=x86_64 \
    --cross-prefix="$mingw/x86_64-w64-mingw32-" --cc="$mingw/x86_64-w64-mingw32-clang"

for name in linux windows android-arm64; do
    make -C "$work/$name" -j"$(nproc)" >"$work/$name/make.log" 2>&1
    (cd "$work/$name" && find lib* -name '*.o' | sed 's/\.o$/.c/' | LC_ALL=C sort) >"$work/$name.sources"
done
cmp "$work/linux.sources" "$work/windows.sources"
cmp "$work/linux.sources" "$work/android-arm64.sources"
{
    echo "# Written by generate.sh."
    echo "set(_ffmpeg_sources"
    sed 's/^/  /' "$work/linux.sources"
    echo ")"
} >"$here/sources.cmake"

python3 "$here/merge-config.py" "$work" "$here/config"
