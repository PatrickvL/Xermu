#!/bin/sh
# make-appimage.sh XERMU_BINARY OUTPUT.AppImage [APPIMAGETOOL]
#
# Packs the xermu executable as an AppImage: an AppDir with the binary, the
# desktop entry and the icon, made into one file by appimagetool (run with
# --appimage-extract-and-run, so FUSE is not needed).  xermu needs nothing
# else at run time: SDL3 and ImGui are linked in, and it loads the system's
# X11/Wayland, audio and Vulkan libraries.
set -eu
bin=$1
out=$2
tool=${3:-appimagetool}
here=$(cd "$(dirname "$0")" && pwd)
appdir=$(mktemp -d)
trap 'rm -r -- "$appdir"' EXIT
mkdir -p "$appdir/usr/bin"
cp "$bin" "$appdir/usr/bin/xermu"
cp "$here/xermu.desktop" "$here/xermu.svg" "$appdir/"
ln -s xermu.svg "$appdir/.DirIcon"
ln -s usr/bin/xermu "$appdir/AppRun"
ARCH=x86_64 "$tool" --appimage-extract-and-run "$appdir" "$out"
