ESP-IDF template app
====================

This is a template application to be used with [Espressif IoT Development Framework](https://github.com/espressif/esp-idf).

Please check [ESP-IDF docs](https://docs.espressif.com/projects/esp-idf/en/latest/get-started/index.html) for getting started instructions.

*Code in this repository is in the Public Domain (or CC0 licensed, at your option.)
Unless required by applicable law or agreed to in writing, this
software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
CONDITIONS OF ANY KIND, either express or implied.*
## Configurable Wi-Fi DHCP acceptance policy

Bad-IP rejection is enabled for Wi-Fi. The accepted IPv4 network, netmask, and
gateway can be changed under `idf.py menuconfig -> Clock Network Configuration`.
Defaults are `192.168.0.0`, `255.255.0.0`, and `192.168.0.1`. See
`BAD_IP_REJECTION_S3.md` for details.


## Network IP diagnostic screen

Hold **DOWN** for 10 seconds to display the current Wi-Fi/Ethernet IPv4 address for up to 20 seconds. Press **DOWN** once on that screen to change the saved network boot mode; press **MENU** or **UP**, or wait 20 seconds, to exit without changing network mode. See `NETWORK_IP_DIAGNOSTIC.md` for details.

## Logo display duration and five-frame playback

The saved **Logo seconds** setting controls the entire logo slot for both a
single image and a five-frame sequence, in fixed and rotation display modes.
Each sequence frame lasts 3 seconds and the sequence repeats until that slot
expires. Playback stops at the configured timeout, without waiting for the
current frame or 15-second cycle to finish. Each new logo slot starts at frame 1.

For example, **Logo seconds = 1000** and **Mode seconds = 45** plays 66 complete
15-second cycles, then 10 seconds of the next cycle. The display
then switches to the normal screen for the configured mode interval. In rotation
mode, each of the three normal screens gets its own mode interval.

The controller uploads exactly five PNG images in filename order. The firmware
also accepts existing four-frame sequences, so a saved sequence keeps working
after the firmware update until it is replaced by a new upload.

## Clock hardware (board and panel)

`idf.py menuconfig -> Clock hardware` selects the board and the panel.

| Board option | R1, G1, B1, R2, G2 | PSRAM | Panels |
|---|---|---|---|
| Waveshare ESP32-S3-ETH, original HUB75 wiring | GPIO 33, 34, 35, 36, 37 | off | FM6126A |
| Waveshare ESP32-S3-ETH, HUB75 rewired for PSRAM | GPIO 44, 43, 3, 46, 42 | octal | FM6126A, ICND2153 P5 / P3 |
| ESP32-S3 DevKitC-1 (Wi-Fi only, no SD card) | GPIO 4, 5, 6, 7, 15 | as fitted | FM6126A, ICND2153 with PSRAM |

On both ETH options B2, A, B, C, LAT, OE and CLK are GPIO 38, 1, 2, 15, 16, 21 and 47.

The ICND2153 panels need PSRAM, and the ETH board's ESP32-S3R8 uses GPIO 33-37 for its octal PSRAM, so they need the rewired board:

- Move the five HUB75 wires, and remove the old ones from header GPIO 33-37: those pins are the PSRAM bus.
- Move the DOWN button from GPIO42 to GPIO0 with its external pull-up (the button inputs turn on the internal one as well). BOOT then also works as DOWN, and holding DOWN while the board powers up or resets starts download mode instead of the clock.
- Set the console to USB Serial/JTAG (Component config > ESP-STDIO). GPIO 43/44 are UART0; logs and flashing go through the USB-C port.

`sdkconfig.defaults.eth_icnd2153` holds that build's settings. It builds next to the FM6126A one:

```
idf.py -B build_eth_icnd -D SDKCONFIG=build_eth_icnd/sdkconfig -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.eth_icnd2153" build
idf.py -B build_eth_icnd -p PORT flash monitor
```

The settings include XIP from PSRAM, which firmware updates were tested with. With the ICND2153 panel, the panel stays blank during a firmware update until the clock restarts into the new version; `components/hub75/ICND2153.md` explains why.
