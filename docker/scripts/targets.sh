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
  mkdir -p "$N/lib/nogpu" "$N/qt6" "$N/share"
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
  licenses
  tar -I 'xz -T0 -6' -cf "dist/scrconnect-$VERSION-linux-x86_64.tar.xz" $B
}

# Our license files and the copyright notice of every package that a bundled file came from
licenses() {
  L=$ROOT/$B/licenses M=/usr/lib/x86_64-linux-gnu
  rm -rf "$L"
  mkdir -p "$L/packages"
  cp LICENSE THIRD_PARTY.md "$L/"
  cp scrcpy/LICENSE "$L/scrcpy-LICENSE-Apache-2.0.txt"
  cp -r desktop/LICENSES "$L/kdeconnect-kde-LICENSES"
  cp -rL /usr/share/common-licenses "$L/common-licenses" # the notices refer to these texts
  find "$B/lib" -maxdepth 1 -name '*.so*' ! -name 'libkdeconnect*' -printf '%f\n' | sort > "$L/libs"
  # The packages of the libraries and of the directories copied whole
  awk -v m="$M" -v libs="$L/libs" -v missing="$L/missing" '
    BEGIN { while ((getline l < libs) > 0) want[l] = 1 }
    { n = $0; sub(/.*\//, "", n); lib = (n in want) && $0 ~ "^(/usr)?/lib/" }
    lib { found[n] = 1 }
    lib || index($0, m "/qt6/plugins/") == 1 || index($0, m "/qt6/qml/") == 1 || index($0, m "/spa-0.2/") == 1 \
      || index($0, m "/pipewire-0.3/") == 1 || index($0, "/usr/share/icons/") == 1 {
      p = FILENAME; sub(/.*\//, "", p); sub(/(:[a-z0-9]+)?\.list$/, "", p); print p
    }
    END { for (l in want) if (!(l in found)) print "no package for " l > missing }
  ' /var/lib/dpkg/info/*.list | sort -u | while read -r p; do
    if [ -e "/usr/share/doc/$p/copyright" ]; then
      cp -L "/usr/share/doc/$p/copyright" "$L/packages/$p.txt"
    else
      echo "no copyright file for $p" >> "$L/missing"
    fi
  done
  rm "$L/libs"
  if [ -s "$L/missing" ]; then cat "$L/missing" >&2; return 1; fi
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

# flatpak [repo]: the .flatpak bundle, or with a repo (make flatpak-install) only an export into that persistent repo
flatpak() {
  W=flatpak-build R=${1:-$ROOT/flatpak-build/repo} OUT=dist/SCR_Connect-$VERSION-x86_64.flatpak
  rm -rf $W
  mkdir $W
  cp -a $B $W/bundle
  cp docker/packaging/flatpak/local.scrconnect.App.yml $W/
  (cd $W && flatpak-builder --force-clean --disable-cache --disable-rofiles-fuse --repo="$R" build-dir local.scrconnect.App.yml)
  if [ -z "$1" ]; then
    # --runtime-repo: lets whoever installs the bundle get the runtime without setting up Flathub first
    command flatpak build-bundle --runtime-repo=https://dl.flathub.org/repo/flathub.flatpakrepo "$R" "$OUT" local.scrconnect.App
  fi
  rm -rf $W
  if [ -n "$OWNER" ]; then chown -R "$OWNER" "${1:-$OUT}"; fi
}

flatpak_install() {
  flatpak "$ROOT/.cache/flatpak-repo"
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
