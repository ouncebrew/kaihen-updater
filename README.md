# KaiHEN Updater

Updates or reloads [kaiHEN](https://github.com/ouncebrew/kaihen) on Switch 2 without restarting the console.

<img src="screenshots/menu.png" width="49%"> <img src="screenshots/done.png" width="49%">

## Use

Copy [`kaihen-updater.nro`](https://github.com/ouncebrew/kaihen-updater/releases/latest) to `/switch/` on the SD card and open it from hbmenu.

- **Check for update:** downloads the latest kaiHEN and reloads into it. When kaiHEN is up to date, it can download and install the same release again.
- **Install from release zip:** lists every zip with kaiHEN's files on the root of the SD card, whatever its name, and marks the latest (never one with a date as its version, such as 20261201.1). Choose one to install, and whether to keep or delete the zip.
- **Apps:** tick "Also install hbmenu and the apps in its switch folder" before an installation to get those that come with kaiHEN, such as hpak and OunceShell. They replace the ones you have. When kaiHEN is up to date, "Check for update" can also install only these.
- **Reload kaiHEN:** use it after replacing kaiHEN's files yourself.

The new kaiHEN starts while the plugins still run. When it cannot, for example because they use too much memory, the updater closes them and tries once more.

Needs a kaiHEN with [hot reload](https://github.com/ouncebrew/kaihen/pull/65).

Plugins stay installed, also when you go back to a kaiHEN from before [plugin folders](https://github.com/ouncebrew/kaihen/pull/73): the updater then moves them back to where that version looks for them. A plugin with `flags/manual.flag` stays in its folder, and off.

## Build

`make`, with [ounce-devkit](https://github.com/ouncebrew/ounce-devkit), `switch-libjson-c` and `switch-zlib`.
