// The shader hooks with a made-up device: which draws ask for a new pipeline
#undef NDEBUG
#include <cassert>
#include <cstring>
#include <windows.h>

#include "../src/dx12.h"
#include "../src/shaders.h"

namespace {

  std::vector<nier::PipelineJob> g_jobs;

  // The exe's vertex element tables as findTables looks for them: the DXGI formats 0x50 bytes before the semantic names
  struct Tables {
    char        position[16] = "POSITION", weight[16] = "BLENDWEIGHT";
    uint32_t    formats[20] = { 41u, 16u };
    const char* names[7] = { position, weight };
  } g_tables;

  int __fastcall made(void*, void*, void*, void*) {
    return 1;
  }

}

namespace nier {

  // What shaders.cpp asks the rest of the engine
  Game& game() {
    static Game g;
    g.base = reinterpret_cast<uintptr_t>(::GetModuleHandleW(nullptr));
    g.rdataBegin = reinterpret_cast<uintptr_t>(&g_tables);
    g.rdataEnd = reinterpret_cast<uintptr_t>(&g_tables + 1);
    return g;
  }

  bool patchSlot(HookedClass& cls, uint32_t slot, void* hook) {
    cls.vtable.slots[slot] = hook;
    return true;
  }

  void dx12ValidatePipeline(PipelineJob job) {
    g_jobs.push_back(std::move(job));
  }

}

void testShaders() {
  using namespace nier;
  void* original[26];
  void* slots[26];

  for (auto& f : original)
    f = reinterpret_cast<void*>(&made);

  HookedClass device;
  device.vtable.slots = slots;
  device.vtable.count = 26u;
  device.original = original;
  hookShaders(device);

  int vs = 0, ps = 0;                       // their addresses are the game's impl pointers
  auto create = [&](uint32_t slot, void* impl, uint8_t contents) {
    uint8_t code[64] = { contents };
    void* hw[2] = { nullptr, impl };
    const uint64_t desc[3] = { 0u, reinterpret_cast<uintptr_t>(code), sizeof(code) };

    if (slot == 23u)
      reinterpret_cast<int(__fastcall*)(void*, void*, const void*)>(slots[slot])(nullptr, hw, desc);
    else
      reinterpret_cast<int(__fastcall*)(void*, void*, const void*, uint64_t)>(slots[slot])(nullptr, hw, code, sizeof(code));
  };
  auto draw = [&] { return notePipeline(&vs, &ps, nullptr, nullptr, 3u); };

  create(23u, &vs, 1u);
  create(24u, &ps, 2u);
  const uint64_t first = draw();
  assert(g_jobs.size() == 1u && draw() == first && g_jobs.size() == 1u);

  // The same shader made again at its address: the pipeline stays
  create(24u, &ps, 2u);
  assert(draw() == first && g_jobs.size() == 1u);

  // Another one there: a new pipeline, from the new contents
  create(24u, &ps, 3u);
  assert(draw() != first && g_jobs.size() == 2u && (*g_jobs[1].ps)[0] == 3u && g_jobs[1].key == draw());

  // Input layouts the same way: element = {u16 slot, u16 offset, format index, semantic, u8 semantic index}
  int impl = 0;
  auto layout = [&](int format) {
    uint8_t hw[0x138] = { };
    void* p = &impl;
    std::memcpy(hw + 0x130, &p, sizeof(p));
    const int element[4] = { 0, format, 0, 0 };
    reinterpret_cast<int(__fastcall*)(void*, void*, const void*, uint32_t, void*)>(slots[22])(nullptr, hw, element, 1u, nullptr);
    return notePipeline(&vs, &ps, &impl, nullptr, 3u);
  };
  const uint64_t one = layout(0);
  assert(g_jobs.size() == 3u && layout(0) == one && g_jobs.size() == 3u);
  assert(layout(1) != one && g_jobs.size() == 4u && (*g_jobs[3].elements)[0].format == 16u);
}
