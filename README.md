# ESP32-C5 Firmware

ESP-IDF 6.0 firmware for the ESP32-C5 on the facial_v2 main PCB. It will own the
PC reliable-UDP control endpoint, UART forwarding to the AG32, SPI Slave HD QIO
receive-buffer ownership and UDP forwarding.

## Layout

| Path | Contents |
|---|---|
| `main/` | Production app (a skeleton for now) |
| `components/board` | Pin assignment (`board_pins.hpp`) |
| `components/spi_receiver` | SPI2 half-duplex QIO slave; READY driven from the SPI receive interrupt; `netbuf_alloc()` receive buffers |
| `components/udp_forwarder` | Zero-copy `netconn_sendto()` data path to the PC; control v2 `DISCOVERY` |
| `components/wifi_link` | 5 GHz Wi-Fi station |
| `components/ag32_control` | AG32 control v1 on UART1: COBS / CRC-16 codec and the request/reply link |
| `test_apps/hw_test` | Board bring-up hw-test (stages 5 to 7), its own ESP-IDF project |
| `docs/SUPERVISOR.md` | Production specification: boot sequence, fault policy, setup mode, status LED, device key provisioning |

The production protocols are specified in the facial_v2_hdl repository:
`protocol/v2/CONTROL_UDP.md` (PC control), `protocol/v2/CONFIG_PARAMS.md`,
`protocol/uart/CONTROL_UART.md` (AG32 link) and `docs/FIRMWARE_UPDATE.md`; the
plan is `docs/PRODUCTION_FIRMWARE_PLAN.md` there.

Both apps take the Wi-Fi credentials from `components/wifi_link/secrets.hpp`,
which is git-ignored: copy `components/wifi_link/secrets.hpp.example` next to it
and fill it in. The build stops with a message while it is missing.

Each app has its own `sdkconfig.defaults`; `sdkconfig` is generated from it and
git-ignored, so delete `sdkconfig` and rebuild after changing the defaults.

```
idf.py build
idf.py -p <port> flash monitor
```

Pins (`components/board/board_pins.hpp`): SPI IO0..IO3 GPIO7, 2, 5, 4, SCK GPIO6,
CSN GPIO10; READY GPIO8; UART1 RX GPIO23, TX GPIO24. GPIO0, GPIO1 (AG32 SWD) and
GPIO9 (AG32 reset) are never driven.

## hw-test (`test_apps/hw_test`)

Board bring-up stages 5 to 7 (see `docs/HW_TEST_BRINGUP.md` in the facial_v2_hdl
repository). Build and flash it from its own directory:

```
cd test_apps/hw_test
idf.py build
idf.py -p <port> flash monitor
```

### Stage 5: the AG32 link

The firmware receives AG32 records over SPI2 half-duplex QIO, checks each one
(length, header, CRC-32, sequence, test payload pattern), sends HELLO and STATUS
control requests to the AG32 over UART1 at 921600 baud, and prints a report
every second on UART0 and USB Serial/JTAG. Every ten seconds it holds READY low
for one report period and checks that the AG32 stops sending.

### Stage 6: Wi-Fi to the PC

The C5 joins a 5 GHz access point (station, power save off). While no PC
streams it broadcasts the control v2 `DISCOVERY` every second on UDP port 47530
and checks records itself as in stage 5. `test_apps/hw_test/tools/stage6_receiver.py`
(Python 3, standard library) finds it, sends the hw-test `STREAM` request to
port 47531 every second and checks every record the C5 forwards (length,
header, CRC-32, sequence, pattern):

```
python test_apps/hw_test/tools/stage6_receiver.py
```

Records go from the SPI DMA buffer to the Wi-Fi driver without a copy: each
receive buffer is a `netbuf_alloc()` payload, sent with `netconn_sendto()`
(`components/udp_forwarder/udp_forwarder.hpp`). The `STREAM` request
(`test_apps/hw_test/main/stream_server.hpp`) stands in for the v2 handshake and
session control, which the hw-test does not implement.

### Stage 7: camera capture end to end

A `STREAM` request with command 2 also has the C5 start the AG32 camera
capture (`START_CAPTURE` over UART1) and stop it when the stream ends; a
capture that faults gets `RESTART_CAPTURE`. The PC side is
`crates/hw-test-receiver` in `facial_v2_pc`, which decodes the three camera
streams and saves frames as PNG. `stage6_receiver.py` keeps using command 1,
which forwards the AG32's synthetic records without starting a capture.

Stopping the PC receiver faults the AG32 (the stage 5 checker blocks READY),
so the next run needs an AG32 reset.

### AG32 production firmware

The hw-test speaks UART control v2 (`protocol/uart/CONTROL_UART.md` in
facial_v2_hdl), so it works with the AG32 production firmware (`pio run -e
debug`) as well as the AG32 hw-test. The console prints the AG32's log lines
(`AG32 I 1234: ...`) and events as they arrive. `tools/configure.py` sends the
camera parameters of `protocol/v2/CONFIG_PARAMS.md` through the C5 (hw-test
`STREAM` command 3):

```
python tools/configure.py <c5-address> get 0xff:0
python tools/configure.py <c5-address> set flip_x:2=1 led_duty:2=200
```
