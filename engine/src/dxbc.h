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

  // The slots a shader reads, from its RDEF chunk (resource bindings, 32 bytes each; shader model 5.1 uses 40 and is
  // not read). A bit per bind point: constant buffers, shader resources (textures, structured and raw buffers),
  // samplers and UAVs. Slots past the width of a mask are left out.
  struct DxbcUse {
    uint32_t cb = 0, sampler = 0;
    uint64_t srv = 0, uav = 0;
  };

  // Does the draw look at slot i? Yes when the shader reads it, and for every slot while its slots are not known
  inline bool dxbcReads(bool known, uint64_t mask, uint32_t i) {
    return !known || (mask >> i & 1u);
  }

  // true = the RDEF chunk was found and read. false = no such chunk or a bad one: the caller then has to treat every slot as used.
  inline bool dxbcUse(const uint8_t* bc, size_t size, DxbcUse& out) {
    auto u32 = [&](size_t off) { uint32_t v; std::memcpy(&v, bc + off, 4); return v; };

    if (!bc || size < 32u || std::memcmp(bc, "DXBC", 4))
      return false;

    uint32_t chunks = u32(28);

    for (size_t i = 0; i < chunks && 32u + 4u * i + 4u <= size; i++) {
      size_t offset = u32(32u + 4u * i);

      if (offset > size - 8u || std::memcmp(bc + offset, "RDEF", 4))
        continue;

      size_t chunkSize = u32(offset + 4u), data = offset + 8u;

      if (chunkSize > size - data || chunkSize < 28u)
        return false;

      uint32_t count = u32(data + 8u), at = u32(data + 12u);
      uint32_t minor = bc[data + 16u], major = bc[data + 17u];

      if ((major == 5u && minor >= 1u) || major > 5u || at > chunkSize || count > (chunkSize - at) / 32u)
        return false;

      DxbcUse use;

      for (uint32_t e = 0; e < count; e++) {
        size_t r = data + at + size_t(e) * 32u;
        uint32_t type = u32(r + 4u), point = u32(r + 20u), n = u32(r + 24u);

        for (uint32_t k = 0; point < 64u && k < n && k < 64u - point; k++) {
          uint32_t slot = point + k;

          switch (type) {
            case 0u:                         if (slot < 32u) use.cb |= 1u << slot; break;
            case 3u:                         if (slot < 32u) use.sampler |= 1u << slot; break;
            case 1u: case 2u: case 5u: case 7u:  use.srv |= 1ull << slot; break;
            default:                         use.uav |= 1ull << slot; break;
          }
        }
      }

      out = use;
      return true;
    }

    return false;
  }

}
