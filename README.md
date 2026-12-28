# SCR Connect

An unofficial [KDE Connect](https://kdeconnect.kde.org/) fork with screen sharing through
[scrcpy](https://github.com/Genymobile/scrcpy). It adds:

- mirroring of the phone's screen or single apps, with sound (Android 11+; only that app's sound: 13+)
- the phone's cameras as webcams (Android 12+)
- drag and drop between the computer and phone apps
- Share input devices on X11, and with a full keyboard on the phone
- sending text copied on the phone automatically, without manual adb commands
- opening the phone's notifications and links on the computer

## Install

Get the packages from the [releases](https://github.com/Matszwe02/scrconnect/releases): the APK for the phone, and the
Flatpak, AppImage or tarball for the computer (x86_64 Linux; glibc 2.39+ except for the Flatpak). Open ports 1714-1764
(TCP and UDP) in the computer's firewall and pair the devices. Then follow the ADB setup in the phone app: most of the
features above need it.

On Wayland, the Flatpak asks for remote control permission: that is how it gets access to the clipboard.

Camera sharing and Share input devices are off by default: turn them on in the plugin settings. Shortcuts are listed in
the Screen mirroring settings on the computer.

## Security

The ADB setup opens TCP port 5555 on the phone, on every network it joins, until it reboots; the app opens it again when it
next connects. New computers need your approval on the phone, so never allow a debugging prompt you did not expect.
Computers you always allow can connect without asking, and that approval no longer expires. To close the port for
good, use "Revoke USB debugging authorizations" in Developer options and reboot.

## Build

Needs only Docker and Make on x86_64 Linux. Packages go to `dist/`.

```sh
make build           # or some of: desktop appimage flatpak apk
```

After changing desktop code, run `make desktop` before `appimage` or `flatpak`. To sign the APK, set `KEYSTORE_FILE` (a path
inside the repository, relative to its root), `KS_PASS`, `KEY_ALIAS` and `KEY_PASS`; otherwise you get a debug build.

## License

[GPL-3.0](LICENSE) for the packages; source files have their own SPDX headers. See [THIRD_PARTY.md](THIRD_PARTY.md).
