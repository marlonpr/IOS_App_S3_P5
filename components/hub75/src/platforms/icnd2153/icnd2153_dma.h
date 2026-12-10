#pragma once

#include "../platform_dma.h"

namespace hub75 {

class Icnd2153Dma final : public PlatformDma {
 public:
  explicit Icnd2153Dma(const Hub75Config &config);
  ~Icnd2153Dma() override;

  Icnd2153Dma(const Icnd2153Dma &) = delete;
  Icnd2153Dma &operator=(const Icnd2153Dma &) = delete;

  bool init() override;
  void shutdown() override;

  void start_transfer() override;
  void stop_transfer() override;

  void set_basis_brightness(uint8_t brightness) override;
  void set_intensity(float intensity) override;
  void set_rotation(Hub75Rotation rotation) override;

  void draw_pixels(uint16_t x,
                   uint16_t y,
                   uint16_t w,
                   uint16_t h,
                   const uint8_t *buffer,
                   Hub75PixelFormat format,
                   Hub75ColorOrder color_order,
                   bool big_endian) override;

  void clear() override;

  void fill(uint16_t x,
            uint16_t y,
            uint16_t w,
            uint16_t h,
            uint8_t r,
            uint8_t g,
            uint8_t b) override;

  void flip_buffer() override;

 private:
  bool initialized_ = false;
  bool transfer_running_ = false;

  uint8_t basis_brightness_ = 255;
  float intensity_ = 1.0f;
  Hub75Rotation rotation_ = Hub75Rotation::ROTATE_0;
};

}  // namespace hub75