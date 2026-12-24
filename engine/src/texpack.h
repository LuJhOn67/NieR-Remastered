#pragma once

#include <cwchar>
#include <fstream>
#include <string>

#include "dds.h"

namespace nier {

  // Our HD textures (the nier_textures folder, built by remaster/inject.py): <key>.dds stands in for the game's
  // DXT texture whose first mip has that key. The same key and rules as our DXVK fork (d3d11_nier_textures.cpp)
  inline uint64_t textureKey(const uint8_t* mip0, size_t size, uint32_t width, uint32_t height) {
    auto hash = [](const void* data, size_t n, uint64_t h) {
      for (size_t i = 0; i < n; i++)
        h = (h ^ static_cast<const uint8_t*>(data)[i]) * 0x100000001b3ull;
      return h;
    };
    constexpr size_t Sample = 4096u;                       // start, middle and end of the mip
    size_t n = std::min(size, Sample), mid = size / 2u - std::min(size / 2u, Sample / 2u);
    uint64_t h = hash(mip0, n, 0xcbf29ce484222325ull);
    h = hash(mip0 + mid, std::min(size - mid, Sample), h);
    h = hash(mip0 + size - n, n, h);
    uint32_t dims[2] = { width, height };
    return hash(dims, sizeof(dims), h);
  }

  // The replacement for the game's DDS out of dir, as a DDS parseDds takes; empty keeps the original. Mips above
  // maxSize are left out (0: none). dir ends with a backslash
  inline std::vector<uint8_t> texturePackLoad(const std::vector<uint8_t>& dds, const std::wstring& dir, uint32_t maxSize) {
    DdsInfo was, hd;

    // The game's own files only: a legacy DXT header
    if (!parseDds(dds, was) || !was.blockBytes || was.faces != 1u || !std::memcmp(&dds[84], "DX10", 4))
      return { };

    uint32_t rowBytes, rows;
    mipLayout(was, 0, rowBytes, rows);
    size_t size = size_t(rowBytes) * rows;

    if (dds.size() < was.dataOffset + size)
      return { };

    wchar_t name[24];
    swprintf(name, 24, L"%016llx.dds",
      static_cast<unsigned long long>(textureKey(&dds[was.dataOffset], size, was.width, was.height)));
    std::ifstream file(dir + name, std::ios::binary | std::ios::ate);

    if (!file)
      return { };

    size_t fileSize = size_t(file.tellg());
    std::vector<uint8_t> head(std::min<size_t>(fileSize, 148u));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(head.data()), std::streamsize(head.size()));

    // A broken file must not send us round a mip loop millions of times: 16 covers a 32768 texture; nor may
    // it claim more mips than its size has (the texture would fail to be made, and the draw would lose it)
    if (!file || !parseDds(head, hd) || hd.faces != 1u || hd.mips > 16u || !(std::max(hd.width, hd.height) >> (hd.mips - 1u))
     || uint64_t(hd.width) * was.height != uint64_t(hd.height) * was.width)
      return { };

    // BC7, or the same DXT kind as the original (BC1-3 come in threes: typeless, unorm, sRGB)
    auto kind = [](DXGI_FORMAT f) { return (int(f) - int(DXGI_FORMAT_BC1_TYPELESS)) / 3; };
    bool bc7 = hd.format >= DXGI_FORMAT_BC7_TYPELESS && hd.format <= DXGI_FORMAT_BC7_UNORM_SRGB;

    if (!bc7 && (hd.format < DXGI_FORMAT_BC1_TYPELESS || hd.format > DXGI_FORMAT_BC3_UNORM_SRGB || kind(hd.format) != kind(was.format)))
      return { };

    size_t offset = hd.dataOffset;

    while (maxSize && hd.mips > 1u && std::max(hd.width, hd.height) > maxSize) {
      mipLayout(hd, 0, rowBytes, rows);
      offset += size_t(rowBytes) * rows;
      hd.width = std::max(1u, hd.width >> 1);
      hd.height = std::max(1u, hd.height >> 1);
      hd.mips--;
    }

    size_t total = 0;

    for (uint32_t m = 0; m < hd.mips; m++) {
      mipLayout(hd, m, rowBytes, rows);
      total += size_t(rowBytes) * rows;
    }

    if (hd.width % 4u || hd.height % 4u || offset + total > fileSize)   // DX12 takes whole blocks only at the top
      return { };

    auto out = ddsHeader(bc7 ? DXGI_FORMAT_BC7_UNORM : was.format, hd.width, hd.height, hd.mips, total);
    file.seekg(std::streamoff(offset));
    file.read(reinterpret_cast<char*>(&out[148]), std::streamsize(total));
    return file ? out : std::vector<uint8_t>();
  }

}
