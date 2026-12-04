#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nier {

  // DXBC container -> version token of its SHEX / SHDR chunk ((type << 16) | (major << 4) | minor), 0 = unknown.
  // Bounds are checked in size_t so a bad chunk offset near 4 GB cannot wrap past the check.
  inline uint32_t dxbcVersion(const uint8_t* bc, size_t size) {
    auto u32 = [&](size_t off) { uint32_t v; std::memcpy(&v, bc + off, 4); return v; };

    if (!bc || size < 32u || std::memcmp(bc, "DXBC", 4))
      return 0u;

    uint32_t chunks = u32(28);

    for (size_t i = 0; i < chunks && 32u + 4u * i + 4u <= size; i++) {
      size_t offset = u32(32u + 4u * i);

      if (offset > size - 12u)
        continue;

      if (!std::memcmp(bc + offset, "SHEX", 4) || !std::memcmp(bc + offset, "SHDR", 4))
        return u32(offset + 8u);
    }

    return 0u;
  }

}
