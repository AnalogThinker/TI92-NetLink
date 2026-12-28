# TI92-NetLink wiring: TI-92 Plus ↔ ESP32-S3-Zero

This guide documents two wiring options for the **TI-92 Plus** and **Waveshare ESP32-S3-Zero**. Both use the same GPIO assignments and the existing TI92-NetLink firmware.

**Disconnect power before changing wiring.** Identify the contacts of your particular **2.5 mm TRS plug/breakout** with a continuity meter; connector pin numbering varies. Never connect TIP or RING directly to 3V3 or 5V.

## 1. Low-cost, simple, tested method (no level shifter)

The author tested a direct TI-92 Plus link connection with **two 330 Ω series resistors**, no BSS138 module, and reported stable operation with TI92-NetLink v1.17.2. This is a **tested prototype configuration**, not a guarantee of electrical safety across all calculators, ESP32 boards, or power states.

| Function | ESP32-S3-Zero | Connection / destination |
|---|---|---|
| TI link TIP | GPIO4 | GPIO4 → **330 Ω series resistor** → TRS TIP |
| TI link RING | GPIO5 | GPIO5 → **330 Ω series resistor** → TRS RING |
| TI link SLEEVE | GND | TRS SLEEVE, common ground |
| OLED SDA | GPIO8 | SSD1306 SDA |
| OLED SCL | GPIO9 | SSD1306 SCL |
| OLED VCC | 3V3 | OLED VCC, **only if the module supports 3.3 V** |
| OLED GND | GND | OLED GND |
| Menu button | GPIO6 | Button between GPIO6 and GND (firmware internal pull-up) |

**Measured on the author's TI-92 Plus:** TIP and RING each measured approximately **3.16 V at idle**, with the calculator powered and no adapter connected. The firmware configures GPIO4 and GPIO5 as **input-enabled open-drain**: LOW pulls the line down; HIGH releases it. Internal GPIO pull-ups are disabled. No additional external pull-up resistors were used in this test.

**Limits and precautions:**
- The **330 Ω resistors limit current** but are **not voltage regulators, level shifters, or complete overvoltage/ESD protection**.
- The ESP32-S3 GPIOs are **not 5 V tolerant**. Do not use this direct method if your calculator's link voltage exceeds the ESP32's safe input range.
- An unpowered ESP32 connected to a powered calculator may experience **back-powering through GPIO protection structures**. This has **not** been validated as safe. For now, power the ESP32 before connecting the calculator and disconnect the link before removing ESP32 power.
- Measure both link lines and check for unexpected voltage/transients before relying on a different calculator or board revision.

## 2. Extra-protection option: BSS138 level-shifter module

This retains the original prototype's BSS138 module as an **optional interface**. It adds separation between the calculator-side and ESP32-side signal paths, but it is **not a guarantee against all overvoltage, ESD, or power-off back-feed conditions**. In the author's working prototype, **both module supply rails were 3.3 V**, not a 3.3 V-to-5 V conversion.

| Function | ESP32-S3-Zero | BSS138 module / destination |
|---|---|---|
| TI link TIP | GPIO4 | LV1 → HV1 → TI TIP |
| TI link RING | GPIO5 | LV2 → HV2 → TI RING |
| TI link SLEEVE | GND | Common ground |
| Level shifter low-side supply | 3V3 | LV |
| Level shifter high-side supply | 3V3 | HV |
| Level shifter ground | GND | GND |
| OLED SDA | GPIO8 | SSD1306 SDA |
| OLED SCL | GPIO9 | SSD1306 SCL |
| OLED VCC | 3V3 | OLED VCC, **only if the module supports 3.3 V** |
| OLED GND | GND | OLED GND |
| Menu button | GPIO6 | Other button terminal to GND (internal pull-up) |

The author also tested this BSS138 setup **without additional external series resistors** and reported working communication. Typical BSS138 breakout boards already contain pull-up resistors; inspect your module rather than assuming all boards are identical. If you add series resistors, document their values and placement.

**Observed idle voltages:** approximately **2.38 V** on TIP/RING with the level-shifter setup connected and ESP32 unpowered, rising to **3.25 V** when ESP32 power was applied. These measurements demonstrate loading/pull-up effects; they do **not** establish safe unpowered operation.

## Shared hardware notes

- **Link connector:** 2.5 mm TRS, with **TIP** and **RING** as separate bidirectional signals and **SLEEVE** as common ground. Check continuity to the actual plug contacts before connecting to the TI-92 Plus.
- **Link protocol:** two-wire, open-drain/open-collector signaling. Never configure GPIO4 or GPIO5 as actively driven HIGH outputs.
- **OLED:** 128 × 64 SSD1306, I²C address **0x3C** in the tested prototype.
- **Button:** GPIO6 to GND, using the firmware's internal pull-up.
- **Power:** Power the ESP32-S3 from its normal USB supply; do not attempt to power it from the calculator link lines.
- **Compatibility:** These results are for the author's **TI-92 Plus** and ESP32-S3 test hardware. Other TI calculators may have different electrical behavior.

**Recommendation:** The direct-resistor design is the simplest experimentally tested build. Choose the BSS138 option if you prefer the original interface arrangement, but neither option replaces proper electrical verification for a production PCB or universal compatibility claim.
