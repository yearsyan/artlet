#!/usr/bin/env bash
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="${1:?usage: CEF_ROOT=/path/to/cef_binary... JAVA_HOME=/path/to/jdk bash build.sh PLUGIN_ROOT [BUILD_DIR]}"
build="${2:-$here/../../build/webview-cef}"
sdk="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Android/Sdk}}"
jar="${ANDROID_JAR:-$(find "$sdk/platforms" -name android.jar | sort -V | tail -1)}"
d8="${D8_BIN:-$(find "$sdk/build-tools" -name d8 -type f | sort -V | tail -1)}"
: "${JAVA_HOME:?set JAVA_HOME to JDK 17 or newer}"
: "${CEF_ROOT:?set CEF_ROOT to a minimal CEF binary distribution for the host}"
export PATH="$JAVA_HOME/bin:$PATH"
CEF_ROOT="$(cd "$CEF_ROOT" && pwd)"
if [[ "$(uname -s)" == Linux && -z "${CXX:-}" ]] && command -v clang++-18 >/dev/null; then
    export CC=clang-18 CXX=clang++-18
fi
mkdir -p "$build" "$root"
cmake -S "$here" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCEF_ROOT="$CEF_ROOT"
cmake --build "$build" --parallel "${JOBS:-6}"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/api" "$tmp/plugin"
# Compile against the pinned framework's hidden webkit constructors.
# Only the adapter goes into the plugin DEX. ART supplies framework classes.
javac --release 11 -cp "$jar" -d "$tmp/api" \
    "$here/../../java/src/dev/artlet/webview/WebEngine.java" \
    "$here/../../java/compile-stubs/android/webkit/WebResourceError.java" \
    "$here"/compile-stubs/android/webkit/*.java
javac --release 11 -cp "$tmp/api:$jar" -d "$tmp/plugin" "$here"/java/*.java
"$d8" --lib "$jar" --classpath "$tmp/api" --min-api 30 --output "$tmp/engine.jar" \
    "$tmp"/plugin/dev/artlet/cef/*.class

dest="$root/webview-cef"
mkdir -p "$dest"
install -m 0444 "$build/libartlet_cef_ipc.so" "$dest/libartlet_cef_ipc.so"
install -m 0444 "$tmp/engine.jar" "$dest/engine.jar"
cp "$CEF_ROOT"/{LICENSE.txt,CREDITS.html} "$dest/"
if [[ "$(uname -s)" = Darwin ]]; then
    # CEF looks up its sandbox and framework relative to the helper bundle.
    bundle() {
        local contents="$1/Contents" name="$2" id="$3" exe="$4"
        mkdir -p "$contents/MacOS"
        cp "$build/$exe" "$contents/MacOS/$name"
        cat >"$contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>$name</string>
<key>CFBundleName</key><string>$name</string>
<key>CFBundleIdentifier</key><string>dev.artlet.web$id</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleVersion</key><string>1</string>
<key>LSUIElement</key><true/>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
EOF
    }
    app="$dest/ArtletWeb.app"
    bundle "$app" ArtletWeb "" ArtletWeb
    frameworks="$app/Contents/Frameworks"
    mkdir -p "$frameworks"
    cp -R "$CEF_ROOT/Release/Chromium Embedded Framework.framework" "$frameworks/"
    for type in "" Alerts GPU Plugin Renderer; do
        name="ArtletWeb Helper${type:+ ($type)}"
        bundle "$frameworks/$name.app" "$name" ".helper${type:+.$type}" ArtletHelper
    done
    codesign --force --deep --sign - "$app"
else
    mkdir -p "$dest/browser"
    cp -R "$CEF_ROOT/Release/." "$CEF_ROOT/Resources/." "$dest/browser/"
    cp "$build/ArtletWeb" "$dest/browser/"
fi
cp "$here/manifest.json" "$dest/"
echo "Installed in $dest"
