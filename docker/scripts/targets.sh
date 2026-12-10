#!/bin/sh
# Build steps run inside the make build images: targets.sh <desktop|appimage|flatpak|apk>. Outputs go to dist/.
set -e
cd "$(dirname "$0")/../.."
ROOT=$PWD
VERSION=${VERSION:-dev}
B=scrconnect-linux-unpacked
mkdir -p dist

desktop() {
  launcher=
  command -v ccache >/dev/null && launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache"
  # shellcheck disable=SC2086
  cmake -S desktop -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF $launcher
  ninja -C build
  rm -rf AppDir $B
  DESTDIR="$PWD/AppDir" ninja -C build install

  N=$ROOT/$B M=/usr/lib/x86_64-linux-gnu
  mkdir -p "$N/lib/nogpu" "$N/qt6" "$N/share" "$N/licenses"
  cp -a AppDir/usr "$N/"
  # Qt plugins and QML modules: the system's, then ours
  cp -a "$M/qt6/plugins" "$M/qt6/qml" "$N/qt6/"
  for d in plugins qml; do [ -d "$N$M/qt6/$d" ] && cp -a "$N$M/qt6/$d/." "$N/qt6/$d/"; done
  [ -d AppDir/etc ] && cp -a AppDir/etc "$N/etc"
  # PipeWire modules for the webcam helper
  for d in spa-0.2 pipewire-0.3; do [ -d "$M/$d" ] && cp -a "$M/$d" "$N/lib/$d"; done
  [ -d /usr/share/icons ] && cp -a /usr/share/icons "$N/share/"

  # Bundle every needed shared library except libc and the GPU stack (those must match the host)
  find "$N" -type f \( -name '*.so*' -o -perm -u+x \) | while read -r f; do
    file -b "$f" | grep -q '^ELF' && LD_LIBRARY_PATH="$N$M:$M" ldd "$f" 2>/dev/null
  done | awk '/=> \//{print $3}' | sort -u \
    | grep -vE '/(libc|libm|libdl|libpthread|librt|libresolv|libutil|libnsl|libanl)\.so|ld-linux|/libGL|/libEGL|/libGLX|/libGLdispatch|/libOpenGL|/libgbm|/libdrm|/libvulkan|/libwayland-(egl|server)|libnvidia|/libstdc\+\+' \
    | while read -r l; do cp --update=none -L "$l" "$N/lib/"; done
  cp --update=none -L "$M/libstdc++.so.6" "$N/lib/"

  # Empty NVIDIA stand-ins so FFmpeg/Qt find no CUDA, NVDEC or NVENC (see run.sh)
  for l in libcuda.so.1 libnvcuvid.so.1 libnvidia-encode.so.1 libnvidia-ml.so.1; do
    printf '' | cc -shared -x c - -o "$N/lib/nogpu/$l"
  done
  cat > "$N/run.sh" <<'R'
#!/bin/sh
# usage: run.sh <binary> [args]
H=$(dirname "$(readlink -f "$0")")
export LD_LIBRARY_PATH="$H/lib:$H/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
# No GPU by default: NVIDIA's driver could hang the daemon unkillably; SCRCONNECT_GPU=1 re-enables it
if [ "${SCRCONNECT_GPU:-}" != 1 ]; then
  export LD_LIBRARY_PATH="$H/lib/nogpu:$LD_LIBRARY_PATH"
  export QT_XCB_GL_INTEGRATION=none QT_QUICK_BACKEND=software LIBGL_ALWAYS_SOFTWARE=1
  export __GLX_VENDOR_LIBRARY_NAME=mesa VK_LOADER_DRIVERS_DISABLE='*nvidia*'
  export VDPAU_DRIVER=none LIBVA_DRIVER_NAME=none
  for f in /usr/share/glvnd/egl_vendor.d/50_mesa.json /usr/lib/x86_64-linux-gnu/GL/default/share/glvnd/egl_vendor.d/50_mesa.json; do
    [ -e "$f" ] && { export __EGL_VENDOR_LIBRARY_FILENAMES="$f"; break; }
  done
fi
export SPA_PLUGIN_DIR="$H/lib/spa-0.2" PIPEWIRE_MODULE_DIR="$H/lib/pipewire-0.3"
export QT_PLUGIN_PATH="$H/qt6/plugins" QML_IMPORT_PATH="$H/qt6/qml" QML2_IMPORT_PATH="$H/qt6/qml"
export QT_QPA_PLATFORM_PLUGIN_PATH="$H/qt6/plugins/platforms"
export XDG_DATA_DIRS="$H/usr/share:$H/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
b=$1; shift
exec "$H/usr/bin/$b" "$@"
R
  cp docker/packaging/scrconnect "$N/"
  chmod +x "$N/run.sh" "$N/scrconnect"
  cp scrcpy/LICENSE "$N/licenses/scrcpy-LICENSE-Apache-2.0.txt"
  cp -r desktop/LICENSES "$N/licenses/kdeconnect-kde-LICENSES"
  tar -I 'xz -T0 -6' -cf "dist/scrconnect-$VERSION-linux-x86_64.tar.xz" $B
}

appimage() {
  export APPIMAGE_EXTRACT_AND_RUN=1 # no FUSE needed (containers, CI)
  if [ -z "$APPIMAGETOOL" ]; then
    APPIMAGETOOL=.cache/appimagetool-1.9.1
    sum="ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0  $APPIMAGETOOL"
    if ! echo "$sum" | sha256sum -c - >/dev/null 2>&1; then
      mkdir -p .cache
      curl -fsSL --retry 5 -o "$APPIMAGETOOL" https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage
      echo "$sum" | sha256sum -c -
    fi
    chmod +x "$APPIMAGETOOL"
  fi
  rm -rf AppImageDir
  cp -a $B AppImageDir
  ln -s scrconnect AppImageDir/AppRun
  printf '[Desktop Entry]\nType=Application\nName=SCR Connect\nExec=scrconnect\nIcon=kdeconnect\nCategories=Network;\n' > AppImageDir/scrconnect.desktop
  cp AppImageDir/usr/share/icons/hicolor/scalable/apps/kdeconnect.svg AppImageDir/
  OUT=dist/SCR_Connect-$VERSION-x86_64.AppImage
  ARCH=x86_64 "$APPIMAGETOOL" AppImageDir "$OUT"
  rm -rf AppImageDir
  QT_QPA_PLATFORM=offscreen timeout 60 "$OUT" run kdeconnect-cli --version 2>&1 </dev/null | grep -qi 'kdeconnect-cli'
}

flatpak() {
  W=flatpak-build OUT=dist/SCR_Connect-$VERSION-x86_64.flatpak
  rm -rf $W
  mkdir $W
  cp -a $B $W/bundle
  cp docker/packaging/flatpak/local.scrconnect.App.yml $W/
  (
    cd $W
    flatpak-builder --force-clean --disable-cache --disable-rofiles-fuse --repo=repo build-dir local.scrconnect.App.yml
    command flatpak build-bundle repo "../$OUT" local.scrconnect.App
  )
  rm -rf $W
  if [ -n "$OWNER" ]; then chown "$OWNER" dist "$OUT"; fi
}

# make flatpak-install: export into a persistent local repo, no .flatpak bundle
flatpak_install() {
  W=flatpak-build R=.cache/flatpak-repo
  rm -rf $W
  mkdir $W
  cp -a $B $W/bundle
  cp docker/packaging/flatpak/local.scrconnect.App.yml $W/
  (
    cd $W
    flatpak-builder --force-clean --disable-cache --disable-rofiles-fuse --repo="$ROOT/$R" build-dir local.scrconnect.App.yml
  )
  rm -rf $W
  if [ -n "$OWNER" ]; then chown -R "$OWNER" $R; fi
}

apk() {
  case "$KEYSTORE_FILE" in ""|/*) ;; *) KEYSTORE_FILE="$ROOT/$KEYSTORE_FILE" ;; esac
  cd android
  # Package from scratch: incremental packaging once kept a stale classes3.dex
  rm -rf build/outputs/apk build/intermediates/incremental/packageDebug build/intermediates/incremental/packageRelease \
    build/intermediates/apk
  if [ -z "$KEYSTORE_FILE$KEYSTORE_B64" ]; then
    [ -n "$GITHUB_ACTIONS" ] && echo "::warning::No signing secrets configured: shipping the debug build"
    ./gradlew --no-daemon testDebugUnitTest assembleDebug
    cp "$(find build/outputs/apk/debug -name '*.apk' | head -n1)" "$ROOT/dist/SCR_Connect-$VERSION-android-debug.apk"
    return
  fi
  ./gradlew --no-daemon testDebugUnitTest assembleRelease
  BT=$ANDROID_HOME/build-tools/36.0.0 OUT=$ROOT/dist/SCR_Connect-$VERSION-android.apk T=$(mktemp -d)
  trap 'rm -rf "$T"' EXIT
  [ -n "$KEYSTORE_FILE" ] || { KEYSTORE_FILE=$T/release.jks; echo "$KEYSTORE_B64" | base64 -d > "$KEYSTORE_FILE"; }
  "$BT/zipalign" -p -f 4 "$(find build/outputs/apk/release -name '*.apk' | head -n1)" "$T/aligned.apk"
  "$BT/apksigner" sign --ks "$KEYSTORE_FILE" --ks-pass env:KS_PASS --ks-key-alias "$KEY_ALIAS" --key-pass env:KEY_PASS \
    --out "$OUT" "$T/aligned.apk"
  "$BT/apksigner" verify "$OUT"
}

"$1"
