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

  // One element of a DXBC input / output signature (ISGN / OSGN, OSG5, ISG1 / OSG1 chunks). name points into the
  // bytecode (checked to end inside its chunk)
  struct DxbcSigElement {
    const char* name = "";
    uint32_t    index = 0, systemValue = 0, componentType = 0, reg = 0;
    uint8_t     mask = 0, rwMask = 0;
  };

  // The signature chunk `fourcc` (the input one: "ISGN" also finds ISG1; the output one: "OSGN" also finds OSG1 /
  // OSG5) -> up to max elements, returns how many there are (0 = no such chunk or a bad one)
  inline size_t dxbcSignature(const uint8_t* bc, size_t size, const char* fourcc, DxbcSigElement* out, size_t max) {
    auto u32 = [&](size_t off) { uint32_t v; std::memcpy(&v, bc + off, 4); return v; };

    if (!bc || size < 32u || std::memcmp(bc, "DXBC", 4))
      return 0u;

    uint32_t chunks = u32(28);

    for (size_t i = 0; i < chunks && 32u + 4u * i + 4u <= size; i++) {
      size_t offset = u32(32u + 4u * i);

      if (offset > size - 8u)
        continue;

      const uint8_t* tag = bc + offset;
      bool input = fourcc[0] == 'I';
      size_t entry = 0, lead = 0;                 // entry size, bytes before the common 24 (the stream index)

      if (!std::memcmp(tag, input ? "ISGN" : "OSGN", 4)) entry = 24u;
      else if (!std::memcmp(tag, input ? "ISG1" : "OSG1", 4)) { entry = 32u; lead = 4u; }
      else if (!input && !std::memcmp(tag, "OSG5", 4)) { entry = 28u; lead = 4u; }
      else continue;

      size_t chunkSize = u32(offset + 4u), data = offset + 8u;

      if (chunkSize > size - data || chunkSize < 8u)
        return 0u;

      size_t count = u32(data);

      if (count > (chunkSize - 8u) / entry)
        return 0u;

      for (size_t e = 0; e < count && e < max; e++) {
        size_t at = data + 8u + e * entry + lead;
        size_t nameOff = u32(at);

        if (nameOff >= chunkSize || !std::memchr(bc + data + nameOff, 0, chunkSize - nameOff))
          return 0u;

        DxbcSigElement& d = out[e];
        d.name = reinterpret_cast<const char*>(bc + data + nameOff);
        d.index = u32(at + 4u);
        d.systemValue = u32(at + 8u);
        d.componentType = u32(at + 12u);
        d.reg = u32(at + 16u);
        d.mask = bc[at + 20u];
        d.rwMask = bc[at + 21u];
      }

      return count;
    }

    return 0u;
  }

}
