#pragma once

namespace blender {

struct GPUVolumeOptions {
  int columns = 0;
  int rows = 0;
  int format = 0;
  bool mipmap = false;

  bool operator==(const GPUVolumeOptions &) const = default;
};

}
