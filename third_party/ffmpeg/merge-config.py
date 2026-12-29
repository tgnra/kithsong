"""generate.sh's last step: merge-config.py <work folder> <config folder>. One config.h out of
each system's, with what differs between them behind #if, and the generated lists as they are."""
import pathlib
import re
import shutil
import sys

work, out = map(pathlib.Path, sys.argv[1:3])
# Known at compile time, whatever the system.
BY_COMPILER = {
    "HAVE_INT128": "#ifdef __SIZEOF_INT128__",
    "HAVE_FAST_64BIT": "#if defined(__LP64__) || defined(_WIN64)",
}


def read(name):
    text = (work / name / "config.h").read_text()
    return dict(re.findall(r"^#define (\w+) (.*)$", text, re.M))


linux, windows = read("linux"), read("windows")
arm, x64 = read("android-arm64"), read("android-x64")
# The architecture's own: off, as the C code doesn't need them.
arch = {k for k in linux if k.startswith("ARCH_") or arm[k] != x64[k]}
fixed = {
    "FFMPEG_CONFIGURATION": '"Kithsong: decoders only, third_party/ffmpeg/generate.sh"',
    "CC_IDENT": '"C compiler"',
    "OS_NAME": "generic",
    "FFMPEG_DATADIR": '""',
    "AVCONV_DATADIR": '""',
    "CONFIG_ICONV": "0",
}

same, differ = [], []
for key, value in linux.items():
    if key in fixed:
        same.append((key, fixed[key]))
    elif key in BY_COMPILER:
        continue
    elif key in arch:
        same.append((key, "0"))
    elif value == arm[key] == windows[key]:
        same.append((key, value))
    else:
        differ.append((key, value, arm[key], windows[key]))

lines = ["/* Written by generate.sh (merge-config.py) from FFmpeg's configure. */",
         "#ifndef FFMPEG_CONFIG_H", "#define FFMPEG_CONFIG_H"]
lines += [f"#define {k} {v}" for k, v in same]
for key, test in BY_COMPILER.items():
    lines += [test, f"#define {key} 1", "#else", f"#define {key} 0", "#endif"]
for i, test in ((3, "#if defined(_WIN32)"), (2, "#elif defined(__ANDROID__)"), (1, "#else")):
    lines += [test] + [f"#define {row[0]} {row[i]}" for row in differ]
lines += ["#endif", "#endif", ""]

shutil.rmtree(out, ignore_errors=True)
for name in ("config_components.h", "libavutil/avconfig.h", "libavutil/ffversion.h",
             "libavcodec/codec_list.c", "libavcodec/bsf_list.c", "libavcodec/parser_list.c",
             "libavformat/protocol_list.c", "libavformat/muxer_list.c", "libavformat/demuxer_list.c"):
    (out / name).parent.mkdir(parents=True, exist_ok=True)
    texts = {(work / system / name).read_text() for system in ("linux", "windows", "android-arm64")}
    assert len(texts) == 1, name
    (out / name).write_text(texts.pop())
(out / "config.h").write_text("\n".join(lines))
