#!/bin/bash
# Builds ProdMesh Caption on macOS. One-time: chmod +x build.sh
# Installs qt/cmake/ninja/portaudio via Homebrew if they are missing.
set -e
cd "$(dirname "$0")"

if ! command -v brew >/dev/null 2>&1; then
    echo "Homebrew is required — install it from https://brew.sh then re-run."
    exit 1
fi

for pkg in qt cmake ninja portaudio; do
    if ! brew list "$pkg" >/dev/null 2>&1; then
        echo "Installing $pkg..."
        brew install "$pkg"
    fi
done

QT_PREFIX="$(brew --prefix qt)"
echo "Using Qt at $QT_PREFIX"

# Relinking into an already-deployed bundle loads two copies of Qt (the freshly
# linked binary uses Homebrew paths, the bundle carries its own frameworks) and
# the app dies at startup — always deploy into a clean bundle. The rm must come
# BEFORE the configure step: CMake writes the bundle's Info.plist at configure
# time, and `cmake --build` alone won't recreate it.
rm -rf build/ProdMeshCaption.app

# Ninja is required, not a preference: CMake only supports the Swift language
# on the Ninja and Xcode generators, and the Apple STT shim is Swift.
cmake -B build -G Ninja -DCMAKE_PREFIX_PATH="$QT_PREFIX" \
      -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0
cmake --build build

"$QT_PREFIX/bin/macdeployqt" build/ProdMeshCaption.app

# macdeployqt rewrites library load paths, which invalidates their code
# signatures — Apple Silicon kills the app at launch unless we re-sign.
# The entitlement must be present or hardened-runtime builds record silence.
codesign --force --deep --sign - \
    --entitlements macos/entitlements.plist build/ProdMeshCaption.app

echo ""
echo "Build complete: build/ProdMeshCaption.app"
echo "Run it with:  open build/ProdMeshCaption.app"
echo "Selftest:     ./build/ProdMeshCaption.app/Contents/MacOS/ProdMeshCaption --selftest"
echo "(First launch triggers the macOS microphone permission prompt.)"
