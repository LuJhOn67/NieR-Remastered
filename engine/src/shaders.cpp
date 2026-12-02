#include "shaders.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "dx12.h"
#include "fixedstate.h"
#include "log.h"

namespace nier {

  namespace {

    constexpr uint32_t LayoutSlot = 22u;
    constexpr uint32_t VertexSlot = 23u;
    constexpr uint32_t PixelSlot = 24u;
    constexpr uint32_t MaxElements = 16u;   // the game copies at most 16 elements (0x100 bytes)
    constexpr uint32_t FormatCount = 14u;

    using CreateLayoutFn = int(__fastcall*)(void* device, uint8_t* hw, const uint8_t* elements, uint32_t count, void* vs);
    using CreateVsFn = int(__fastcall*)(void* device, uint8_t* hw, const uint8_t* desc);
    using CreatePsFn = int(__fastcall*)(void* device, uint8_t* hw, const uint8_t* bytecode, uint64_t size);

    using Blob = std::shared_ptr<const std::vector<uint8_t>>;
    using Layout = std::shared_ptr<const std::vector<PipelineElement>>;
    using Triple = std::tuple<const void*, const void*, const void*, uint64_t, uint32_t>;   // + fixed state hash, topology

    CreateLayoutFn         g_createLayout = nullptr;
    CreateVsFn             g_createVs = nullptr;
    CreatePsFn             g_createPs = nullptr;

    // The game's tables for its vertex element enums (found at run time: the semantic names start with POSITION)
    const char* const*     g_semantics = nullptr;
    const uint32_t*        g_formats = nullptr;

    std::mutex                                 g_lock;
    std::unordered_map<const void*, Blob>      g_vs, g_ps;
    std::unordered_map<const void*, Layout>    g_layouts;
    std::set<Triple>                           g_seen;
    std::map<uint32_t, uint32_t>               g_versions;   // DXBC version token -> shaders

    std::atomic<uint64_t>  g_vsCount, g_psCount, g_layoutCount, g_pipelines, g_unknown;
    thread_local Triple    t_last;

    template<typename T> T field(const uint8_t* p, size_t offset) {
      T v;
      std::memcpy(&v, p + offset, sizeof(T));
      return v;
    }

    // DXBC container -> version token of its SHEX / SHDR chunk ((type << 16) | (major << 4) | minor), 0 = unknown
    uint32_t dxbcVersion(const uint8_t* bc, size_t size) {
      if (size < 32u || std::memcmp(bc, "DXBC", 4))
        return 0u;

      uint32_t chunks = field<uint32_t>(bc, 28);

      for (uint32_t i = 0; i < chunks && 32u + 4u * i + 4u <= size; i++) {
        uint32_t offset = field<uint32_t>(bc, 32 + 4 * i);

        if (offset + 12u > size)
          continue;

        if (!std::memcmp(bc + offset, "SHEX", 4) || !std::memcmp(bc + offset, "SHDR", 4))
          return field<uint32_t>(bc, offset + 8);
      }

      return 0u;
    }

    void keepShader(std::unordered_map<const void*, Blob>& map, const void* impl, const uint8_t* bc, uint64_t size) {
      if (!impl || !bc || !size || size > (64u << 20))
        return;

      auto blob = std::make_shared<std::vector<uint8_t>>(bc, bc + size);
      uint32_t version = dxbcVersion(bc, size_t(size));
      std::lock_guard lock(g_lock);
      map[impl] = std::move(blob);
      g_versions[version]++;
    }

    int __fastcall createVsHook(void* device, uint8_t* hw, const uint8_t* desc) {
      int ok = g_createVs(device, hw, desc);

      if (ok && hw && desc) {
        g_vsCount.fetch_add(1, std::memory_order_relaxed);
        keepShader(g_vs, field<void*>(hw, 8), field<const uint8_t*>(desc, 8), field<uint64_t>(desc, 0x10));
      }

      return ok;
    }

    int __fastcall createPsHook(void* device, uint8_t* hw, const uint8_t* bytecode, uint64_t size) {
      int ok = g_createPs(device, hw, bytecode, size);

      if (ok && hw) {
        g_psCount.fetch_add(1, std::memory_order_relaxed);
        keepShader(g_ps, field<void*>(hw, 8), bytecode, size);
      }

      return ok;
    }

    int __fastcall createLayoutHook(void* device, uint8_t* hw, const uint8_t* elements, uint32_t count, void* vs) {
      int ok = g_createLayout(device, hw, elements, count, vs);

      if (!ok || !hw || !elements || !count || count > MaxElements || !g_semantics)
        return ok;

      auto layout = std::make_shared<std::vector<PipelineElement>>();

      for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = elements + 16u * i;
        int format = field<int32_t>(e, 4);
        int semantic = field<int32_t>(e, 8);

        if (semantic < 0 || semantic > 6 || format >= int(FormatCount))
          return ok;                          // not a layout we understand: no pipelines for it

        PipelineElement out;
        out.semantic = g_semantics[semantic];
        out.semanticIndex = e[0xC];
        out.format = format < 0 ? 0u : g_formats[format];
        out.slot = field<uint16_t>(e, 0);
        out.offset = field<uint16_t>(e, 2);
        layout->push_back(out);
      }

      g_layoutCount.fetch_add(1, std::memory_order_relaxed);
      std::lock_guard lock(g_lock);
      g_layouts[field<void*>(hw, 0x130)] = std::move(layout);
      return ok;
    }

    bool findTables() {
      auto& g = game();
      auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g.base);
      auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g.base + dos->e_lfanew);
      uintptr_t end = g.base + nt->OptionalHeader.SizeOfImage;
      static const char name[] = "POSITION";

      for (uintptr_t s = g.rdataBegin; s + sizeof(name) < g.rdataEnd; s++) {
        if (std::memcmp(reinterpret_cast<const void*>(s), name, sizeof(name)))
          continue;

        // A pointer table whose first entry is this string and whose second is BLENDWEIGHT
        for (uintptr_t p = g.rdataBegin; p + 16 <= g.rdataEnd; p += 8) {
          auto table = reinterpret_cast<const char* const*>(p);

          if (reinterpret_cast<uintptr_t>(table[0]) != s)
            continue;

          auto second = reinterpret_cast<uintptr_t>(table[1]);

          if (second < g.base || second >= end || std::strcmp(table[1], "BLENDWEIGHT"))
            continue;

          // The DXGI format table sits 0x50 bytes before the names in both builds
          auto formats = reinterpret_cast<const uint32_t*>(p - 0x50u);

          if (formats[0] != 41u)              // DXGI_FORMAT_R32_FLOAT, element format 0
            continue;

          g_semantics = table;
          g_formats = formats;
          return true;
        }
      }

      return false;
    }

    bool patchSlot(HookedClass& cls, uint32_t slot, void* hook) {
      DWORD old = 0;
      void** p = cls.vtable.slots + slot;

      if (!::VirtualProtect(p, sizeof(void*), PAGE_READWRITE, &old))
        return false;

      *p = hook;
      ::VirtualProtect(p, sizeof(void*), old, &old);
      return true;
    }

  }


  void hookShaders(HookedClass& device) {
    if (!device.original || device.vtable.count <= PixelSlot)
      return;

    if (!findTables())
      log("vertex element tables NOT FOUND: input layouts are not captured");

    g_createLayout = reinterpret_cast<CreateLayoutFn>(device.original[LayoutSlot]);
    g_createVs = reinterpret_cast<CreateVsFn>(device.original[VertexSlot]);
    g_createPs = reinterpret_cast<CreatePsFn>(device.original[PixelSlot]);
    patchSlot(device, LayoutSlot, reinterpret_cast<void*>(&createLayoutHook));
    patchSlot(device, VertexSlot, reinterpret_cast<void*>(&createVsHook));
    patchSlot(device, PixelSlot, reinterpret_cast<void*>(&createPsHook));
    log("typed hooks: Device vf22 / vf23 / vf24 (input layouts, vertex / pixel shaders), element tables %p / %p",
      static_cast<const void*>(g_semantics), static_cast<const void*>(g_formats));
  }


  void notePipeline(const void* vsImpl, const void* psImpl, const void* layoutImpl, void* ctx, uint32_t hwType) {
    auto fixed = currentFixedState(ctx);
    auto topology = hwType == 0u ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                  : hwType <= 2u ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                  : hwType == 5u ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                  : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

    Triple key(vsImpl, psImpl, layoutImpl, fixed ? fixed->hash : 0ull, uint32_t(topology));

    // Consecutive draws usually share their shaders
    if (key == t_last)
      return;

    t_last = key;

    PipelineJob job;
    {
      std::lock_guard lock(g_lock);

      if (!g_seen.insert(key).second)
        return;

      auto vs = g_vs.find(vsImpl);
      auto ps = psImpl ? g_ps.find(psImpl) : g_ps.end();
      auto layout = layoutImpl ? g_layouts.find(layoutImpl) : g_layouts.end();

      if (vs == g_vs.end() || (psImpl && ps == g_ps.end()) || (layoutImpl && layout == g_layouts.end())) {
        g_unknown.fetch_add(1, std::memory_order_relaxed);
        return;
      }

      job.vs = vs->second;
      job.ps = psImpl ? ps->second : nullptr;
      job.elements = layoutImpl ? layout->second : nullptr;
    }

    job.fixed = std::move(fixed);
    job.topology = topology;

    g_pipelines.fetch_add(1, std::memory_order_relaxed);
    dx12ValidatePipeline(std::move(job));
  }


  void reportShaders(uint32_t seconds) {
    uint64_t vs = g_vsCount.exchange(0), ps = g_psCount.exchange(0), layouts = g_layoutCount.exchange(0);
    uint64_t pipelines = g_pipelines.exchange(0), unknown = g_unknown.exchange(0);

    if (!vs && !ps && !layouts && !pipelines && !unknown)
      return;

    char versions[256] = { };
    int len = 0;
    {
      std::lock_guard lock(g_lock);

      for (auto& [token, n] : g_versions) {
        const char* type = (token >> 16) == 0 ? "ps" : (token >> 16) == 1 ? "vs" : "other";
        len += snprintf(versions + len, sizeof(versions) - len, " %s_%u_%u:%u", type, (token >> 4) & 0xF, token & 0xF, n);

        if (len >= int(sizeof(versions)) - 24)
          break;
      }
    }

    log("%3us shaders: +%llu VS, +%llu PS, +%llu layouts | new pipelines %llu (unknown shaders %llu) | totals%s", seconds,
      static_cast<unsigned long long>(vs), static_cast<unsigned long long>(ps), static_cast<unsigned long long>(layouts),
      static_cast<unsigned long long>(pipelines), static_cast<unsigned long long>(unknown), versions);
  }

}
