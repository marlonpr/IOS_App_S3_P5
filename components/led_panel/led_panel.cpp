#include <string.h>
#include "sdkconfig.h" /* CONFIG_LED_PANEL_* (Kconfig.projbuild) */

/* Board checks for the "Clock hardware" menu (Kconfig.projbuild). */
#if defined(CONFIG_LED_PANEL_BOARD_ETH) && \
    (defined(CONFIG_SPIRAM) || defined(CONFIG_ESPTOOLPY_OCT_FLASH))
#error "Waveshare ESP32-S3-ETH, original wiring: R1-G2 are on GPIO 33-37, which the ESP32-S3R8's octal PSRAM uses (quad mode doesn't run that chip). Turn PSRAM off (FM6126A panel), or rewire and select the board \"HUB75 rewired for PSRAM\"."
#endif
#if defined(CONFIG_LED_PANEL_BOARD_ETH_PSRAM) && defined(CONFIG_ESP_CONSOLE_UART)
#error "Waveshare ESP32-S3-ETH, rewired: R1/G1 are on GPIO 44/43 (UART0). Set Component config > ESP-STDIO > Channel for console output to USB Serial/JTAG Controller."
#endif
#if defined(CONFIG_LED_PANEL_BOARD_ETH_PSRAM) && defined(CONFIG_SPIRAM) && \
    !defined(CONFIG_SPIRAM_MODE_OCT)
#error "Waveshare ESP32-S3-ETH: the ESP32-S3R8 has octal PSRAM. Set Component config > ESP PSRAM > SPI RAM config > Mode to Octal Mode PSRAM."
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "led_panel.h"

#include "font6x9.h"
#include "font5x7.h"
#include "font5x5.h"
#include "font10x15.h"
#include "font2x9.h"
#include "font3x5.h"


Hub75Config make_config()
{
    Hub75Config config{};

    // Panel type: "LED panel" menu in menuconfig (Kconfig.projbuild).
#if defined(CONFIG_LED_PANEL_ICND2153_P5_64X32)
    // P5 64x32: ICND2153 column drivers + ICND2018 row switches.
    config.panel_width  = 64;
    config.panel_height = 32;
    config.scan_wiring  = Hub75ScanWiring::ICND2153_ICND2018_P5_64X32;
    config.shift_driver = Hub75ShiftDriver::ICND2153;
#elif defined(CONFIG_LED_PANEL_ICND2153_P3_80X40)
    // P3 80x40: ICND2153 column drivers + HX6158H row driver. The clock
    // layout is 64x32, so it uses the top-left 64x32 of this panel.
    config.panel_width  = 80;
    config.panel_height = 40;
    config.scan_wiring  = Hub75ScanWiring::ICND2153_HX6158H_1_20;
    config.shift_driver = Hub75ShiftDriver::ICND2153;
#else
    // 64x32 FM6126A panel, 1/8 scan.
    config.panel_width  = 64;
    config.panel_height = 32;
    config.scan_wiring  = Hub75ScanWiring::SCAN_1_8_32PX_FULL;
    config.shift_driver = Hub75ShiftDriver::FM6126A;
#endif
	
    config.double_buffer = true;   // required by the ICND2153 backend
	
	// N×M grid — virtual display
	config.layout_rows  = 1;
	config.layout_cols  = 1;

	config.layout = Hub75PanelLayout::HORIZONTAL;	
	
	config.min_refresh_rate = 200;


    // Board: "Clock hardware" menu in menuconfig (Kconfig.projbuild).
#if defined(CONFIG_LED_PANEL_BOARD_DEVKITC)
    // ESP32-S3 DevKitC-1. GPIO 4-7 and 9-13 are the SD card and W5500 pins
    // of the ETH board, so this build has neither (clock_board.h).
    // Upper RGB
    config.pins.r1 = 4;
    config.pins.g1 = 5;
    config.pins.b1 = 6;

    // Lower RGB
    config.pins.r2 = 7;
    config.pins.g2 = 15;
    config.pins.b2 = 16;

    // Address
    config.pins.a = 11;
    config.pins.b = 12;
    config.pins.c = 13;

    // Control
    config.pins.lat = 9;
    config.pins.oe  = 10;
    config.pins.clk = 8;
#elif defined(CONFIG_LED_PANEL_BOARD_ETH_PSRAM)
    // Waveshare ESP32-S3-ETH with R1-G2 moved off GPIO 33-37 (the octal
    // PSRAM bus). GPIO 44/43 are UART0, so the console is on USB Serial/JTAG.
    // G2 takes GPIO42 from the DOWN button, which moves to GPIO0, the BOOT
    // button pin (main.cpp). GPIO3 and GPIO46 are strapping pins that the
    // backend drives only after boot.
    // Upper RGB
    config.pins.r1 = 44;
    config.pins.g1 = 43;
    config.pins.b1 = 3;

    // Lower RGB
    config.pins.r2 = 46;
    config.pins.g2 = 42;
    config.pins.b2 = 38;

    // Address
    config.pins.a = 1;
    config.pins.b = 2;
    config.pins.c = 15;

    // Control
    config.pins.lat = 16;
    config.pins.oe  = 21;
    config.pins.clk = 47;
#else
    // Waveshare ESP32-S3-ETH, original wiring (PSRAM off).
    // Upper RGB
    config.pins.r1 = 33;
    config.pins.g1 = 34;
    config.pins.b1 = 35;

    // Lower RGB
    config.pins.r2 = 36;
    config.pins.g2 = 37;
    config.pins.b2 = 38;

    // Address
    config.pins.a = 1;
    config.pins.b = 2;
    config.pins.c = 15;

    // Control
    config.pins.lat = 16;
    config.pins.oe  = 21;
    config.pins.clk = 47;
#endif
    config.pins.d = -1;
    config.pins.e = -1;

    return config;
}

int draw_char(Hub75Driver& drv,
              int x, int y,
              char ch,
              uint8_t r, uint8_t g, uint8_t b,
              bool bg_enable,
              uint8_t bg_r,
              uint8_t bg_g,
              uint8_t bg_b)
{
    if (ch < FONT6x9_FIRST || ch > FONT6x9_LAST) {
        ch = '?';
    }

    const uint16_t* glyph = FONT6x9[ch - FONT6x9_FIRST]; // adjust size for different font 8, 16 or 32

    for (int col = 0; col < FONT6x9_CHAR_W; col++) {
        uint16_t bits = glyph[col];						// adjust size for different font 8, 16 or 32

        for (int row = 0; row < FONT6x9_CHAR_H; row++) {
            if (bits & (1U << row)) {   					// adjust size for different font,16 use if (bits & (1U << row)) {,  if uint32 use 		if (bits & (1UL << row)) {
                drv.set_pixel(x + col, y + row, r, g, b);
            } else if (bg_enable) {
                drv.set_pixel(x + col, y + row, bg_r, bg_g, bg_b);
            }
        }
    }

    if (bg_enable) {
        for (int row = 0; row < FONT6x9_CHAR_H; row++) {
            drv.set_pixel(x + FONT6x9_CHAR_W, y + row, bg_r, bg_g, bg_b);
        }
    }

    return FONT6x9_CHAR_W + FONT6x9_SPACING;
}

int draw_string(Hub75Driver& drv,
                int x, int y,
                const char* str,
                uint8_t r, uint8_t g, uint8_t b,
                bool bg_enable,
                uint8_t bg_r,
                uint8_t bg_g,
                uint8_t bg_b)
{
    if (!str) {
        return x;
    }

    while (*str) {
        x += draw_char(drv,
                       x,
                       y,
                       *str++,
                       r,
                       g,
                       b,
                       bg_enable,
                       bg_r,
                       bg_g,
                       bg_b);
    }

    return x;
}

// ======================================================
// Scroll text
// ======================================================

typedef struct {
    char text[96];
    float x;
    int y;
    uint8_t r;
    uint8_t g;
    uint8_t b;
    bool active;
    TickType_t last_tick;
    int speed_px_per_sec;
} scroll_state_t;

static scroll_state_t scroll_state = {};

static int text_pixel_width(const char *text)
{
    if (!text) {
        return 0;
    }

    int len = strlen(text);

    if (len <= 0) {
        return 0;
    }

    return len * (FONT6x9_CHAR_W + FONT6x9_SPACING);  // adjust size for different font
}

void scroll_start(const char *text,
                  int y,
                  uint8_t r,
                  uint8_t g,
                  uint8_t b,
                  int speed_px_per_sec)
{
    if (!text) {
        return;
    }

    strncpy(scroll_state.text, text, sizeof(scroll_state.text) - 1);
    scroll_state.text[sizeof(scroll_state.text) - 1] = '\0';

    scroll_state.x = 64.0f;   // Start from right side of 64x32 panel
    scroll_state.y = y;

    scroll_state.r = r;
    scroll_state.g = g;
    scroll_state.b = b;

    scroll_state.speed_px_per_sec = speed_px_per_sec;
    scroll_state.last_tick = xTaskGetTickCount();
    scroll_state.active = true;
}

void scroll_stop(void)
{
    scroll_state.active = false;
}

bool scroll_is_active(void)
{
    return scroll_state.active;
}

void scroll_update(Hub75Driver& drv)
{
    if (!scroll_state.active) {
        return;
    }

    TickType_t now = xTaskGetTickCount();
    TickType_t elapsed_ticks = now - scroll_state.last_tick;

    float dt = (float)elapsed_ticks / (float)configTICK_RATE_HZ;

    scroll_state.last_tick = now;

    scroll_state.x -= scroll_state.speed_px_per_sec * dt;

    draw_string(drv,
                (int)scroll_state.x,
                scroll_state.y,
                scroll_state.text,
                scroll_state.r,
                scroll_state.g,
                scroll_state.b);

    int width = text_pixel_width(scroll_state.text);

    if (scroll_state.x < -width) {
        scroll_state.active = false;
    }
}







void scroll_start_if_needed(const char *text,
                            int y,
                            uint8_t r,
                            uint8_t g,
                            uint8_t b,
                            int speed_px_per_sec)
{
    if (!text) {
        return;
    }

    bool different_text = strcmp(scroll_state.text, text) != 0;
    bool different_y = scroll_state.y != y;
    bool different_color =
        scroll_state.r != r ||
        scroll_state.g != g ||
        scroll_state.b != b;

    bool different_speed = scroll_state.speed_px_per_sec != speed_px_per_sec;

    if (!scroll_state.active ||
        different_text ||
        different_y ||
        different_color ||
        different_speed) {
        scroll_start(text, y, r, g, b, speed_px_per_sec);
    }
}


// ======================================================
// =========================FONT5x7==============================
// ======================================================


int draw_char_5x7(Hub75Driver& drv,
              int x, int y,
              char ch,
              uint8_t r, uint8_t g, uint8_t b,
              bool bg_enable,
              uint8_t bg_r,
              uint8_t bg_g,
              uint8_t bg_b)
{
    if (ch < FONT5x7_FIRST || ch > FONT5x7_LAST) { 					// adjust size for different font
        ch = '?';
    }

    const uint8_t* glyph = FONT5x7[ch - FONT5x7_FIRST]; 			// adjust size for different font 8, 16 or 32

    for (int col = 0; col < FONT5x7_CHAR_W; col++) {				// adjust size for different font
        uint8_t bits = glyph[col];									// adjust size for different font 8, 16 or 32

        for (int row = 0; row < FONT5x7_CHAR_H; row++) {			// adjust size for different font
            if (bits & (1 << row)) {								// adjust size for different font,for 8 use if (bits & (1 << row)) { , 16 use if (bits & (1U << row)) {,  if uint32 use 		if (bits & (1UL << row)) {
                drv.set_pixel(x + col, y + row, r, g, b);
            } else if (bg_enable) {
                drv.set_pixel(x + col, y + row, bg_r, bg_g, bg_b);
            }
        }
    }

    if (bg_enable) {
        for (int row = 0; row < FONT5x7_CHAR_H; row++) {				// adjust size for different font
            drv.set_pixel(x + FONT5x7_CHAR_W, y + row, bg_r, bg_g, bg_b);	// adjust size for different font
        }
    }

    return FONT5x7_CHAR_W + FONT5x7_SPACING;								// adjust size for different font
	
	
						// !! Also modify draw string and for different scrolling modify ->  text_width return len * (FONT6x9_CHAR_W + FONT6x9_SPACING);  !! 		================
}

int draw_string_5x7(Hub75Driver& drv,
                int x, int y,
                const char* str,
                uint8_t r, uint8_t g, uint8_t b,
                bool bg_enable,
                uint8_t bg_r,
                uint8_t bg_g,
                uint8_t bg_b)
{
    if (!str) {
        return x;
    }

    while (*str) {
        x += draw_char_5x7(drv,  		// adjust size for different font
                       x,
                       y,
                       *str++,
                       r,
                       g,
                       b,
                       bg_enable,
                       bg_r,
                       bg_g,
                       bg_b);
    }

    return x;
}


// ======================================================
// =========================FONT5X5==============================
// ======================================================


int draw_char_5x5(Hub75Driver& drv,
              int x, int y,
              char ch,
              uint8_t r, uint8_t g, uint8_t b,
              bool bg_enable,
              uint8_t bg_r,
              uint8_t bg_g,
              uint8_t bg_b)
{
    if (ch < FONT5x5_FIRST || ch > FONT5x5_LAST) { 					// adjust size for different font
        ch = '?';
    }

    const uint8_t* glyph = FONT5x5[ch - FONT5x5_FIRST]; 			// adjust size for different font 8, 16 or 32

    for (int col = 0; col < FONT5x5_CHAR_W; col++) {				// adjust size for different font
        uint8_t bits = glyph[col];									// adjust size for different font 8, 16 or 32

        for (int row = 0; row < FONT5x5_CHAR_H; row++) {			// adjust size for different font
            if (bits & (1 << row)) {								// adjust size for different font,for 8 use if (bits & (1 << row)) { , 16 use if (bits & (1U << row)) {,  if uint32 use 		if (bits & (1UL << row)) {
                drv.set_pixel(x + col, y + row, r, g, b);
            } else if (bg_enable) {
                drv.set_pixel(x + col, y + row, bg_r, bg_g, bg_b);
            }
        }
    }

    if (bg_enable) {
        for (int row = 0; row < FONT5x5_CHAR_H; row++) {				// adjust size for different font
            drv.set_pixel(x + FONT5x5_CHAR_W, y + row, bg_r, bg_g, bg_b);	// adjust size for different font
        }
    }

    return FONT5x5_CHAR_W + FONT5x5_SPACING;								// adjust size for different font
	
	
						// !! Also modify draw string and for different scrolling modify ->  text_width return len * (FONT6x9_CHAR_W + FONT6x9_SPACING);  !! 		================
}

int draw_string_5x5(Hub75Driver& drv,
                int x, int y,
                const char* str,
                uint8_t r, uint8_t g, uint8_t b,
                bool bg_enable,
                uint8_t bg_r,
                uint8_t bg_g,
                uint8_t bg_b)
{
    if (!str) {
        return x;
    }

    while (*str) {
        x += draw_char_5x5(drv,
                       x,
                       y,
                       *str++,
                       r,
                       g,
                       b,
                       bg_enable,
                       bg_r,
                       bg_g,
                       bg_b);
    }

    return x;
}

// ======================================================
// =========================FONT10X15==============================
// ======================================================

int draw_char_10x15(Hub75Driver& drv,
              int x, int y,
              char ch,
              uint8_t r, uint8_t g, uint8_t b,
              bool bg_enable,
              uint8_t bg_r,
              uint8_t bg_g,
              uint8_t bg_b)
{
    if (ch < FONT10x15_FIRST || ch > FONT10x15_LAST) { 					// adjust size for different font
        ch = '?';
    }

    const uint16_t* glyph = FONT10x15[ch - FONT10x15_FIRST]; 			// adjust size for different font 8, 16 or 32

    for (int col = 0; col < FONT10x15_CHAR_W; col++) {				// adjust size for different font
        uint16_t bits = glyph[col];									// adjust size for different font 8, 16 or 32

        for (int row = 0; row < FONT10x15_CHAR_H; row++) {			// adjust size for different font
            if (bits & (1U << row)) {								// adjust size for different font,for 8 use if (bits & (1 << row)) { , 16 use if (bits & (1U << row)) {,  if uint32 use 		if (bits & (1UL << row)) {
                drv.set_pixel(x + col, y + row, r, g, b);
            } else if (bg_enable) {
                drv.set_pixel(x + col, y + row, bg_r, bg_g, bg_b);
            }
        }
    }

    if (bg_enable) {
        for (int row = 0; row < FONT10x15_CHAR_H; row++) {				// adjust size for different font
            drv.set_pixel(x + FONT10x15_CHAR_W, y + row, bg_r, bg_g, bg_b);	// adjust size for different font
        }
    }

    return FONT10x15_CHAR_W + FONT10x15_SPACING;								// adjust size for different font
	
	
						// !! Also modify draw string and for different scrolling modify ->  text_width return len * (FONT6x9_CHAR_W + FONT6x9_SPACING);  !! 		================
}



int draw_string_10x15(Hub75Driver& drv,
                int x, int y,
                const char* str,
                uint8_t r, uint8_t g, uint8_t b,
                bool bg_enable,
                uint8_t bg_r,
                uint8_t bg_g,
                uint8_t bg_b)
{
    if (!str) {
        return x;
    }

    while (*str) {
        x += draw_char_10x15(drv,
                       x,
                       y,
                       *str++,
                       r,
                       g,
                       b,
                       bg_enable,
                       bg_r,
                       bg_g,
                       bg_b);
    }

    return x;
}

// ======================================================
// =========================FONT2X9==============================
// ======================================================

int draw_char_2x9(Hub75Driver& drv,
              int x, int y,
              char ch,
              uint8_t r, uint8_t g, uint8_t b,
              bool bg_enable,
              uint8_t bg_r,
              uint8_t bg_g,
              uint8_t bg_b)
{
    if (ch < FONT2x9_FIRST || ch > FONT2x9_LAST) { 					// adjust size for different font
        ch = '?';
    }

    const uint16_t* glyph = FONT2x9[ch - FONT2x9_FIRST]; 			// adjust size for different font 8, 16 or 32

    for (int col = 0; col < FONT2x9_CHAR_W; col++) {				// adjust size for different font
        uint16_t bits = glyph[col];									// adjust size for different font 8, 16 or 32

        for (int row = 0; row < FONT2x9_CHAR_H; row++) {			// adjust size for different font
            if (bits & (1U << row)) {								// adjust size for different font,for 8 use if (bits & (1 << row)) { , 16 use if (bits & (1U << row)) {,  if uint32 use 		if (bits & (1UL << row)) {
                drv.set_pixel(x + col, y + row, r, g, b);
            } else if (bg_enable) {
                drv.set_pixel(x + col, y + row, bg_r, bg_g, bg_b);
            }
        }
    }

    if (bg_enable) {
        for (int row = 0; row < FONT2x9_CHAR_H; row++) {				// adjust size for different font
            drv.set_pixel(x + FONT2x9_CHAR_W, y + row, bg_r, bg_g, bg_b);	// adjust size for different font
        }
    }

    return FONT2x9_CHAR_W + FONT2x9_SPACING;								// adjust size for different font
	
	
						// !! Also modify draw string and for different scrolling modify ->  text_width return len * (FONT6x9_CHAR_W + FONT6x9_SPACING);  !! 		================
}



int draw_string_2x9(Hub75Driver& drv,
                int x, int y,
                const char* str,
                uint8_t r, uint8_t g, uint8_t b,
                bool bg_enable,
                uint8_t bg_r,
                uint8_t bg_g,
                uint8_t bg_b)
{
    if (!str) {
        return x;
    }

    while (*str) {
        x += draw_char_2x9(drv,
                       x,
                       y,
                       *str++,
                       r,
                       g,
                       b,
                       bg_enable,
                       bg_r,
                       bg_g,
                       bg_b);
    }

    return x;
}


// ======================================================
// =========================FONT3X5==============================
// ======================================================

int draw_char_3x5(Hub75Driver& drv,
              int x, int y,
              char ch,
              uint8_t r, uint8_t g, uint8_t b,
              bool bg_enable,
              uint8_t bg_r,
              uint8_t bg_g,
              uint8_t bg_b)
{
    if (ch < FONT3x5_FIRST || ch > FONT3x5_LAST) { 					// adjust size for different font
        ch = '?';
    }

    const uint8_t* glyph = FONT3x5[ch - FONT3x5_FIRST]; 			// adjust size for different font 8, 16 or 32

    for (int col = 0; col < FONT3x5_CHAR_W; col++) {				// adjust size for different font
        uint8_t bits = glyph[col];									// adjust size for different font 8, 16 or 32

        for (int row = 0; row < FONT3x5_CHAR_H; row++) {			// adjust size for different font
            if (bits & (1 << row)) {								// adjust size for different font,for 8 use if (bits & (1 << row)) { , 16 use if (bits & (1U << row)) {,  if uint32 use 		if (bits & (1UL << row)) {
                drv.set_pixel(x + col, y + row, r, g, b);
            } else if (bg_enable) {
                drv.set_pixel(x + col, y + row, bg_r, bg_g, bg_b);
            }
        }
    }

    if (bg_enable) {
        for (int row = 0; row < FONT3x5_CHAR_H; row++) {				// adjust size for different font
            drv.set_pixel(x + FONT3x5_CHAR_W, y + row, bg_r, bg_g, bg_b);	// adjust size for different font
        }
    }

    return FONT3x5_CHAR_W + FONT3x5_SPACING;								// adjust size for different font
	
	
						// !! Also modify draw string and for different scrolling modify ->  text_width return len * (FONT6x9_CHAR_W + FONT6x9_SPACING);  !! 		================
}

int draw_string_3x5(Hub75Driver& drv,
                int x, int y,
                const char* str,
                uint8_t r, uint8_t g, uint8_t b,
                bool bg_enable,
                uint8_t bg_r,
                uint8_t bg_g,
                uint8_t bg_b)
{
    if (!str) {
        return x;
    }

    while (*str) {
        x += draw_char_3x5(drv,
                       x,
                       y,
                       *str++,
                       r,
                       g,
                       b,
                       bg_enable,
                       bg_r,
                       bg_g,
                       bg_b);
    }

    return x;
}

//=========================================================//===========================================================================

void draw_bitmap_rgb32(Hub75Driver& drv,
                       int x,
                       int y,
                       const uint32_t *bitmap,
                       int width,
                       int height)
{
    if (!bitmap) {
        return;
    }

    for (int py = 0; py < height; py++) {
        for (int px = 0; px < width; px++) {
            uint32_t color = bitmap[py * width + px];

            /*
             * Assumes format: 0x00RRGGBB or 0xRRGGBB
             */
            uint8_t r = (color >> 16) & 0xFF;
            uint8_t g = (color >> 8)  & 0xFF;
            uint8_t b =  color        & 0xFF;

            drv.set_pixel(x + px, y + py, r, g, b);
        }
    }
}