#!/bin/sh
# check-app.sh XERMU_APP [--no-vulkan-instance]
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
# --no-vulkan-instance: only check that the bundled MoltenVK loads, for a
# machine whose Metal driver aborts in MoltenVK's device set-up (the Intel
# CI runner: a 2012 Mac mini on a patched macOS, which macOS 12+ does not
# support).
set -eu
app=$1
instance=1
[ "${2:-}" = --no-vulkan-instance ] && instance=0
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

# On failure: the exit status (128+n: signal n), MoltenVK's debug log, the
# crash report, and the same on a copy without the hardened runtime (does
# signing or an entitlement matter?).
diagnose() {
    echo "--- exit status $1"
    echo "--- MoltenVK debug log"
    MVK_CONFIG_LOG_LEVEL=4 MVK_CONFIG_DEBUG=1 "$exe" --vulkan-info || echo "(exit $?)"
    echo "--- backtrace (lldb)"
    lldb --batch -o run -k "thread backtrace all" -k quit -- "$exe" --vulkan-info 2>&1 | tail -n 120 || true
    # ReportCrash writes the report a little after the process ends.
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        ls "$HOME"/Library/Logs/DiagnosticReports/Xermu* >/dev/null 2>&1 && break
        sleep 1
    done
    for r in $(ls -t "$HOME"/Library/Logs/DiagnosticReports/Xermu* 2>/dev/null | head -n 1); do
        echo "--- crash report $r"
        head -c 20000 "$r"
    done
    copy=$(mktemp -d)/Xermu.app
    cp -R "$app" "$copy"
    codesign --force --sign - "$copy/Contents/Frameworks/libMoltenVK.dylib"
    codesign --force --sign - "$copy"
    echo "--- without the hardened runtime"
    "$copy/Contents/MacOS/Xermu" --vulkan-info || echo "(exit $?)"
}
set +e
info=$("$exe" --vulkan-info)
status=$?
set -e
if [ "$instance" = 0 ]; then
    echo "$info"
    echo "(--no-vulkan-instance: exit status $status not checked)"
elif [ "$status" -ne 0 ]; then
    echo "$info"; diagnose "$status"; fail "--vulkan-info failed"
fi
echo "$info"
echo "$info" | grep -q 'Vulkan library: @executable_path/../Frameworks/libMoltenVK.dylib' ||
    fail "--vulkan-info did not use the bundled MoltenVK"
echo "check-app: $app OK (macOS $min+, $archs)"
