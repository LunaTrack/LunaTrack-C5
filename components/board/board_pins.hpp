#pragma once

#include <driver/gpio.h>

namespace c5 {

// ESP32-C5 pins on the facial_v2 main PCB (KiCad netlist of eda/main_pcb.kicad_sch
// in the facial_v2_hdl repository). The SPI pins are the SPI2 IO_MUX pins.
//
// GPIO0 and GPIO1 (AG32 SWDIO and SWCLK) belong to the AG32 debug port and stay
// high-impedance. GPIO9 (AG32_nRST) is high-impedance too, except for the reset
// pulse of Ag32Link::reset_ag32(), which pulls it low as an open-drain output, so
// SW4 and an external debug probe can still reset the AG32.
constexpr gpio_num_t AG32_NRST = GPIO_NUM_9;

// AG32 FlashSPI1 master to the C5 SPI2 half-duplex QIO slave.
constexpr gpio_num_t SPI_IO0 = GPIO_NUM_7; // FSPID
constexpr gpio_num_t SPI_IO1 = GPIO_NUM_2; // FSPIQ
constexpr gpio_num_t SPI_IO2 = GPIO_NUM_5; // FSPIWP
constexpr gpio_num_t SPI_IO3 = GPIO_NUM_4; // FSPIHD
constexpr gpio_num_t SPI_SCK = GPIO_NUM_6;
constexpr gpio_num_t SPI_CSN = GPIO_NUM_10;

// Active-high READY to AG32 pin 44 (GPIO3.0), with a pull-down on the board.
constexpr gpio_num_t READY = GPIO_NUM_8;

// UART1 control link at 921600 baud: C5 RX from AG32 pin 40, C5 TX to AG32 pin 42.
constexpr gpio_num_t CONTROL_RX = GPIO_NUM_23;
constexpr gpio_num_t CONTROL_TX = GPIO_NUM_24;

// Status LED D2, an SK6812 behind a level shifter. GPIO25 straps only the SDIO
// edge mode, which is unused.
constexpr gpio_num_t STATUS_LED = GPIO_NUM_25;

// BOOT button SW3, active low with a pull-up; an input after boot.
constexpr gpio_num_t BOOT_BUTTON = GPIO_NUM_28;

} // namespace c5
