#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

#include <dxgiformat.h>

namespace nier {

  // A colour format the picture comparison can read: texel size, channels (up to 3, alpha is left out), and how far
  // two renderers may be apart, absolute and relative to the value
  struct TexelLayout {
    uint8_t bytes, channels;
    enum : uint8_t { Unorm8, Unorm10, Float11, Half, Float } kind;
    float   slack, relative;
  };

  inline const TexelLayout* texelLayout(DXGI_FORMAT f) {
    static constexpr TexelLayout rgba8 = { 4, 3, TexelLayout::Unorm8, 0.0081f, 0.0f };
    static constexpr TexelLayout r8 = { 1, 1, TexelLayout::Unorm8, 0.0081f, 0.0f };
    static constexpr TexelLayout rgb10 = { 4, 3, TexelLayout::Unorm10, 0.0081f, 0.0f };
    static constexpr TexelLayout rgb11 = { 4, 3, TexelLayout::Float11, 0.001f, 0.032f };   // 2 steps of 6 bits
    static constexpr TexelLayout rgba16 = { 8, 3, TexelLayout::Half, 0.001f, 0.01f };
    static constexpr TexelLayout rg16 = { 4, 2, TexelLayout::Half, 0.001f, 0.01f };
    static constexpr TexelLayout r16 = { 2, 1, TexelLayout::Half, 0.001f, 0.01f };
    static constexpr TexelLayout r32 = { 4, 1, TexelLayout::Float, 0.001f, 0.01f };

    switch (f) {
      case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return &rgba8;
      case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM:                       return &r8;
      case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:     return &rgb10;
      case DXGI_FORMAT_R11G11B10_FLOAT:                                              return &rgb11;
      case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:   return &rgba16;
      case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:               return &rg16;
      case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT:                     return &r16;
      case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT:                     return &r32;
      default:                                                                       return nullptr;
    }
  }

  // A small float: 5 bits of exponent, `mantissa` bits below it, a sign only in the 16-bit one
  inline float smallFloat(uint32_t v, uint32_t mantissa) {
    float m = float(v & ((1u << mantissa) - 1u)) / float(1u << mantissa);
    uint32_t e = (v >> mantissa) & 31u;
    float r = e == 31u ? (m != 0.0f ? NAN : INFINITY) : e ? std::ldexp(1.0f + m, int(e) - 15) : std::ldexp(m, -14);
    return mantissa == 10u && (v & 0x8000u) ? -r : r;
  }

  inline void readTexel(const uint8_t* p, const TexelLayout& l, float (&out)[3]) {
    uint32_t v = 0;
    uint16_t h[3] = { };
    out[0] = out[1] = out[2] = 0.0f;

    switch (l.kind) {
      case TexelLayout::Unorm8:
        for (int c = 0; c < l.channels; c++)
          out[c] = float(p[c]) / 255.0f;
        break;
      case TexelLayout::Unorm10:
        std::memcpy(&v, p, 4);
        for (int c = 0; c < 3; c++)
          out[c] = float((v >> (10 * c)) & 1023u) / 1023.0f;
        break;
      case TexelLayout::Float11:
        std::memcpy(&v, p, 4);
        out[0] = smallFloat(v & 2047u, 6u);
        out[1] = smallFloat((v >> 11) & 2047u, 6u);
        out[2] = smallFloat(v >> 22, 5u);
        break;
      case TexelLayout::Half:
        std::memcpy(h, p, size_t(l.channels) * 2u);
        for (int c = 0; c < l.channels; c++)
          out[c] = smallFloat(h[c], 10u);
        break;
      case TexelLayout::Float:
        std::memcpy(out, p, 4);
        break;
    }
  }

  // Is a row of pixels ruined by huge, infinite or not-a-number values? 1 in 16 pixels, so that a few sparks do not count.
  // at = the first such pixel
  inline bool blownRow(const uint8_t* row, uint32_t width, const TexelLayout& l, uint32_t& at) {
    uint32_t bad = 0;

    for (uint32_t x = 0; x < width; x++) {
      float v[3];
      readTexel(row + size_t(x) * l.bytes, l, v);

      if (!(v[0] <= 1e4f && v[1] <= 1e4f && v[2] <= 1e4f) && !bad++)
        at = x;
    }

    return bad * 16u > width;
  }

  inline bool sameTexel(const float (&a)[3], const float (&b)[3], const TexelLayout& l) {
    for (int c = 0; c < l.channels; c++) {
      if (a[c] == b[c] || (std::isnan(a[c]) && std::isnan(b[c])))
        continue;

      if (!(std::fabs(a[c] - b[c]) <= l.slack + l.relative * std::fmin(std::fabs(a[c]), std::fabs(b[c]))))
        return false;
    }

    return true;
  }

}
