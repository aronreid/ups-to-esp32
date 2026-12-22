/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Board abstraction for My UPS Pal.
 *
 * Rev A is the board that is made; Rev B is its respin. Rev A
 * OLED is a second firmware IDENTITY on the same PCB, for a VCC-first display
 * module; it is not a second board. The two DEV_S3 targets are generic
 * ESP32-S3 boards people flash themselves (docs/dev-board.md): build from
 * source only, never released, never offered an update. So is WS_P4_ETH, the
 * Waveshare ESP32-P4-ETH and ESP32-P4-POE-ETH.
 *
 * Every pin the application touches is named here. Application code must not
 * contain GPIO numbers, so that a future board is a new block below and
 * nothing else.
 *
 * GPIO19/20 (USB D-/D+ on the S3) are deliberately absent. They are fixed by
 * silicon and are owned by the usb_host peripheral, not by us. The P4's
 * high-speed USB pins are not GPIOs at all.
 */
#ifndef UPSA_BOARD_H
#define UPSA_BOARD_H

#include <stdbool.h>
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_mac.h"
#include "sdkconfig.h"

#if defined(CONFIG_UPSA_BOARD_REV_A)

#define BOARD_NAME              "My UPS Pal Rev A"
/* Picks the OTA asset: ups-adaptor-reva.bin. The two targets have different
 * pin maps, so installing the wrong one is not a cosmetic mistake. */
#define BOARD_OTA_TARGET        "reva"
/* What an image built FOR THIS BOARD calls itself in its app descriptor. The
 * OTA client refuses anything else, so a mislabelled asset cannot be
 * installed -- which has happened. */
#define BOARD_IMAGE_NAME        "ups-adaptor-reva"
/* Rev A: see docs/hardware.md pin assignment table. */
#define BOARD_PIN_VBUS_EN       GPIO_NUM_4   /* AP2171W EN, active high        */
/* Rev A uses an AP2171W: a SOT-23-5 load switch fits EN plus exactly one of
 * ILIM or FLAG, and this part chose FLAG. So fault reporting is back and the
 * current limit is fixed by the part rather than set by a resistor.
 * See docs/hardware-schematic.md section 1. */
#define BOARD_PIN_VBUS_FAULT    GPIO_NUM_5   /* AP2171W FLG, open drain, active low */
#define BOARD_PIN_LED_STATUS    GPIO_NUM_48  /* green, plain LED, 1k series    */
#define BOARD_PIN_LED_FAULT     GPIO_NUM_47  /* red, plain LED, 1k series      */
#define BOARD_PIN_I2C_SDA       GPIO_NUM_8
#define BOARD_PIN_I2C_SCL       GPIO_NUM_9
#define BOARD_PIN_FACTORY_BTN   GPIO_NUM_0   /* BOOT button, doubles as reset  */
#define BOARD_HAS_VBUS_SWITCH   1
#define BOARD_HAS_VBUS_FAULT    1
#define BOARD_HAS_STATUS_LEDS   1
/* The expansion header J5, pins 4 to 7: the four Outputs (components/outputs).
 * Same pins on Rev A and Rev B. */
#define BOARD_OUT_PINS          { GPIO_NUM_10, GPIO_NUM_11, GPIO_NUM_12, GPIO_NUM_13 }
#define BOARD_OUT_HEADER_PIN0   4            /* J5 pin of the first output */
#define BOARD_HAS_OUTPUTS       1
/* A display on plain Rev A only with a VCC-first module; Kconfig hides every
 * other way, and this catches an edit to it. */
#if defined(CONFIG_UPSA_HAVE_OLED) && !defined(CONFIG_UPSA_REVA_OLED_VCC_FIRST)
#error "No OLED on plain Rev A except a VCC-first module: J3 powers a standard one backwards (use the reva-oled board target)"
#endif

#elif defined(CONFIG_UPSA_BOARD_REVA_OLED)

#define BOARD_NAME              "My UPS Pal Rev A (OLED)"
/* Same PCB and pin map as plain Rev A -- a second firmware IDENTITY, not a
 * second board. That is what makes it safe to hand to someone else: the OTA
 * client's own-board check keeps a plain Rev A board from ever being offered
 * a build that assumes a VCC-first display is fitted, and keeps a board
 * already running this build from being offered a plain Rev A release that
 * would leave its screen dark without saying why. */
#define BOARD_OTA_TARGET        "reva-oled"
#define BOARD_IMAGE_NAME        "ups-adaptor-reva-oled"
#define BOARD_PIN_VBUS_EN       GPIO_NUM_4   /* AP2171W EN, active high        */
#define BOARD_PIN_VBUS_FAULT    GPIO_NUM_5   /* AP2171W FLG, open drain, active low */
#define BOARD_PIN_LED_STATUS    GPIO_NUM_48  /* green, plain LED, 1k series    */
#define BOARD_PIN_LED_FAULT     GPIO_NUM_47  /* red, plain LED, 1k series      */
#define BOARD_PIN_I2C_SDA       GPIO_NUM_8
#define BOARD_PIN_I2C_SCL       GPIO_NUM_9
#define BOARD_PIN_FACTORY_BTN   GPIO_NUM_0   /* BOOT button, doubles as reset  */
#define BOARD_HAS_VBUS_SWITCH   1
#define BOARD_HAS_VBUS_FAULT    1
#define BOARD_HAS_STATUS_LEDS   1
/* The expansion header J5, pins 4 to 7: the four Outputs (components/outputs).
 * Same pins on Rev A and Rev B. */
#define BOARD_OUT_PINS          { GPIO_NUM_10, GPIO_NUM_11, GPIO_NUM_12, GPIO_NUM_13 }
#define BOARD_OUT_HEADER_PIN0   4            /* J5 pin of the first output */
#define BOARD_HAS_OUTPUTS       1
/* This target exists FOR a VCC-first module: Kconfig ties the two together
 * (UPSA_BOARD_REVA_OLED selects UPSA_REVA_OLED_VCC_FIRST), so this catches an
 * edit that lets them drift apart rather than a module that was never fitted. */
#if !defined(CONFIG_UPSA_REVA_OLED_VCC_FIRST)
#error "UPSA_BOARD_REVA_OLED without UPSA_REVA_OLED_VCC_FIRST: Kconfig should have set both together"
#endif

#elif defined(CONFIG_UPSA_BOARD_REV_B)

#define BOARD_NAME              "My UPS Pal Rev B"
/* Picks the OTA asset: ups-adaptor-revb.bin. A Rev A board must never take a
 * Rev B image -- its N4 has a quarter of the flash the 16 MB partition table
 * describes -- and the image-name check below is what guarantees that. */
#define BOARD_OTA_TARGET        "revb"
#define BOARD_IMAGE_NAME        "ups-adaptor-revb"
/* Rev B keeps Rev A's pin map. The N16R8's octal PSRAM takes GPIO35-37, which
 * Rev A never used; D3/D4 moved on the board, not in the netlist. */
#define BOARD_PIN_VBUS_EN       GPIO_NUM_4   /* AP2171W EN, active high        */
#define BOARD_PIN_VBUS_FAULT    GPIO_NUM_5   /* AP2171W FLG, open drain, active low */
#define BOARD_PIN_LED_STATUS    GPIO_NUM_48  /* yellow, plain LED, 1k series   */
#define BOARD_PIN_LED_FAULT     GPIO_NUM_47  /* red, plain LED, 1k series      */
#define BOARD_PIN_I2C_SDA       GPIO_NUM_8
#define BOARD_PIN_I2C_SCL       GPIO_NUM_9
#define BOARD_PIN_FACTORY_BTN   GPIO_NUM_0   /* BOOT button, doubles as reset  */
#define BOARD_HAS_VBUS_SWITCH   1
#define BOARD_HAS_VBUS_FAULT    1
#define BOARD_HAS_STATUS_LEDS   1
/* The expansion header J5, pins 4 to 7: the four Outputs (components/outputs).
 * Same pins on Rev A and Rev B. */
#define BOARD_OUT_PINS          { GPIO_NUM_10, GPIO_NUM_11, GPIO_NUM_12, GPIO_NUM_13 }
#define BOARD_OUT_HEADER_PIN0   4            /* J5 pin of the first output */
#define BOARD_HAS_OUTPUTS       1
/* The Rev B build is only right with sdkconfig.defaults.revb loaded. Without
 * it the image is laid out for 4 MB and no PSRAM: it would boot, and never see
 * the flash or memory Rev B exists for. */
#if !defined(CONFIG_ESPTOOLPY_FLASHSIZE_16MB) || !defined(CONFIG_SPIRAM_MODE_OCT)
#error "Rev B needs sdkconfig.defaults.revb: 16 MB flash and octal PSRAM (see that file)"
#endif

#elif defined(CONFIG_UPSA_BOARD_DEV_S3) || defined(CONFIG_UPSA_BOARD_DEV_S3_PSRAM)

/* A generic ESP32-S3 board, flashed by its owner. Nothing here is known about
 * it except what every S3 has: the native USB pins (GPIO19/20, owned by
 * usb_host) and the BOOT button on GPIO0. So no load switch, no FLAG line, no
 * LEDs and no display. Without the switch, recovery of a wedged UPS falls back
 * to closing and re-enumerating it (ups_hid's do_recover), which is the path a
 * self-powered UPS takes on Rev A anyway.
 *
 * Its own OTA target and image name, so it is never offered a Rev A or Rev B
 * image: none is published for it, and the image-name check refuses one if it
 * ever were. The check-in reports BOARD_IMAGE_NAME, which is how the project
 * counts these boards. */
#if defined(CONFIG_UPSA_BOARD_DEV_S3_PSRAM)
#define BOARD_NAME              "ESP32-S3 dev board (PSRAM)"
#define BOARD_OTA_TARGET        "dev-s3-psram"
#define BOARD_IMAGE_NAME        "ups-adaptor-dev-s3-psram"
/* Rev B's module (N16R8) and memory settings: sdkconfig.defaults.revb then
 * sdkconfig.defaults.dev-s3-psram. Without them the image is laid out for 4 MB
 * and no PSRAM, and the Rev B features it was built for are missing. */
#if !defined(CONFIG_ESPTOOLPY_FLASHSIZE_16MB) || !defined(CONFIG_SPIRAM_MODE_OCT)
#error "The PSRAM dev board needs sdkconfig.defaults.revb then sdkconfig.defaults.dev-s3-psram: 16 MB flash and octal PSRAM"
#endif
#else
#define BOARD_NAME              "ESP32-S3 dev board"
#define BOARD_OTA_TARGET        "dev-s3"
#define BOARD_IMAGE_NAME        "ups-adaptor-dev-s3"
#endif
#define BOARD_PIN_VBUS_EN       GPIO_NUM_NC  /* no load switch: VBUS is wired */
#define BOARD_PIN_VBUS_FAULT    GPIO_NUM_NC
#define BOARD_PIN_LED_STATUS    GPIO_NUM_NC  /* many have an RGB LED; not driven */
#define BOARD_PIN_LED_FAULT     GPIO_NUM_NC
#define BOARD_PIN_I2C_SDA       GPIO_NUM_8   /* unused: no display on this target */
#define BOARD_PIN_I2C_SCL       GPIO_NUM_9
#define BOARD_PIN_FACTORY_BTN   GPIO_NUM_0   /* BOOT button, as on every S3 board */
#define BOARD_HAS_VBUS_SWITCH   0
#define BOARD_HAS_VBUS_FAULT    0
#define BOARD_HAS_STATUS_LEDS   0
/* No Outputs: nothing is known about what a dev board's pins are wired to. */
#define BOARD_HAS_OUTPUTS       0

#elif defined(CONFIG_UPSA_BOARD_WS_P4_ETH)

/* Waveshare ESP32-P4-ETH, and the ESP32-P4-POE-ETH, which is the same PCB with
 * a PoE module fitted. Pins from Waveshare's schematic (Rev1.1, 2025-08-12).
 * ESP32-P4 with 32 MB PSRAM in the package, 32 MB flash, IP101GRI PHY, no
 * radio. The UPS goes on J3, the 4-pin MX1.25 connector: 5 V, D-, D+, GND,
 * wired to the P4's high-speed OTG port. J3's 5 V is the board's own 5 V rail,
 * with no switch and no fault line, so a wedged UPS is recovered by
 * re-enumeration only, as on the S3 dev boards.
 *
 * Build from source only, like the S3 dev boards: its own OTA target and
 * image name, and none is published. */
#define BOARD_NAME              "Waveshare ESP32-P4-ETH"
#define BOARD_OTA_TARGET        "ws-p4-eth"
#define BOARD_IMAGE_NAME        "ups-adaptor-ws-p4-eth"
#define BOARD_PIN_VBUS_EN       GPIO_NUM_NC  /* no load switch: VBUS is wired */
#define BOARD_PIN_VBUS_FAULT    GPIO_NUM_NC
#define BOARD_PIN_LED_STATUS    GPIO_NUM_NC  /* only a power LED, hardwired */
#define BOARD_PIN_LED_FAULT     GPIO_NUM_NC
#define BOARD_PIN_I2C_SDA       GPIO_NUM_7   /* unused: no display on this target */
#define BOARD_PIN_I2C_SCL       GPIO_NUM_8
/* BOOT is on GPIO35, which is also RMII TXD1. Once Ethernet runs the pin
 * carries transmit data, which would read as presses, and five of those are a
 * factory reset. So this board has no button as far as the firmware is
 * concerned; "factory-reset" on the serial console does its job (main.c). */
#define BOARD_PIN_FACTORY_BTN   GPIO_NUM_NC
#define BOARD_HAS_FACTORY_BTN   0
#define BOARD_HAS_VBUS_SWITCH   0
#define BOARD_HAS_VBUS_FAULT    0
#define BOARD_HAS_STATUS_LEDS   0
#define BOARD_HAS_OUTPUTS       0
/* The PHY, for netmgr_eth.c. The RMII data pins are ESP-IDF's P4 defaults, as
 * wired here: TX_EN 49, TXD0 34, TXD1 35, CRS_DV 28, RXD0 29, RXD1 30. */
#define BOARD_ETH_PIN_MDC       GPIO_NUM_31
#define BOARD_ETH_PIN_MDIO      GPIO_NUM_52
#define BOARD_ETH_PIN_RESET     GPIO_NUM_51
#define BOARD_ETH_PIN_REFCLK    GPIO_NUM_50  /* 50 MHz, from the PHY */
#define BOARD_ETH_PHY_ADDR      1            /* AD0 pulled up, AD3 down */
#if !defined(CONFIG_ESPTOOLPY_FLASHSIZE_16MB) || !defined(CONFIG_SPIRAM_MODE_HEX)
#error "The Waveshare P4 board needs sdkconfig.defaults.revb then sdkconfig.defaults.ws-p4-eth (see that file)"
#endif

#else
#error "No target board selected. Run idf.py menuconfig -> My UPS Pal board."
#endif

#if defined(CONFIG_UPSA_REVA_OLED_VCC_FIRST)
/* J3 pin 3 is the board's SDA net (GPIO8) and pin 4 its SCL (GPIO9); a
 * VCC-first module puts SCL on pin 3 and SDA on pin 4. The board's nets are
 * unchanged -- BOARD_PIN_I2C_* still describe them -- only the display swaps. */
#define BOARD_OLED_SDA          BOARD_PIN_I2C_SCL
#define BOARD_OLED_SCL          BOARD_PIN_I2C_SDA
#endif

/* The pins the DISPLAY uses for SDA and SCL. The board's own I2C nets, unless
 * a board block above says the module in its socket crosses them. */
#ifndef BOARD_OLED_SDA
#define BOARD_OLED_SDA          BOARD_PIN_I2C_SDA
#define BOARD_OLED_SCL          BOARD_PIN_I2C_SCL
#endif

/* A button the firmware can read while it runs. Every board but one: there
 * the BOOT pin belongs to Ethernet. */
#ifndef BOARD_HAS_FACTORY_BTN
#define BOARD_HAS_FACTORY_BTN   1
#endif

/* The MAC that names this board in the fleet heartbeat and on the status page:
 * the Wi-Fi station's where there is a radio, the Ethernet MAC where there is
 * not (a P4 has no Wi-Fi MAC to read). */
#ifdef CONFIG_UPSA_NET_ETHERNET
#define BOARD_ID_MAC_TYPE       ESP_MAC_ETH
#else
#define BOARD_ID_MAC_TYPE       ESP_MAC_WIFI_STA
#endif

/* Bring up board-owned GPIO. Call once, first, from app_main. */
esp_err_t board_init(void);

/* NULL, or a sentence saying this firmware was built for another board
 * (board_check.h): shown on the page and in NUT's ups.alarm. */
const char *board_wrong_firmware(void);

/* Assert or deassert VBUS on the USB-A host port.
 * Returns ESP_ERR_NOT_SUPPORTED on boards without a load switch, so callers
 * can log-and-continue rather than treating it as fatal. */
esp_err_t board_vbus_set(bool on);

/* Drop VBUS for CONFIG_UPSA_VBUS_CYCLE_MS, then restore it. Blocks.
 * This is the recovery path for a wedged UPS USB interface. */
esp_err_t board_vbus_cycle(void);

/* True if the load switch is reporting an overcurrent or thermal fault.
 * Always false where the board has no FLAG line. */
bool board_vbus_fault(void);

/* True while the factory-reset button is held (active low). Always false where
 * the board has none (BOARD_HAS_FACTORY_BTN). */
bool board_factory_button_pressed(void);

/* Coarse device state, shown on two plain LEDs.
 *
 * Semantic rather than per-pin: Rev A has a green and a red LED, a later board
 * may not, and callers should not know or care. Deliberately coarse -- the OLED
 * and web UI carry anything that needs detail.
 *
 * THE OLED MUST SHOW EVERY STATE HERE. On Rev A the display module sits
 * directly over both LEDs, so with it fitted the LEDs cannot be seen and the
 * screen is the only local indicator. display.c renders board_status_get()
 * through a switch with no default, so a state added here and not there is a
 * -Wswitch error, and tools/test/test_display_parity.py checks the same thing
 * without a build. */
typedef enum {
    BOARD_STATUS_BOOTING,       /* green solid                    */
    BOARD_STATUS_PROVISIONING,  /* green fast blink: setup AP up  */
    BOARD_STATUS_CONNECTING,    /* green slow blink               */
    BOARD_STATUS_ONLINE,        /* green solid, red off           */
    BOARD_STATUS_NO_UPS,        /* green solid, red slow blink    */
    BOARD_STATUS_FAULT,         /* red solid: VBUS fault          */
} board_status_t;

void board_status_set(board_status_t state);

/* The state last set, for the OLED to mirror what the LEDs are showing. */
board_status_t board_status_get(void);

#endif /* UPSA_BOARD_H */
