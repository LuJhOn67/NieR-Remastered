#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "dx12.h"

namespace nier {

  // Byte ranges of `memory` (VirtualAlloc MEM_WRITE_WATCH, `size` bytes) written since the last call or
  // ResetWriteWatch; adjacent pages merge, the last range stops at `size`. Resets the watch. If Windows gives
  // no watch info the whole block counts as written.
  inline void writtenRanges(uint8_t* memory, uint32_t size, std::vector<ByteRange>& ranges) {
    thread_local std::vector<void*> pages;
    pages.resize((size + 4095u) / 4096u);
    ranges.clear();
    ULONG_PTR count = pages.size();
    ULONG page = 4096;

    if (::GetWriteWatch(WRITE_WATCH_FLAG_RESET, memory, size, pages.data(), &count, &page) != 0) {
      ranges.push_back({ 0u, size });
      return;
    }

    for (ULONG_PTR i = 0; i < count; i++) {
      uint32_t offset = uint32_t(static_cast<uint8_t*>(pages[i]) - memory);

      if (!ranges.empty() && ranges.back().offset + ranges.back().size == offset)
        ranges.back().size += page;
      else
        ranges.push_back({ offset, uint32_t(page) });
    }

    for (auto& r : ranges)
      r.size = std::min(r.size, size - r.offset);
  }

}
