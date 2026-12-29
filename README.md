# BatteryTray v1.0.0

**Ultra-lightweight native battery monitor for Windows 10 & 11** — built in pure Win32 & Direct2D (`~100 KB` idle private RAM, zero Electron, zero background bloat).
**100% offline & portable in a single `.exe`** (`< 500 KB`), with zero installation, zero network access, and zero telemetry.

<p align="center">
  <img src="docs/media/demo.gif" alt="BatteryTray live demo — floating translucent widget, continuous opacity, tray styles, and instant language switching" width="820" />
</p>

---

## ✨ Highlights

- **Featherweight Native Engine:** Pure C++20 / Win32 / Direct2D single executable (`BatteryTray.exe`). Uses **~100 KB of private RAM** at idle (`< 1 MB`) and `~0%` CPU.
- **Crisp System Tray Icons:** Choose between **Minimalist Single Icon**, **Dual Numeric Icons** (instant percentages right on your taskbar), or **Single Numeric (Lowest Battery)** — automatically adapting to Windows light/dark themes and High-DPI displays.
- **Translucent Floating Widget (`0%–100%`):** Smooth glass opacity slider, optional **Pin to Desktop** mode, and **Behind Windows** desktop layer (pauses repainting automatically when covered by other apps).
- **Custom Device Names & Visibility:** Hide any device you do not need in the tray or give any device a clean custom alias with one click.
- **13 Built-in Languages:** Instant zero-RAM switching (`constexpr` lookup tables) with automatic Windows language detection.

<p align="center">
  <img src="docs/media/01_flyout.png" alt="Floating battery widget" height="230" />
  <img src="docs/media/02_settings.png" alt="Settings window" height="380" />
</p>

---

## 🎧 Compatible Devices

BatteryTray works out of the box with standard Windows battery reporting and popular wireless protocols — no vendor bloatware required:

- **Bluetooth & Bluetooth Low Energy (BLE) Peripherals:** Wireless headphones, earbuds, mice, keyboards, speakers, and styluses from any brand that reports battery level to Windows.
- **Wireless Gamepads:** Xbox Wireless Controllers (`XInput`) and PlayStation **DualSense / DualShock 4** controllers.
- **2.4 GHz & USB Wireless Mice:** Mice using **Logitech HID++ 2.0** receivers and **Compx / ATK / VXE / MCHOSE** 2.4 GHz wireless dongles (including live battery voltage when supported).
- **Laptop Internal Battery:** Automatically shown on laptops and hidden on desktop PCs.
- **Optional Per-Earbud & Charging Case Mode (`L / R / Case`):** Toggle **"Battery per earbud and case"** in Settings for individual left earbud, right earbud, and charging case readings on compatible wireless earbuds *(kept off by default so idle RAM stays near ~100 KB; adds ~1–2 MB when enabled)*.

---

## 🚀 Quick Start

1. [**Download** the latest portable `.zip` release](https://github.com/submeg-dev/BatteryTray/releases/latest).
2. **Unzip** `BatteryTray.exe` into any folder you like (no installer or admin rights needed).
3. **Run** `BatteryTray.exe` — your battery icon(s) will appear in the Windows system tray next to the clock.
4. **Left-click** the tray icon to open/close the floating battery widget, or **right-click** to open **Settings...**, pin the widget to your desktop, or enable **Start with Windows**.

> [!NOTE]
> ### About Windows SmartScreen ("Windows protected your PC")
> Because `BatteryTray.exe` is an independent open/indie portable binary distributed without a paid corporate EV code-signing certificate, Windows Defender SmartScreen may show an *"Unrecognized app"* prompt the very first time you launch it.
>
> This is completely normal for unsigned indie utilities. To run it:
> 1. Click **More info**.
> 2. Click **Run anyway**.
>
> `BatteryTray` is **100% local**, contains zero telemetry, and never connects to the internet.

---

## 🌍 13 Supported Languages

BatteryTray detects your Windows UI language automatically (`auto`), or lets you switch live from Settings with zero restart:

| Standard Languages | Bonus & Community Editions |
| :--- | :--- |
| 🇬🇧 **English** (`en`)<br>🇪🇸 **Español** (`es`)<br>🇫🇷 **Français** (`fr`)<br>🇩🇪 **Deutsch** (`de`)<br>🇵🇹 **Português** (`pt`)<br>🇮🇹 **Italiano** (`it`)<br>🇨🇳 **简体中文** (`zh`)<br>🇯🇵 **日本語** (`ja`)<br>🇰🇷 **한국어** (`ko`) | 💚 **Esperanto** (`eo`) — *Por la tuta mondo*<br>🌿 **Andalûh** (`es-an`) — *Andalûh EPA («Bateríâ», «Caharrito»)*<br>🏴‍☠️ **Pirate Speak** (`en-pirate`) — *Ahoy! Keep watch on yer plunder's charge*<br>✋ **W.D. Gaster** (`gaster`) — *☝︎✌︎💧︎❄︎☜☼ canonical Wingdings mode (never auto-selected unless you dare pick it!)* |

<p align="center">
  <img src="docs/media/03_languages_gaster.png" alt="W.D. Gaster Wingdings language mode" width="760" />
</p>

---

## ⚙️ Configuration & Privacy

- **Zero Registry Clutter:** All preferences, hidden device filters, widget coordinates, and custom device aliases are stored in a single human-readable INI file:
  ```text
  %APPDATA%\BatteryTray\config.ini
  ```
- *(Only if you turn on **"Start with Windows"**, a standard per-user startup entry is added under `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\BatteryTrayMonitor`, and removed cleanly if toggled off.)*
- **Offline Socket Usage (`WS2_32.dll`):** `BatteryTray.exe` imports `WS2_32.dll` solely for local Bluetooth RFCOMM sockets (`AF_BTH` / `BTHPROTO_RFCOMM`) to read compatible wireless earbuds, with no TCP/IP sockets and no internet access.
- **Uninstalling:** Turn off *"Start with Windows"* (if enabled), close BatteryTray from the tray menu, and delete `BatteryTray.exe` (and `%APPDATA%\BatteryTray\` if you wish to clear your saved preferences).

---

## 🛠️ Building & Automated Stress Testing

To compile from source on Windows with Visual Studio Build Tools (MSVC x64, C++20):

```bat
build.bat
```

To run the automated non-intrusive Win32 UI & leak stress test (automatically backs up and restores `%APPDATA%\BatteryTray\config.ini`, uses your secondary monitor without stealing focus if available, and writes a CSV report and summary log inside `tests/`):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tests\stress_test.ps1 -DurationMinutes 30
```
