#pragma once

#include <cstdint>

#include <dxgiformat.h>

namespace nier {

  // Red, green and blue of a 4-byte colour texel, lowest bits first: how many bits each has and how many steps two
  // renderers may differ. R11G11B10F compares as integers too: a bigger value has bigger bits
  struct ColorLayout {
    uint8_t bits[3], slack[3];
  };

  inline const ColorLayout* colorLayout(DXGI_FORMAT f) {
    static constexpr ColorLayout unorm8 = { { 8, 8, 8 }, { 2, 2, 2 } };
    static constexpr ColorLayout unorm10 = { { 10, 10, 10 }, { 8, 8, 8 } };
    static constexpr ColorLayout float11 = { { 11, 11, 10 }, { 2, 2, 1 } };

    switch (f) {
      case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return &unorm8;
      case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
        return &unorm10;
      case DXGI_FORMAT_R11G11B10_FLOAT:
        return &float11;
      default:
        return nullptr;
    }
  }

  inline bool sameColor(uint32_t a, uint32_t b, const ColorLayout& l) {
    for (int c = 0; c < 3; c++) {
      uint32_t mask = (1u << l.bits[c]) - 1u, x = a & mask, y = b & mask;

      if ((x > y ? x - y : y - x) > l.slack[c])
        return false;

      a >>= l.bits[c];
      b >>= l.bits[c];
    }

    return true;
  }

  inline bool isBlack(uint32_t texel, const ColorLayout& l) {
    return sameColor(texel, 0u, l);
  }

}
