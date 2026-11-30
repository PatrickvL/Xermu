#!/bin/sh
# make-dmg.sh XERMU_APP OUTPUT.dmg
#
# Signs Xermu.app (as built, with MoltenVK in Contents/Frameworks) and packs
# it into a disk image with the README, the licence and a link to
# /Applications.  Signing: $XERMU_CODESIGN_IDENTITY, else ad hoc ("-").  An
# ad hoc signature is enough to run on Apple silicon (Rosetta) and Intel
# Macs; Gatekeeper still asks the user to confirm the first start (see
# README-macOS.txt) until the app is signed with a Developer ID and
# notarised.  Either way it is signed with the hardened runtime and the JIT
# entitlements, so that what CI checks is what a notarised build runs.
set -eu
app=$1
out=$2
here=$(cd "$(dirname "$0")" && pwd)
identity=${XERMU_CODESIGN_IDENTITY:--}
stage=$(mktemp -d)
trap 'rm -r -- "$stage"' EXIT

cp -R "$app" "$stage/Xermu.app"
# Inside out: the dylib first, then the bundle.
for lib in "$stage"/Xermu.app/Contents/Frameworks/*.dylib; do
    [ -e "$lib" ] && codesign --force --timestamp=none --sign "$identity" "$lib"
done
codesign --force --timestamp=none --options runtime \
    --entitlements "$here/xermu.entitlements" --sign "$identity" "$stage/Xermu.app"
codesign --verify --strict --deep --verbose=2 "$stage/Xermu.app"

cp "$here/README-macOS.txt" "$stage/README.txt"
cp "$here/../../LICENSE" "$stage/LICENSE.txt"
ln -s /Applications "$stage/Applications"
rm -f "$out"
hdiutil create -volname Xermu -srcfolder "$stage" -fs HFS+ -format UDZO -ov "$out"
