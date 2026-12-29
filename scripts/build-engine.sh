#!/bin/bash
# Build AndroidEngine.framework (Husk translation layer only, packaged as
# a LiveContainer UIAddOn plugin) on macOS CI.
# Assumes: cwd = repo root; engine source lives in engine/src (our own tree).
# Xcode selected, xcodegen + JDK 17 installed (JAVA_HOME set).
# Self-use stage: java-runtime/android-system/ANGLE are extracted from the
# official Husk IPA (not in git). Do not redistribute the artifact publicly;
# switch to reproducible sources before any open-source release.
set -euo pipefail

HUSK_IPA_VERSION="${HUSK_IPA_VERSION:-3.5.1}"
R8_VERSION="${R8_VERSION:-8.5.35}"


echo "== Build Java framework dex =="
curl -fsSL -o r8.jar \
  "https://dl.google.com/dl/android/maven2/com/android/tools/r8/${R8_VERSION}/r8-${R8_VERSION}.jar"
mkdir -p build
HUSK_JDK="$JAVA_HOME" HUSK_D8="$PWD/r8.jar" \
  engine/src/java-framework/build.sh "$PWD/build/husk-framework.dex"
ls -lh build/husk-framework*.dex

echo "== Extract runtime resources from official Husk IPA =="
if [ ! -f Husk.ipa ]; then
  curl -fsSL -o Husk.ipa \
    "https://github.com/Leviidev/Husk/releases/download/${HUSK_IPA_VERSION}/Husk.ipa"
fi
shasum -a 256 Husk.ipa
rm -rf ipa && mkdir ipa
unzip -q Husk.ipa -d ipa
APP=ipa/Payload/Husk.app
# Fail loudly if the upstream bundle layout changes.
test -d "$APP/java-runtime"
test -d "$APP/android-system"
test -f "$APP/Frameworks/libANGLE-shared.dylib"
mkdir -p build/module
cp -R "$APP/java-runtime" build/module/
cp -R "$APP/android-system" build/module/
cp "$APP/Frameworks/libANGLE-shared.dylib" build/module/
# Our own dex wins over the extracted one.
cp build/husk-framework.dex build/husk-framework-core.dex build/module/java-runtime/
cp engine/src/cacert.pem build/module/
# Our bundled CJK font subset (Noto Sans CJK SC, OFL; GB2312+kana, ~4 MB total):
# lands where /system/fonts resolves, so the engine's cascade and Skia both find it.
mkdir -p build/module/android-system/fonts
# Fetch Noto Sans CJK SC (OFL) at build time instead of storing binaries in git.
curl -fsSL -o build/module/android-system/fonts/NotoSansCJK-Regular.otf https://raw.githubusercontent.com/googlefonts/noto-cjk/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf
curl -fsSL -o build/module/android-system/fonts/NotoSansCJK-Bold.otf https://raw.githubusercontent.com/googlefonts/noto-cjk/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Bold.otf
du -sh build/module/*

echo "== Generate engine project =="
(cd engine && xcodegen generate --quiet)

echo "== Build AndroidEngine.framework (unsigned) =="
xcodebuild -project engine/AndroidEngine.xcodeproj \
  -scheme AndroidEngine \
  -sdk iphoneos -arch arm64 \
  -configuration Release \
  -derivedDataPath build/engine-dd \
  CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO CODE_SIGN_IDENTITY="" \
  build 2>&1 | tee build/engine-build.log | grep -E "error:|warning: |undefined|Undefined|ld: |symbol|BUILD (SUCCEEDED|FAILED)" || true
if ! grep -q "BUILD SUCCEEDED" build/engine-build.log; then echo "== last 200 lines of build log =="; tail -n 200 build/engine-build.log; fi
grep -q "BUILD SUCCEEDED" build/engine-build.log

echo "== Assemble module bundle =="
FW_SRC=build/engine-dd/Build/Products/Release-iphoneos/AndroidEngine.framework
test -f "$FW_SRC/AndroidEngine"
test -f "$FW_SRC/Info.plist"
# UIAddOn entry point must be exported (constructor registers the settings
# page; host probes lc_android_engine_ready to detect TweakLoader load).
nm -gU "$FW_SRC/AndroidEngine" > build/engine-symbols.txt
grep -q " _lc_android_engine_ready$" build/engine-symbols.txt
rm -rf dist && mkdir -p dist/AndroidEngine.framework/Frameworks
cp -R "$FW_SRC/" dist/AndroidEngine.framework/
cp build/module/libANGLE-shared.dylib dist/AndroidEngine.framework/Frameworks/
cp -R build/module/java-runtime dist/AndroidEngine.framework/
cp -R build/module/android-system dist/AndroidEngine.framework/
cp build/module/cacert.pem dist/AndroidEngine.framework/
# Ad-hoc sign inside-out so the bundle is well-formed; LiveContainer
# re-signs recursively (incl. nested ANGLE) with the user's certificate
# on import into Tweaks/UIAddOns/.
codesign --force --sign - --timestamp=none \
  dist/AndroidEngine.framework/Frameworks/libANGLE-shared.dylib
codesign --force --sign - --timestamp=none dist/AndroidEngine.framework
(cd dist && zip -qry ../AndroidEngine.framework.zip AndroidEngine.framework)
shasum -a 256 AndroidEngine.framework.zip | tee AndroidEngine.framework.zip.sha256
du -h AndroidEngine.framework.zip
