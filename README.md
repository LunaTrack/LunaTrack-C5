# ESP32-C5 Firmware

ESP-IDF 6.0 firmware for the ESP32-C5 on the facial_v2 main PCB. It will own the
PC reliable-UDP control endpoint, UART forwarding to the AG32, SPI Slave HD QIO
receive-buffer ownership and UDP forwarding.

## hw-test (`feature/hw-test`)

Board bring-up stage 5 (see `docs/HW_TEST_BRINGUP.md` in the facial_v2_hdl
repository). The firmware receives AG32 records over SPI2 half-duplex QIO, checks
each one (length, header, CRC-32, sequence, test payload pattern), sends HELLO and
STATUS control requests to the AG32 over UART1 at 921600 baud, and prints a
report every second on UART0 and USB Serial/JTAG.

Pins (`main/board_pins.hpp`): SPI IO0..IO3 GPIO7, 2, 5, 4, SCK GPIO6, CSN GPIO10;
READY GPIO8; UART1 RX GPIO23, TX GPIO24. GPIO0, GPIO1 (AG32 SWD) and GPIO9
(AG32 reset) are never driven.

```
idf.py build
idf.py -p <port> flash monitor
```

### Stage 6: Wi-Fi to the PC

The C5 joins a 5 GHz access point (station, power save off) with the
credentials in `main/secrets.hpp`, which is git-ignored: copy
`main/secrets.hpp.example` and fill it in. While no PC streams it broadcasts the
control v2 `DISCOVERY` every second on UDP port 47530 and checks records itself
as in stage 5. `tools/stage6_receiver.py` (Python 3, standard library) finds it,
sends the hw-test `STREAM` request to port 47531 every second and checks every
record the C5 forwards (length, header, CRC-32, sequence, pattern):

```
python tools/stage6_receiver.py
```

Records go from the SPI DMA buffer to the Wi-Fi driver without a copy: each
receive buffer is a `netbuf_alloc()` payload, sent with `netconn_sendto()`
(`main/udp_forwarder.hpp`). The v2 handshake and session control are not
implemented yet.

`sdkconfig` is generated from `sdkconfig.defaults`; delete it and rebuild after
changing the defaults.

### Stage 7: camera capture end to end

A `STREAM` request with command 2 also has the C5 start the AG32 camera
capture (`START_CAPTURE` over UART1) and stop it when the stream ends; a
capture that faults gets `RESTART_CAPTURE`. The PC side is
`crates/hw-test-receiver` in `facial_v2_pc` (branch `feature/hw-test-receiver`),
which decodes the three camera streams and saves frames as PNG.
`tools/stage6_receiver.py` keeps using command 1, which forwards the AG32's
synthetic records without starting a capture.
