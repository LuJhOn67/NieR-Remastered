#pragma once

#include <cstdint>
#include <string>

namespace nier {

  // The game's module and its C++ classes, found at run time from MSVC RTTI, so the engine does not depend on
  // fixed addresses (the game was updated in 2026 and the build we reverse engineered first is no longer current).
  struct VTable {
    const char* name = nullptr;     // RTTI type name, e.g. ".?AVcGraphicDeviceDx11@Hw@@"
    void**      slots = nullptr;    // first virtual function pointer
    uint32_t    count = 0;          // slots that point into .text
  };

  struct Game {
    uintptr_t   base = 0;
    uintptr_t   textBegin = 0, textEnd = 0;
    uintptr_t   rdataBegin = 0, rdataEnd = 0;
    uint32_t    timestamp = 0;
    std::wstring dir;               // folder of NieRAutomata.exe, with trailing backslash

    bool init();
    VTable findVTable(const char* typeName) const;
  };

  Game& game();

}
