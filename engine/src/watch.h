#pragma once

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <functional>
#include <utility>

namespace nier {

  // Set when the engine DLL detaches: D3D11 objects destroyed after that must not touch our (destroyed) tables
  inline std::atomic<bool> g_watchersOff { false };

  // Runs `gone` when a D3D11 object is destroyed: the object keeps this tiny COM object as private data and
  // releases it in its destructor (DXVK does, like the D3D11 runtime). One watcher per GUID per object.
  class ReleaseWatcher final : public IUnknown {
  public:
    explicit ReleaseWatcher(std::function<void()> gone) : m_gone(std::move(gone)) { }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
      if (!out)
        return E_POINTER;

      *out = riid == __uuidof(IUnknown) ? static_cast<IUnknown*>(this) : nullptr;

      if (!*out)
        return E_NOINTERFACE;

      AddRef();
      return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }

    ULONG STDMETHODCALLTYPE Release() override {
      ULONG n = --m_refs;

      if (!n) {
        if (m_gone && !g_watchersOff.load())
          m_gone();
        delete this;
      }

      return n;
    }

    void disarm() { m_gone = nullptr; }

  private:
    std::atomic<ULONG>    m_refs { 1 };
    std::function<void()> m_gone;
  };

  inline void watchRelease(ID3D11DeviceChild* obj, const GUID& id, std::function<void()> gone) {
    if (!obj)
      return;

    auto w = new ReleaseWatcher(std::move(gone));
    // The object takes its own reference; if it refused, dropping ours must not look like a destruction
    if (FAILED(obj->SetPrivateDataInterface(id, w)))
      w->disarm();

    w->Release();
  }

}
