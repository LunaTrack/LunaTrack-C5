# LunaTrack C5 firmware

Firmware for the ESP32-C5 on the LunaTrack main board. It sends the camera data from the AG32 chip to the PC over Wi-Fi, and it sets up, updates and watches over the tracker.

| Repository | What it is |
|---|---|
| **This one** | Firmware of the ESP32-C5 |
| [LunaTrack-HDL](https://github.com/LunaTrack/LunaTrack-HDL) | Boards, FPGA logic, AG32 firmware, and the protocol all parts share |
| [LunaTrack-App](https://github.com/LunaTrack/LunaTrack-App) | PC app: tracking models, calibration, output to VRCFaceTracking |

> [!CAUTION]
> LunaTrack lights up your eyes with infrared LEDs. Read the [safety notice](https://github.com/LunaTrack/LunaTrack-App/blob/main/SAFETY.md) before you wear it. A board built exactly from the published schematic must not be worn before its LED circuit is changed.

## What it does

- **Data:** receives the compressed pictures over four-lane SPI and forwards them to the PC over UDP.
- **Control:** the PC pairs with the device key. Control packets are authenticated, and the camera data is encrypted when the PC asks for it.
- **AG32:** carries the matching AG32 firmware and FPGA image, and programs them over SWD when the chip has others.
- **Update:** takes one image for both chips over Wi-Fi, and goes back to the old one if the new one fails its self-test.
- **Faults:** recovers by itself where it can. Otherwise it opens a setup page and shows the fault there.

## Build and flash

You need ESP-IDF 6.0 and the AG32 images, which `scripts/ag32_release.sh` in the [hardware repository](https://github.com/LunaTrack/LunaTrack-HDL#build) builds.

```sh
export AG32_RELEASE_DIR=<hardware repository>/build/ag32_release
idf.py build
idf.py -p <port> flash monitor
```

- **New board:** prepare its AG32 with a debugger first, as the [hardware repository](https://github.com/LunaTrack/LunaTrack-HDL#new-board-prepare-the-ag32-once) describes. Without that the C5 cannot program the AG32, and opens the setup page with fault 4.
- **Blank C5:** it restarts all the time, so its USB port comes and goes. Hold the BOOT button (SW3) while you plug in the cable, flash, then plug it in again.
- The build stops if `AG32_RELEASE_DIR` is not set or its images don't match their manifest.
- On the first start the C5 programs the AG32. The status LED pulses purple meanwhile.
- `sdkconfig` is generated. After a change in `sdkconfig.defaults`, delete it and build again.

> [!WARNING]
> `components/wifi_link/secrets.hpp` is an optional file for development with your Wi-Fi password and device key. **Never share a firmware image that was built while this file existed:** both can be read from it.

## First start

1. Without a device key, the C5 makes one. Without Wi-Fi settings, it prints the key on the USB console every 5 seconds, until a device joins the setup Wi-Fi. **Write it down:** it pairs the PC, and it is the password of the setup Wi-Fi.
2. It then also opens the access point `LunaTrack-XXXX-Setup`. Join it with the device key.
3. Open `http://lunatrack.local` or `http://192.168.4.1` and enter your Wi-Fi.
4. The C5 restarts and joins your network, and the app finds it there.

To open the setup page later, hold the BOOT button (SW3) for 3 seconds while the tracker runs.

Instead of steps 1 to 3, `python tools/provision.py --port <port> --wifi-ssid <name>` writes a new key and your Wi-Fi from the PC. Run it in an ESP-IDF shell. It erases the stored settings, the paired PCs and the saved capture profile.

### Status LED

| LED | Meaning |
|---|---|
| Blue, steady | Starting |
| Blue, blinking | Connecting to Wi-Fi |
| Green, breathing | Ready, no PC connected |
| Green, steady | Streaming to the PC |
| Amber, pulsing | Setup page is open |
| Purple, pulsing | Updating, or programming the AG32. **Do not unplug it.** |
| Purple, breathing | Testing a new firmware |
| Red, blinking | Setup mode could not start. The number of flashes is the [fault code](docs/SUPERVISOR.md#faults). |

## Repository

| Folder | Contents |
|---|---|
| `main/` | The app: start-up, faults, and the link between the parts below |
| `components/spi_receiver`, `udp_forwarder` | Camera data from the AG32 to the PC, without copying it |
| `components/control_server` | Control connection with the PC |
| `components/ag32_control` | Control connection with the AG32 (UART) |
| `components/ag32_images`, `swd_programmer` | AG32 images, and programming them over SWD |
| `components/ota_update` | Firmware update |
| `components/wifi_link`, `setup_portal` | Wi-Fi, and the setup page |
| `components/config_store`, `device_key` | Stored settings, and the device key |
| `components/log_ring`, `diag_log` | Logs of both chips |
| `components/status_led`, `board` | Status LED, and the pins |
| `test_apps/hw_test/` | Separate firmware for testing a new board |
| `tools/` | Tools for the PC |

### Pins

| Signal | GPIO |
|---|---|
| SPI IO0 to IO3, SCK, CSN | 7, 2, 5, 4, 6, 10 |
| READY to the AG32 | 8 |
| UART RX, TX | 23, 24 |
| AG32 SWDIO, SWCLK, reset | 0, 1, 9 |
| Status LED, BOOT button | 25, 28 |

The C5 only drives SWDIO, SWCLK and the reset while it programs or resets the AG32, so a debug probe on J1 can use them. Ten seconds after the probe goes quiet, the C5 programs its own images back if the probe left others.

## Tools

| Command | What it does |
|---|---|
| `python tools/provision.py` | Writes the device key and Wi-Fi settings to a board |
| `python tools/fv2ctl.py` | Controls the tracker from the command line, without the app. Needs the `cryptography` package. |
| `node tools/setup_mock.mjs` | Shows the setup page in a browser, without a tracker |

## Testing a new board

`test_apps/hw_test` checks a new board step by step. The steps and their expected results are in [HW_TEST_BRINGUP.md](https://github.com/LunaTrack/LunaTrack-HDL/blob/main/docs/HW_TEST_BRINGUP.md) of the hardware repository; this app covers stages 5 to 7.

```sh
cp components/wifi_link/secrets.hpp.example components/wifi_link/secrets.hpp   # then enter your Wi-Fi (5 GHz)
cd test_apps/hw_test
idf.py build
idf.py -p <port> flash monitor
```

| Stage | Checks | On the PC |
|---:|---|---|
| 5 | Data and control between AG32 and C5 | Nothing, the report is on the console |
| 6 | Wi-Fi to the PC | `python test_apps/hw_test/tools/stage6_receiver.py` |
| 7 | Pictures of all three cameras | `crates/hw-test-receiver` in the app's repository |

`python test_apps/hw_test/tools/configure.py <c5-address> get 0xff:0` reads the camera settings, and `set` changes them. After you stop the receiver of stage 7, reset the AG32 before the next run. Delete `secrets.hpp` when you are done.

## Documentation

- [SUPERVISOR.md](docs/SUPERVISOR.md): start-up, faults, setup page and its API, status LED, device key
- [Protocol and firmware update](https://github.com/LunaTrack/LunaTrack-HDL#documentation), in the hardware repository

## Licence

[Apache License 2.0](LICENSE). [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists what comes from others.
