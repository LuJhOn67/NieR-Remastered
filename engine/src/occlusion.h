#pragma once

#include <cstdint>

#include <d3d11.h>

namespace nier {

  // The game asks the GPU how many pixels of a thing passed the depth test (its sun glare and the like). With its own
  // draws left out that count is of nothing, so the same queries run on our DX12 draws too. Hooks Begin / End / GetData
  // of Windows' own D3D11 context. counting(): we record every draw now. answering(): the game's draws are left out, so
  // GetData gets our count. While the game draws, the two counts are compared and reported
  void occlusionWatch(ID3D11DeviceContext* immediate, bool (*counting)(), bool (*answering)());
  void occlusionKeep();
  // Logs the counts since the last call; returns how many were compared, and in differ how many of those did not agree
  uint64_t occlusionReport(uint32_t seconds, uint64_t* differ = nullptr);

}
