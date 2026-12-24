#pragma once

#include <dxgiformat.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace nier {

  // DDS files as the game hands them to Device vf15 (and as texture packs store them). Kept apart from dx12.cpp
  // so tests/parsers_test.cpp can check them without a device.

  struct DdsInfo {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t    width = 0, height = 0, mips = 1, faces = 1;
    size_t      dataOffset = 128u;
    uint32_t    blockBytes = 0;          // BC formats; 0 = uncompressed
    uint32_t    pixelBytes = 0;
  };

  // Bytes per 4x4 block of a BC format, 0 = not block compressed
  inline uint32_t bcBlockBytes(DXGI_FORMAT f) {
    if (f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC1_UNORM_SRGB) return 8u;
    if (f >= DXGI_FORMAT_BC4_TYPELESS && f <= DXGI_FORMAT_BC4_SNORM) return 8u;
    if ((f >= DXGI_FORMAT_BC2_TYPELESS && f <= DXGI_FORMAT_BC3_UNORM_SRGB)
     || (f >= DXGI_FORMAT_BC5_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM)
     || (f >= DXGI_FORMAT_BC6H_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB)) return 16u;
    return 0u;
  }

  // Bytes per pixel of the uncompressed formats DDS textures use here, 0 = unknown
  inline uint32_t pixelBytesOf(DXGI_FORMAT f) {
    switch (f) {
      case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R32_FLOAT:
        return 4u;
      case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8u;
      case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM: return 1u;
      default:                             return 0u;
    }
  }

  // Legacy DDS header (+ optional DX10 header) -> format, size, mips, cube faces
  inline bool parseDds(const std::vector<uint8_t>& d, DdsInfo& out) {
    if (d.size() < 128u || std::memcmp(d.data(), "DDS ", 4))
      return false;

    auto u32 = [&](size_t off) { uint32_t v; std::memcpy(&v, &d[off], 4); return v; };
    out.height = u32(12);
    out.width  = u32(16);
    out.mips   = std::max(1u, u32(28));
    out.faces  = (u32(112) & 0x200u) ? 6u : 1u;    // DDSCAPS2_CUBEMAP

    const char* fourcc = reinterpret_cast<const char*>(&d[84]);

    if (!std::memcmp(fourcc, "DX10", 4)) {
      if (d.size() < 148u)
        return false;
      out.format = DXGI_FORMAT(u32(128));
      out.dataOffset = 148u;
      if (u32(136) & 0x4u)                            // D3D11_RESOURCE_MISC_TEXTURECUBE
        out.faces = 6u * std::max(1u, u32(140));
    } else if (!std::memcmp(fourcc, "DXT1", 4)) {
      out.format = DXGI_FORMAT_BC1_UNORM;
    } else if (!std::memcmp(fourcc, "DXT3", 4)) {
      out.format = DXGI_FORMAT_BC2_UNORM;
    } else if (!std::memcmp(fourcc, "DXT5", 4)) {
      out.format = DXGI_FORMAT_BC3_UNORM;
    } else if (!d[84] && u32(88) == 32u) {
      // Uncompressed 32-bit: red mask tells BGRA from RGBA
      out.format = u32(92) == 0x00FF0000u ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    } else if (!d[84] && u32(88) == 8u && (u32(80) & 0x2u)) {
      out.format = DXGI_FORMAT_A8_UNORM;               // DDPF_ALPHA: the game's 4096x4096 font
    } else {
      return false;
    }

    out.blockBytes = bcBlockBytes(out.format);
    out.pixelBytes = out.blockBytes ? 0u : pixelBytesOf(out.format);
    return out.width && out.height && (out.blockBytes || out.pixelBytes);
  }

  // A DX10 DDS of a plain 2D texture: the header, and `data` bytes after it left for the mips
  inline std::vector<uint8_t> ddsHeader(DXGI_FORMAT format, uint32_t width, uint32_t height, uint32_t mips, size_t data) {
    std::vector<uint8_t> d(148u + data, 0u);
    auto put = [&](size_t off, uint32_t v) { std::memcpy(&d[off], &v, 4); };
    std::memcpy(d.data(), "DDS ", 4);
    put(4, 124u);                           // header size
    put(8, 0x1007u);                        // CAPS | HEIGHT | WIDTH | PIXELFORMAT
    put(12, height);
    put(16, width);
    put(28, mips);
    put(76, 32u);                           // pixel format size
    put(80, 0x4u);                          // DDPF_FOURCC
    std::memcpy(&d[84], "DX10", 4);
    put(108, 0x1000u);                      // DDSCAPS_TEXTURE
    put(128, uint32_t(format));
    put(132, 3u);                           // D3D10_RESOURCE_DIMENSION_TEXTURE2D
    put(140, 1u);                           // array size

    return d;
  }

  // One-mip DX10 DDS from an image the game wrote through Map (rows `rowPitch` apart), so a CPU-filled texture can
  // go through the same mirror path as the game's DDS files. Empty when the format's size is unknown here.
  inline std::vector<uint8_t> makeDds(DXGI_FORMAT format, uint32_t width, uint32_t height, const uint8_t* image,
      uint32_t rowPitch) {
    DdsInfo info;
    info.format = format;
    info.width = width;
    info.height = height;
    info.blockBytes = bcBlockBytes(format);
    info.pixelBytes = info.blockBytes ? 0u : pixelBytesOf(format);

    if (!image || !width || !height || (!info.blockBytes && !info.pixelBytes))
      return { };

    uint32_t rowBytes = info.blockBytes ? std::max(1u, (width + 3u) / 4u) * info.blockBytes : width * info.pixelBytes;
    uint32_t rows = info.blockBytes ? std::max(1u, (height + 3u) / 4u) : height;

    if (rowPitch < rowBytes)
      return { };

    auto d = ddsHeader(format, width, height, 1u, size_t(rowBytes) * rows);

    for (uint32_t r = 0; r < rows; r++)
      std::memcpy(&d[148u + size_t(r) * rowBytes], image + size_t(r) * rowPitch, rowBytes);

    return d;
  }

  // Tightly packed size of one mip as stored in the DDS file
  inline void mipLayout(const DdsInfo& info, uint32_t mip, uint32_t& rowBytes, uint32_t& rows) {
    uint32_t w = std::max(1u, info.width >> mip), h = std::max(1u, info.height >> mip);

    if (info.blockBytes) {
      rowBytes = std::max(1u, (w + 3u) / 4u) * info.blockBytes;
      rows = std::max(1u, (h + 3u) / 4u);
    } else {
      rowBytes = w * info.pixelBytes;
      rows = h;
    }
  }

}
