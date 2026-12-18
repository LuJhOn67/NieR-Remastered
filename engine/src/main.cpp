// NieR Recomp engine, stage 0: a dinput8.dll proxy. The game imports only DirectInput8Create from dinput8.dll,
// so this DLL forwards that call to the system DLL and uses DllMain to find the game's Hw rendering classes.

#include <windows.h>
#include <unknwn.h>

#include "bindings.h"
#include "buffers.h"
#include "game.h"
#include "draws.h"
#include "dynamic.h"
#include "fixedstate.h"
#include "hooks.h"
#include "log.h"
#include "passes.h"
#include "shaders.h"
#include "textures.h"
#include "watch.h"

namespace {

  using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

  DirectInput8CreateFn realDirectInput8Create() {
    static DirectInput8CreateFn fn = [] {
      wchar_t path[MAX_PATH];
      ::GetSystemDirectoryW(path, MAX_PATH);
      wcscat_s(path, L"\\dinput8.dll");
      HMODULE module = ::LoadLibraryW(path);
      return module ? reinterpret_cast<DirectInput8CreateFn>(::GetProcAddress(module, "DirectInput8Create")) : nullptr;
    }();
    return fn;
  }

  void report() {
    auto& g = nier::game();
    nier::log("NieR Recomp engine loaded; game base %p, build timestamp %08X", reinterpret_cast<void*>(g.base), g.timestamp);

    // The three Hw classes the engine will replace (slot counts in the 2021 build: 53 / 54 / 35)
    const char* classes[] = {
      ".?AVcGraphicDeviceDx11@Hw@@",
      ".?AVcGraphicContextDx11@Hw@@",
      ".?AVcComputeContextDx11@Hw@@",
    };

    const char* labels[] = { "Device", "Context", "Compute" };
    static nier::HookedClass hooked[3];

    for (uint32_t i = 0; i < 3; i++) {
      nier::VTable vt = g.findVTable(classes[i]);

      if (!vt.slots) {
        nier::log("  %s: NOT FOUND", classes[i]);
        continue;
      }

      nier::log("  %s: vtable %p (rva %08llX), %u slots", classes[i], static_cast<void*>(vt.slots),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vt.slots) - g.base), vt.count);

      // Stage 1: count every call, pass it through unchanged
      hooked[i].label = labels[i];
      hooked[i].vtable = vt;
      nier::hookClass(hooked[i]);

      if (i == 0u) {
        nier::hookTextures(hooked[i]);
        nier::hookBuffers(hooked[i]);
        nier::hookShaders(hooked[i]);
      }

      if (i == 1u) {
        nier::hookDraws(hooked[i]);
        nier::hookPasses(hooked[i], hooked[0]);
        nier::hookDynamic(hooked[0], hooked[i]);
        nier::hookFixedState(hooked[i]);
        nier::hookBindings(hooked[0]);
      }

      if (i == 2u)
        nier::hookDispatch(hooked[i]);
    }

    nier::startReporter(hooked, 3);
  }

}


extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE inst, DWORD version, REFIID riid, LPVOID* out, LPUNKNOWN outer) {
  auto fn = realDirectInput8Create();
  return fn ? fn(inst, version, riid, out, outer) : E_FAIL;
}


BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    // Only reads the game's own image here (no LoadLibrary under the loader lock)
    if (nier::game().init()) {
      nier::logInit(nier::game().dir);
      report();
    }
  }

  if (reason == DLL_PROCESS_DETACH)
    nier::g_watchersOff = true;      // before our statics are destroyed; DXVK may free objects later

  return TRUE;
}
