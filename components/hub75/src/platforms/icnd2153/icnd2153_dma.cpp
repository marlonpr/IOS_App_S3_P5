#include "icnd2153_dma.h"
#include "hub75_icnd2153_map.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "sdkconfig.h"

#if !defined(CONFIG_IDF_TARGET_ESP32S3) || !CONFIG_IDF_TARGET_ESP32S3
#error "Icnd2153Dma currently requires ESP32-S3 LCD_CAM and AHB GDMA."
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_cache.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "hub75_icnd2153.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#include "esp_private/gdma.h"        /* AHB-DMA channel driver              */
#include "esp_private/periph_ctrl.h" /* periph_module_enable (verified v6)  */
#include "soc/gdma_struct.h"         /* GDMA current-descriptor register    */
#include "soc/gpio_sig_map.h"        /* LCD_DATA_OUT0_IDX..15, LCD_PCLK_IDX */
#include "soc/lcd_cam_struct.h"      /* LCD_CAM register file (verified v6) */
#include "soc/periph_defs.h"         /* PERIPH_LCD_CAM_MODULE               */

#if !defined(CONFIG_SPIRAM) || !CONFIG_SPIRAM
#error "This build requires octal PSRAM (the waveform rings live there)."
#endif
#if !defined(CONFIG_SPIRAM_MODE_OCT) || !CONFIG_SPIRAM_MODE_OCT
#error "ESP32-S3R8 requires octal PSRAM mode."
#endif

static const char *TAG = "HUB75_ICND";

/* -------------------------------------------------------------------------- */
/* GPIO MAP                                                                   */
/* -------------------------------------------------------------------------- */

static Hub75Config s_config{};
static hub75::Icnd2153Dma *s_owner = nullptr;
static gpio_num_t s_lane_gpio[12] = {};

#define PIN_R1       static_cast<gpio_num_t>(s_config.pins.r1)
#define PIN_G1       static_cast<gpio_num_t>(s_config.pins.g1)
#define PIN_B1       static_cast<gpio_num_t>(s_config.pins.b1)
#define PIN_R2       static_cast<gpio_num_t>(s_config.pins.r2)
#define PIN_G2       static_cast<gpio_num_t>(s_config.pins.g2)
#define PIN_B2       static_cast<gpio_num_t>(s_config.pins.b2)

#define PIN_ROW_A    static_cast<gpio_num_t>(s_config.pins.a)
#define PIN_ROW_OE_N static_cast<gpio_num_t>(s_config.pins.b)
#define PIN_ROW_C    static_cast<gpio_num_t>(s_config.pins.c)

#define PIN_LE       static_cast<gpio_num_t>(s_config.pins.lat)
#define PIN_GCLK     static_cast<gpio_num_t>(s_config.pins.oe)
#define PIN_DCLK     static_cast<gpio_num_t>(s_config.pins.clk)

#define PCLK_DEBUG_GPIO -1

/* -------------------------------------------------------------------------- */
/* PANEL GEOMETRY / ICND2153 PARAMETERS                                       */
/* -------------------------------------------------------------------------- */

/*
 * The panel geometry is taken from Hub75Config in init() (see
 * make_geometry()). Every supported panel has two data lanes (R1G1B1 and
 * R2G2B2) and a serial row driver clocked by A with data on C:
 *
 *   ICND2153_HX6158H_1_20: 80x40, 1/20 scan, 5 drivers per colour line
 *                          (P3: every register/timing value was proven here)
 *   ICND2153_HX6158H_1_16: 64x32, 1/16 scan, 4 drivers per colour line,
 *                          lane 1 = rows 0-15, lane 2 = rows 16-31
 *   ICND2153_ICND2018_P5_64X32: 64x32, 1/16 scan, 6 drivers per colour line,
 *                          pixels placed by hub75_icnd2153_map.h (the scan
 *                          lines of that panel are its columns)
 *
 * Static buffers are sized for the largest geometry below; the PSRAM rings
 * are sized at run time from the live geometry.
 */
static constexpr uint8_t ICND_CHANNELS = 16;

static constexpr uint16_t MAX_PANEL_WIDTH = 80;
static constexpr uint16_t MAX_PANEL_HEIGHT = 40;
static constexpr uint8_t MAX_SCAN_ROWS = MAX_PANEL_HEIGHT / 2; /* 20 */

/*
 * REG1 high byte = scan_rows - 1. PROVEN: 0x1370 (19) works on the
 * 20-scan P3; forcing 0x1F70 (31, the 32-scan value from the demo
 * source) produces full-white noise because the chip then expects a
 * 32-row frame while we upload 20 — its display-SRAM addressing and PWM
 * framing desync. The transport is unaffected (still 70.52 uploads/s),
 * so this is purely a chip-side interpretation failure. Never hardcode:
 * init() derives it from the configured scan.
 */
static constexpr uint16_t make_reg1(uint8_t scan_rows)
{
    return static_cast<uint16_t>(((scan_rows - 1U) << 8) | 0x70U);
}
static_assert(make_reg1(20) == 0x1370, "REG1 drifted from the proven value");
static_assert(make_reg1(16) == 0x0F70, "1/16-scan REG1");
static constexpr uint16_t ICND_REG1 = make_reg1(MAX_SCAN_ROWS);
/*
 * REG2 candidate field used by the validated brightness sweep.
 *
 * Hardware tests showed that changing bits 9..2 changes brightness smoothly
 * on this panel. The exact ICND2153 field definition and current transfer
 * function are not independently verified, so the library treats this as an
 * opaque candidate code rather than a calibrated current-gain setting.
 *
 * Code 0xFF produces the accepted maximum register value 0xFFFF.
 */
static constexpr uint16_t REG2_GAIN_MASK = 0x03FC; /* bits 9..2 */

static constexpr uint16_t make_reg2(uint8_t candidate)
{
    return static_cast<uint16_t>((0xFFFFU & ~REG2_GAIN_MASK) |
                                 (static_cast<uint16_t>(candidate) << 2));
}
static_assert(make_reg2(0xFF) == 0xFFFF, "candidate 0xFF must reproduce 0xFFFF");
static_assert(make_reg2(0xAB) == 0xFEAF, "historical candidate 0xAB mapping");

static constexpr uint16_t ICND_REG2 = make_reg2(0xFF);
/*
 * REG3=0x40FC is the accepted hardware result. Its exact field definitions
 * remain undocumented in the material available for this panel.
 */
static constexpr uint16_t ICND_REG3 = 0x40FC;
static constexpr uint16_t ICND_REG4 = 0x0000;
static constexpr uint16_t ICND_DEBUG = 0x0000;

/*
 * Silicon requirement, NOT width-derived: 90 fails, 138 works. A slot is
 * 16 GCLK interleaved with each driver's pixel packet plus a prefix of
 * 138 - 16 * drivers_per_chain (58 on the 80-wide P3, 74 on a 64-wide
 * panel), so at most 8 drivers (128 columns) fit in one slot.
 */
static constexpr uint16_t ICND_GCLK_PER_SCAN_SLOT = 138;
static constexpr uint8_t ICND_MAX_DRIVERS_PER_SLOT =
    ICND_GCLK_PER_SCAN_SLOT / ICND_CHANNELS; /* 8 */

/* Live ICND configuration copied from Hub75Config during begin(). */
struct IcndConfig {
    uint16_t reg1;
    uint16_t reg2;
    uint16_t reg3;
    uint16_t reg4;
    uint16_t dbg;
};

static IcndConfig s_icnd_cfg = {
    ICND_REG1, ICND_REG2, ICND_REG3, ICND_REG4, ICND_DEBUG,
};

/*
 * Accepted HX placement: advance first, then emit the complete 58-pulse
 * prefix. This remains fixed at phase 0 in the production backend.
 */
static uint16_t s_hx_phase = 0;

/*
 * ROW OUTPUT-ENABLE POLICY (HX6158H pin B, active low).
 *
 * PROVEN ON HARDWARE by a static-image A/B/A (B high => panel black;
 * enable-on-GCLK-only => ghost gone; enable-always => ghost returns):
 * the ICND2153 column outputs conduct residual state whenever GCLK is
 * paused (packet shifting, LE, HX advance, vsync, idle). With rows
 * enabled continuously, the selected row conducted that residual and
 * painted a full-half vertical bar at the lit column's x.
 *
 * PRODUCTION INVARIANT (mode 3): rows are enabled ONLY during the 138
 * GCLK pulses of each slot and blanked through every other word. The
 * blanked intervals were never supposed to emit light, so legitimate
 * brightness is essentially unaffected. Do NOT enable rows during
 * pixel packets to "reclaim duty" — that is exactly the ghost.
 *
 * Modes 0/1/2 are retained only for the ghost-tuning harness:
 *   0 = enabled always (the original bug — reproduces the ghost)
 *   1 = blanked always (panel black; the OE-polarity proof)
 *   2 = blanked only as a guard around the HX advance
 *   3 = PRODUCTION: enabled only during GCLK
 */
static uint8_t s_row_oe_mode = 3;

/* Accepted row-enable settling value: zero extra blank GCLK pulses. */
static uint16_t s_oe_settle = 0;

/* Diagnostic outputs remain disabled in the production backend. */
#define FRAME_SYNC_GPIO -1
static constexpr uint16_t SIG_FRAME_SYNC = 1U << 12;

/*
 * Gamma exponent for the u8 -> u16 grayscale expansion.
 * 1.0f reproduces the proven linear (*257) behavior exactly — keep it for
 * the transport-verification flash so brightness is comparable, then
 * switch to 2.2f once the ring is confirmed pixel-identical.
 */
static float s_gamma_exponent = 2.2f;

/*
 * Maximum digital grayscale drive as a fraction of 65535. Gamma changes
 * midtones but never changes endpoint 255, so this is the actual full-scale
 * ceiling. The backend maps the public brightness setting to the full-scale PWM ceiling.
 * The optional sparse limiter remains disabled by default.
 */
static float s_max_drive = 1.00f;


/* -------------------------------------------------------------------------- */
/* LCD SAMPLE CLOCK                                                           */
/* -------------------------------------------------------------------------- */

/*
 * Target: 10 MHz sample clock = 5 MHz max DCLK/GCLK pulse rate, the rate
 * proven with esp_lcd. Source mux value 3 selects PLL_F160M on the S3
 * (2 = PLL240M, 1 = XTAL 40M). 160 / 16 = 10 MHz.
 * The telemetry log verifies this: 70.5 uploads/s <=> exactly 10 MHz.
 */
static constexpr uint32_t LCD_CLK_SEL_VALUE = 3;  /* PLL_F160M            */
static constexpr uint32_t LCD_CLK_DIV_NUM = 16;   /* integer divider       */

/* -------------------------------------------------------------------------- */
/* LCD DATA-LANE ASSIGNMENT (unchanged word format)                           */
/* -------------------------------------------------------------------------- */

enum SignalLane : uint8_t {
    LANE_R1 = 0, LANE_G1 = 1, LANE_B1 = 2,
    LANE_R2 = 3, LANE_G2 = 4, LANE_B2 = 5,
    LANE_DCLK = 6, LANE_LE = 7, LANE_GCLK = 8,
    LANE_ROW_A = 9, LANE_ROW_OE_N = 10, LANE_ROW_C = 11,
    LANE_COUNT = 12,
};

static constexpr uint16_t SIG_R1 = 1U << LANE_R1;
static constexpr uint16_t SIG_G1 = 1U << LANE_G1;
static constexpr uint16_t SIG_B1 = 1U << LANE_B1;
static constexpr uint16_t SIG_R2 = 1U << LANE_R2;
static constexpr uint16_t SIG_G2 = 1U << LANE_G2;
static constexpr uint16_t SIG_B2 = 1U << LANE_B2;
static constexpr uint16_t SIG_DCLK = 1U << LANE_DCLK;
static constexpr uint16_t SIG_LE = 1U << LANE_LE;
static constexpr uint16_t SIG_GCLK = 1U << LANE_GCLK;
static constexpr uint16_t SIG_ROW_A = 1U << LANE_ROW_A;
static constexpr uint16_t SIG_ROW_OE_N = 1U << LANE_ROW_OE_N;
static constexpr uint16_t SIG_ROW_C = 1U << LANE_ROW_C;

static constexpr uint16_t RGB1_MASK = SIG_R1 | SIG_G1 | SIG_B1;
static constexpr uint16_t RGB2_MASK = SIG_R2 | SIG_G2 | SIG_B2;

/* Populated from Hub75Config during begin(). */

/* -------------------------------------------------------------------------- */
/* RING GEOMETRY — computed by simulating the proven encoder                  */
/* -------------------------------------------------------------------------- */

static constexpr size_t WORDS_PER_SECTION = 16 * 2 /*GCLK*/ + 16 * 2 /*data*/ + 1;
static constexpr size_t CACHE_LINE = 64;

/* Descriptor slicing: 4032 = 63 * 64, so every chunk start is 64-aligned
 * (required for GDMA external-memory access) and < 4095 (12-bit size field). */
static constexpr size_t DESC_CHUNK_BYTES = 4032;

struct IcndGeometry {
    uint16_t width;            /* pixels                                   */
    uint16_t height;           /* pixels = 2 * scan_rows                   */
    uint8_t scan_rows;         /* ICND scan lines                          */
    uint8_t drivers_per_chain; /* ICND2153 (16-bit words) per colour line  */
    uint16_t gclk_prefix;      /* 138 - 16 * drivers_per_chain             */
    size_t words_slot_base;    /* words per slot, HX advance excluded      */
    size_t ring_words;
    size_t ring_bytes;
    size_t ring_bytes_padded;
    size_t ring_lines;         /* 64-byte cache lines per ring             */
    size_t desc_per_ring;
    size_t last_chunk_bytes;
    size_t total_packets;      /* unique RGB-carrying packets (patch table) */
    size_t canvas_bytes;
};

static constexpr size_t compute_ring_words(uint8_t scan_rows,
                                           size_t words_slot_base)
{
    size_t words = 8; /* vsync */
    unsigned hx = 0;
    for (unsigned row = 0; row < scan_rows; row++) {
        for (unsigned ch = 0; ch < ICND_CHANNELS; ch++) {
            words += (hx == 0) ? 4 : 2; /* HX advance */
            hx = (hx + 1) % scan_rows;
            words += words_slot_base;
        }
        words += 1; /* per-row idle word, kept for byte-exactness */
    }
    return words;
}

/*
 * Caller guarantees height == 2 * scan and 1 <= drivers <= 8. drivers = 0
 * means one driver per 16 columns (panels without a pixel map).
 */
static constexpr IcndGeometry make_geometry(uint16_t width, uint16_t height,
                                            uint8_t scan_rows,
                                            uint8_t drivers = 0)
{
    IcndGeometry g{};
    g.width = width;
    g.height = height;
    g.scan_rows = scan_rows;
    g.drivers_per_chain = (drivers != 0)
                              ? drivers
                              : static_cast<uint8_t>(width / ICND_CHANNELS);
    g.gclk_prefix = static_cast<uint16_t>(
        ICND_GCLK_PER_SCAN_SLOT - g.drivers_per_chain * ICND_CHANNELS);
    g.words_slot_base =
        static_cast<size_t>(g.gclk_prefix) * 2U +
        static_cast<size_t>(g.drivers_per_chain) * WORDS_PER_SECTION;
    g.ring_words = compute_ring_words(scan_rows, g.words_slot_base);
    g.ring_bytes = g.ring_words * sizeof(uint16_t);
    g.ring_bytes_padded = (g.ring_bytes + CACHE_LINE - 1) & ~(CACHE_LINE - 1);
    g.ring_lines = g.ring_bytes_padded / CACHE_LINE;
    g.desc_per_ring = (g.ring_bytes + DESC_CHUNK_BYTES - 1) / DESC_CHUNK_BYTES;
    g.last_chunk_bytes =
        g.ring_bytes - (g.desc_per_ring - 1) * DESC_CHUNK_BYTES;
    g.total_packets = static_cast<size_t>(scan_rows) * ICND_CHANNELS *
                      g.drivers_per_chain;
    g.canvas_bytes = static_cast<size_t>(width) * height * 3U;
    return g;
}

/* The proven P3 waveform: none of these may drift. */
static constexpr IcndGeometry GEO_80X40 = make_geometry(80, 40, 20);
static_assert(GEO_80X40.gclk_prefix == 58, "80x40 GCLK prefix drifted");
static_assert(GEO_80X40.words_slot_base == 441, "80x40 slot layout drifted");
static_assert(GEO_80X40.ring_words == 141820,
              "ring layout drifted from proven waveform");
static_assert(GEO_80X40.ring_bytes_padded == 283648, "80x40 padding drifted");
static_assert(GEO_80X40.desc_per_ring == 71 &&
                  GEO_80X40.last_chunk_bytes == 1400,
              "80x40 descriptor slicing drifted");
static_assert(GEO_80X40.total_packets == 1600, "80x40 packet count drifted");

/* 64x32 1/16: same 138-GCLK slot, four drivers, 74-pulse prefix. */
static constexpr IcndGeometry GEO_64X32 = make_geometry(64, 32, 16);
static_assert(GEO_64X32.gclk_prefix == 74, "64x32 GCLK prefix");
static_assert(GEO_64X32.ring_words == 105016, "64x32 ring layout");
static_assert(GEO_64X32.desc_per_ring == 53 &&
                  GEO_64X32.last_chunk_bytes == 368,
              "64x32 descriptor slicing");

/* Static buffers are sized for the largest supported geometry. */
static constexpr IcndGeometry GEO_MAX =
    make_geometry(MAX_PANEL_WIDTH, MAX_PANEL_HEIGHT, MAX_SCAN_ROWS);
static constexpr size_t MAX_DESC_PER_RING = GEO_MAX.desc_per_ring; /* 71   */
static constexpr size_t MAX_TOTAL_PACKETS = GEO_MAX.total_packets; /* 1600 */
static constexpr size_t MAX_CANVAS_BYTES = GEO_MAX.canvas_bytes;   /* 9600 */
static constexpr size_t MAX_RING_LINES = GEO_MAX.ring_lines;       /* 4432 */

/* P5 64x32 ICND2153 + ICND2018: six words per latch, 42-pulse prefix. */
static constexpr IcndGeometry GEO_P5_64X32 =
    make_geometry(hub75::ICND_P5_WIDTH, hub75::ICND_P5_HEIGHT,
                  hub75::ICND_P5_SCAN, hub75::ICND_P5_CHIPS);
static_assert(GEO_P5_64X32.gclk_prefix == 42, "P5 GCLK prefix");
static_assert(GEO_P5_64X32.total_packets == 1536, "P5 packet count");
static_assert(GEO_P5_64X32.desc_per_ring <= MAX_DESC_PER_RING &&
                  GEO_P5_64X32.total_packets <= MAX_TOTAL_PACKETS &&
                  GEO_P5_64X32.canvas_bytes <= MAX_CANVAS_BYTES &&
                  GEO_P5_64X32.ring_lines <= MAX_RING_LINES,
              "P5 must fit the static buffers sized for 80x40");

/* Live geometry: set by init() from Hub75Config before anything is built. */
static IcndGeometry s_geo = GEO_80X40;

/* -------------------------------------------------------------------------- */
/* GDMA descriptor — hardware layout (matches hal/dma_types.h, defined        */
/* locally so this file has no dependency on that header's disk location)     */
/* -------------------------------------------------------------------------- */

typedef struct lcd_dma_desc_s {
    struct {
        uint32_t size : 12;      /* buffer capacity                  */
        uint32_t length : 12;    /* valid bytes to transmit          */
        uint32_t reserved24 : 4;
        uint32_t err_eof : 1;
        uint32_t reserved29 : 1;
        uint32_t suc_eof : 1;    /* fire OUT_EOF when this completes */
        uint32_t owner : 1;      /* 1 = DMA                          */
    } dw0;
    uint8_t *buffer;
    struct lcd_dma_desc_s *next;
} lcd_dma_desc_t;

static_assert(sizeof(lcd_dma_desc_t) == 12, "unexpected GDMA descriptor size");

/* Descriptors MUST live in internal RAM (uncached, DMA-visible). Static
 * arrays in DRAM satisfy both requirements with zero heap involvement.   */
static lcd_dma_desc_t s_desc[2][MAX_DESC_PER_RING] __attribute__((aligned(4)));

/* -------------------------------------------------------------------------- */
/* GLOBAL STATE                                                               */
/* -------------------------------------------------------------------------- */

static uint16_t *s_ring[2] = {nullptr, nullptr}; /* PSRAM waveforms         */
static uint32_t s_packet_off[MAX_TOTAL_PACKETS]; /* word offset per packet  */
static uint16_t s_gamma16[256];

/* -------------------------------------------------------------------------- */
/* PIXEL MAP                                                                  */
/* -------------------------------------------------------------------------- */

/*
 * Panels without a pixel map keep the proven arithmetic map: x -> word
 * x / 16, channel x % 16; y -> line y % scan on lane y / scan. Mapped panels
 * go through two tables that init() builds:
 *
 *   s_pixel_slot[y * width + x]    = packed (lane, line, word, channel)
 *   s_slot_pixel[packet * 2 + lane] = y * width + x, or NO_PIXEL
 *
 * packet = (line * 16 + channel) * drivers + word, the s_packet_off index;
 * word 0 is shifted first and ends in the chip farthest from the connector.
 * Slots no pixel uses are sent black.
 */
enum class IcndMap : uint8_t { ARITHMETIC, P5 };

static IcndMap s_map = IcndMap::ARITHMETIC;

static constexpr uint16_t NO_PIXEL = 0xFFFF;
static constexpr size_t MAX_CANVAS_PIXELS = MAX_CANVAS_BYTES / 3U;
static uint16_t s_pixel_slot[MAX_CANVAS_PIXELS];
static uint16_t s_slot_pixel[MAX_TOTAL_PACKETS * 2U];

static constexpr uint16_t pack_slot(uint8_t lane, uint8_t line, uint8_t word,
                                    uint8_t channel)
{
    return static_cast<uint16_t>((lane << 12) | (line << 7) | (word << 4) |
                                 channel);
}
static constexpr uint8_t slot_lane(uint16_t s)
{
    return static_cast<uint8_t>((s >> 12) & 0x1U);
}
static constexpr uint8_t slot_line(uint16_t s)
{
    return static_cast<uint8_t>((s >> 7) & 0x1FU);
}
static constexpr uint8_t slot_word(uint16_t s)
{
    return static_cast<uint8_t>((s >> 4) & 0x7U);
}
static constexpr uint8_t slot_channel(uint16_t s)
{
    return static_cast<uint8_t>(s & 0xFU);
}
static_assert(slot_lane(pack_slot(1, 31, 7, 15)) == 1 &&
                  slot_line(pack_slot(1, 31, 7, 15)) == 31 &&
                  slot_word(pack_slot(1, 31, 7, 15)) == 7 &&
                  slot_channel(pack_slot(1, 31, 7, 15)) == 15,
              "slot packing");

static bool build_pixel_map()
{
    for (size_t i = 0; i < MAX_CANVAS_PIXELS; i++) {
        s_pixel_slot[i] = 0;
    }
    for (size_t i = 0; i < MAX_TOTAL_PACKETS * 2U; i++) {
        s_slot_pixel[i] = NO_PIXEL;
    }

    if (s_map == IcndMap::ARITHMETIC) {
        return true;
    }

    for (uint16_t y = 0; y < s_geo.height; y++) {
        for (uint16_t x = 0; x < s_geo.width; x++) {
            const hub75::IcndSlot s = hub75::icnd2153_p5_slot(x, y);

            if (s.lane > 1 || s.line >= s_geo.scan_rows ||
                s.section >= s_geo.drivers_per_chain ||
                s.channel >= ICND_CHANNELS) {
                ESP_LOGE(TAG, "pixel (%u,%u) maps outside the chain",
                         static_cast<unsigned>(x), static_cast<unsigned>(y));
                return false;
            }

            const size_t packet =
                ((static_cast<size_t>(s.line) * ICND_CHANNELS + s.channel) *
                 s_geo.drivers_per_chain) + s.section;
            const size_t entry = packet * 2U + s.lane;
            const uint16_t pixel =
                static_cast<uint16_t>((y * s_geo.width) + x);

            if (s_slot_pixel[entry] != NO_PIXEL) {
                ESP_LOGE(TAG, "pixel (%u,%u) shares a slot with pixel %u",
                         static_cast<unsigned>(x), static_cast<unsigned>(y),
                         static_cast<unsigned>(s_slot_pixel[entry]));
                return false;
            }

            s_slot_pixel[entry] = pixel;
            s_pixel_slot[pixel] = pack_slot(s.lane, s.line, s.section, s.channel);
        }
    }

    return true;
}

/* -------------------------------------------------------------------------- */
/* RED/GREEN SPARSE-OUTPUT CONDITIONER WITH ASYMMETRIC HYSTERESIS             */
/* -------------------------------------------------------------------------- */

static constexpr uint8_t SPARSE_STRONG_LEVEL = 192;
static constexpr uint8_t SPARSE_MAX_OUTPUTS = 3;
static constexpr uint8_t CHANNEL_RED = 0;
static constexpr uint8_t CHANNEL_GREEN = 1;
static constexpr uint8_t CHANNEL_BLUE = 2;

static constexpr uint16_t SPARSE_PWM_CAP = 0x8000;
static constexpr uint16_t FULL_PWM_CAP = 0xFFFF;
static constexpr uint16_t RELEASE_STEP = 0x0800;
static constexpr uint8_t RELEASE_CONFIRM_FRAMES = 3;

static bool s_sparse_limit_enabled = false;
static uint16_t s_sparse_pwm_cap = SPARSE_PWM_CAP; /* telemetry/base policy */

/* [memory_row 0..scan_rows-1][half 0/1][colour R/G/B]. Counts saturate at 4
 * because only sparse (0..3) versus dense (>=4) matters. */
static uint8_t s_sparse_count[MAX_SCAN_ROWS][2][3];

struct SparseLimiterState {
    uint16_t cap;
    uint8_t release_confirm;
    bool clamped;
};

/* BLUE state exists only to keep indexing simple; BLUE is never conditioned. */
static SparseLimiterState s_limiter_state[MAX_SCAN_ROWS][2][3];

static void analyze_sparse_groups(const uint8_t *frame)
{
    memset(s_sparse_count, 0, sizeof(s_sparse_count));

    for (uint16_t y = 0; y < s_geo.height; y++) {
        uint8_t memory_row = static_cast<uint8_t>(y % s_geo.scan_rows);
        uint8_t half = static_cast<uint8_t>(y / s_geo.scan_rows);

        for (uint16_t x = 0; x < s_geo.width; x++) {
            const size_t p = (static_cast<size_t>(y) * s_geo.width) + x;
            const size_t i = p * 3U;

            if (s_map == IcndMap::P5) {
                /* Group by the scan line and lane the pixel is sent on. */
                memory_row = slot_line(s_pixel_slot[p]);
                half = slot_lane(s_pixel_slot[p]);
            }

            for (uint8_t colour = 0; colour < 3; colour++) {
                if (frame[i + colour] >= SPARSE_STRONG_LEVEL &&
                    s_sparse_count[memory_row][half][colour] < 4) {
                    s_sparse_count[memory_row][half][colour]++;
                }
            }
        }
    }
}

static void update_sparse_limiter_states()
{
    for (uint8_t row = 0; row < s_geo.scan_rows; row++) {
        for (uint8_t half = 0; half < 2; half++) {
            for (uint8_t colour = 0; colour < 3; colour++) {
                SparseLimiterState &state =
                    s_limiter_state[row][half][colour];

                if (!s_sparse_limit_enabled || colour == CHANNEL_BLUE) {
                    state.cap = FULL_PWM_CAP;
                    state.release_confirm = 0;
                    state.clamped = false;
                    continue;
                }

                /* Ensure deterministic startup from zero-initialized BSS. */
                if (state.cap < s_sparse_pwm_cap) {
                    state.cap = s_sparse_pwm_cap;
                    state.release_confirm = 0;
                    state.clamped = true;
                }

                const uint8_t count = s_sparse_count[row][half][colour];

                if (count <= SPARSE_MAX_OUTPUTS) {
                    /* Safety edge: immediate clamp, including count=0 so a
                     * future sparse appearance starts from the safe ceiling. */
                    state.cap = s_sparse_pwm_cap;
                    state.release_confirm = 0;
                    state.clamped = true;
                    continue;
                }

                /* Comfort edge: require sustained dense content before release. */
                if (state.clamped) {
                    if (state.release_confirm < RELEASE_CONFIRM_FRAMES) {
                        state.release_confirm++;
                    }
                    if (state.release_confirm >= RELEASE_CONFIRM_FRAMES) {
                        state.clamped = false;
                        state.release_confirm = 0;
                    }
                }

                if (!state.clamped && state.cap < FULL_PWM_CAP) {
                    const uint32_t next =
                        static_cast<uint32_t>(state.cap) + RELEASE_STEP;
                    state.cap = static_cast<uint16_t>(
                        next > FULL_PWM_CAP ? FULL_PWM_CAP : next);
                }
            }
        }
    }
}

static inline uint16_t conditioned_gray(uint8_t value,
                                        uint8_t memory_row,
                                        uint8_t half,
                                        uint8_t colour)
{
    uint16_t pwm = s_gamma16[value];

    if (!s_sparse_limit_enabled ||
        colour == CHANNEL_BLUE ||
        value < SPARSE_STRONG_LEVEL) {
        return pwm;
    }

    const uint16_t cap =
        s_limiter_state[memory_row][half][colour].cap;

    return pwm > cap ? cap : pwm;
}

static uint8_t s_front = 0; /* ring currently looping in hardware           */

/*
 * Presentation layer state.
 *
 * Drawing NEVER touches the rings: all primitives write the canonical
 * 8-bit RGB canvas. present() discovers what changed by diffing the
 * canvas against the back ring's shadow (a copy of the canvas state that
 * ring currently encodes), patches only those pixels, and syncs only the
 * cache lines it touched. The line bitmap is transient scratch inside
 * present() — it never outlives a call, so one bitmap serves both rings
 * and drawing code carries zero dirty-tracking obligations.
 */
/* Sized for the largest geometry; s_geo.canvas_bytes are in use, packed
 * with the live width: index = (y * s_geo.width + x) * 3. */
static uint8_t s_canvas[MAX_CANVAS_BYTES];    /* what the app draws        */
static uint8_t s_shadow[2][MAX_CANVAS_BYTES]; /* what each ring encodes    */

static uint32_t s_line_dirty[(MAX_RING_LINES + 31) / 32]; /* scratch, 556 B */

static SemaphoreHandle_t s_present_mutex = nullptr;

/* last-present stats, read by telemetry */
static uint32_t s_present_px = 0;
static uint32_t s_present_lines = 0;
static uint32_t s_present_sync_bytes = 0;
static uint32_t s_present_work_us = 0;

static gdma_channel_handle_t s_dma_chan = nullptr;
static int s_gdma_chan_id = 0; /* channel number, for its registers */
static bool s_transport_active = false;
static SemaphoreHandle_t s_flip_done = nullptr;

/* ISR<->task shared state: accessed only via __atomic builtins. The
 * watch/pending pair uses release/acquire so the ISR can never observe
 * pending=true before the watch address it must compare against. */
static bool s_flip_pending = false;
static uint32_t s_flip_watch_addr = 0;  /* &s_desc[back][last] */
static uint32_t s_eof_count = 0;
static uint32_t s_flip_count = 0;

/* -------------------------------------------------------------------------- */
/* BIT-BANGED STARTUP — proven ICND2153/HX6158H init, unchanged               */
/* -------------------------------------------------------------------------- */

static inline void pin_write(gpio_num_t pin, bool high)
{
    gpio_set_level(pin, high ? 1 : 0);
}

static void configure_output(gpio_num_t pin)
{
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << static_cast<unsigned>(pin);
    cfg.mode = GPIO_MODE_OUTPUT;
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&cfg));
}

static inline void pulse_dclk_bitbang()
{
    pin_write(PIN_DCLK, true);
    pin_write(PIN_DCLK, false);
}

static void icnd_latch_command_bitbang(uint8_t clocks)
{
    pin_write(PIN_LE, true);
    while (clocks-- > 0) {
        pulse_dclk_bitbang();
    }
    pin_write(PIN_LE, false);
}

static void icnd_send_six_words_bitbang(uint16_t v, uint8_t latch_bits)
{
    uint16_t mask = 0x8000;
    uint8_t bit_index = 0;

    pin_write(PIN_LE, false);
    while (mask != 0) {
        pin_write(PIN_DCLK, false);
        if ((latch_bits != 0) &&
            (bit_index == static_cast<uint8_t>(16U - latch_bits))) {
            pin_write(PIN_LE, true);
        }
        const bool b = (v & mask) != 0;
        pin_write(PIN_R1, b);
        pin_write(PIN_G1, b);
        pin_write(PIN_B1, b);
        pin_write(PIN_R2, b);
        pin_write(PIN_G2, b);
        pin_write(PIN_B2, b);
        pin_write(PIN_DCLK, true);
        mask >>= 1U;
        bit_index++;
    }
    pin_write(PIN_DCLK, false);
    pin_write(PIN_LE, false);
}

static void icnd_send_value_to_all_drivers_bitbang(uint16_t value,
                                                   uint8_t latch_bits)
{
    for (uint8_t d = 0; d < s_geo.drivers_per_chain; d++) {
        const bool last = d == (s_geo.drivers_per_chain - 1);
        icnd_send_six_words_bitbang(value, last ? latch_bits : 0);
    }
}

static void hx_shift_zero_bitbang()
{
    pin_write(PIN_ROW_C, false);
    pin_write(PIN_ROW_A, false);
    pin_write(PIN_ROW_A, true);
    pin_write(PIN_ROW_A, false);
}

static void hx_clear_chain_bitbang()
{
    /* HX6158H B/OE is active low: keep every row disabled while the
     * serial row register is cleared. */
    pin_write(PIN_ROW_OE_N, true);
    for (uint8_t i = 0; i < 48; i++) {
        hx_shift_zero_bitbang();
    }
}

static void initialize_panel_gpio_bitbang()
{
    /* Configure active-low row OE first and immediately drive it inactive. */
    configure_output(PIN_ROW_OE_N);
    pin_write(PIN_ROW_OE_N, true);

    for (size_t i = 0; i < LANE_COUNT; i++) {
        if (s_lane_gpio[i] == PIN_ROW_OE_N) {
            continue;
        }
        configure_output(s_lane_gpio[i]);
        pin_write(s_lane_gpio[i], false);
    }
}

static void icnd_start_memory_protocol_bitbang()
{
    ESP_LOGI(TAG,
             "ICND init REG1=0x%04X REG2=0x%04X REG3=0x%04X REG4=0x%04X "
             "DBG=0x%04X, GCLK/slot=%u, prefix=%u",
             s_icnd_cfg.reg1, s_icnd_cfg.reg2, s_icnd_cfg.reg3,
             s_icnd_cfg.reg4, s_icnd_cfg.dbg,
             ICND_GCLK_PER_SCAN_SLOT, s_geo.gclk_prefix);

    icnd_latch_command_bitbang(14); /* PRE-ACTIVE     */
    icnd_latch_command_bitbang(12); /* ENABLE OUTPUTS */
    icnd_latch_command_bitbang(3);  /* VSYNC          */

    icnd_latch_command_bitbang(14);
    icnd_send_value_to_all_drivers_bitbang(s_icnd_cfg.reg1, 4);
    icnd_latch_command_bitbang(14);
    icnd_send_value_to_all_drivers_bitbang(s_icnd_cfg.reg2, 6);
    icnd_latch_command_bitbang(14);
    icnd_send_value_to_all_drivers_bitbang(s_icnd_cfg.reg3, 8);
    icnd_latch_command_bitbang(14);
    icnd_send_value_to_all_drivers_bitbang(s_icnd_cfg.reg4, 10);
    icnd_latch_command_bitbang(14);
    icnd_send_value_to_all_drivers_bitbang(s_icnd_cfg.dbg, 2);

    pin_write(PIN_LE, false);
    pin_write(PIN_DCLK, false);
    pin_write(PIN_GCLK, false);
}

/* -------------------------------------------------------------------------- */
/* RING BUILDER — same emit sequence as the proven encoder, plus a packet     */
/* offset table recorded on the fly (layout is identical for both rings)     */
/* -------------------------------------------------------------------------- */

struct RingWriter {
    uint16_t *data;
    size_t pos;

    inline void push(uint16_t word)
    {
        if (pos >= s_geo.ring_words) {
            ESP_LOGE(TAG, "ring overflow at word %u",
                     static_cast<unsigned>(pos));
            abort();
        }
        data[pos++] = word;
    }
};

static void emit_vsync(RingWriter &w, uint16_t or_mask = 0)
{
    /* SIG_FRAME_SYNC rides otherwise-unused lane D12 through the whole
     * vsync burst (~800 ns) — a scope trigger at every upload start.
     * Unrouted unless FRAME_SYNC_GPIO >= 0. */
    w.push(static_cast<uint16_t>(SIG_LE | SIG_FRAME_SYNC | or_mask));
    for (uint8_t i = 0; i < 3; i++) {
        w.push(static_cast<uint16_t>(SIG_LE | SIG_DCLK | SIG_FRAME_SYNC |
                                     or_mask));
        w.push(static_cast<uint16_t>(SIG_LE | SIG_FRAME_SYNC | or_mask));
    }
    w.push(static_cast<uint16_t>(SIG_FRAME_SYNC | or_mask));
}

static void emit_gclk_pulses(RingWriter &w, uint16_t clocks,
                             uint16_t or_mask = 0)
{
    while (clocks-- > 0) {
        w.push(static_cast<uint16_t>(SIG_GCLK | or_mask));
        w.push(or_mask);
    }
}

static void emit_hx_advance(RingWriter &w, bool inject_token,
                            uint16_t or_mask = 0)
{
    if (inject_token) {
        w.push(static_cast<uint16_t>(SIG_ROW_C | or_mask));
        w.push(static_cast<uint16_t>(SIG_ROW_C | SIG_ROW_A | or_mask));
        w.push(static_cast<uint16_t>(SIG_ROW_C | or_mask));
        w.push(or_mask);
    } else {
        w.push(static_cast<uint16_t>(SIG_ROW_A | or_mask));
        w.push(or_mask);
    }
}

static inline uint16_t expand_gray(uint8_t v)
{
    return s_gamma16[v];
}

static void emit_pixel_packet(RingWriter &w, uint8_t section, uint8_t channel,
                              uint8_t memory_row, const uint8_t *frame,
                              uint16_t or_mask = 0)
{
    /* Record where this packet's 32 data words start (same for both rings). */
    const size_t packet =
        ((static_cast<size_t>(memory_row) * ICND_CHANNELS + channel) *
         s_geo.drivers_per_chain) + section;

    uint16_t r1 = 0, g1 = 0, b1 = 0, r2 = 0, g2 = 0, b2 = 0;

    if (s_map == IcndMap::ARITHMETIC) {
        const uint16_t x =
            static_cast<uint16_t>(section) * ICND_CHANNELS + channel;
        const uint16_t lower_row =
            static_cast<uint16_t>(memory_row) + s_geo.scan_rows;

        const size_t ui =
            ((static_cast<size_t>(memory_row) * s_geo.width) + x) * 3U;
        const size_t li =
            ((static_cast<size_t>(lower_row) * s_geo.width) + x) * 3U;

        r1 = conditioned_gray(frame[ui + 0], memory_row, 0, 0);
        g1 = conditioned_gray(frame[ui + 1], memory_row, 0, 1);
        b1 = conditioned_gray(frame[ui + 2], memory_row, 0, 2);
        r2 = conditioned_gray(frame[li + 0], memory_row, 1, 0);
        g2 = conditioned_gray(frame[li + 1], memory_row, 1, 1);
        b2 = conditioned_gray(frame[li + 2], memory_row, 1, 2);
    } else {
        /* Mapped panel: each lane carries whichever pixel owns the slot. */
        const uint16_t p1 = s_slot_pixel[packet * 2U + 0U];
        const uint16_t p2 = s_slot_pixel[packet * 2U + 1U];
        if (p1 != NO_PIXEL) {
            const size_t i = static_cast<size_t>(p1) * 3U;
            r1 = conditioned_gray(frame[i + 0], memory_row, 0, 0);
            g1 = conditioned_gray(frame[i + 1], memory_row, 0, 1);
            b1 = conditioned_gray(frame[i + 2], memory_row, 0, 2);
        }
        if (p2 != NO_PIXEL) {
            const size_t i = static_cast<size_t>(p2) * 3U;
            r2 = conditioned_gray(frame[i + 0], memory_row, 1, 0);
            g2 = conditioned_gray(frame[i + 1], memory_row, 1, 1);
            b2 = conditioned_gray(frame[i + 2], memory_row, 1, 2);
        }
    }

    s_packet_off[packet] = static_cast<uint32_t>(w.pos);

    const bool final_driver = section == (s_geo.drivers_per_chain - 1);

    for (uint8_t bit = 0; bit < 16; bit++) {
        const uint16_t mask = static_cast<uint16_t>(0x8000U >> bit);
        uint16_t state = or_mask;
        if (r1 & mask) state |= SIG_R1;
        if (g1 & mask) state |= SIG_G1;
        if (b1 & mask) state |= SIG_B1;
        if (r2 & mask) state |= SIG_R2;
        if (g2 & mask) state |= SIG_G2;
        if (b2 & mask) state |= SIG_B2;
        if (final_driver && (bit == 15)) state |= SIG_LE;

        w.push(state);            /* DCLK low  */
        w.push(state | SIG_DCLK); /* DCLK high */
    }

    w.push(or_mask); /* return DCLK/LE low before the next GCLK burst */
}

static void build_ring(uint16_t *dst, const uint8_t *frame)
{
    analyze_sparse_groups(frame);
    update_sparse_limiter_states();

    if (s_hx_phase > s_geo.gclk_prefix) {
        ESP_LOGE(TAG, "hx_phase %u exceeds prefix %u", s_hx_phase,
                 s_geo.gclk_prefix);
        abort();
    }

    RingWriter w = {dst, 0};
    uint8_t hx = 0;

    /* Mode 3: rows enabled only during GCLK — blank everything else. */
    const uint16_t blank = (s_row_oe_mode == 3) ? SIG_ROW_OE_N : 0;

    emit_vsync(w, blank);

    for (uint8_t row = 0; row < s_geo.scan_rows; row++) {
        for (uint8_t ch = 0; ch < ICND_CHANNELS; ch++) {
            const uint16_t b_guard =
                (s_row_oe_mode == 2) ? SIG_ROW_OE_N : 0;

            const uint16_t pre = s_hx_phase;
            const uint16_t tail_budget =
                static_cast<uint16_t>(s_geo.gclk_prefix - pre);

            /* Guard windows exist only in experimental mode 2. Keeping
             * guard_post=4 in production mode 3 would enable four GCLK
             * pulses before s_oe_settle and defeat a true post-advance
             * settling test. */
            const uint16_t guard_pre =
                (s_row_oe_mode == 2) ? ((pre < 4) ? pre : 4) : 0;
            const uint16_t guard_post =
                (s_row_oe_mode == 2)
                    ? ((tail_budget < 4) ? tail_budget : 4)
                    : 0;

            emit_gclk_pulses(w,
                             static_cast<uint16_t>(pre - guard_pre));
            emit_gclk_pulses(w, guard_pre, b_guard);
            emit_hx_advance(w, hx == 0,
                            static_cast<uint16_t>(b_guard | blank));
            hx = static_cast<uint8_t>((hx + 1) % s_geo.scan_rows);
            emit_gclk_pulses(w, guard_post, b_guard);

            /* Settling blank: first N post-advance GCLKs with rows off. */
            const uint16_t tail_free =
                static_cast<uint16_t>(tail_budget - guard_post);
            const uint16_t settle =
                (blank != 0)
                    ? ((s_oe_settle < tail_free) ? s_oe_settle : tail_free)
                    : 0;
            emit_gclk_pulses(w, settle, blank);
            emit_gclk_pulses(w,
                             static_cast<uint16_t>(tail_free - settle));
            for (uint8_t s = 0; s < s_geo.drivers_per_chain; s++) {
                emit_gclk_pulses(w, 16);
                emit_pixel_packet(w, s, ch, row, frame, blank);
            }
        }
        w.push(blank); /* per-row idle word */
    }

    if (w.pos != s_geo.ring_words || hx != 0) {
        ESP_LOGE(TAG, "ring build invariant broken: pos=%u hx=%u",
                 static_cast<unsigned>(w.pos), hx);
        abort();
    }

    /* Mode 1: true ROW_B-high test — OR B into EVERY word, including
     * vsync, packets, and idle. Safe under later pixel patching:
     * ring_set_pixel masks only the RGB lanes and preserves B. */
    if (s_row_oe_mode == 1) {
        for (size_t i = 0; i < s_geo.ring_words; i++) {
            dst[i] |= SIG_ROW_OE_N;
        }
    }
}

/* -------------------------------------------------------------------------- */
/* PIXEL PATCHING — direct read-modify-write into a ring, dirty tracking      */
/* -------------------------------------------------------------------------- */

static void ring_set_pixel_raw16(uint8_t ring, uint16_t x, uint16_t y,
                                 uint16_t r16, uint16_t g16, uint16_t b16)
{
    if (x >= s_geo.width || y >= s_geo.height) {
        return;
    }

    uint8_t memory_row = static_cast<uint8_t>(y % s_geo.scan_rows);
    uint8_t half = static_cast<uint8_t>(y / s_geo.scan_rows);
    uint8_t section = static_cast<uint8_t>(x / ICND_CHANNELS);
    uint8_t channel = static_cast<uint8_t>(x % ICND_CHANNELS);

    if (s_map == IcndMap::P5) {
        const uint16_t slot =
            s_pixel_slot[(static_cast<size_t>(y) * s_geo.width) + x];
        memory_row = slot_line(slot);
        half = slot_lane(slot);
        section = slot_word(slot);
        channel = slot_channel(slot);
    }

    const size_t packet =
        ((static_cast<size_t>(memory_row) * ICND_CHANNELS + channel) *
         s_geo.drivers_per_chain) + section;

    uint16_t *w = s_ring[ring] + s_packet_off[packet];
    const uint16_t lane_mask = (half == 0) ? RGB1_MASK : RGB2_MASK;

    for (uint8_t bit = 0; bit < 16; bit++) {
        const uint16_t gm = static_cast<uint16_t>(0x8000U >> bit);
        uint16_t rgb = 0;
        if (half == 0) {
            if (r16 & gm) rgb |= SIG_R1;
            if (g16 & gm) rgb |= SIG_G1;
            if (b16 & gm) rgb |= SIG_B1;
        } else {
            if (r16 & gm) rgb |= SIG_R2;
            if (g16 & gm) rgb |= SIG_G2;
            if (b16 & gm) rgb |= SIG_B2;
        }
        const size_t lo = static_cast<size_t>(bit) * 2U;
        w[lo] = static_cast<uint16_t>((w[lo] & ~lane_mask) | rgb);
        w[lo + 1] = static_cast<uint16_t>((w[lo + 1] & ~lane_mask) | rgb);
    }

    /* Mark the cache lines this packet's 66-byte range touches. */
    const size_t off = s_packet_off[packet];
    const size_t first_line = (off * sizeof(uint16_t)) / CACHE_LINE;
    const size_t last_line =
        ((off + 33) * sizeof(uint16_t) - 1) / CACHE_LINE;
    for (size_t l = first_line; l <= last_line; l++) {
        s_line_dirty[l >> 5] |= 1UL << (l & 31);
    }
}

static void ring_set_pixel(uint8_t ring, uint16_t x, uint16_t y,
                           uint8_t r8, uint8_t g8, uint8_t b8)
{
    ring_set_pixel_raw16(ring, x, y,
                         s_gamma16[r8], s_gamma16[g8], s_gamma16[b8]);
}

/*
 * Write back every dirty cache line of the ring, coalescing runs into as
 * few esp_cache_msync calls as possible. A single CLEAN line between two
 * dirty ones is bridged: full repaints touch every packet but skip the
 * 64-byte GCLK gaps between them, and without bridging that alternation
 * would fragment into ~1,600 tiny msync calls. Bridging costs one extra
 * clean line per merge and collapses full repaints into a handful of
 * large syncs, while sparse updates stay tight.
 */
static void msync_dirty_lines(uint8_t ring, uint32_t *out_lines,
                              uint32_t *out_bytes)
{
    uint8_t *base = reinterpret_cast<uint8_t *>(s_ring[ring]);
    uint32_t lines = 0;
    uint32_t bytes = 0;

    auto dirty = [](size_t l) -> bool {
        return (s_line_dirty[l >> 5] & (1UL << (l & 31))) != 0;
    };

    size_t line = 0;
    while (line < s_geo.ring_lines) {
        /* fast-skip fully clean bitmap words */
        if ((line & 31) == 0 && s_line_dirty[line >> 5] == 0) {
            line += 32;
            continue;
        }
        if (!dirty(line)) {
            line++;
            continue;
        }

        size_t run = line;
        while (run < s_geo.ring_lines) {
            if (dirty(run)) {
                run++;
            } else if (run + 1 < s_geo.ring_lines && dirty(run + 1)) {
                run++; /* bridge a single clean line */
            } else {
                break;
            }
        }

        const size_t len = (run - line) * CACHE_LINE;
        ESP_ERROR_CHECK(esp_cache_msync(base + line * CACHE_LINE, len,
                                        ESP_CACHE_MSYNC_FLAG_DIR_C2M));
        lines += static_cast<uint32_t>(run - line);
        bytes += static_cast<uint32_t>(len);
        line = run;
    }

    *out_lines = lines;
    *out_bytes = bytes;
}

/* Full writeback: used once per ring after the initial black build. */
static void ring_writeback_full(uint8_t ring)
{
    ESP_ERROR_CHECK(esp_cache_msync(s_ring[ring], s_geo.ring_bytes_padded,
                                    ESP_CACHE_MSYNC_FLAG_DIR_C2M));
}

/* -------------------------------------------------------------------------- */
/* DESCRIPTOR CHAINS                                                          */
/* -------------------------------------------------------------------------- */

static void init_ring_descriptors(uint8_t ring)
{
    uint8_t *base = reinterpret_cast<uint8_t *>(s_ring[ring]);

    for (size_t i = 0; i < s_geo.desc_per_ring; i++) {
        const bool last = i == (s_geo.desc_per_ring - 1);
        const size_t len = last ? s_geo.last_chunk_bytes : DESC_CHUNK_BYTES;

        s_desc[ring][i].dw0.size = DESC_CHUNK_BYTES;
        s_desc[ring][i].dw0.length = len;
        s_desc[ring][i].dw0.reserved24 = 0;
        s_desc[ring][i].dw0.err_eof = 0;
        s_desc[ring][i].dw0.reserved29 = 0;
        s_desc[ring][i].dw0.suc_eof = last ? 1 : 0; /* one EOF per upload */
        s_desc[ring][i].dw0.owner = 1;              /* DMA               */
        s_desc[ring][i].buffer = base + i * DESC_CHUNK_BYTES;
        s_desc[ring][i].next = last ? &s_desc[ring][0] : &s_desc[ring][i + 1];
    }
}

/* -------------------------------------------------------------------------- */
/* GDMA — AHB channel bound to the LCD peripheral, circular chain             */
/* -------------------------------------------------------------------------- */

static bool IRAM_ATTR on_gdma_eof(gdma_channel_handle_t,
                                  gdma_event_data_t *event_data, void *)
{
    __atomic_fetch_add(&s_eof_count, 1U, __ATOMIC_RELAXED);

    BaseType_t woken = pdFALSE;
    if (__atomic_load_n(&s_flip_pending, __ATOMIC_ACQUIRE) &&
        event_data->tx_eof_desc_addr ==
            __atomic_load_n(&s_flip_watch_addr, __ATOMIC_RELAXED)) {
        __atomic_store_n(&s_flip_pending, false, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_flip_count, 1U, __ATOMIC_RELAXED);
        xSemaphoreGiveFromISR(s_flip_done, &woken);
    }
    return woken == pdTRUE;
}

static void initialize_gdma()
{
    s_flip_done = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(s_flip_done != nullptr ? ESP_OK : ESP_ERR_NO_MEM);

    /* v6 API (esp_driver_dma): no .direction field — the direction is
     * expressed by which handle pointers you pass. TX only, so RX = NULL. */
    gdma_channel_alloc_config_t alloc_cfg = {};
    ESP_ERROR_CHECK(gdma_new_ahb_channel(&alloc_cfg, &s_dma_chan, nullptr));
    int gdma_group_id = 0;
    ESP_ERROR_CHECK(gdma_get_group_channel_id(s_dma_chan, &gdma_group_id,
                                              &s_gdma_chan_id));

    ESP_ERROR_CHECK(gdma_connect(
        s_dma_chan, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_LCD, 0)));

    /* access_ext_mem is mandatory: the ring lives in octal PSRAM. */
    gdma_transfer_config_t trans_cfg = {};
    trans_cfg.max_data_burst_size = 64;
    trans_cfg.access_ext_mem = true;
    ESP_ERROR_CHECK(gdma_config_transfer(s_dma_chan, &trans_cfg));

    gdma_tx_event_callbacks_t cbs = {};
    cbs.on_trans_eof = on_gdma_eof;
    ESP_ERROR_CHECK(gdma_register_tx_event_callbacks(s_dma_chan, &cbs, nullptr));
}

/* -------------------------------------------------------------------------- */
/* LCD_CAM — raw register bring-up, i8080 mode, 16-bit, continuous output     */
/* Field names verified against IDF v6.0.1 soc/lcd_cam_struct.h.              */
/* -------------------------------------------------------------------------- */

static void route_lcd_gpio()
{
    for (size_t lane = 0; lane < LANE_COUNT; lane++) {
        const gpio_num_t pin = s_lane_gpio[lane];
        ESP_ERROR_CHECK(gpio_set_direction(pin, GPIO_MODE_OUTPUT));
        ESP_ERROR_CHECK(gpio_set_pull_mode(pin, GPIO_FLOATING));
        /* Preserve the ESP32-S3 default drive capability. */
        esp_rom_gpio_connect_out_signal(
            pin, LCD_DATA_OUT0_IDX + lane, false, false);
    }
    /* D13-D15, WR/PCLK and DC are intentionally NOT routed. D12 is routed
     * optionally routed only when FRAME_SYNC_GPIO is enabled. */

#if FRAME_SYNC_GPIO >= 0
    gpio_set_direction(static_cast<gpio_num_t>(FRAME_SYNC_GPIO),
                       GPIO_MODE_OUTPUT);
    esp_rom_gpio_connect_out_signal(FRAME_SYNC_GPIO,
                                    LCD_DATA_OUT0_IDX + 12, false, false);
#endif

#if PCLK_DEBUG_GPIO >= 0
    gpio_set_direction(static_cast<gpio_num_t>(PCLK_DEBUG_GPIO),
                       GPIO_MODE_OUTPUT);
    esp_rom_gpio_connect_out_signal(PCLK_DEBUG_GPIO, LCD_PCLK_IDX,
                                    false, false);
    static bool s_pclk_logged = false;
    if (!s_pclk_logged) {
        s_pclk_logged = true;
        ESP_LOGI(TAG,
                 "PCLK mirrored on GPIO%d for scope check (expect 10 MHz)",
                 PCLK_DEBUG_GPIO);
    }
#endif
}

static void initialize_lcd_cam()
{
    periph_module_enable(PERIPH_LCD_CAM_MODULE);
    periph_module_reset(PERIPH_LCD_CAM_MODULE);

    /* Clock: PLL_F160M / 16 = 10 MHz, PCLK = module clock. */
    LCD_CAM.lcd_clock.clk_en = 1;
    LCD_CAM.lcd_clock.lcd_clk_sel = LCD_CLK_SEL_VALUE;
    LCD_CAM.lcd_clock.lcd_clkm_div_num = LCD_CLK_DIV_NUM;
    LCD_CAM.lcd_clock.lcd_clkm_div_a = 0;
    LCD_CAM.lcd_clock.lcd_clkm_div_b = 0;
    LCD_CAM.lcd_clock.lcd_clk_equ_sysclk = 1; /* PCLK == divided clock */
    LCD_CAM.lcd_clock.lcd_clkcnt_n = 0;
    LCD_CAM.lcd_clock.lcd_ck_idle_edge = 0;
    LCD_CAM.lcd_clock.lcd_ck_out_edge = 0;

    /* i8080 mode, 16-bit bus, no cmd/dummy phases, no color conversion. */
    LCD_CAM.lcd_ctrl.lcd_rgb_mode_en = 0;
    LCD_CAM.lcd_rgb_yuv.lcd_conv_bypass = 0;

    LCD_CAM.lcd_user.lcd_2byte_en = 1;
    LCD_CAM.lcd_user.lcd_byte_order = 0;
    LCD_CAM.lcd_user.lcd_bit_order = 0;
    LCD_CAM.lcd_user.lcd_8bits_order = 0;
    LCD_CAM.lcd_user.lcd_cmd = 0;
    LCD_CAM.lcd_user.lcd_dummy = 0;
    LCD_CAM.lcd_user.lcd_dummy_cyclelen = 0;
    LCD_CAM.lcd_user.lcd_cmd_2_cycle_en = 0;
    LCD_CAM.lcd_user.lcd_dout = 1;
    LCD_CAM.lcd_user.lcd_dout_cyclelen = 8191;
    /* The key bit: never stop at a frame boundary; DMA's circular list is
     * the only frame structure. A momentary DMA stall just holds the last
     * word (all-zero fill would equal our idle word) — both are benign for
     * this encoding, since every control line is a data bit. */
    LCD_CAM.lcd_user.lcd_always_out_en = 1;

    LCD_CAM.lcd_misc.lcd_next_frame_en = 0;
    LCD_CAM.lcd_misc.lcd_bk_en = 0;
    LCD_CAM.lcd_misc.lcd_vfk_cyclelen = 0;
    LCD_CAM.lcd_misc.lcd_vbk_cyclelen = 0;
    LCD_CAM.lcd_misc.lcd_cd_data_set = 0;
    LCD_CAM.lcd_misc.lcd_cd_dummy_set = 0;
    LCD_CAM.lcd_misc.lcd_cd_cmd_set = 0;
    LCD_CAM.lcd_misc.lcd_cd_idle_edge = 0;

    LCD_CAM.lcd_data_dout_mode.val = 0; /* no per-lane output delay */

    /* Reset the peripheral state and its async FIFO before starting. */
    LCD_CAM.lcd_user.lcd_reset = 1;
    LCD_CAM.lcd_misc.lcd_afifo_reset = 1;
}

/* -------------------------------------------------------------------------- */
/* TRANSPORT START/STOP — verified start with retry                           */
/*                                                                            */
/* The LCD_CAM start sequence is marginal: on a small fraction of attempts    */
/* (observed at cold boot AND after live reconfiguration) the peripheral      */
/* never begins consuming DMA data. The EOF counter is a perfect started-     */
/* ness oracle — the first EOF arrives ~14.2 ms after any good start — so     */
/* start is verified and retried instead of trusted.                          */
/* -------------------------------------------------------------------------- */

static void transport_stop()
{
    if (s_dma_chan == nullptr || !s_transport_active) {
        return;
    }

    /* Consumer first, then producer: stopping the LCD before GDMA means
     * we never force an underrun mid-word. */
    LCD_CAM.lcd_user.lcd_start = 0;
    LCD_CAM.lcd_user.lcd_update = 1;

    ESP_ERROR_CHECK(gdma_stop(s_dma_chan));
    ESP_ERROR_CHECK(gdma_reset(s_dma_chan));
    s_transport_active = false;

    LCD_CAM.lcd_user.lcd_reset = 1;
    LCD_CAM.lcd_misc.lcd_afifo_reset = 1;

    __atomic_store_n(&s_flip_pending, false, __ATOMIC_RELAXED);
    xSemaphoreTake(s_flip_done, 0); /* drain any in-flight give */

    /* Hand every panel pin back to plain GPIO output. Keep active-low row
     * OE high so no row conducts during register writes or restart retries. */
    for (size_t lane = 0; lane < LANE_COUNT; lane++) {
        esp_rom_gpio_connect_out_signal(s_lane_gpio[lane],
                                        SIG_GPIO_OUT_IDX, false, false);
        gpio_set_level(s_lane_gpio[lane],
                       (s_lane_gpio[lane] == PIN_ROW_OE_N) ? 1 : 0);
    }
#if FRAME_SYNC_GPIO >= 0
    esp_rom_gpio_connect_out_signal(static_cast<gpio_num_t>(FRAME_SYNC_GPIO),
                                    SIG_GPIO_OUT_IDX, false, false);
    gpio_set_level(static_cast<gpio_num_t>(FRAME_SYNC_GPIO), 0);
#endif
}

static bool transport_try_start()
{
    route_lcd_gpio();

    LCD_CAM.lcd_user.lcd_reset = 1;
    LCD_CAM.lcd_misc.lcd_afifo_reset = 1;
    esp_rom_delay_us(10);

    /* Start at the FRONT ring's head: its first words are VSYNC, and the
     * HX chain state matches (freshly cleared on reconfig, cold on boot).
     * Ring contents (the current frame) are untouched. */
    ESP_ERROR_CHECK(gdma_start(
        s_dma_chan, reinterpret_cast<intptr_t>(&s_desc[s_front][0])));
    s_transport_active = true;

    /* Let GDMA prefill the FIFO from PSRAM before the LCD starts. */
    esp_rom_delay_us(200);

    LCD_CAM.lcd_user.lcd_update = 1;
    LCD_CAM.lcd_user.lcd_start = 1;

    /* Verify: allow four upload periods for the first EOF. */
    const uint32_t baseline =
        __atomic_load_n(&s_eof_count, __ATOMIC_RELAXED);
    const int64_t deadline = esp_timer_get_time() + 60000;
    while (esp_timer_get_time() < deadline) {
        if (__atomic_load_n(&s_eof_count, __ATOMIC_RELAXED) != baseline) {
            return true;
        }
        vTaskDelay(1);
    }
    return false;
}

/* Returns true if streaming EOFs appear within the retry budget. */
static bool transport_start_nonfatal()
{
    for (int attempt = 1; attempt <= 10; attempt++) {
        if (transport_try_start()) {
            if (attempt > 1) {
                ESP_LOGW(TAG, "transport started on attempt %d", attempt);
            }
            return true;
        }
        ESP_LOGW(TAG, "start attempt %d: no EOF within 60 ms; full "
                      "protocol reset", attempt);

        /* A failed attempt may have emitted a partial ring: HX could sit
         * at a non-multiple-of-scan-rows position and the ICND data port may
         * hold a partial packet. Restore the exact known state a sweep
         * transition uses, not just peripheral resets. */
        transport_stop();
        hx_clear_chain_bitbang();
        icnd_start_memory_protocol_bitbang();
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return false;
}

/* Stream down: started by the app, but stopped and blank, after a stall or
 * while held by hub75_icnd2153_hold(). Flash writes block the DMA's PSRAM
 * reads (with XIP from PSRAM too), and a long run of them (an OTA update)
 * defeats every restart, so the board never reboots for this: frames keep
 * going into the rings, and presents retry a restart every RESTART_RETRY_US
 * until the stream runs again. */
static bool s_transport_down = false;
static bool s_output_held = false;
static int64_t s_down_since_us = 0;
static int64_t s_next_restart_us = 0;
static uint32_t s_restart_attempts = 0;
static constexpr int64_t RESTART_RETRY_US = 250000;

static void transport_go_down()
{
    transport_stop();
    if (!s_transport_down) {
        s_transport_down = true;
        s_down_since_us = esp_timer_get_time();
        s_restart_attempts = 0;
    }
    s_next_restart_us = esp_timer_get_time() + RESTART_RETRY_US;
}

/* One restart on the front ring, with the protocol reset a start retry
 * uses. Leaves the stream down and blank if it does not come up. */
static bool transport_try_restart()
{
    s_restart_attempts++;
    hx_clear_chain_bitbang();
    icnd_start_memory_protocol_bitbang();
    if (transport_try_start()) {
        ESP_LOGW(TAG, "panel stream restarted after %lld ms (%lu attempts)",
                 static_cast<long long>(
                     (esp_timer_get_time() - s_down_since_us) / 1000),
                 static_cast<unsigned long>(s_restart_attempts));
        s_transport_down = false;
        return true;
    }
    transport_stop();
    s_next_restart_us = esp_timer_get_time() + RESTART_RETRY_US;
    return false;
}

static void transport_start()
{
    s_transport_down = false;
    if (s_output_held) {
        transport_go_down();
        ESP_LOGI(TAG, "panel stream held: it starts on release");
        return;
    }
    if (!transport_start_nonfatal()) {
        ESP_LOGE(TAG, "transport failed to start after 10 attempts; "
                      "retrying in the background");
        transport_go_down();
    }
}

/* Used by live drive/settle reconfiguration before its definition in the
 * setup-helper section. This declaration must remain outside every test
 * preprocessor guard. */
static void initialize_gamma();



/* -------------------------------------------------------------------------- */
/* PRESENT — patch back ring, write back cache, retarget one pointer          */
/* -------------------------------------------------------------------------- */

static uint8_t back_ring()
{
    return s_front ^ 1U;
}

/* A flip normally completes within two uploads (about 25 ms). */
static constexpr uint32_t FLIP_TIMEOUT_MS = 100;
/* How much longer a late flip may still finish before the stream counts as
 * stalled. A held-off EOF interrupt is told apart by asking the GDMA, so the
 * grace only covers a stream that is late to switch. A stalled stream leaves
 * the panel frozen on one scan line, so it is stopped (blank) soon. */
static constexpr uint32_t FLIP_GRACE_MS = 100;

/* Which ring a descriptor address belongs to: 0, 1, or -1 for neither. */
static int ring_of_desc(uint32_t addr)
{
    for (int ring = 0; ring < 2; ring++) {
        const uint32_t first = reinterpret_cast<uint32_t>(&s_desc[ring][0]);
        const uint32_t last = reinterpret_cast<uint32_t>(
            &s_desc[ring][s_geo.desc_per_ring - 1]);
        if (addr >= first && addr <= last) {
            return ring;
        }
    }
    return -1;
}

/* What the GDMA is doing: the descriptor it is on, that descriptor's ring,
 * and whether it is advancing. One descriptor lasts about 0.2 ms, so a
 * running channel is always on another one 1 ms later. */
struct DmaProbe {
    uint32_t addr;
    int ring;
    bool moving;
};

static DmaProbe probe_dma()
{
    const uint32_t before = GDMA.channel[s_gdma_chan_id].out.dscr;
    esp_rom_delay_us(1000);
    const uint32_t after = GDMA.channel[s_gdma_chan_id].out.dscr;
    return DmaProbe{after, ring_of_desc(after), after != before};
}

/* Flip with the stream stopped (down, held, or not started): nothing reads
 * the rings, so the new frame is current at once. When the stream is down
 * and a restart is due, restart it on that frame. */
static void flip_while_stopped(uint8_t back)
{
    s_desc[back][s_geo.desc_per_ring - 1].next = &s_desc[back][0];
    s_front = back;
    if (s_transport_down && !s_output_held &&
        esp_timer_get_time() >= s_next_restart_us) {
        transport_try_restart();
    }
}

static void flip_locked(uint8_t back)
{
    if (!s_transport_active) {
        flip_while_stopped(back);
        return;
    }

    const uint8_t front = s_front;

    /* Drain a give left over from a flip that finished late (see below). */
    xSemaphoreTake(s_flip_done, 0);

    /* Back ring must self-loop before we route traffic into it. */
    const size_t last = s_geo.desc_per_ring - 1;

    s_desc[back][last].next = &s_desc[back][0];

    __atomic_store_n(&s_flip_watch_addr,
                     reinterpret_cast<uint32_t>(&s_desc[back][last]),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&s_flip_pending, true, __ATOMIC_RELEASE);

    /* Single aligned pointer store; DMA picks it up at the next upload
     * boundary. Descriptors are in internal (uncached) DRAM, so no msync. */
    __atomic_store_n(&s_desc[front][last].next,
                     &s_desc[back][0], __ATOMIC_RELEASE);

    /* Worst case: retarget lands just after the boundary -> ~2 uploads. */
    const int64_t start_us = esp_timer_get_time();
    if (xSemaphoreTake(s_flip_done, pdMS_TO_TICKS(FLIP_TIMEOUT_MS)) == pdTRUE) {
        s_front = back;
        return;
    }

    /* No EOF in time: the retarget is published, so the hardware may or may
     * not have switched rings. Ask the GDMA which descriptor it is on rather
     * than trusting the interrupt, and give a late flip FLIP_GRACE_MS more. */
    const int64_t deadline_us =
        start_us + static_cast<int64_t>(FLIP_TIMEOUT_MS + FLIP_GRACE_MS) * 1000;
    DmaProbe first = {};
    DmaProbe probe = {};
    bool probed = false;
    do {
        probe = probe_dma();
        if (!probed) {
            first = probe;
            probed = true;
        }
        if (probe.moving && probe.ring == back) {
            /* The switch happened; only its EOF interrupt is late. A give
             * that still arrives is drained at the next flip. */
            __atomic_store_n(&s_flip_pending, false, __ATOMIC_RELAXED);
            ESP_LOGW(TAG, "flip: EOF interrupt held off %lld ms; the DMA was "
                          "already on the new frame",
                     static_cast<long long>(
                         (esp_timer_get_time() - start_us) / 1000));
            s_front = back;
            return;
        }
        if (xSemaphoreTake(s_flip_done, pdMS_TO_TICKS(10)) == pdTRUE) {
            ESP_LOGW(TAG, "flip: finished %lld ms late; at %u ms the DMA was "
                          "%s on ring %d",
                     static_cast<long long>(
                         (esp_timer_get_time() - start_us) / 1000),
                     static_cast<unsigned>(FLIP_TIMEOUT_MS),
                     first.moving ? "running" : "stopped", first.ring);
            s_front = back;
            return;
        }
    } while (esp_timer_get_time() < deadline_us);

    /* Stalled (typically a flash write): stop and blank the stream, make the
     * back ring, which holds the new frame, the front, and restart on it now.
     * If the flash is still busy, the stream stays down and later presents
     * retry. */
    ESP_LOGW(TAG, "flip: no EOF for %lld ms, DMA %s at 0x%08lx (ring %d); "
                  "stopping the panel stream until it can run",
             static_cast<long long>((esp_timer_get_time() - start_us) / 1000),
             probe.moving ? "running" : "stopped",
             static_cast<unsigned long>(probe.addr), probe.ring);
    transport_go_down();
    s_front = back;
    transport_try_restart();
}

/* Public: hold or release the panel stream (hub75_icnd2153.h). */
extern "C" void hub75_icnd2153_hold(bool hold)
{
    if (s_present_mutex == nullptr) {
        return; /* driver not initialized */
    }
    xSemaphoreTake(s_present_mutex, portMAX_DELAY);
    if (hold && !s_output_held) {
        s_output_held = true;
        if (s_transport_active) {
            transport_go_down();
        }
        ESP_LOGI(TAG, "panel stream held");
    } else if (!hold && s_output_held) {
        s_output_held = false;
        ESP_LOGI(TAG, "panel stream released");
        if (s_transport_down) {
            transport_try_restart();
        }
    }
    xSemaphoreGive(s_present_mutex);
}

/*
 * Present the canvas.
 *
 * Diffs the canvas against the back ring's shadow, patches only changed
 * pixels, writes back only the touched cache lines, flips at the upload
 * boundary, then records the canvas as that ring's new shadow. If
 * nothing changed, no flip occurs.
 */
static void present()
{
    xSemaphoreTake(s_present_mutex, portMAX_DELAY);

    const int64_t t0 = esp_timer_get_time();
    const uint8_t back = back_ring();
    const uint8_t *shadow = s_shadow[back];

    memset(s_line_dirty, 0, sizeof(s_line_dirty));

    uint32_t changed = 0;
    for (uint16_t y = 0; y < s_geo.height; y++) {
        for (uint16_t x = 0; x < s_geo.width; x++) {
            const size_t i =
                ((static_cast<size_t>(y) * s_geo.width) + x) * 3U;
            if (s_canvas[i] != shadow[i] ||
                s_canvas[i + 1] != shadow[i + 1] ||
                s_canvas[i + 2] != shadow[i + 2]) {
                ring_set_pixel(back, x, y, s_canvas[i],
                               s_canvas[i + 1], s_canvas[i + 2]);
                changed++;
            }
        }
    }

    if (changed == 0) {
        /* With the stream down, presents are what retry the restart: flip
         * anyway, to the back ring, which already holds the canvas. */
        if (s_transport_down) {
            flip_while_stopped(back);
        }
        xSemaphoreGive(s_present_mutex);
        return;
    }

    uint32_t lines = 0;
    uint32_t bytes = 0;
    msync_dirty_lines(back, &lines, &bytes);

    const int64_t t1 = esp_timer_get_time();

    flip_locked(back);
    memcpy(s_shadow[back], s_canvas, s_geo.canvas_bytes);

    s_present_px = changed;
    s_present_lines = lines;
    s_present_sync_bytes = bytes;
    s_present_work_us = static_cast<uint32_t>(t1 - t0);

    xSemaphoreGive(s_present_mutex);
}

/*
 * Present the canvas while overriding one helper pixel with an exact raw
 * 16-bit GREEN PWM code. The helper location is forced into the inactive ring
 * even when its canvas marker is unchanged, so this routine is correct without
 * relying on gamma-table mutation or shadow side effects.
 */
static void present_with_raw_green_helper(uint16_t helper_pwm)
{
    /* (72, 38) on the 80x40 P3: same offset from the lower-right corner. */
    const uint16_t HELPER_X = static_cast<uint16_t>(s_geo.width - 8U);
    const uint16_t HELPER_Y = static_cast<uint16_t>(s_geo.height - 2U);

    xSemaphoreTake(s_present_mutex, portMAX_DELAY);

    const int64_t t0 = esp_timer_get_time();
    const uint8_t back = back_ring();
    const uint8_t *shadow = s_shadow[back];

    memset(s_line_dirty, 0, sizeof(s_line_dirty));

    uint32_t changed = 0;
    for (uint16_t y = 0; y < s_geo.height; y++) {
        for (uint16_t x = 0; x < s_geo.width; x++) {
            const size_t i =
                ((static_cast<size_t>(y) * s_geo.width) + x) * 3U;
            const bool helper = (x == HELPER_X && y == HELPER_Y);
            const bool canvas_changed =
                s_canvas[i] != shadow[i] ||
                s_canvas[i + 1] != shadow[i + 1] ||
                s_canvas[i + 2] != shadow[i + 2];

            if (helper) {
                ring_set_pixel_raw16(back, x, y, 0, helper_pwm, 0);
                changed++;
            } else if (canvas_changed) {
                ring_set_pixel(back, x, y, s_canvas[i],
                               s_canvas[i + 1], s_canvas[i + 2]);
                changed++;
            }
        }
    }

    uint32_t lines = 0;
    uint32_t bytes = 0;
    msync_dirty_lines(back, &lines, &bytes);

    const int64_t t1 = esp_timer_get_time();

    flip_locked(back);
    memcpy(s_shadow[back], s_canvas, s_geo.canvas_bytes);

    s_present_px = changed;
    s_present_lines = lines;
    s_present_sync_bytes = bytes;
    s_present_work_us = static_cast<uint32_t>(t1 - t0);

    xSemaphoreGive(s_present_mutex);
}

/*
 * Change drive and post-row OE settling live. Both parameters are encoded
 * into the waveform: drive through s_gamma16[], settle through ROW_OE_N
 * bits on the first post-advance GCLK pulses. Rebuild only the inactive
 * ring, flip at an upload boundary, then rebuild the other ring. Never
 * rewrite the ring DMA is currently reading.
 *
 * Both rings are rebuilt from the frame on screen (the front ring's
 * shadow), never from s_canvas: set_brightness()/set_intensity() may run
 * in another task while the app is drawing its next frame. Built from the
 * canvas, the flip could leave the older frame on screen with the newer
 * one in the back ring, so present() found nothing to change and never
 * flipped (the clock's brightness menu showed the previous level), or a
 * ring could encode a half-drawn frame its shadow did not record. The
 * next flip_buffer() presents the canvas as usual.
 */
static void apply_drive_and_settle(float drive, uint16_t settle)
{
    xSemaphoreTake(s_present_mutex, portMAX_DELAY);

    s_max_drive = drive;
    s_oe_settle = settle;
    initialize_gamma();

    const uint8_t front = s_front;
    uint8_t back = back_ring();
    memcpy(s_shadow[back], s_shadow[front], s_geo.canvas_bytes);
    build_ring(s_ring[back], s_shadow[back]);
    ring_writeback_full(back);
    flip_locked(back);

    /* The retired ring already holds the same frame: re-encode it. */
    back = back_ring();
    build_ring(s_ring[back], s_shadow[back]);
    ring_writeback_full(back);

    xSemaphoreGive(s_present_mutex);
}

static void apply_drive(float drive)
{
    apply_drive_and_settle(drive, s_oe_settle);
}

/* The adaptive limiter is a group property: one changed pixel can change the
 * encoded ceiling of other, unchanged pixels in the same row/half/colour.
 * For this acceptance build, every presentation completely rebuilds ONLY the
 * inactive ring, writes it back, and then flips at the verified GDMA boundary.
 * The active ring is never modified. On the next presentation the retired ring
 * is inactive and is rebuilt from the complete canonical canvas before reuse. */
static void present_full_conditioned()
{
    xSemaphoreTake(s_present_mutex, portMAX_DELAY);

    const int64_t t0 = esp_timer_get_time();

    const uint8_t back = back_ring();
    build_ring(s_ring[back], s_canvas);
    ring_writeback_full(back);
    memcpy(s_shadow[back], s_canvas, s_geo.canvas_bytes);

    /* flip_locked() returns only after the new ring has completed an upload,
     * so the transaction is frame-atomic and the former front is retired. */
    flip_locked(back);

    s_present_px = static_cast<uint32_t>(s_geo.width) * s_geo.height;
    s_present_lines = static_cast<uint32_t>(s_geo.ring_lines);
    s_present_sync_bytes = static_cast<uint32_t>(s_geo.ring_bytes_padded);
    s_present_work_us = static_cast<uint32_t>(esp_timer_get_time() - t0);

    xSemaphoreGive(s_present_mutex);
}



static void rebuild_both_rings_locked()
{
    uint8_t back = back_ring();
    build_ring(s_ring[back], s_canvas);
    ring_writeback_full(back);
    memcpy(s_shadow[back], s_canvas, s_geo.canvas_bytes);
    flip_locked(back);

    back = back_ring();
    build_ring(s_ring[back], s_canvas);
    ring_writeback_full(back);
    memcpy(s_shadow[back], s_canvas, s_geo.canvas_bytes);
}

static void initialize_gamma()
{
    const float ceiling = 65535.0f * s_max_drive;

    for (uint32_t i = 0; i < 256; i++) {
        const float n = static_cast<float>(i) / 255.0f;
        const float c = (s_gamma_exponent == 1.0f)
                            ? n
                            : __builtin_powf(n, s_gamma_exponent);
        s_gamma16[i] = static_cast<uint16_t>(c * ceiling + 0.5f);
    }

    ESP_LOGI(TAG, "gamma=%.2f max_drive=%.2f -> level 255 = %u/65535",
             static_cast<double>(s_gamma_exponent),
             static_cast<double>(s_max_drive),
             static_cast<unsigned>(s_gamma16[255]));
}

static void allocate_and_build_rings()
{
    for (uint8_t r = 0; r < 2; r++) {
        s_ring[r] = static_cast<uint16_t *>(heap_caps_aligned_alloc(
            CACHE_LINE, s_geo.ring_bytes_padded,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
        if (s_ring[r] == nullptr) {
            ESP_LOGE(TAG, "PSRAM ring %u allocation failed", r);
            abort();
        }
    }

    /* Build both rings black; padding stays zero. */
    static uint8_t black[MAX_CANVAS_BYTES]; /* zero-init BSS */
    memset(s_ring[0], 0, s_geo.ring_bytes_padded);
    memset(s_ring[1], 0, s_geo.ring_bytes_padded);
    build_ring(s_ring[0], black);
    build_ring(s_ring[1], black);

    /* Full writeback of both rings before DMA ever reads them. Shadows
     * are zero-initialized BSS = black, matching the black rings. */
    ring_writeback_full(0);
    ring_writeback_full(1);

    init_ring_descriptors(0);
    init_ring_descriptors(1);

    ESP_LOGI(TAG,
             "rings: 2 x %u B PSRAM @ %p / %p, %u desc x %u B chunks, "
             "packets=%u",
             static_cast<unsigned>(s_geo.ring_bytes), s_ring[0], s_ring[1],
             static_cast<unsigned>(s_geo.desc_per_ring),
             static_cast<unsigned>(DESC_CHUNK_BYTES),
             static_cast<unsigned>(s_geo.total_packets));
}



/* -------------------------------------------------------------------------- */
/* COMPLETE-LIBRARY ICND2153 PLATFORM DMA API                                 */
/* -------------------------------------------------------------------------- */

template <typename Pins>
static bool pins_are_unique(const Pins &p)
{
    const int pins[] = {
        static_cast<int>(p.r1),
        static_cast<int>(p.g1),
        static_cast<int>(p.b1),
        static_cast<int>(p.r2),
        static_cast<int>(p.g2),
        static_cast<int>(p.b2),
        static_cast<int>(p.a),
        static_cast<int>(p.b),
        static_cast<int>(p.c),
        static_cast<int>(p.lat),
        static_cast<int>(p.oe),
        static_cast<int>(p.clk),
    };

    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pins[i] < 0 || pins[i] >= static_cast<int>(GPIO_NUM_MAX)) {
            return false;
        }

        for (size_t j = i + 1; j < sizeof(pins) / sizeof(pins[0]); j++) {
            if (pins[i] == pins[j]) {
                return false;
            }
        }
    }

    return true;
}

static float clamp_unit_float(float value)
{
    if (value < 0.0f) {
        return 0.0f;
    }

    if (value > 1.0f) {
        return 1.0f;
    }

    return value;
}

static float effective_drive(uint8_t brightness, float intensity)
{
    return (static_cast<float>(brightness) / 255.0f) *
           clamp_unit_float(intensity);
}

static void canvas_set_pixel_physical(uint16_t x,
                                      uint16_t y,
                                      uint8_t r,
                                      uint8_t g,
                                      uint8_t b)
{
    if (x >= s_geo.width || y >= s_geo.height) {
        return;
    }

    uint8_t *pixel =
        &s_canvas[
            ((static_cast<size_t>(y) * s_geo.width) + x) * 3U];

    pixel[0] = r;
    pixel[1] = g;
    pixel[2] = b;
}

static void rebuild_both_rings_without_flip(float drive)
{
    if (s_present_mutex == nullptr ||
        s_ring[0] == nullptr ||
        s_ring[1] == nullptr) {
        return;
    }

    xSemaphoreTake(s_present_mutex, portMAX_DELAY);

    s_max_drive = drive;
    initialize_gamma();

    /* Re-encode what each ring holds, as apply_drive_and_settle() does. */
    for (uint8_t ring = 0; ring < 2; ring++) {
        build_ring(s_ring[ring], s_shadow[ring]);
        ring_writeback_full(ring);
    }

    xSemaphoreGive(s_present_mutex);
}

static void release_backend_resources()
{
    if (s_transport_active) {
        transport_stop();
    }

    if (s_dma_chan != nullptr) {
        gdma_disconnect(s_dma_chan);
        gdma_del_channel(s_dma_chan);
        s_dma_chan = nullptr;
    }

    periph_module_disable(PERIPH_LCD_CAM_MODULE);

    for (uint8_t ring = 0; ring < 2; ring++) {
        if (s_ring[ring] != nullptr) {
            heap_caps_free(s_ring[ring]);
            s_ring[ring] = nullptr;
        }
    }

    if (s_flip_done != nullptr) {
        vSemaphoreDelete(s_flip_done);
        s_flip_done = nullptr;
    }

    if (s_present_mutex != nullptr) {
        vSemaphoreDelete(s_present_mutex);
        s_present_mutex = nullptr;
    }

    /*
     * Leave every panel output in a defined non-conducting state.
     * HX6158H B/ROW_OE_N is active low, so it is held high.
     */
    for (size_t lane = 0; lane < LANE_COUNT; lane++) {
        const gpio_num_t pin = s_lane_gpio[lane];

        if (pin >= GPIO_NUM_0 && pin < GPIO_NUM_MAX) {
            esp_rom_gpio_connect_out_signal(
                pin, SIG_GPIO_OUT_IDX, false, false);
            gpio_set_direction(pin, GPIO_MODE_OUTPUT);
            gpio_set_level(pin, pin == PIN_ROW_OE_N ? 1 : 0);
        }
    }

    memset(s_canvas, 0, sizeof(s_canvas));
    memset(s_shadow, 0, sizeof(s_shadow));
    memset(s_sparse_count, 0, sizeof(s_sparse_count));
    memset(s_limiter_state, 0, sizeof(s_limiter_state));
    memset(s_line_dirty, 0, sizeof(s_line_dirty));

    s_front = 0;
    s_present_px = 0;
    s_present_lines = 0;
    s_present_sync_bytes = 0;
    s_present_work_us = 0;
    s_transport_active = false;
    s_transport_down = false;
    s_output_held = false;

    __atomic_store_n(&s_eof_count, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&s_flip_count, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&s_flip_pending, false, __ATOMIC_RELAXED);
    __atomic_store_n(&s_flip_watch_addr, 0U, __ATOMIC_RELAXED);
}

hub75::Icnd2153Dma::Icnd2153Dma(const Hub75Config &config)
    : PlatformDma(config)
{
}

hub75::Icnd2153Dma::~Icnd2153Dma()
{
    shutdown();
}

bool hub75::Icnd2153Dma::init()
{
    if (initialized_) {
        return true;
    }

    if (s_owner != nullptr && s_owner != this) {
        ESP_LOGE(TAG, "only one ICND2153 DMA instance is supported");
        return false;
    }

    /*
     * One double-buffered panel. The ICND2153 encoder owns the scan mapping;
     * it must not be passed through the standard HUB75 scan remapper. The
     * scan comes from the wiring enum and must agree with the height, so a
     * mismatched config is rejected here instead of drawing a shifted image.
     */
    uint8_t scan_rows = 0;
    uint8_t drivers = 0; /* 0: one per 16 columns */
    IcndMap map = IcndMap::ARITHMETIC;
    switch (config_.scan_wiring) {
        case Hub75ScanWiring::ICND2153_HX6158H_1_20:
            scan_rows = 20;
            break;
        case Hub75ScanWiring::ICND2153_HX6158H_1_16:
            scan_rows = 16;
            break;
        case Hub75ScanWiring::ICND2153_ICND2018_P5_64X32:
            scan_rows = hub75::ICND_P5_SCAN;
            drivers = hub75::ICND_P5_CHIPS;
            map = IcndMap::P5;
            break;
        default:
            break;
    }

    const uint16_t width = config_.panel_width;
    const uint16_t height = config_.panel_height;

    if (scan_rows == 0 ||
        height != 2U * scan_rows ||
        width == 0 ||
        (width % ICND_CHANNELS) != 0 ||
        (width / ICND_CHANNELS) > ICND_MAX_DRIVERS_PER_SLOT ||
        (map == IcndMap::P5 && (width != hub75::ICND_P5_WIDTH ||
                                height != hub75::ICND_P5_HEIGHT)) ||
        width > MAX_PANEL_WIDTH ||
        height > MAX_PANEL_HEIGHT ||
        !config_.double_buffer ||
        config_.layout_rows != 1 ||
        config_.layout_cols != 1 ||
        config_.layout != Hub75PanelLayout::HORIZONTAL) {
        ESP_LOGE(TAG,
                 "ICND2153 DMA: unsupported %ux%u (wiring scan %u). Needs one "
                 "horizontal double-buffered panel, width a multiple of 16 "
                 "(max %u), height = 2 x scan (max %u): "
                 "ICND2153_HX6158H_1_20 for 80x40, "
                 "ICND2153_HX6158H_1_16 or ICND2153_ICND2018_P5_64X32 "
                 "for 64x32",
                 static_cast<unsigned>(width), static_cast<unsigned>(height),
                 static_cast<unsigned>(scan_rows),
                 static_cast<unsigned>(MAX_PANEL_WIDTH),
                 static_cast<unsigned>(MAX_PANEL_HEIGHT));
        return false;
    }

    if (!pins_are_unique(config_.pins)) {
        ESP_LOGE(TAG, "invalid or duplicated ICND2153/HX6158H GPIO");
        return false;
    }

    /* The chip size, not the PSRAM heap: with XIP from PSRAM
     * (CONFIG_SPIRAM_XIP_FROM_PSRAM) code and read-only data take about
     * 1 MB of an 8 MB part. */
    const size_t psram_size = esp_psram_get_size();

    if (psram_size < 7U * 1024U * 1024U) {
        ESP_LOGE(TAG, "approximately 8 MB octal PSRAM is required (found %u KB)",
                 static_cast<unsigned>(psram_size / 1024U));
        return false;
    }

    s_geo = make_geometry(width, height, scan_rows, drivers);
    if (s_geo.desc_per_ring > MAX_DESC_PER_RING ||
        s_geo.total_packets > MAX_TOTAL_PACKETS ||
        s_geo.canvas_bytes > MAX_CANVAS_BYTES ||
        s_geo.ring_lines > MAX_RING_LINES) {
        ESP_LOGE(TAG, "ICND2153 geometry exceeds the static buffer limits");
        return false;
    }

    s_map = map;
    if (!build_pixel_map()) {
        return false;
    }

    s_config = config_;
    s_owner = this;

    s_lane_gpio[LANE_R1] = PIN_R1;
    s_lane_gpio[LANE_G1] = PIN_G1;
    s_lane_gpio[LANE_B1] = PIN_B1;
    s_lane_gpio[LANE_R2] = PIN_R2;
    s_lane_gpio[LANE_G2] = PIN_G2;
    s_lane_gpio[LANE_B2] = PIN_B2;
    s_lane_gpio[LANE_DCLK] = PIN_DCLK;
    s_lane_gpio[LANE_LE] = PIN_LE;
    s_lane_gpio[LANE_GCLK] = PIN_GCLK;
    s_lane_gpio[LANE_ROW_A] = PIN_ROW_A;
    s_lane_gpio[LANE_ROW_OE_N] = PIN_ROW_OE_N;
    s_lane_gpio[LANE_ROW_C] = PIN_ROW_C;

    /*
     * Accepted hardware baseline. REG2=0xFFFF is the maximum tested opaque
     * candidate value; it is not treated as a calibrated current setting.
     */
    s_icnd_cfg.reg1 = make_reg1(s_geo.scan_rows); /* 0x1370 @1/20, 0x0F70 @1/16 */
    s_icnd_cfg.reg2 = 0xFFFF;
    s_icnd_cfg.reg3 = 0x40FC;
    s_icnd_cfg.reg4 = 0x0000;
    s_icnd_cfg.dbg = 0x0000;

    s_gamma_exponent = 2.2f;
    s_max_drive = effective_drive(basis_brightness_, intensity_);

    /*
     * The accepted full-pattern, 2x2 bounce, and seven-colour scroll run was
     * clean without sparse conditioning.
     */
    s_sparse_limit_enabled = false;
    s_sparse_pwm_cap = 0x8000;

    memset(s_canvas, 0, sizeof(s_canvas));
    memset(s_shadow, 0, sizeof(s_shadow));
    memset(s_limiter_state, 0, sizeof(s_limiter_state));
    memset(s_sparse_count, 0, sizeof(s_sparse_count));
    memset(s_line_dirty, 0, sizeof(s_line_dirty));

    s_front = 0;
    s_transport_active = false;
    s_transport_down = false;
    s_output_held = false;

    __atomic_store_n(&s_eof_count, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&s_flip_count, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&s_flip_pending, false, __ATOMIC_RELAXED);
    __atomic_store_n(&s_flip_watch_addr, 0U, __ATOMIC_RELAXED);

    initialize_gamma();

    s_present_mutex = xSemaphoreCreateMutex();
    if (s_present_mutex == nullptr) {
        ESP_LOGE(TAG, "failed to allocate presentation mutex");
        s_owner = nullptr;
        return false;
    }

    initialize_panel_gpio_bitbang();
    hx_clear_chain_bitbang();
    icnd_start_memory_protocol_bitbang();

    allocate_and_build_rings();
    initialize_gdma();
    initialize_lcd_cam();
    route_lcd_gpio();

    initialized_ = true;
    transfer_running_ = false;

    ESP_LOGI(TAG,
             "ICND2153 DMA initialized: %ux%u 1/%u scan, %u drivers/chain, "
             "%s map, REG1=0x%04X "
             "REG2=0x%04X REG3=0x%04X gamma=%.2f "
             "brightness=%u intensity=%.3f PWM255=%u ring=%u words",
             s_geo.width,
             s_geo.height,
             s_geo.scan_rows,
             s_geo.drivers_per_chain,
             (s_map == IcndMap::P5) ? "P5" : "arithmetic",
             s_icnd_cfg.reg1,
             s_icnd_cfg.reg2,
             s_icnd_cfg.reg3,
             static_cast<double>(s_gamma_exponent),
             static_cast<unsigned>(basis_brightness_),
             static_cast<double>(intensity_),
             static_cast<unsigned>(s_gamma16[255]),
             static_cast<unsigned>(s_geo.ring_words));

    return true;
}

void hub75::Icnd2153Dma::start_transfer()
{
    if (!initialized_) {
        ESP_LOGE(TAG, "start_transfer called before init");
        return;
    }

    if (transfer_running_) {
        return;
    }

    /*
     * PlatformDma::start_transfer() cannot report an error. Use the validated
     * retry-and-verify path and fail loudly if the LCD_CAM/GDMA stream cannot
     * produce EOF events.
     */
    transport_start();

    transfer_running_ = true;

    const uint32_t eof =
        __atomic_load_n(&s_eof_count, __ATOMIC_RELAXED);

    /* PLL_F160M / LCD_CLK_DIV_NUM sample clock, one ring word per sample. */
    const double uploads_per_s =
        (160.0e6 / LCD_CLK_DIV_NUM) / static_cast<double>(s_geo.ring_words);

    ESP_LOGI(TAG,
             "ICND2153 transfer started: eof=%u, expected uploads=%.2f/s",
             static_cast<unsigned>(eof), uploads_per_s);
}

void hub75::Icnd2153Dma::stop_transfer()
{
    if (!initialized_) {
        return;
    }

    if (s_transport_active) {
        transport_stop();
    }
    s_transport_down = false; /* stopped on purpose: nothing to restart */

    transfer_running_ = false;
}

void hub75::Icnd2153Dma::shutdown()
{
    if (!initialized_ && s_owner != this) {
        return;
    }

    stop_transfer();
    release_backend_resources();

    initialized_ = false;
    transfer_running_ = false;

    if (s_owner == this) {
        s_owner = nullptr;
    }

    ESP_LOGI(TAG, "ICND2153 DMA shutdown complete");
}

void hub75::Icnd2153Dma::set_basis_brightness(uint8_t brightness)
{
    basis_brightness_ = brightness;

    if (!initialized_) {
        return;
    }

    const float drive =
        effective_drive(basis_brightness_, intensity_);

    /*
     * apply_drive() rebuilds the inactive ring, flips at a verified EOF, and
     * then rebuilds the retired ring. Before streaming begins there is no EOF
     * to wait for, so both rings are rebuilt directly instead. Neither reads
     * the canvas, so this is safe to call from any task.
     */
    if (transfer_running_) {
        apply_drive(drive);
    } else {
        rebuild_both_rings_without_flip(drive);
    }

    ESP_LOGD(TAG,
             "basis brightness=%u effective_drive=%.4f",
             static_cast<unsigned>(basis_brightness_),
             static_cast<double>(drive));
}

void hub75::Icnd2153Dma::set_intensity(float intensity)
{
    intensity_ = clamp_unit_float(intensity);

    if (!initialized_) {
        return;
    }

    const float drive =
        effective_drive(basis_brightness_, intensity_);

    if (transfer_running_) {
        apply_drive(drive);
    } else {
        rebuild_both_rings_without_flip(drive);
    }

    ESP_LOGD(TAG,
             "intensity=%.4f effective_drive=%.4f",
             static_cast<double>(intensity_),
             static_cast<double>(drive));
}

void hub75::Icnd2153Dma::set_rotation(Hub75Rotation rotation)
{
    rotation_ = rotation;
}

void hub75::Icnd2153Dma::draw_pixels(
    uint16_t dst_x,
    uint16_t dst_y,
    uint16_t width,
    uint16_t height,
    const uint8_t *buffer,
    Hub75PixelFormat format,
    Hub75ColorOrder color_order,
    bool big_endian)
{
    if (buffer == nullptr || width == 0 || height == 0) {
        return;
    }

    const uint16_t logical_width =
        RotationTransform::get_rotated_width(
            s_geo.width, s_geo.height, rotation_);
    const uint16_t logical_height =
        RotationTransform::get_rotated_height(
            s_geo.width, s_geo.height, rotation_);

    if (dst_x >= logical_width || dst_y >= logical_height) {
        return;
    }

    const uint16_t clipped_width =
        static_cast<uint16_t>(
            (static_cast<uint32_t>(dst_x) + width > logical_width)
                ? logical_width - dst_x
                : width);
    const uint16_t clipped_height =
        static_cast<uint16_t>(
            (static_cast<uint32_t>(dst_y) + height > logical_height)
                ? logical_height - dst_y
                : height);

    for (uint16_t sy = 0; sy < clipped_height; sy++) {
        for (uint16_t sx = 0; sx < clipped_width; sx++) {
            const size_t source_pixel =
                static_cast<size_t>(sy) * width + sx;

            uint8_t r = 0;
            uint8_t g = 0;
            uint8_t b = 0;

            switch (format) {
                case Hub75PixelFormat::RGB888: {
                    const uint8_t *src =
                        buffer + source_pixel * 3U;

                    r = src[0];
                    g = src[1];
                    b = src[2];
                    break;
                }

                case Hub75PixelFormat::RGB888_32: {
                    const uint8_t *src =
                        buffer + source_pixel * 4U;

                    /*
                     * Big-endian:    x, R, G, B
                     * Little-endian: B, G, R, x
                     */
                    if (big_endian) {
                        r = src[1];
                        g = src[2];
                        b = src[3];
                    } else {
                        b = src[0];
                        g = src[1];
                        r = src[2];
                    }
                    break;
                }

                case Hub75PixelFormat::RGB565: {
                    const uint8_t *src =
                        buffer + source_pixel * 2U;

                    const uint16_t value =
                        big_endian
                            ? static_cast<uint16_t>(
                                  (static_cast<uint16_t>(src[0]) << 8) |
                                  src[1])
                            : static_cast<uint16_t>(
                                  (static_cast<uint16_t>(src[1]) << 8) |
                                  src[0]);

                    const uint8_t r5 =
                        static_cast<uint8_t>((value >> 11) & 0x1F);
                    const uint8_t g6 =
                        static_cast<uint8_t>((value >> 5) & 0x3F);
                    const uint8_t b5 =
                        static_cast<uint8_t>(value & 0x1F);

                    r = static_cast<uint8_t>(
                        (static_cast<uint16_t>(r5) * 255U + 15U) / 31U);
                    g = static_cast<uint8_t>(
                        (static_cast<uint16_t>(g6) * 255U + 31U) / 63U);
                    b = static_cast<uint8_t>(
                        (static_cast<uint16_t>(b5) * 255U + 15U) / 31U);
                    break;
                }

                default:
                    return;
            }

            /*
             * color_order applies to RGB888 and RGB888_32. RGB565 already has
             * a fixed R5:G6:B5 bit assignment.
             */
            if (format != Hub75PixelFormat::RGB565 &&
                color_order == Hub75ColorOrder::BGR) {
                const uint8_t tmp = r;
                r = b;
                b = tmp;
            }

            Coords physical = {
                static_cast<uint16_t>(dst_x + sx),
                static_cast<uint16_t>(dst_y + sy),
            };

            if (rotation_ != Hub75Rotation::ROTATE_0) {
                physical = RotationTransform::apply(
                    physical, rotation_, s_geo.width, s_geo.height);
            }

            canvas_set_pixel_physical(
                physical.x, physical.y, r, g, b);
        }
    }
}

void hub75::Icnd2153Dma::clear()
{
    memset(s_canvas, 0, sizeof(s_canvas));
}

void hub75::Icnd2153Dma::fill(
    uint16_t x,
    uint16_t y,
    uint16_t width,
    uint16_t height,
    uint8_t r,
    uint8_t g,
    uint8_t b)
{
    if (width == 0 || height == 0) {
        return;
    }

    const uint16_t logical_width =
        RotationTransform::get_rotated_width(
            s_geo.width, s_geo.height, rotation_);
    const uint16_t logical_height =
        RotationTransform::get_rotated_height(
            s_geo.width, s_geo.height, rotation_);

    if (x >= logical_width || y >= logical_height) {
        return;
    }

    const uint16_t x_end =
        static_cast<uint16_t>(
            (static_cast<uint32_t>(x) + width > logical_width)
                ? logical_width
                : x + width);
    const uint16_t y_end =
        static_cast<uint16_t>(
            (static_cast<uint32_t>(y) + height > logical_height)
                ? logical_height
                : y + height);

    /*
     * Preserve the direct contiguous fast path for the normal orientation.
     */
    if (rotation_ == Hub75Rotation::ROTATE_0) {
        for (uint16_t py = y; py < y_end; py++) {
            uint8_t *pixel =
                &s_canvas[
                    ((static_cast<size_t>(py) * s_geo.width) + x) * 3U];

            for (uint16_t px = x; px < x_end; px++) {
                *pixel++ = r;
                *pixel++ = g;
                *pixel++ = b;
            }
        }

        return;
    }

    for (uint16_t py = y; py < y_end; py++) {
        for (uint16_t px = x; px < x_end; px++) {
            Coords physical = {px, py};
            physical = RotationTransform::apply(
                physical, rotation_, s_geo.width, s_geo.height);

            canvas_set_pixel_physical(
                physical.x, physical.y, r, g, b);
        }
    }
}

void hub75::Icnd2153Dma::flip_buffer()
{
    if (!initialized_ || !transfer_running_) {
        return;
    }

    if (s_sparse_limit_enabled) {
        present_full_conditioned();
    } else {
        present();
    }
}

