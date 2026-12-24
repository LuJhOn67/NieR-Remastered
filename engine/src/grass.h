#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace nier {

  // Extra grass: `copies` more of every instance, turned and moved by a hash of its position, so that the depth and colour
  // passes place the same ones. The arithmetic of NierGrassBuild in our DXVK fork (d3d11_context.cpp), kept equal so both
  // pictures show the same plants. src: 16 floats an instance (object to world, 4 rows). Empty when a matrix is not a plain
  // affine one: then these are not plants
  inline std::vector<float> grassCopies(const float* src, uint32_t instances, uint32_t copies) {
    for (uint32_t i = 0; i < instances; i++) {
      const float* m = src + 16u * i;

      for (uint32_t j = 0; j < 12u; j++) {
        if (!std::isfinite(m[j]) || std::abs(m[j]) > 1.0e5f)
          return { };
      }

      if (m[12] != 0.0f || m[13] != 0.0f || m[14] != 0.0f || m[15] != 1.0f)
        return { };
    }

    std::vector<float> out(size_t(instances) * copies * 16u);
    float* dst = out.data();

    for (uint32_t c = 1u; c <= copies; c++) {
      for (uint32_t i = 0; i < instances; i++, dst += 16u) {
        const float* m = src + 16u * i;
        uint32_t key[4];
        std::memcpy(key, &m[3], 4u);
        std::memcpy(key + 1, &m[7], 4u);
        std::memcpy(key + 2, &m[11], 4u);
        key[3] = c;
        uint64_t h = 0xcbf29ce484222325ull;

        for (uint32_t k = 0; k < sizeof(key); k++)
          h = (h ^ reinterpret_cast<const uint8_t*>(key)[k]) * 0x100000001b3ull;

        float r0 = float((h >>  0) & 0xffffu) / 65535.0f;
        float r1 = float((h >> 16) & 0xffffu) / 65535.0f;
        float r2 = float((h >> 32) & 0xffffu) / 65535.0f;

        // Turn around the world's up axis (Y) and move sideways by about one clump
        float yaw = r0 * 6.2831853f, dir = r1 * 6.2831853f;
        float dist = std::sqrt(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]) * (0.5f + 0.7f * r2);
        float cy = std::cos(yaw), sy = std::sin(yaw);

        for (uint32_t col = 0; col < 3u; col++) {
          dst[0 + col] = cy * m[0 + col] + sy * m[8 + col];
          dst[4 + col] = m[4 + col];
          dst[8 + col] = -sy * m[0 + col] + cy * m[8 + col];
        }

        dst[3]  = m[3]  + dist * std::cos(dir);
        dst[7]  = m[7];
        dst[11] = m[11] + dist * std::sin(dir);
        std::memcpy(dst + 12u, m + 12u, 16u);
      }
    }

    return out;
  }

}
