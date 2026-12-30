# TI92-NetLink 📟🌐

### Your 1990s calculator just got access to your homelab.

**Real SSH. Real Linux shells. On a TI-92 Plus.** TI92-NetLink connects the TI-92 Plus (or Voyage 200) link port to a tiny ESP32-S3 Wi-Fi adapter, giving a classic calculator a modern network connection, a terminal, and a way to install its own companion app. No calculator-side compilation is needed to try the prebuilt release.

> **Experimental community hardware project.** Tested on the author's ESP32-S3 setup; other boards need pin and flash-layout review. This is not a commercial product. More build documentation and demonstrations are being added.

![TI-92 Plus connected to the TI92-NetLink ESP32-S3 adapter](media/01-hero.jpg)

*The TI-92 Plus and the ESP32-S3 NetLink prototype, connected over the original calculator link port.*

## 🎬 Video Demonstration
 
[![TI92-NetLink Demo](https://img.youtube.com/vi/tj4V-K2Q5z4/maxresdefault.jpg)](https://www.youtube.com/watch?v=tj4V-K2Q5z4)
 
*▶️ Click the image or **[watch the demo on YouTube](https://www.youtube.com/watch?v=tj4V-K2Q5z4)** to see TI92-NetLink running SSH on a TI-92 Plus.*


- **SSH terminal:** connect from the TI-92 Plus (or Voyage 200) to Linux and homelab machines.
- **Eight SSH profiles:** calculator-local profiles with F1–F8 quick launch and host-key approval.
- **Calculator-side Wi-Fi settings:** SSID/password entry, symbol picker, DHCP/static settings.
- **OLED + one button:** network status, operating modes, offline app installation.
- **No PC needed to install the calculator app:** it is bundled into the ESP32 firmware.
- **Browser file manager:** browse, upload, and download TI calculator variables over Wi-Fi.
- **Recovery access point:** configure Wi-Fi when no saved network is available.

## 📸 See it working

### A real Linux SSH session on a TI-92 Plus (and Voyage 200)

![TI-92 Plus displaying a live SSH terminal session](media/03-terminal.jpg)

### Eight SSH profiles with F1–F8 quick launch

![TI92-NetLink calculator SSH session manager](media/04-menu.jpg)

### OLED status and one-button controls

![TI92-NetLink OLED status display](media/05-OLED.jpg)

## 🚀 Quick start: no coding required

### 1. Get the parts

- TI-92 Plus calculator with working link port
- **Waveshare ESP32-S3-Zero**, 4 MB flash / 2 MB PSRAM reference configuration
- **[OPTIONAL] BSS138 two-channel bidirectional level-shifter module**, I realized this can be replaced by a pair of 330 Ohm resistors, it works just as good!
- **SSD1306 128×64 I²C OLED**, 3.3 V compatible
- Momentary pushbutton
- **2.5 mm TRS** plug/cable for the calculator link port, wires and USB data cable

**Wire the hardware before using it:** see [the exact pinout and electrical cautions](hardware/wiring.md). Power off while wiring. Verify TRS tip/ring/sleeve with a multimeter. Do not connect calculator TIP or RING directly to 3.3 V or 5 V.

### 2. Download the prebuilt firmware

Open **[GitHub Releases](https://github.com/AnalogThinker/TI92-NetLink/releases)** and download the **latest factory DIO binary**:

`TI92-NetLink-v1.18.1-Factory-DIO.bin`

This is a **complete merged firmware image**, including the ESP32 bootloader, custom partition table, NetLink firmware and bundled `netlink.9xz`. **Do not use PlatformIO's application-only `firmware.bin` for a blank chip.**

> If the release is not visible yet, it has not been published. Build from source using the instructions below instead.

### 3. Flash from your browser

1. Connect the ESP32-S3 to your Windows/Linux/macOS computer with a **USB data cable**.
2. Open **[ESPWebTool](https://esp.huhn.me/)** in Chrome or Edge.
3. Click **Connect** and select the ESP32 serial port.
4. Click **Add File**, select the downloaded bin file.
5. Set flash address to **`0x0000`** (the merged image starts at zero).
6. Click **Program**. Wait for **Done**, then reset or reconnect the ESP32.

If the board cannot be reached, disconnect USB, hold **BOOT** while reconnecting, release BOOT and retry. A complete flash erase removes all saved settings; do it only if you intend a fresh installation.

**Reference release image settings:** ESP32-S3, 4 MB flash, **DIO / 40 MHz**, offset `0x0000`. A QIO/80 MHz merged image failed to boot in the author's browser-flash test; DIO/40 MHz booted successfully.

### 4. Install the app on the calculator

1. Connect the wired adapter to the TI-92 Plus and power both devices.
2. On the adapter, **long-press** the button to open the OLED menu.
3. Short-press to highlight **Install NetLink**, then **long-press** to select it.
4. The adapter temporarily enters File Transfer mode, checks `main\netlink`, installs it only if absent, and returns to its previous mode.
5. The firmware starts in **Interactive Stream** mode by default. Confirm the OLED says `MODE: INTERACTIVE`.
6. On the calculator, launch `netlink()`.
7. In the calculator app, open **APPS → Wi-Fi Settings** to configure the network, then create/select an SSH profile and connect.

**Already installed?** The installer deliberately does not overwrite `main\netlink`. Back up and delete the existing variable first if you need to reinstall it.

### 5. First-boot Wi-Fi

With no saved Wi-Fi credentials, NetLink starts its fallback access point. Use the OLED to identify its SSID, then configure your network through the calculator app OR the adapter's WebUI. **Change the published default AP/WebUI credentials (default is admin/admin, defined in include/wifi_config.h - recompilation needed after editing) and do not expose the WebUI to the Internet.** The WebUI uses HTTP authentication, not HTTPS.

### 6. File Transfer

You can browse the ESP32's IP address (check the OLED display or on the Calculator's NetLink app WiFi details).
Make sure the ESP is in File Transfer mode. you can change this from the WebUI or simply by a short press of the button.
Calculator must be on the Home screen.
On the browser, Navigate to the file transfer tab. You can now refresh the current folder, upload and download files. Limited size to 32kb for now, no delete option. Just another proof of concept!



## 🔌 Reference wiring

| Function | ESP32 GPIO / connection |
|---|---|
| TI TIP | GPIO4 → 330 Ohms → TIP |
| TI RING | GPIO5 → 330 Ohms → RING |
| TI SLEEVE | GND (common ground) |
| OLED SDA / SCL | GPIO8 / GPIO9 |
| OLED VCC / GND | 3.3 V / GND |
| Pushbutton | GPIO6 → button → GND |

**Read [hardware/wiring.md](hardware/wiring.md) before soldering.** The module labeling and 2.5 mm connector contacts must be verified on your parts.

### The breadboard prototype

![ESP32-S3, BSS138 level shifter (Optional), button and OLED wired on a breadboard](media/02-hardware.jpg)

*This photograph shows the tested prototype. Follow the wiring table and [hardware notes](hardware/wiring.md), not wire colors alone.*

## 🛠 Build from source / modify the hardware

The repository includes both software components:

- `src/main.cpp`: ESP32-S3 firmware
- `src/embedded_netlink.S` + `assets/netlink.9xz`: native binary embedding of the calculator app
- `calculator/netlink.c`: GCC4TI calculator application source
- `boards/waveshare_esp32_s3_zero.json`: custom PlatformIO board definition
- `platformio.ini` + `partitions.csv`: ESP32 toolchain and flash layout

**ESP32 build:** Install Git, VS Code and the PlatformIO IDE extension. Clone this repository, open its root in VS Code, and select **PlatformIO: Build**. The build automatically includes `assets/netlink.9xz`; no custom Python conversion script is needed. The application binary appears under `.pio/build/waveshare_s3_ssh_test/firmware.bin`.

**Calculator build:** The source is available in `calculator/netlink.c` for GCC4TI developers. The prebuilt ESP32 image already contains the compiled calculator app; ordinary users do not need GCC4TI.

**Different ESP32 board?** Adjust the PlatformIO `board` entry and project-local board JSON, check flash size/PSRAM and partition layout, then remap GPIO4/5/6/8/9 to your wiring. Rebuild and validate on your actual board. The prebuilt release is **not** universal across ESP32-S3 boards.

**Creating a factory image:** use the bootloader, partition table and app binaries from one successful PlatformIO build, at the offsets from that build's upload log. For the tested ESP32-S3 layout these were `0x0`, `0x8000`, `0x10000`. Merge with Espressif esptool using **DIO / 40 MHz / 4 MB** and flash the merged image at `0x0`.

## 📸 Show us your setup

Have a TI-92 Plus talking to a Raspberry Pi, Proxmox host, or Linux server? Share a photo or a short demo! Contributions to terminal rendering, documentation, hardware layouts, and additional board targets are welcome through Issues and Pull Requests.

## ⚠️ Notes

- Experimental firmware. Back up calculator variables before transfers or reinstalling.
- SSH profiles and stored passwords on the calculator are not encrypted at rest; use appropriate test accounts.
- Host-key approval is supported, but the WebUI is intended for a trusted local network only.
- Firmware installation was validated on a 4 MB ESP32-S3 test board with the DIO factory image; other hardware is not yet validated.
- License and third-party dependency obligations should be reviewed before broad redistribution.
- DISCLAIMER: I don't have the amount of time I had back in my TIGCC days, therefore A.I. (Copilot) has been involved heavily in the making of this release.
- Compatibility Note: Voyage 200 is untested, but likely works out of the box. The regular Ti92 (non Plus) however is unlikely to work without a full rework of the Calculator companion app.


### Calculator compatibility

- **Calculator:** TI-92 Plus
- **Tested AMS version:** 2.09
- **Expected minimum AMS version:** 2.04 (not yet tested)
- **Executable format:** Native GCC4TI NoStub (`.9xz`)
- **Additional kernel:** Not required

**Important:**
AMS 2.03 and earlier have an 8 KB native executable limit.
AMS 2.04–2.09 support approximately 24 KB.
NetLink v4.4.6 is close to this limit and may not launch on older AMS versions. If encountering errors, make sure to update your AMS to 2.04 or above.
