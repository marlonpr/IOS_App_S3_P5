// SPDX-License-Identifier: MIT
//
// Pixel map for the P5 64x32 ICND2153 + ICND2018 panel (Absen OF5S-A5-1),
// used by Hub75ScanWiring::ICND2153_ICND2018_P5_64X32.
//
// Measured from probe photos (Dec 2026): this map reproduces all eight test
// photos, taken under two different drivers.
//
// Orientation: landscape, LED side, with the HUB75 input connector behind
// the right half. (0,0) is the top-left LED.
//
//   * Two data lanes: R1/G1/B1 feed the right half (x 32-63), R2/G2/B2 the
//     left half (x 0-31). Each lane is one chain of 6 ICND2153 per colour.
//   * Each chip drives a block of 10 or 11 columns by 16 rows. Chip at chain
//     position p (1 = nearest the input) is the latch word 6 - p:
//         columns (x % 32)   rows 0-15   rows 16-31
//              0-9            word 0      word 1
//             10-20           word 2      word 3
//             21-31           word 4      word 5
//   * Inside a block the ICND2153 output picks the row: channel = y % 16.
//   * The 8 ICND2018 (64 switches) drive COLUMNS, not rows: 1/16 scan where
//     scan line l lights columns 15-l, 31-l, 47-l and 63-l.
//     So line = 15 - (x % 16).
//
// That last point is why images drawn for an ordinary panel come out turned
// by 90 degrees on this one.
#pragma once

#include <stdint.h>

namespace hub75 {

struct IcndSlot {
  uint8_t line;     // ICND2153 scan line / SRAM row
  uint8_t section;  // word position in one latch: 0 = shifted first = farthest chip
  uint8_t channel;  // ICND2153 output 0-15
  uint8_t lane;     // 0 = R1G1B1, 1 = R2G2B2
};

static constexpr uint16_t ICND_P5_WIDTH = 64;
static constexpr uint16_t ICND_P5_HEIGHT = 32;
static constexpr uint8_t ICND_P5_CHIPS = 6;   // ICND2153 per colour line per lane
static constexpr uint8_t ICND_P5_SCAN = 16;   // scan lines

// Caller guarantees x < 64, y < 32.
constexpr IcndSlot icnd2153_p5_slot(uint16_t x, uint16_t y) {
  const uint8_t xh = static_cast<uint8_t>(x % 32);
  const uint8_t region = (xh < 10) ? 0 : ((xh < 21) ? 1 : 2);

  IcndSlot s{};
  s.lane = (x < 32) ? 1 : 0;
  s.section = static_cast<uint8_t>(2 * region + y / 16);
  s.channel = static_cast<uint8_t>(y % 16);
  s.line = static_cast<uint8_t>(15 - (x % 16));
  return s;
}

}  // namespace hub75
