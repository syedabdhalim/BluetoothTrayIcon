# BluetoothTrayIcon

A Bluetooth icon for the notification area, made for [RetroBar](https://github.com/dremin/RetroBar) and other replacement taskbars. On Windows 11 the Bluetooth controls live in the quick-settings flyout, which cannot be opened when the Windows taskbar is replaced. This app puts them back in a normal tray icon.

Companion to [WifiTrayIcon](https://github.com/syedabdhalim/WifiTrayIcon).

## Features

- Icon shows the state: on, a device connected (green dot), or off / no adapter (grey). The tooltip names the connected devices.
- Left-click: paired devices, connected ones first and checked
  - Audio devices (headphones, earbuds, speakers): click to connect or disconnect
  - Other devices (mouse, keyboard, phone): click to open Bluetooth settings
  - Turn Bluetooth on or off
  - Add a device, send or receive files (`fsquirt`)
- Right-click: Bluetooth settings, Devices and Printers, refresh, exit

![Bluetooth device menu in RetroBar](docs/menu.png)

The icon is the Windows Bluetooth glyph, read from `bthprops.cpl` at run time and drawn at the current tray-icon size.

## How connecting works

Windows has no public API to connect an already-paired device. For audio devices the Bluetooth audio driver accepts two one-shot kernel-streaming properties, `KSPROPERTY_ONESHOT_RECONNECT` and `KSPROPERTY_ONESHOT_DISCONNECT` (`KSPROPSETID_BtAudio`, documented in `ksmedia.h`). The app finds the device's audio endpoints through the Core Audio API, matches them to the paired device by container ID, and sends the request to each Bluetooth audio filter (A2DP and Hands-Free). This is the same approach used by ToothTray.

Device and connection state come from a `DeviceWatcher` on Bluetooth association endpoints, so the icon updates as soon as Windows reports a change. The radio is switched with `Windows.Devices.Radios`.

## Build

Requires the Visual Studio C++ build tools (MSVC) and a Windows 10 SDK with C++/WinRT headers (10.0.17763 or newer). From an "x64 Native Tools" prompt:

```
rc /nologo /fo app.res app.rc
cl /nologo /EHsc /std:c++17 /await /W4 /DUNICODE /D_UNICODE /O2 /Fe:BluetoothTrayIcon.exe bt_tray_icon.cpp app.res ^
   /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib ole32.lib windowsapp.lib
```

or run `build.bat` after adjusting the Visual Studio path inside it. `install.ps1` copies the build to `%LOCALAPPDATA%\BluetoothTrayIcon` and adds a Startup shortcut (`-NoAutostart` to skip it); `setup.iss` builds an Inno Setup installer instead.

The executable is not code signed, so antivirus engines may flag it. Building it yourself is the safest option.

## Diagnostics

```
BluetoothTrayIcon.exe --dump out.txt         radios, paired devices, audio endpoints and how they match
BluetoothTrayIcon.exe --icons out.bmp [size] the three icon states side by side
```

## Status and limitations

- Limited testing so far: Windows 11 with RetroBar, a Realtek Bluetooth adapter and two pairs of headphones (connect and disconnect confirmed working).
- Connect / disconnect works only for audio devices. Other devices are connected by Windows on its own; their entry opens Settings.
- Pairing and removing devices is left to Windows Settings ("Add a device..." opens the pairing dialog).
- Bluetooth LE Audio devices have not been tested.
