# Publishing steps

1. Keep this starter as a **private working copy**. The validated partition CSV and executable are included. Confirm that `include/wifi_config.h` contains only publishable placeholders, not home credentials.
2. Build with PlatformIO and verify your existing calculator/ESP setup. Re-test the offline installer before advertising it as plug-and-play.
3. On GitHub, create **one** public repository named `TI92-NetLink` under your preferred account (e.g. AnalogThinker), with description: `Give a TI-92 Plus Wi-Fi, SSH and a gateway to your homelab with an ESP32-S3.` Do not auto-add a README if uploading these files.
4. Upload the root project files, not the enclosing starter directory. Verify that the GitHub root shows README.md, platformio.ini, src/, calculator/, assets/, hardware/ and docs/.
5. Add real hardware/terminal photos in `media/`, update README image links, and set topics: `ti92`, `ti92-plus`, `esp32-s3`, `retrocomputing`, `ssh`, `homelab`, `gcc4ti`, `platformio`.
6. Choose and add an actual license (e.g. MIT or GPL-3.0 after checking library and source obligations) before calling the code open source. Never publish private keys, Wi-Fi passwords or personal IPs.
7. Only after clean-build + offline-install testing: tag an alpha release and attach the verified `firmware.bin` **with flashing instructions for the exact board/partition layout** and the matching `netlink.9xz`.
