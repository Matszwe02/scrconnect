# Builds SCR Connect in Docker into dist/: make build (all) or make desktop appimage flatpak apk. See README.md.
ROOT := $(CURDIR)
VERSION := $(shell v='$(or $(VERSION),dev-$(shell git rev-parse --short=7 HEAD 2>/dev/null || echo local))'; printf '%s' "$$v" | tr -c 'A-Za-z0-9._-' '_')
export VERSION

# local APK signing key, unless one is given in the environment
ifeq ($(KEYSTORE_FILE)$(KEYSTORE_B64),)
ifneq ($(wildcard .cache/signing/signing.env),)
include .cache/signing/signing.env
export KEYSTORE_FILE KEY_ALIAS KS_PASS KEY_PASS
endif
endif

# docker_run <image> <target>: as the calling user, with the repository at /src
define docker_run
docker build -t scrconnect-$(1)-build -f docker/$(1).Dockerfile docker
docker run --rm --user "$$(id -u):$$(id -g)" -e HOME=/src/.cache/home -e VERSION \
	-e CCACHE_DIR=/src/.cache/ccache -e GRADLE_USER_HOME=/src/.cache/gradle -e ANDROID_USER_HOME=/src/.cache/home/.android \
	-e CCACHE_MAXSIZE -e GITHUB_ACTIONS -e APPIMAGETOOL -e KEYSTORE_FILE -e KEYSTORE_B64 -e KS_PASS -e KEY_ALIAS -e KEY_PASS \
	-v "$(ROOT):/src" -w /src scrconnect-$(1)-build sh docker/scripts/targets.sh $(2)
endef

# prune <glob>: drop outputs of other versions
define prune
for f in dist/$(1); do case "$$f" in *"-$(VERSION)-"*) ;; *) rm -f -- "$$f" ;; esac; done
endef

define finish
cd dist && sha256sum -- *.apk *.AppImage *.flatpak *.tar.xz > SHA256SUMS 2>/dev/null || true
ls -lh dist
endef

.PHONY: build desktop appimage flatpak apk bundle install flatpak-install

build:
	$(MAKE) --no-print-directory desktop appimage flatpak apk

desktop:
	@echo "==> desktop"
	mkdir -p .cache/home dist
	$(call docker_run,desktop,desktop)
	$(call prune,scrconnect-*-linux-x86_64.tar.xz)
	$(call finish)

bundle:
	[ -d scrconnect-linux-unpacked ] || $(MAKE) --no-print-directory desktop

appimage: bundle
	@echo "==> appimage"
	mkdir -p .cache/home dist
	$(call docker_run,desktop,appimage)
	$(call prune,SCR_Connect-*-x86_64.AppImage)
	$(call finish)

flatpak: bundle
	@echo "==> flatpak"
	mkdir -p .cache/home dist
	docker run --rm --privileged -e VERSION -e OWNER="$$(id -u):$$(id -g)" -v "$(ROOT):/src" -w /src \
		ghcr.io/flathub-infra/flatpak-github-actions:freedesktop-24.08 sh docker/scripts/targets.sh flatpak
	$(call prune,SCR_Connect-*-x86_64.flatpak)
	$(call finish)

apk:
	@echo "==> apk"
	mkdir -p .cache/home dist
	$(call docker_run,android,apk)
	$(call prune,SCR_Connect-*-android*.apk*)
	$(call finish)

# install the freshly built apk on the device connected over adb
install: apk
	adb install -r "$$(ls -t dist/SCR_Connect-$(VERSION)-android*.apk | head -n1)"

# build into a local flatpak repo (skips the slow .flatpak bundle compression), install from it, stop every old daemon (start it yourself afterwards)
flatpak-install: bundle
	@echo "==> flatpak-install"
	mkdir -p .cache/home
	docker run --rm --privileged -e VERSION -e OWNER="$$(id -u):$$(id -g)" -v "$(ROOT):/src" -w /src \
		ghcr.io/flathub-infra/flatpak-github-actions:freedesktop-24.08 sh docker/scripts/targets.sh flatpak_install
# the runtime comes from Flathub; a user install only resolves dependencies from user remotes
	flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
	flatpak remote-add --user --if-not-exists --no-gpg-verify scrconnect-local "file://$(ROOT)/.cache/flatpak-repo"
	flatpak install --user -y --noninteractive --reinstall scrconnect-local local.scrconnect.App
	-flatpak kill local.scrconnect.App
	-pkill -f '^/app/usr/bin/kdeconnect'; sleep 2; pkill -9 -f '^/app/usr/bin/kdeconnect'
	-pid=$$(gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus --method org.freedesktop.DBus.GetConnectionUnixProcessID org.kde.kdeconnect 2>/dev/null | grep -o '[0-9]\+' | tail -n1); [ -z "$$pid" ] || kill "$$pid"
