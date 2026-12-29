#!/bin/bash
# Build the modified LiveContainer IPA (host only — the Android engine is a
# plugin module the user imports into the app, NOT embedded in the IPA).
# Assumes: cwd = repo root, upstream/LiveContainer cloned at pinned ref with
# submodules, Xcode 27 selected. Output: LiveContainer-Android-unsigned.ipa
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
set +e
(cd upstream/LiveContainer && xcodebuild archive \
  -archivePath "$GITHUB_WORKSPACE/archive" \
  -scheme LiveContainer \
  -project LiveContainer.xcodeproj \
  -sdk iphoneos -arch arm64 \
  -configuration Release \
  CODE_SIGNING_ALLOWED=NO) > host-build.log 2>&1
status=$?
set -e
grep -E "error:|warning: |BUILD (SUCCEEDED|FAILED)" host-build.log | head -100 || true
if [ "$status" -ne 0 ]; then
  echo "== xcodebuild failed ($status), last 200 log lines =="
  tail -200 host-build.log
  exit "$status"
fi

APP=archive.xcarchive/Products/Applications/LiveContainer.app
test -d "$APP"
# Guard: engine must not sneak back into the IPA.
test ! -e "$APP/Frameworks/AndroidEngine.framework"

echo "== Package unsigned IPA =="
rm -rf Payload && mkdir Payload
cp -R "$APP" Payload/
zip -qry LiveContainer-Android-unsigned.ipa Payload -x "._*" -x ".DS_Store" -x "__MACOSX"
shasum -a 256 LiveContainer-Android-unsigned.ipa | tee LiveContainer-Android-unsigned.ipa.sha256
du -h LiveContainer-Android-unsigned.ipa
