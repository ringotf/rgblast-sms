/*
 * Board header for SpotPear RP2350B-MINI-A used on pico_md_cart.
 * Onboard LED is WS2812B on GPIO20.
 * Only preprocessor directives — may be included by assembler.
 */

#ifndef _BOARDS_SPOTPEAR_RP2350B_MINI_H
#define _BOARDS_SPOTPEAR_RP2350B_MINI_H

/* Assembler can include this header without pico.h; provide no-op stubs. */
#ifndef pico_board_cmake_set
#define pico_board_cmake_set(x, y)
#endif
#ifndef pico_board_cmake_set_default
#define pico_board_cmake_set_default(x, y)
#endif

pico_board_cmake_set(PICO_PLATFORM, rp2350)

#define SPOTPEAR_RP2350B_MINI

/* RP2350B has the full GPIO set (not the A variant) */
#define PICO_RP2350A 0

#ifndef PICO_DEFAULT_UART
#define PICO_DEFAULT_UART 0
#endif
#ifndef PICO_DEFAULT_UART_TX_PIN
#define PICO_DEFAULT_UART_TX_PIN 0
#endif
#ifndef PICO_DEFAULT_UART_RX_PIN
#define PICO_DEFAULT_UART_RX_PIN 1
#endif

/* Onboard LED is a WS2812B on GPIO20, not a GPIO LED */
#ifndef PICO_DEFAULT_WS2812_PIN
#define PICO_DEFAULT_WS2812_PIN 20
#endif

#ifndef PICO_DEFAULT_I2C
#define PICO_DEFAULT_I2C 0
#endif
#ifndef PICO_DEFAULT_I2C_SDA_PIN
#define PICO_DEFAULT_I2C_SDA_PIN 4
#endif
#ifndef PICO_DEFAULT_I2C_SCL_PIN
#define PICO_DEFAULT_I2C_SCL_PIN 5
#endif

#ifndef PICO_DEFAULT_SPI
#define PICO_DEFAULT_SPI 0
#endif
#ifndef PICO_DEFAULT_SPI_SCK_PIN
#define PICO_DEFAULT_SPI_SCK_PIN 18
#endif
#ifndef PICO_DEFAULT_SPI_TX_PIN
#define PICO_DEFAULT_SPI_TX_PIN 19
#endif
#ifndef PICO_DEFAULT_SPI_RX_PIN
#define PICO_DEFAULT_SPI_RX_PIN 16
#endif
#ifndef PICO_DEFAULT_SPI_CSN_PIN
#define PICO_DEFAULT_SPI_CSN_PIN 17
#endif

#define PICO_BOOT_STAGE2_CHOOSE_W25Q080 1

#ifndef PICO_FLASH_SPI_CLKDIV
#define PICO_FLASH_SPI_CLKDIV 2
#endif

pico_board_cmake_set_default(PICO_FLASH_SIZE_BYTES, (16 * 1024 * 1024))
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (16 * 1024 * 1024)
#endif

pico_board_cmake_set_default(PICO_RP2350_A2_SUPPORTED, 1)
#ifndef PICO_RP2350_A2_SUPPORTED
#define PICO_RP2350_A2_SUPPORTED 1
#endif

/* Raspberry Pi Radio Module 2 (CYW43439) on this board, not the Pico W pins.
 * DAT, data-in, and host-wake share GPIO5. PWR is WL_REG_ON (WL_ON and BT_ON). */
pico_board_cmake_set(PICO_CYW43_SUPPORTED, 1)

#ifndef CYW43_DEFAULT_PIN_WL_CLOCK
#define CYW43_DEFAULT_PIN_WL_CLOCK 4u
#endif
#ifndef CYW43_DEFAULT_PIN_WL_DATA_OUT
#define CYW43_DEFAULT_PIN_WL_DATA_OUT 5u
#endif
#ifndef CYW43_DEFAULT_PIN_WL_DATA_IN
#define CYW43_DEFAULT_PIN_WL_DATA_IN 5u
#endif
#ifndef CYW43_DEFAULT_PIN_WL_HOST_WAKE
#define CYW43_DEFAULT_PIN_WL_HOST_WAKE 5u
#endif
#ifndef CYW43_DEFAULT_PIN_WL_CS
#define CYW43_DEFAULT_PIN_WL_CS 6u
#endif
#ifndef CYW43_DEFAULT_PIN_WL_REG_ON
#define CYW43_DEFAULT_PIN_WL_REG_ON 7u
#endif
/* LED on the Radio Module 2, CYW43439 GPIO0. */
#ifndef CYW43_WL_GPIO_LED_PIN
#define CYW43_WL_GPIO_LED_PIN 0
#endif

/* Sys clock is the 252 MHz DVI bit clock. Divider 2 would clock gSPI at
 * about 63 MHz. Divider 4 matches the ~31 MHz the driver uses at 125 MHz. */
#ifndef CYW43_PIO_CLOCK_DIV_INT
#define CYW43_PIO_CLOCK_DIV_INT 4
#endif

/* copy_to_ram would otherwise copy the CYW43 firmware blob into SRAM. */
#ifndef CYW43_RESOURCE_ATTRIBUTE
#define CYW43_RESOURCE_ATTRIBUTE __attribute__((aligned(4), section(".flashdata.cyw43")))
#endif

#endif
