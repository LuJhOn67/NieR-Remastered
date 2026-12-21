#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

#include <d3d12.h>

namespace nier {

  // One sampler table of the heap: the slots some shader reads (claimed) and what they hold. A claimed slot never
  // changes, so the GPU can still read the table for an older frame; the other slots are free to be claimed later.
  struct SamplerSet {
    uint32_t           claimed = 0;
    D3D12_SAMPLER_DESC descs[16] = { };
  };

  // The first table that holds `want` in every `used` slot, a new one if none does, UINT32_MAX if there are `max`
  // already. write = the slots claimed just now: the caller writes these descriptors.
  inline uint32_t samplerSetFor(std::vector<SamplerSet>& sets, uint32_t used, const D3D12_SAMPLER_DESC (&want)[16],
      uint32_t max, uint32_t& write) {
    write = 0;
    uint32_t t = 0;

    for (; t < sets.size(); t++) {
      bool fits = true;

      for (uint32_t i = 0; i < 16u && fits; i++)
        fits = !(used & sets[t].claimed & 1u << i) || !std::memcmp(&sets[t].descs[i], &want[i], sizeof(want[i]));

      if (fits)
        break;
    }

    if (t == sets.size()) {
      if (t >= max)
        return UINT32_MAX;

      sets.emplace_back();
    }

    write = used & ~sets[t].claimed;
    sets[t].claimed |= used;

    for (uint32_t i = 0; i < 16u; i++) {
      if (write >> i & 1u)
        sets[t].descs[i] = want[i];
    }

    return t;
  }

}
