# Reference wiring: TI-92 Plus ↔ ESP32-S3-Zero

**Power OFF before wiring.** This describes the author's prototype. Verify your own TRS connector contacts with a meter, because plug and socket numbering can differ.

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
| OLED VCC | 3V3 | OLED VCC, **only if your module supports 3.3 V** |
| OLED GND | GND | OLED GND |
| Menu button | GPIO6 | Other button terminal to GND (internal pull-up) |

**Important:** Both sides of the BSS138 module are supplied with **3.3 V in the tested prototype**; this is not a universal 5 V level-shifting recipe. The calculator link lines are open-drain style; verify that neither side is driven high against another device. Do not connect TIP/RING to power. Verify the 2.5 mm TRS connector with continuity before plugging it into the calculator.

The onboard ESP32-S3-Zero RGB LED uses GPIO21. OLED is 128×64 I²C at 0x3C in this prototype.

## Photos needed before public hardware release

1. Front and back of assembled adapter, with GPIO labels readable.
2. Close-up of BSS138 board showing LV1/LV2/HV1/HV2, LV/HV/GND.
3. TRS plug or breakout clearly showing TIP/RING/SLEEVE.
4. One wide shot showing ESP32, button, OLED, and calculator together.

No generic schematic should be substituted for a continuity-verified photo of the actual build.
