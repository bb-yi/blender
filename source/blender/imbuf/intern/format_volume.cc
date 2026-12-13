#include "IMB_filetype.hh"
#include "IMB_imbuf_types.hh"
#include "IMB_volume.hh"
#include "IMB_colormanagement.hh"
#include "BLI_math_half.hh"
#include "BLI_string.hh"
#include "CLG_log.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>

#ifdef WITH_KTX
#  include <ktx.h>
#endif

namespace blender {

static CLG_LogRef LOG = {"imbuf.volume"};

void imbuf::Volume::read_rgba(const uint8_t *pixel, float *rgba) const
{
  rgba[1] = rgba[2] = 0.0f;
  rgba[3] = 1.0f;
  for (int channel = 0; channel < channels; channel++, pixel += component_size) {
    if (component_size == 1) {
      rgba[channel] = float(*pixel) / 255.0f;
    }
    else if (component_size == 2) {
      unsigned short bits;
      memcpy(&bits, pixel, 2);
      rgba[channel] = math::half_to_float(bits);
    }
    else {
      memcpy(rgba + channel, pixel, 4);
    }
  }
}

static uint32_t read_word(const uchar *data)
{
  return data[0] | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
}

bool imb_is_volume_dds(const uchar *mem, size_t size)
{
  return size >= 128 && memcmp(mem, "DDS ", 4) == 0 &&
         ((read_word(mem + 112) & 0x200000) || (read_word(mem + 8) & 0x800000) ||
          (size >= 148 && memcmp(mem + 84, "DX10", 4) == 0 && read_word(mem + 132) == 4));
}

#ifdef WITH_KTX
const char *imb_file_extensions_ktx2[] = {".ktx2", nullptr};

bool imb_is_ktx2(const uchar *mem, size_t size)
{
  static const uchar magic[] = {0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb, 13, 10, 26, 10};
  return size >= sizeof(magic) && memcmp(mem, magic, sizeof(magic)) == 0;
}
#endif

struct VolumeFormat {
  uint32_t dxgi, vulkan;
  int channels, bytes;
};

static constexpr VolumeFormat formats[] = {
    {61, 9, 1, 1}, {49, 16, 2, 1}, {28, 37, 4, 1}, {54, 76, 1, 2},
    {34, 83, 2, 2}, {10, 97, 4, 2}, {41, 100, 1, 4}, {2, 109, 4, 4},
};

static uint32_t legacy_format(const uchar *mem, bool &bgra)
{
  const uint32_t flags = read_word(mem + 80);
  if (flags & 4) {
    switch (read_word(mem + 84)) {
      case 111: return 54;
      case 112: return 34;
      case 113: return 10;
      case 114: return 41;
      case 116: return 2;
      default: return 0;
    }
  }
  const uint32_t bits = read_word(mem + 88);
  const uint32_t red = read_word(mem + 92);
  const uint32_t green = read_word(mem + 96);
  const uint32_t blue = read_word(mem + 100);
  if (bits == 8 && red == 255) {
    return 61;
  }
  if (bits == 16 && red == 255 && green == 0xff00) {
    return 49;
  }
  if (bits == 32 && green == 0xff00 && read_word(mem + 104) == 0xff000000) {
    bgra = red == 0xff0000 && blue == 255;
    if (bgra || (red == 255 && blue == 0xff0000)) {
      return 28;
    }
  }
  return 0;
}

ImBuf *imb_load_volume(const uchar *mem, size_t size, ImBufFlags flags, ImFileColorSpace &space)
{
  const bool dds = imb_is_volume_dds(mem, size);
  const auto invalid = [&](const char *reason) -> ImBuf * {
    CLOG_ERROR(&LOG, "Invalid %s Texture3D: %s", dds ? "DDS" : "KTX2", reason);
    return nullptr;
  };
  uint32_t width = 0, height = 0, depth = 0, count = 0, format = 0;
  size_t offset = 0, pitch = 0;
  bool bgra = false, flip_x = false, flip_y = false, flip_z = false;
#ifdef WITH_KTX
  std::unique_ptr<ktxTexture2, decltype(&ktxTexture2_Destroy)> texture(nullptr, ktxTexture2_Destroy);
  if (!dds) {
    if (!imb_is_ktx2(mem, size)) {
      return nullptr;
    }
    if (size < 80 || read_word(mem + 32) != 0 ||
        read_word(mem + 36) != 1 || !ELEM(read_word(mem + 44), KTX_SS_NONE, KTX_SS_ZSTD)) {
      return invalid("expected a non-array, uncompressed or Zstd KTX2 volume");
    }
    format = read_word(mem + 12);
    width = read_word(mem + 20);
    height = read_word(mem + 24);
    depth = read_word(mem + 28);
    count = std::max(1u, read_word(mem + 40));
  }
#endif
  if (dds) {
    if (read_word(mem + 4) != 124 || read_word(mem + 76) != 32 || (read_word(mem + 112) & 0x200)) {
      return invalid("invalid header or cubemap");
    }
    width = read_word(mem + 16);
    height = read_word(mem + 12);
    depth = read_word(mem + 24);
    count = (read_word(mem + 8) & 0x20000) ? read_word(mem + 28) : 1;
    pitch = (read_word(mem + 8) & 8) ? read_word(mem + 20) : 0;
    offset = 128;
    if (memcmp(mem + 84, "DX10", 4) == 0) {
      if (size < 148 || read_word(mem + 132) != 4 || read_word(mem + 140) != 1 ||
          (read_word(mem + 136) & 4)) {
        return invalid("expected one DX10 Texture3D");
      }
      offset = 148;
      format = read_word(mem + 128);
      bgra = format == 87;
      if (bgra) {
        format = 28;
      }
    }
    else {
      format = legacy_format(mem, bgra);
    }
  }
  const uint32_t largest = std::max({width, height, depth});
  if (!width || !height || !depth || largest > 16384 || !count || count > std::bit_width(largest)) {
    return invalid("invalid dimensions or mip count");
  }
  auto volume = std::make_shared<imbuf::Volume>();
  volume->width = int(width);
  volume->height = int(height);
  volume->depth = int(depth);
  for (const auto &entry : formats) {
    if ((dds ? entry.dxgi : entry.vulkan) == format) {
      volume->channels = entry.channels;
      volume->component_size = entry.bytes;
      break;
    }
  }
  const size_t pixel_bytes = volume->channels * volume->component_size;
  if (!pixel_bytes) {
    return invalid("unsupported pixel format");
  }
  if (pitch && pitch < width * pixel_bytes) {
    return invalid("short row pitch");
  }
  const bool padded = pitch > width * pixel_bytes && pitch == ((width * pixel_bytes + 3) & ~size_t(3));
  const bool test = flag_is_set(flags, ImBufFlags::Test);
#ifdef WITH_KTX
  if (!dds) {
    if (size < 80 + count * 24) {
      return invalid("truncated level index");
    }
    for (uint32_t level = 0; level < count; level++) {
      const size_t expected = pixel_bytes * std::max(1u, width >> level) *
                              std::max(1u, height >> level) * std::max(1u, depth >> level);
      const uchar *length = mem + 96 + level * 24;
      if (expected != (uint64_t(read_word(length + 4)) << 32 | read_word(length))) {
        return invalid("inconsistent uncompressed mip length");
      }
    }
    ktxTexture2 *raw = nullptr;
    const auto status = ktxTexture2_CreateFromMemory(
        mem, size, test ? KTX_TEXTURE_CREATE_NO_FLAGS : KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &raw);
    if (status != KTX_SUCCESS) {
      return invalid(ktxErrorString(status));
    }
    texture.reset(raw);
    ktxHashListEntry *orientation = nullptr;
    if (ktxHashList_FindEntry(&raw->kvDataHead, KTX_ORIENTATION_KEY, &orientation) == KTX_SUCCESS) {
      flip_x = raw->orientation.x == KTX_ORIENT_X_LEFT;
      flip_y = raw->orientation.y == KTX_ORIENT_Y_UP;
      flip_z = raw->orientation.z == KTX_ORIENT_Z_OUT;
    }
    mem = raw->pData;
    size = raw->dataSize;
  }
#endif
  for (uint32_t level = 0; level < count; level++) {
    const size_t columns = std::max(1u, width >> level);
    const size_t rows = std::max(1u, height >> level);
    const size_t slices = std::max(1u, depth >> level);
    const size_t row_size = columns * pixel_bytes;
    const size_t stride = level == 0 && pitch ? pitch : padded ? (row_size + 3) & ~size_t(3) : row_size;
#ifdef WITH_KTX
    if (!dds && test) {
      break;
    }
    if (!dds && ktxTexture_GetImageOffset(ktxTexture(texture.get()), level, 0, 0, &offset) != KTX_SUCCESS) {
      return invalid("invalid mip offset");
    }
#endif
    if (offset > size || stride > (size - offset) / rows / slices) {
      return invalid("truncated mip level");
    }
    if (!test) {
      auto &pixels = volume->levels.emplace_back(row_size * rows * slices);
      for (size_t slice = 0; slice < slices; slice++) {
        for (size_t row = 0; row < rows; row++) {
          const size_t input = (flip_z ? slices - 1 - slice : slice) * rows + (flip_y ? rows - 1 - row : row);
          const uchar *src = mem + offset + stride * input;
          uchar *dst = pixels.data() + row_size * (slice * rows + row);
          if (!flip_x && !bgra) {
            memcpy(dst, src, row_size);
            continue;
          }
          for (size_t column = 0; column < columns; column++, dst += pixel_bytes) {
            memcpy(dst, src + (flip_x ? columns - 1 - column : column) * pixel_bytes, pixel_bytes);
            if (bgra) {
              std::swap(dst[0], dst[2]);
            }
          }
        }
      }
    }
    offset += stride * rows * slices;
  }
  ImBuf *ibuf = IMB_allocImBuf(width, height, test ? ImBufFlags::Zero : ImBufFlags::FloatData);
  if (!ibuf) {
    return nullptr;
  }
  ibuf->ftype = dds ? IMB_FTYPE_DDS : IMB_FTYPE_KTX2;
  STRNCPY(space.metadata_colorspace, IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_DATA));
  if (!test) {
    const uchar *middle = volume->levels.front().data() + (depth / 2) * pixel_bytes * width * height;
    float *preview = ibuf->float_data_for_write();
    for (size_t index = 0; index < size_t(width) * height; index++) {
      volume->read_rgba(middle + index * pixel_bytes, preview + index * 4);
    }
    ibuf->volume = std::move(volume);
  }
  return ibuf;
}

}
