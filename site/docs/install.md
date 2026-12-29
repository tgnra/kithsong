---
title: Installing
order: 1
description: Where to get Kithsong for Windows, Linux and Android.
---

## Windows

Windows 10 version **1903** or newer is required to run this application.

The recommended way to install Kithsong on Windows is using the [Microsoft Store](ms-windows-store://pdp/?productid=9PFD50NWXCT5). This will give you automatic updates and the firewall is configured automatically. If you don't want to use the Microsoft Store app, you can install with Winget using the following command:

```powershell
winget install 9PFD50NWXCT5 --source msstore
```

Alternatively, there are portable zips with a .exe built for each release, available [here on Github](https://github.com/tgnra/kithsong/releases)

## Linux

The recommended way to install Kithsong is using a Flatpak. See installation instructions for Flatpak for your distro [at Flathub's website](https://flathub.org/en/setup)

Then [open Kithsong in your software centre](flatpak+https://kithso.ng/kithsong.flatpakref), or [download kithsong.flatpakref](/kithsong.flatpakref) and open it with GNOME Software or Discover.

Or run this command:

```bash
flatpak install --user https://kithso.ng/kithsong.flatpakref
```

Kithsong then updates with `flatpak update` or your software centre.

Alternatively, there is a `.flatpak` bundle, and a tarball built for each release, available [here on GitHub](https://github.com/tgnra/kithsong/releases). It doesn't update by itself.

## Android

The recommended way to install Kithsong is with [Obtainium](https://obtainium.imranr.dev/), which gets it from GitHub and checks for updates. Install Obtainium, then [add Kithsong to it](https://apps.obtainium.imranr.dev/redirect?r=obtainium://app/%7B%22id%22%3A%22ng.kithso%22%2C%22url%22%3A%22https%3A%2F%2Fgithub.com%2Ftgnra%2Fkithsong%22%2C%22author%22%3A%22tgnra%22%2C%22name%22%3A%22Kithsong%22%7D) from your phone.

Or:

Join [the Closed Test Google Group](https://groups.google.com/g/kithsong) and download the app from [Google Play](https://play.google.com/store/apps/details?id=ng.kithso)

Or:

Install an APK from [the Releases page](https://github.com/tgnra/kithsong/releases). It doesn't update by itself.
