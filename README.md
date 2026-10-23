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
