#include "state.h"

#include <windows.h>

#include <cstring>

#include "game.h"
#include "log.h"

namespace nier {

  namespace {

    // RVAs of the game's globals (found in the 2021 decompile, mapped to 2026 by matching the same functions)
    struct StateRvas {
      uint32_t timestamp;
      uint32_t windowInactive;   // window object +0x30, set by WM_ACTIVATE (wParam == WA_INACTIVE)
      uint32_t windowMinimized;  // window object +0x34, set by WM_SIZE (SIZE_MINIMIZED)
      uint32_t stateWord;        // read by FUN_14026cd80(mask): bits 1 quit, 2 inactive, 4 minimized, 0x20 overlay
      uint32_t background;       // options menu item 7: nonzero = keep running while inactive
      uint32_t paused;           // App_MainLoop: nonzero = no scene / UI submit this frame
      uint32_t sceneReady;       // App_MainLoop: 0 = UI only
      uint32_t sceneActive;      // App_MainLoop: nonzero = full scene
    };

    constexpr StateRvas Builds[] = {
      { 0x60D3A8D2u, 0x00F82DA0u, 0x00F82DA4u, 0x0177F6C4u, 0x0149571Cu, 0x0102A0A0u, 0x01029C70u, 0x01029C68u },
      { 0x6AC89519u, 0x00F83060u, 0x00F83064u, 0x0177F528u, 0x01495A8Cu, 0x0102A3E0u, 0x01029FB0u, 0x01029FA8u },
    };

    uint32_t read32(uint32_t rva) {
      uint32_t v;
      std::memcpy(&v, reinterpret_cast<const void*>(game().base + rva), sizeof(v));
      return v;
    }

    BOOL CALLBACK findWindow(HWND hwnd, LPARAM out) {
      DWORD pid = 0;
      ::GetWindowThreadProcessId(hwnd, &pid);

      if (pid == ::GetCurrentProcessId() && ::IsWindowVisible(hwnd)) {
        *reinterpret_cast<HWND*>(out) = hwnd;
        return FALSE;
      }

      return TRUE;
    }

  }


  void reportState(uint32_t seconds) {
    const StateRvas* rvas = nullptr;

    for (const auto& b : Builds) {
      if (b.timestamp == game().timestamp)
        rvas = &b;
    }

    HWND own = nullptr;
    ::EnumWindows(findWindow, reinterpret_cast<LPARAM>(&own));

    DWORD fgPid = 0;
    HWND fg = ::GetForegroundWindow();
    ::GetWindowThreadProcessId(fg, &fgPid);
    bool focused = fgPid == ::GetCurrentProcessId();

    if (!rvas) {
      log("%3us state: window %s, foreground %s (no flag addresses for this build)", seconds, own ? "yes" : "none",
        focused ? "GAME" : "other app");
      return;
    }

    uint32_t word = read32(rvas->stateWord);
    log("%3us state: foreground %s | window inactive %u minimized %u | state word %02X (inactive %u, minimized %u, "
      "overlay %u) | background option %u | paused %u | scene ready %u active %u", seconds,
      focused ? "GAME" : "other app", read32(rvas->windowInactive), read32(rvas->windowMinimized), word,
      (word >> 1) & 1u, (word >> 2) & 1u, (word >> 5) & 1u, read32(rvas->background), read32(rvas->paused),
      read32(rvas->sceneReady), read32(rvas->sceneActive));
  }

}
