# Third-party software

| Component | License | Source |
|---|---|---|
| KDE Connect desktop, modified (`desktop/`) | GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL, some files differ (SPDX headers) | [kdeconnect-kde](https://invent.kde.org/network/kdeconnect-kde) at `69ecd8e5c` |
| KDE Connect Android, modified (`android/`) | Same | [kdeconnect-android](https://invent.kde.org/network/kdeconnect-android) at `eb65f4c05` |
| scrcpy server 5.0.1, unmodified (`scrcpy/`) | [Apache-2.0](scrcpy/LICENSE), © 2018 Genymobile, © 2018-2026 Romain Vimont | [scrcpy](https://github.com/Genymobile/scrcpy) at `v5.0.1` |
| libadb-android 3.0.0 (APK) | GPL-3.0-or-later OR Apache-2.0 | [libadb-android](https://github.com/MuntashirAkon/libadb-android) |
| spake2-java 2.0.0 (APK) | LGPL-3.0 | [spake2-java](https://github.com/MuntashirAkon/spake2-java) |
| Conscrypt 2.5.3 (APK) | Apache-2.0 | [conscrypt](https://github.com/google/conscrypt) |

`AppAudioCapture.kt` and `ShellInput.kt` contain code adapted from scrcpy.

**Android app:** its licenses screen lists all libraries.

**Desktop packages:** they also contain unmodified libraries and icons from Ubuntu 24.04 and KDE neon, including Qt 6 (LGPL-3.0,
some modules GPL-3.0), KDE Frameworks 6 (mostly LGPL) and FFmpeg with x264 and x265 (GPL-2.0-or-later). Their notices are in
`licenses/packages/` inside each package. Their source: `apt source <package>`, from
[Ubuntu](https://launchpad.net/ubuntu) or [KDE neon](https://archive.neon.kde.org/user).
