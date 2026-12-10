#pragma once

#include <stdbool.h>

#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#endif

/*
 * Peripherals that depend on the board picked in menuconfig (Clock hardware >
 * Board). On the ESP32-S3 DevKitC-1 the HUB75 panel uses GPIO 4-7 and 9-13,
 * the pins of the ETH board's SD card and W5500, so a DevKitC build has
 * neither. Without sdkconfig.h (host tests) this is the ETH board.
 */
static inline bool clock_board_has_ethernet(void)
{
#if defined(CONFIG_LED_PANEL_BOARD_DEVKITC)
    return false;
#else
    return true;
#endif
}

static inline bool clock_board_has_sd_card(void)
{
#if defined(CONFIG_LED_PANEL_BOARD_DEVKITC)
    return false;
#else
    return true;
#endif
}
