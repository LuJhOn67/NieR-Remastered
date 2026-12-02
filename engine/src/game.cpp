#include "game.h"

#include <windows.h>

#include <cstring>

namespace nier {

  Game& game() {
    static Game g;
    return g;
  }

  bool Game::init() {
    base = reinterpret_cast<uintptr_t>(::GetModuleHandleW(nullptr));

    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    timestamp = nt->FileHeader.TimeDateStamp;

    auto section = IMAGE_FIRST_SECTION(nt);

    for (uint32_t i = 0; i < nt->FileHeader.NumberOfSections; i++, section++) {
      uintptr_t begin = base + section->VirtualAddress;
      uintptr_t end = begin + section->Misc.VirtualSize;

      if (!std::memcmp(section->Name, ".text", 6)) {
        textBegin = begin;
        textEnd = end;
      } else if (!std::memcmp(section->Name, ".rdata", 7)) {
        rdataBegin = begin;
        rdataEnd = end;
      }
    }

    wchar_t path[MAX_PATH];
    ::GetModuleFileNameW(nullptr, path, MAX_PATH);
    dir = path;
    dir.resize(dir.find_last_of(L"\\/") + 1);

    return textBegin && rdataBegin;
  }

  VTable Game::findVTable(const char* typeName) const {
    // x64 MSVC RTTI: TypeDescriptor { vftable*, spare, char name[] } usually in .data; the Complete Object Locator
    // (signature 1, offset 0, ..., typeDescriptor RVA, hierarchy RVA, self RVA) is in .rdata; the vtable is preceded
    // by a pointer to its COL.
    VTable result;
    result.name = typeName;
    size_t len = std::strlen(typeName) + 1;

    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    uintptr_t imageEnd = base + nt->OptionalHeader.SizeOfImage;

    // 1. the type descriptor: name at +16
    uint32_t tdRva = 0;

    for (uintptr_t p = base + 0x1000; p + len < imageEnd && !tdRva; p += 8) {
      if (!std::memcmp(reinterpret_cast<const void*>(p + 16), typeName, len))
        tdRva = uint32_t(p - base);
    }

    if (!tdRva)
      return result;

    // 2. the complete object locator with offset 0 that points at it
    uint32_t colRva = 0;

    for (uintptr_t p = rdataBegin; p + 24 <= rdataEnd && !colRva; p += 4) {
      auto col = reinterpret_cast<const uint32_t*>(p);

      if (col[0] == 1u && col[1] == 0u && col[3] == tdRva && col[5] == uint32_t(p - base))
        colRva = col[5];
    }

    if (!colRva)
      return result;

    // 3. the vtable: the qword after a pointer to the COL
    uintptr_t colVa = base + colRva;

    for (uintptr_t p = rdataBegin; p + 16 <= rdataEnd; p += 8) {
      if (*reinterpret_cast<const uintptr_t*>(p) != colVa)
        continue;

      result.slots = reinterpret_cast<void**>(p + 8);

      while (true) {
        auto fn = reinterpret_cast<uintptr_t>(result.slots[result.count]);

        if (fn < textBegin || fn >= textEnd)
          break;

        result.count++;
      }

      break;
    }

    return result;
  }

}
