# OpenCarMind on the Hosyond 4.3" ESP32-S3

This branch (`hosyond-4.3`) runs [OpenCarMind](README.md) on the Hosyond / LCDwiki ES3C43P, a cheap ESP32-S3 board with a 4.3" 800x480 touch screen. It adds a dashboard made for that screen. The other boards keep their own builds.

**Status:** the screen, touch, SD card, Bluetooth scan and on-board AI run on the bench. It has not been tried with an OBD adapter or a car yet.

## What you need

- Hosyond ES3C43P (ESP32-S3 N16R8, 16 MB flash, 8 MB PSRAM, GT911 touch). The no-touch ES3N43P may work with the BOOT button, but has not been tried.
- A Bluetooth **LE** OBD-II adapter that speaks ELM327 commands. Classic-only adapters cannot connect.
- A FAT-formatted micro-SD card and a USB-C data cable.
- ESP-IDF v6.1.

## Build and flash

Save the factory firmware first if you may want it back:

```sh
esptool -p /dev/ttyUSB0 read-flash 0 0x1000000 factory-16MB.bin
```

Then, from the repository root:

```sh
idf.py -B build_hosyond43 -D SDKCONFIG=build_hosyond43/sdkconfig \
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.hosyond43" build
idf.py -B build_hosyond43 -p /dev/ttyUSB0 flash monitor
```

To go back: `esptool -p /dev/ttyUSB0 write-flash 0 factory-16MB.bin`

## Use

| Tab | Shows |
|---|---|
| Drive | speed, engine speed, coolant, battery, economy, fuel level |
| Trip | adapter, VIN, protocol, codes, fuel used, tank and range |
| Engine | twelve engine readings, your custom PIDs, recent events |
| Faults | trouble codes, worst first, with a likely cause |
| System | CPU, memory, jobs and what the AI model sees |

BOOT button: tap for the next page, hold 2 seconds to power off, hold 8 seconds to forget the adapter.

Units start as metric. For mph and mpg, put this in `obd/config.json` on the card and restart:

```json
{"units": "us"}
```

Other settings are in [docs/CONFIGURATION.md](docs/CONFIGURATION.md).

## Not there yet

- **Several cars.** Fuel learning, tank size and calibration are kept for one car, so moving the board between cars mixes them. Per-car profiles are planned.
- **Desktop app.** It cannot talk to this board, because the USB port is a CH340 serial converter.
- **Status LED.** The board has none.

## Hardware notes

These pins were checked on the board. The LCDwiki page lists red bit 0 as GPIO42, which is the pixel clock; it is GPIO45. It also has the SD data pins swapped.

| Part | Pins |
|---|---|
| LCD sync | DE 40, VSYNC 41, HSYNC 39, PCLK 42 |
| LCD red 0-4 | 45, 48, 47, 21, 14 |
| LCD green 0-5 | 5, 6, 7, 15, 16, 4 |
| LCD blue 0-4 | 8, 3, 46, 9, 1 |
| Backlight | 2 (PWM) |
| Touch (GT911, 0x5D) | SDA 19, SCL 20, reset 38 |
| Micro-SD (SPI) | CLK 12, MOSI 11, MISO 13, CS 10 |
| Console (CH340) | TX 43, RX 44 |

- LCD timing: 16 MHz pixel clock, front porch, pulse and back porch 8 / 4 / 8 in both directions, 39 frames per second.
- GPIO19 and 20 are also the chip's own USB pins. Turning on USB Serial/JTAG takes them away from the touch controller.
- Opening the serial port restarts the board.

`tools/bringup_hosyond43` is a small standalone test for the screen, touch and card. Use it first if something looks dead.

## Keeping the picture steady

The picture lives in PSRAM. An interrupt copies it to the panel 20 lines at a time and has 1,025 µs for each copy. A late copy shows up in one of two ways:

| Symptom | Cause | Fix |
|---|---|---|
| The whole picture jumps | code running from flash uses the same memory bus | run code from PSRAM, 64-byte cache lines, 20-line buffers (`sdkconfig.hosyond43`) |
| A thin strip repeats rows from 40 lines higher | Bluetooth on core 0 delays the copy | panel interrupt and LVGL both on core 1 (`main/hosyond43_display.c`) |

Keep the interrupt and LVGL on the same core. On different cores they compete for PSRAM and a copy took up to 1,190 µs. With the fixes, bench runs had no late copies. The slowest took 476 µs on a still page and 934 µs while switching pages about three times a second.

## Development build

Add `CONFIG_OCM_BENCH=y` to a copy of `sdkconfig.hosyond43` and build with that. It logs display timing every 5 seconds and takes keys on the serial console:

| Key | Does |
|---|---|
| `1` to `5` | selects a page |
| `d` | toggles invented car data on the screen (never logged) |
| `t` | toggles the theme |
| `s` | sends a screenshot, for `tools/h43_shot.py` |
| `c` | restarts with the display on the other core, for comparison |

```sh
python3 tools/h43_shot.py /dev/ttyUSB0 shots d1s2s3s     # needs pyserial
```

In that log, `late` is the number to watch. `glitches` only counts whole-picture jumps.
