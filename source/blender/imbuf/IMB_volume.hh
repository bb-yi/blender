#pragma once

#include <cstdint>
#include <vector>

namespace blender::imbuf {

struct Volume {
  int width, height, depth;
  int channels, component_size;
  std::vector<std::vector<uint8_t>> levels;

  void read_rgba(const uint8_t *pixel, float *rgba) const;
};

}
