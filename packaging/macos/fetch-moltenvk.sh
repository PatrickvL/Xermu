#!/bin/sh
# fetch-moltenvk.sh DEST_DIR
#
# Downloads the pinned MoltenVK release (universal x86_64 + arm64 dylib) and
# leaves DEST_DIR/libMoltenVK.dylib and DEST_DIR/MoltenVK-LICENSE.txt.  Pass
# the dylib to CMake as -DXERMU_MOLTENVK=DEST_DIR/libMoltenVK.dylib.
# Homebrew's molten-vk on Apple silicon is arm64 only and cannot be loaded
# by xermu, which is an x86-64 process.
set -eu
version=v1.4.2
sha256=f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e
dest=$1
mkdir -p "$dest"
tmp=$(mktemp -d)
trap 'rm -r -- "$tmp"' EXIT
curl -sSLf -o "$tmp/MoltenVK-macos.tar" \
    "https://github.com/KhronosGroup/MoltenVK/releases/download/$version/MoltenVK-macos.tar"
echo "$sha256  $tmp/MoltenVK-macos.tar" | shasum -a 256 -c -
tar -xf "$tmp/MoltenVK-macos.tar" -C "$tmp" \
    MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib MoltenVK/LICENSE
cp "$tmp/MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib" "$dest/"
cp "$tmp/MoltenVK/LICENSE" "$dest/MoltenVK-LICENSE.txt"
echo "MoltenVK $version in $dest"
