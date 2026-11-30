#!/bin/sh
# check-app.sh XERMU_APP
#
# Checks that a built Xermu.app can start on another Mac: CI runs it on the
# app inside the disk image.
#   - Info.plist is valid; the executable is x86-64 (runs under Rosetta 2
#     on Apple silicon) and needs no newer macOS than LSMinimumSystemVersion
#   - it links only system libraries (nothing from Homebrew or the build)
#   - the bundled MoltenVK has an x86-64 slice, and the signature is valid
#   - it starts: --version, and --vulkan-info loads the bundled MoltenVK and
#     creates a Vulkan instance (devices are listed if the machine has a
#     Metal GPU; CI runners may have none)
set -eu
app=$1
contents="$app/Contents"
exe="$contents/MacOS/Xermu"
mvk="$contents/Frameworks/libMoltenVK.dylib"
fail() { echo "check-app: $*" >&2; exit 1; }

plutil -lint "$contents/Info.plist"
min=$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "$contents/Info.plist")
[ -f "$contents/Resources/xermu.icns" ] || fail "no icon in Resources"

archs=$(lipo -archs "$exe")
[ "$archs" = x86_64 ] || fail "executable architectures: $archs (expected x86_64)"
# minos of the executable (LC_BUILD_VERSION) against the plist's minimum.
minos=$(otool -l "$exe" | awk '/LC_BUILD_VERSION/ { f = 1 } f && $1 == "minos" { print $2; exit }')
[ -n "$minos" ] || fail "no LC_BUILD_VERSION minos"
lowest=$(printf '%s\n%s\n' "$minos" "$min" | sort -t. -k1,1n -k2,2n -k3,3n | head -n1)
[ "$lowest" = "$minos" ] || fail "executable needs macOS $minos, Info.plist says $min"

echo "Linked libraries:"
otool -L "$exe" | tail -n +2
bad=$(otool -L "$exe" | tail -n +2 | awk '{ print $1 }' | grep -v -E '^(/usr/lib/|/System/Library/)' || true)
[ -z "$bad" ] || fail "links non-system libraries: $bad"

[ -f "$mvk" ] || fail "no MoltenVK in Contents/Frameworks"
lipo -archs "$mvk" | grep -qw x86_64 || fail "MoltenVK has no x86_64 slice: $(lipo -archs "$mvk")"
[ -f "$contents/Resources/MoltenVK-LICENSE.txt" ] || fail "no MoltenVK licence in Resources"
codesign --verify --strict --deep --verbose=2 "$app"

"$exe" --version
info=$("$exe" --vulkan-info) || { echo "$info"; fail "--vulkan-info failed"; }
echo "$info"
echo "$info" | grep -q 'Vulkan library: @executable_path/../Frameworks/libMoltenVK.dylib' ||
    fail "--vulkan-info did not use the bundled MoltenVK"
echo "check-app: $app OK (macOS $min+, $archs)"
