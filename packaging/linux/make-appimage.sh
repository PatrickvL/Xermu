#!/bin/sh
# make-appimage.sh XERMU_BINARY OUTPUT.AppImage [APPIMAGETOOL]
#
# Packs the xermu executable as an AppImage: an AppDir with the binary, the
# desktop entry and the icon, made into one file by appimagetool (run with
# --appimage-extract-and-run, so FUSE is not needed).  xermu needs nothing
# else at run time: SDL3 and ImGui are linked in, and it loads the system's
# X11/Wayland, audio and Vulkan libraries.
#
# Nothing that must come from the host is bundled: the Vulkan loader and
# drivers, libdrm, the display and audio libraries and glibc are the
# system's (on SteamOS, an Arch base, they have to be: a bundled loader or
# libdrm would not match its Mesa).  The check below keeps it so: xermu may
# link only glibc's libraries and the GCC runtime (libstdc++ / libgcc are
# linked statically in release builds, XERMU_STATIC_RUNTIME).
set -eu
bin=$1
out=$2
tool=${3:-appimagetool}
here=$(cd "$(dirname "$0")" && pwd)

if command -v readelf >/dev/null 2>&1; then
    bad=$(readelf -d "$bin" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' |
          grep -Ev '^(libc|libm|libdl|libpthread|librt|libgcc_s|libstdc\+\+|ld-linux-x86-64)\.so' || true)
    if [ -n "$bad" ]; then
        echo "make-appimage.sh: $bin links libraries the host must provide unbundled:" $bad >&2
        exit 1
    fi
    glibc=$(readelf -V "$bin" | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -n 1)
    echo "make-appimage.sh: needs ${glibc:-GLIBC (unknown)} or newer"
fi

appdir=$(mktemp -d)
trap 'rm -r -- "$appdir"' EXIT
mkdir -p "$appdir/usr/bin"
cp "$bin" "$appdir/usr/bin/xermu"
cp "$here/xermu.desktop" "$here/xermu.svg" "$appdir/"
ln -s xermu.svg "$appdir/.DirIcon"
ln -s usr/bin/xermu "$appdir/AppRun"
ARCH=x86_64 "$tool" --appimage-extract-and-run "$appdir" "$out"
