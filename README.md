# KaiHEN Updater

Updates or reloads [kaiHEN](https://github.com/ouncebrew/kaihen) on Switch 2 without restarting the console.

<img src="screenshots/menu.png" width="49%"> <img src="screenshots/done.png" width="49%">

## Use

Copy [`kaihen-updater.nro`](https://github.com/ouncebrew/kaihen-updater/releases/latest) to `/switch/` on the SD card and open it from hbmenu.

- **Check for update:** downloads the latest kaiHEN and reloads into it.
- **Install from release zip:** installs the newest `kaiHEN-VERSION.zip` on the root of the SD card, then deletes it.
- **Reload kaiHEN:** use it after replacing kaiHEN's files yourself.

Needs a kaiHEN with [hot reload](https://github.com/ouncebrew/kaihen/pull/65).

## Build

`make`, with [ounce-devkit](https://github.com/ouncebrew/ounce-devkit), `switch-libjson-c` and `switch-zlib`.
