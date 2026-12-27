# TI92-NetLink 📟 ↔ 🌐

### A 1990s graphing calculator. A modern SSH terminal. Your homelab, in your pocket.

**What if your TI-92 Plus could SSH into your Linux server, manage Wi-Fi, and install its own software, without a PC?** TI92-NetLink is an open hardware/software experiment that bridges the TI calculator link port to a tiny ESP32-S3 Wi-Fi adapter. Real calculator keys, real terminal sessions, real retro hardware.

> **Experimental community project.** Core SSH, profiles, calculator-side Wi-Fi configuration, WebUI transfers and recovery AP have been exercised on the author's hardware. The new offline installer and a fully blank-calculator onboarding flow still need end-to-end confirmation before being advertised as plug-and-play.

<!-- Add real hero photo here: ![TI-92+ connected to homelab](media/hero.jpg) -->

## What it can do

- **SSH from a TI-92 Plus** to Linux and homelab systems through an ESP32-S3 bridge.
- **Eight calculator-local SSH profiles** with quick-launch keys and stored host-key trust; new/changed host keys require calculator approval.
- **Configure Wi-Fi from the calculator** with a symbol picker, password show/hide, DHCP and static network fields.
- **Fallback access point and WebUI** for setup and recovery.
- **Browse, upload and download calculator variables** from a browser over the local network.
- **OLED and button controls** for mode selection, network status and SSH activity.
- **Offline app installer (experimental):** bundle `assets/netlink.9xz` into ESP32 firmware, then select **Install NetLink** from the OLED menu. It checks for `main\netlink` and does not overwrite it.

## See it in action

| SSH terminal | Calculator Wi-Fi editor | Hardware + OLED |
|---|---|---|
| _Add real photo_ | _Add real photo_ | _Add real photo_ |

A 20–30 second clip showing a calculator connecting to a homelab SSH shell is the best demo for this project.

## Hardware: start with these parts

- TI-92 Plus with working link port
- Waveshare ESP32-S3-Zero (the tested target; **4 MB flash** configuration)
- BSS138 bidirectional level-shifter module
- 128×64 SSD1306 I²C OLED (address 0x3C)
- Momentary push button
- 2.5 mm TRS TI link connector/cable, wires, and suitable power

**Exact wiring:** [hardware/wiring.md](hardware/wiring.md). Read it before powering the adapter. This is a reference build, not a claim that arbitrary boards or pinouts are interchangeable.

## Quick start

1. Assemble the adapter using [the wiring table](hardware/wiring.md). Verify continuity and common ground.
2. Build `calculator/netlink.c` with GCC4TI and copy the resulting **`netlink.9xz`** to `assets/netlink.9xz`.
3. Open this repository root as a PlatformIO project in VS Code. `platformio.ini` targets the Waveshare ESP32-S3-Zero with Arduino and LibSSH-ESP32.
4. **Before flashing, replace the example AP and WebUI passwords** in `include/wifi_config.h` with unique values. Keep personal credentials out of commits. Home SSID is empty by default; configuration is stored in ESP32 NVS.
5. Build and flash the ESP32. The `.S` file embeds the `.9xz` directly, without a Python build script.
6. On the OLED, select **File Transfer** mode, then **Install NetLink**. Launch `main\netlink` on the calculator.
7. In the calculator Apps menu, enter your Wi-Fi SSID and password, then create an SSH profile and approve the host key after independently checking its fingerprint.

**First-time install is not yet validated on a blank calculator.** If the offline installer fails, use the existing WebUI/TI-link transfer workflow and report the Serial log.

## Different ESP32 board?

The `platformio.ini` environment is board-specific. Change `board = waveshare_esp32_s3_zero` to a supported PlatformIO board and confirm its flash size, partitions, USB mode, PSRAM, GPIO availability, I²C pins, and boot strapping restrictions. Then update GPIO definitions in `src/main.cpp` to match your wiring. **Do not assume the current 4 MB partition file fits a different flash layout.** The current project uses `board_build.partitions = partitions.csv`; review and adapt the included `partitions.csv` before attempting a build for another board.

## Repository map

- `src/main.cpp`: ESP32 firmware
- `src/embedded_netlink.S`: native binary embedding via `.incbin`
- `assets/netlink.9xz`: calculator executable, provided by builder
- `calculator/netlink.c`: full GCC4TI calculator app source
- `hardware/wiring.md`: electrical connections and safety checks
- `docs/known-issues.md`: current limitations and testing status

## Security and limitations

This is hobbyist experimental firmware, **not a hardened security appliance**. WebUI authentication uses HTTP, and stored calculator profiles may contain plaintext passwords. Keep it on a trusted network; never expose the WebUI directly to the Internet. Change AP/WebUI defaults before use. Fingerprint trust is designed to detect changed SSH server keys, not to replace independent first-use verification.

## Join in

Have a TI-92 Plus gathering dust? Build an adapter, show us your calculator talking to your homelab, and open an issue or pull request. Terminal rendering, link reliability, installation UX, documentation, and board ports are all welcome contributions.

**Status:** experimental source preview. Prebuilt releases will be added after the offline installer and clean first-boot flow pass hardware testing. License to be selected by the maintainer before accepting contributions.
