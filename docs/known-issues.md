# Known issues / validation status

- Occasional rapid-connection TI-link transport errors and ESC cancellation errors were reported in earlier builds; retest current firmware.
- Static IP editor implemented; DHCP/static switching needs more regression testing.
- ESP32 recovery AP was fixed by stopping repeated STA retries; validated by the author.
- WebUI uses HTTP Basic Auth without TLS; calculator CNF may store SSH passwords in plaintext.
- Only the Waveshare ESP32-S3-Zero reference hardware and wiring have been exercised. Other boards require porting.
- The supplied `partitions.csv` and `assets/netlink.9xz` came from the author; test the full firmware build and offline install before flashing to a blank calculator.
- Probably a bunch of bugs, graphical errors and more. This is just a proof of concept.
