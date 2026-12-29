#!/bin/bash
# Build the modified LiveContainer IPA with AndroidEngine.framework embedded.
# Assumes: cwd = repo root, upstream/LiveContainer cloned at pinned ref with
# submodules, AndroidEngine.framework.zip in cwd (from the engine job),
# Xcode 27 selected. Output: LiveContainer-Android-unsigned.ipa
set -euo pipefail

echo "== Apply host patches + overlay =="
for patch in host/patches/*.patch; do
  echo "applying $patch"
  git -C upstream/LiveContainer apply --check "$PWD/$patch"
  git -C upstream/LiveContainer apply "$PWD/$patch"
done
cp -R host/overlay/LiveContainerSwiftUI/Android \
  upstream/LiveContainer/LiveContainerSwiftUI/Android
ls upstream/LiveContainer/LiveContainerSwiftUI/Android

echo "== Archive LiveContainer (unsigned) =="
(cd upstream/LiveContainer && xcodebuild archive \
  -archivePath "$GITHUB_WORKSPACE/archive" \
  -scheme LiveContainer \
  -project LiveContainer.xcodeproj \
  -sdk iphoneos -arch arm64 \
  -configuration Release \
  CODE_SIGNING_ALLOWED=NO | xcpretty && exit ${PIPESTATUS[0]})

echo "== Embed AndroidEngine.framework =="
APP=archive.xcarchive/Products/Applications/LiveContainer.app
test -d "$APP"
rm -rf engine-unzip && mkdir engine-unzip
unzip -q AndroidEngine.framework.zip -d engine-unzip
test -f engine-unzip/AndroidEngine.framework/AndroidEngine
mkdir -p "$APP/Frameworks"
rm -rf "$APP/Frameworks/AndroidEngine.framework"
cp -R engine-unzip/AndroidEngine.framework "$APP/Frameworks/"
# Ad-hoc sign inside-out so the bundle is well-formed; AltStore re-signs
# everything (including the nested framework + ANGLE) with the user's cert.
codesign --force --sign - --timestamp=none \
  "$APP/Frameworks/AndroidEngine.framework/Frameworks/libANGLE-shared.dylib"
codesign --force --sign - --timestamp=none \
  "$APP/Frameworks/AndroidEngine.framework"
du -sh "$APP/Frameworks/AndroidEngine.framework"

echo "== Package unsigned IPA =="
rm -rf Payload && mkdir Payload
cp -R "$APP" Payload/
zip -qry LiveContainer-Android-unsigned.ipa Payload -x "._*" -x ".DS_Store" -x "__MACOSX"
shasum -a 256 LiveContainer-Android-unsigned.ipa | tee LiveContainer-Android-unsigned.ipa.sha256
du -h LiveContainer-Android-unsigned.ipa
