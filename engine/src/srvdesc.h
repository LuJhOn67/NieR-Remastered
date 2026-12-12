#pragma once

#include <d3d11.h>
#include <d3d12.h>

#include <algorithm>
#include <cstdint>

#include "dds.h"

namespace nier {

  inline bool typelessFormat(DXGI_FORMAT f) {
    switch (f) {
      case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
      case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R16_TYPELESS:
      case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC2_TYPELESS:
      case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC5_TYPELESS:
      case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_BC6H_TYPELESS:
      case DXGI_FORMAT_BC7_TYPELESS:
        return true;
      default:
        return false;
    }
  }

  inline DXGI_FORMAT srgbOf(DXGI_FORMAT f) {
    switch (f) {
      case DXGI_FORMAT_BC1_UNORM:      return DXGI_FORMAT_BC1_UNORM_SRGB;
      case DXGI_FORMAT_BC2_UNORM:      return DXGI_FORMAT_BC2_UNORM_SRGB;
      case DXGI_FORMAT_BC3_UNORM:      return DXGI_FORMAT_BC3_UNORM_SRGB;
      case DXGI_FORMAT_BC7_UNORM:      return DXGI_FORMAT_BC7_UNORM_SRGB;
      case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
      case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
      default:                         return f;
    }
  }

  // Format: the copy has another format (e.g. a BC1 game texture the HD pack replaced with BC7). Srgb: the same
  // format with only sRGB / linear differing, which a typeless copy would fix (counted to see if that is needed)
  enum class SrvFit : uint8_t { Ok, Format, Srgb, Unaligned, Bad };

  // A D3D11 SRV desc -> the D3D12 SRV desc of our copy (rd). Buffers: bd = the D3D11 buffer's desc, offset / size =
  // where the copy's bytes are (ring versions sit at an offset). Mips and array slices are clamped to what the copy
  // has (CPU-filled textures are mirrored with mip 0 only). Format: a typed copy is viewed in its own format.
  // why = a short reason when Bad.
  inline SrvFit srvDescFor(const D3D11_SHADER_RESOURCE_VIEW_DESC& vd, const D3D12_RESOURCE_DESC& rd,
      const D3D11_BUFFER_DESC& bd, uint64_t offset, uint64_t size, D3D12_SHADER_RESOURCE_VIEW_DESC& d, const char*& why) {
    d = { };
    d.Format = vd.Format;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    bool buffer = rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    bool wantBuffer = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER || vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX;

    if (buffer != wantBuffer || (rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
      why = "buffer / texture or no SRV allowed";
      return SrvFit::Bad;
    }

    if (buffer) {
      bool raw = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX && (vd.BufferEx.Flags & D3D11_BUFFEREX_SRV_FLAG_RAW);
      bool structured = !raw && (bd.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED);
      uint32_t stride = raw ? 4u : structured ? bd.StructureByteStride : pixelBytesOf(vd.Format);

      if (!stride) {
        why = "element size unknown";
        return SrvFit::Bad;
      }

      if (offset % stride)
        return SrvFit::Unaligned;

      // BufferEx.FirstElement / NumElements share the place of Buffer's
      if ((uint64_t(vd.Buffer.FirstElement) + vd.Buffer.NumElements) * stride > size) {
        why = "elements past the copy";
        return SrvFit::Bad;
      }

      d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
      d.Buffer.FirstElement = vd.Buffer.FirstElement + offset / stride;
      d.Buffer.NumElements = vd.Buffer.NumElements;

      if (raw) {
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
      } else if (structured) {
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.Buffer.StructureByteStride = stride;
      }

      return SrvFit::Ok;
    }

    SrvFit fit = SrvFit::Ok;

    if (vd.Format != rd.Format && !typelessFormat(rd.Format)) {
      d.Format = rd.Format;
      fit = srgbOf(vd.Format) == srgbOf(rd.Format) ? SrvFit::Srgb : SrvFit::Format;
    }

    UINT copyMips = std::max<UINT>(rd.MipLevels, 1u), copySlices = std::max<UINT>(rd.DepthOrArraySize, 1u);
    auto mips = [&](UINT most, UINT levels, UINT& outMost, UINT& outLevels) {
      outMost = std::min<UINT>(most, copyMips - 1u);
      outLevels = std::min<UINT>(levels == UINT(-1) ? copyMips : levels, copyMips - outMost);
    };
    auto slices = [&](UINT first, UINT count, UINT& outFirst, UINT& outCount) {
      outFirst = std::min<UINT>(first, copySlices - 1u);
      outCount = std::min<UINT>(count, copySlices - outFirst);
    };
    D3D12_RESOURCE_DIMENSION need = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    UINT cubeSlices = 0;

    switch (vd.ViewDimension) {
      case D3D11_SRV_DIMENSION_TEXTURE1D:
        need = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
        mips(vd.Texture1D.MostDetailedMip, vd.Texture1D.MipLevels, d.Texture1D.MostDetailedMip, d.Texture1D.MipLevels);
        break;
      case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
        need = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
        mips(vd.Texture1DArray.MostDetailedMip, vd.Texture1DArray.MipLevels, d.Texture1DArray.MostDetailedMip,
          d.Texture1DArray.MipLevels);
        slices(vd.Texture1DArray.FirstArraySlice, vd.Texture1DArray.ArraySize, d.Texture1DArray.FirstArraySlice,
          d.Texture1DArray.ArraySize);
        break;
      case D3D11_SRV_DIMENSION_TEXTURE2D:
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        mips(vd.Texture2D.MostDetailedMip, vd.Texture2D.MipLevels, d.Texture2D.MostDetailedMip, d.Texture2D.MipLevels);
        break;
      case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        mips(vd.Texture2DArray.MostDetailedMip, vd.Texture2DArray.MipLevels, d.Texture2DArray.MostDetailedMip,
          d.Texture2DArray.MipLevels);
        slices(vd.Texture2DArray.FirstArraySlice, vd.Texture2DArray.ArraySize, d.Texture2DArray.FirstArraySlice,
          d.Texture2DArray.ArraySize);
        break;
      case D3D11_SRV_DIMENSION_TEXTURE2DMS:
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        break;
      case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
        slices(vd.Texture2DMSArray.FirstArraySlice, vd.Texture2DMSArray.ArraySize, d.Texture2DMSArray.FirstArraySlice,
          d.Texture2DMSArray.ArraySize);
        break;
      case D3D11_SRV_DIMENSION_TEXTURE3D:
        need = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        mips(vd.Texture3D.MostDetailedMip, vd.Texture3D.MipLevels, d.Texture3D.MostDetailedMip, d.Texture3D.MipLevels);
        break;
      case D3D11_SRV_DIMENSION_TEXTURECUBE:
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        mips(vd.TextureCube.MostDetailedMip, vd.TextureCube.MipLevels, d.TextureCube.MostDetailedMip, d.TextureCube.MipLevels);
        cubeSlices = 6u;
        break;
      case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
        mips(vd.TextureCubeArray.MostDetailedMip, vd.TextureCubeArray.MipLevels, d.TextureCubeArray.MostDetailedMip,
          d.TextureCubeArray.MipLevels);
        d.TextureCubeArray.First2DArrayFace = vd.TextureCubeArray.First2DArrayFace;
        d.TextureCubeArray.NumCubes = vd.TextureCubeArray.NumCubes;
        cubeSlices = vd.TextureCubeArray.First2DArrayFace + 6u * vd.TextureCubeArray.NumCubes;
        break;
      default:
        why = "view dimension unknown";
        return SrvFit::Bad;
    }

    bool ms = rd.SampleDesc.Count > 1u;
    bool wantMs = vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS || vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;

    if (rd.Dimension != need || ms != wantMs || copySlices < cubeSlices) {
      why = "dimension, samples or cube faces differ";
      return SrvFit::Bad;
    }

    return fit;
  }

}
