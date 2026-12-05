#!/bin/sh
# Builds SCR Connect in Docker into dist/: docker/build.sh [desktop appimage flatpak apk] (default: all). See README.md.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
export VERSION="$(printf '%s' "${VERSION:-dev-$(git rev-parse --short=7 HEAD 2>/dev/null || echo local)}" | tr -c 'A-Za-z0-9._-' '_')"
mkdir -p .cache/home dist

run() { # run <image> <target>: as the calling user, with the repository at /src
  docker build -t "scrconnect-$1-build" -f "docker/$1.Dockerfile" docker
  docker run --rm --user "$(id -u):$(id -g)" -e HOME=/src/.cache/home -e VERSION \
    -e CCACHE_DIR=/src/.cache/ccache -e GRADLE_USER_HOME=/src/.cache/gradle -e ANDROID_USER_HOME=/src/.cache/home/.android \
    -e CCACHE_MAXSIZE -e GITHUB_ACTIONS -e APPIMAGETOOL -e KEYSTORE_FILE -e KEYSTORE_B64 -e KS_PASS -e KEY_ALIAS -e KEY_PASS \
    -v "$ROOT:/src" -w /src "scrconnect-$1-build" sh docker/scripts/targets.sh "$2"
}
need_bundle() { [ -d scrconnect-linux-unpacked ] || run desktop desktop; }

targets=${*:-all}
[ "$targets" = all ] && targets="desktop appimage flatpak apk"
for t in $targets; do
  echo "==> $t"
  case "$t" in
    desktop) run desktop desktop; glob='scrconnect-*-linux-x86_64.tar.xz' ;;
    appimage) need_bundle; run desktop appimage; glob='SCR_Connect-*-x86_64.AppImage' ;;
    flatpak)
      need_bundle
      docker run --rm --privileged -e VERSION -e OWNER="$(id -u):$(id -g)" -v "$ROOT:/src" -w /src \
        ghcr.io/flathub-infra/flatpak-github-actions:freedesktop-24.08 sh docker/scripts/targets.sh flatpak
      glob='SCR_Connect-*-x86_64.flatpak' ;;
    apk) run android apk; glob='SCR_Connect-*-android*.apk' ;;
    *) echo "unknown target: $t (desktop, appimage, flatpak, apk, all)" >&2; exit 2 ;;
  esac
  for f in dist/$glob; do case "$f" in *"-$VERSION-"*) ;; *) rm -f -- "$f" ;; esac; done
done

(cd dist && sha256sum -- *.apk *.AppImage *.flatpak *.tar.xz > SHA256SUMS 2>/dev/null || true)
ls -lh dist
