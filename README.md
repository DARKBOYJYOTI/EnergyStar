<p align="center">
  <img src="Assets/EnergyStar.svg" alt="EnergyStar Logo" width="96" height="96">
</p>

<h1 align="center">EnergyStar</h1>

<p align="center">
  Lightweight background efficiency, battery, and desktop responsiveness optimizer for Windows 11 and 10.
</p>

<p align="center">
  <a href="https://github.com/DARKBOYJYOTI/EnergyStar/releases/latest">
    <img src="https://img.shields.io/github/v/release/DARKBOYJYOTI/EnergyStar?style=for-the-badge&color=0969da" alt="Latest Release">
  </a>
  <a href="https://github.com/DARKBOYJYOTI/EnergyStar/releases">
    <img src="https://img.shields.io/badge/Download-Latest%20Build-2ea44f?style=for-the-badge&logo=windows" alt="Download">
  </a>
  <a href="LICENSE">
    <img src="https://img.shields.io/badge/License-MIT-orange?style=for-the-badge" alt="License">
  </a>
</p>

---

## Overview

EnergyStar keeps your system running cool, extends laptop battery life, and boosts foreground app smoothness and desktop responsiveness by applying Windows EcoQoS (Efficiency Mode) and reduced process priority to background applications. When you switch between windows, your active application and its child processes automatically receive full CPU performance.

<p align="center">
  <img src="Assets/ui.png" alt="EnergyStar Interface" width="320">
</p>

Available as both a **standalone single-executable portable build** and a **guided installer** for both x64 and ARM64.

---

## Features

- **Foreground Smoothness & Desktop Responsiveness**: Boosts active foreground applications with full CPU performance and immediate priority while reducing background contention.
- **Startup Grace & Background Throttle Delay**: Configurable 7-second default grace period on app launch and switch delay (On / Off / Custom 1–60 sec + Reset Defaults in Settings) for stutter-free multitasking.
- **Dynamic EcoQoS**: Throttles inactive background applications into Windows Efficiency Mode to reduce CPU load and heat, with built-in audio/input and high-priority app protection.
- **Dynamic Session 0 Service Spike Protection**: Monitors non-Windows third-party services for sustained CPU spikes (`>= 10%` system CPU or `>= 50%` of one core for ~10s) and temporarily applies EcoQoS + `IDLE` priority, automatically restoring once calm (~15s).
- **Opt-In Experimental Controls**: Optional **Experimental** tab (all disabled by default) with Timer Resolution Coalescing, Background Memory Priority (`MEMORY_PRIORITY_VERY_LOW`), and WASAPI Active Audio Session Protection.
- **Adaptive Power Modes**: Auto (battery only on laptops), Always on (default on desktop systems for maximum responsiveness), or Off.
- **Smart Whitelist**: Keep selected apps running at unrestricted speed. Add executables or Start Menu shortcuts (`.lnk`) directly.
- **Single Native Binary**: UI, background service, and session event agent are hosted in a single lightweight C++20 binary with no external runtimes.
- **Privacy-First**: No telemetry, no background network calls, and 100% local configuration.

---

## Download

Get the latest installer or standalone portable executable:

<p align="center">
  <a href="https://github.com/DARKBOYJYOTI/EnergyStar/releases/latest">
    <img src="https://img.shields.io/badge/⬇%20Download%20EnergyStar-Releases-blue?style=for-the-badge&logo=github" alt="Download EnergyStar">
  </a>
</p>

| Package | Architecture | Description |
| :--- | :--- | :--- |
| **Setup Installer** | x64 / ARM64 | Installs service, autostart, and shortcuts |
| **Standalone Portable** | x64 / ARM64 | Single `.exe`, no installation required |

---

## Development & Building

### Prerequisites
- Visual Studio 2022 (Desktop development with C++)
- Windows 11 SDK (10.0.22000 or newer)
- CMake 3.24+

### Build Steps

```powershell
# Clone the repository
git clone https://github.com/DARKBOYJYOTI/EnergyStar.git
cd EnergyStar

# Configure, build, and run unit tests for x64
cmake -S Native -B build -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# Built binary: build/bin/EnergyStar.exe
```

For ARM64, replace `-A x64` with `-A ARM64`.

### Project Structure
- `Native/Main.cpp`: Entry point routing between UI, service, and agent modes.
- `Native/Core/`: Pure C++20 policy, config, process-tree, CPU-spike hysteresis, and overlapped pipe helpers.
- `Native/UI/`: Native Win32 property sheet UI (`Power`, `Whitelist`, `Settings`, `Experimental`, `Help`, `About`).
- `Native/Service/`: Core Windows service managing EcoQoS, process priority, and Session 0 spike protection.
- `Native/Agent/`: Lightweight user session helper monitoring foreground window focus and active WASAPI audio sessions.
- `Native/Tests/`: Zero-dependency CTest unit test suite (`CoreTests.cpp`).
- `Package/`: Inno Setup installer packaging script.

---

## Credits & License

- Developed by **[darkboyjyoti](https://github.com/DARKBOYJYOTI)**
- Based on the original CLI concept by **[imbushuo](https://github.com/imbushuo)**

Released under the [MIT License](LICENSE).
