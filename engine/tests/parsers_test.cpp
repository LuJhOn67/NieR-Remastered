// Self-check for the parsers that read the game's data: run build\parsers_test.exe, exit code 0 = all good.
// The DDS sizes are real ones from the engine log (texture #4: 256x256 DXT1, 9 mips, 43832 bytes).
#undef NDEBUG                // the checks must run in Release builds too
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../src/dds.h"
#include "../src/grass.h"
#include "../src/texpack.h"
#include "../src/dxbc.h"
#include "../src/writewatch.h"
#include "../src/frame.h"
#include "../src/preview.h"
#include "../src/srvdesc.h"
#include "../src/samplerset.h"
#include "../src/texeldiff.h"
#include "../src/slotkeep.h"
#include "../src/draws.h"
#include "../src/drawpath.h"
#include "../src/occlusion.h"

#include <dxgi1_4.h>
#include <d3dcompiler.h>

using namespace nier;

void testTables(ID3D12Device* device, IDXGIAdapter* warp);   // tables_test.cpp
void testShaders();   // shaders_test.cpp

static std::vector<uint8_t> dds(uint32_t w, uint32_t h, uint32_t mips, const char* fourcc, uint32_t bits, size_t total) {
  std::vector<uint8_t> d(total, 0);
  std::memcpy(d.data(), "DDS ", 4);
  std::memcpy(&d[12], &h, 4);
  std::memcpy(&d[16], &w, 4);
  std::memcpy(&d[28], &mips, 4);
  if (fourcc)
    std::memcpy(&d[84], fourcc, 4);
  std::memcpy(&d[88], &bits, 4);
  return d;
}

// Bytes of all mips as laid out in the file
static size_t payload(const DdsInfo& info) {
  size_t n = 0;
  for (uint32_t m = 0; m < info.mips; m++) {
    uint32_t rowBytes, rows;
    mipLayout(info, m, rowBytes, rows);
    n += size_t(rowBytes) * rows;
  }
  return n * info.faces;
}

static nier::KeptSlot g_kept;
static int            g_seen;

static void STDMETHODCALLTYPE countUpdate(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* data,
    UINT row, UINT depth) {
  g_seen++;
  reinterpret_cast<decltype(&countUpdate)>(g_kept.original)(c, r, sub, box, data, row, depth);
  g_kept.keep();
}

static nier::KeptSlot g_keptResolve;
static int            g_resolves;

static void STDMETHODCALLTYPE countResolve(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT f) {
  g_resolves++;
  reinterpret_cast<decltype(&countResolve)>(g_keptResolve.original)(c, dst, dstSub, src, srcSub, f);
  g_keptResolve.keep();
}

int main() {
  // The game's draws are left out only while our picture keeps coming, and come back when it stops
  {
    nier::GameDraws d;
    auto off = [&](bool wanted, uint64_t shown) { d.step(wanted, shown); return d.leftOut(); };
    assert(!off(true, 0));                        // nothing shown yet
    assert(off(true, 1));
    assert(!off(false, 2));                       // not wanted
    assert(off(true, 3));

    for (uint32_t i = 1; i < nier::GameDraws::Grace; i++)
      assert(off(true, 3));

    assert(!off(true, 3));
    assert(!off(true, 3));
    assert(off(true, 4));
  }

  // A hook on Windows' own D3D11 stays: the runtime writes its function back into the slot, at Flush and on each call
  {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    assert(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)));
    D3D11_TEXTURE2D_DESC desc = { 4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    ID3D11Texture2D* texture = nullptr;
    assert(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &texture)));
    uint32_t texels[16] = { };
    assert(g_kept.install(*reinterpret_cast<void***>(context) + 48, reinterpret_cast<void*>(&countUpdate)));

    for (int i = 0; i < 4; i++) {
      context->Flush();
      g_kept.keep();
      context->UpdateSubresource(texture, 0, nullptr, texels, 16, 0);
      context->UpdateSubresource(texture, 0, nullptr, texels, 16, 0);
    }

    assert(g_seen == 8);

    // The same for ResolveSubresource: the first clear after a Flush takes the hook out once more
    ID3D11Texture2D* ms = nullptr;
    ID3D11RenderTargetView* view = nullptr;
    desc.SampleDesc.Count = 4;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    assert(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &ms)) && SUCCEEDED(device->CreateRenderTargetView(ms, nullptr, &view)));
    assert(g_keptResolve.install(*reinterpret_cast<void***>(context) + 57, reinterpret_cast<void*>(&countResolve)));

    for (int i = 0; i < 4; i++) {
      const float color[4] = { };
      context->Flush();
      g_keptResolve.keep();
      context->OMSetRenderTargets(1, &view, nullptr);
      context->ClearRenderTargetView(view, color);
      g_keptResolve.keep();
      context->ResolveSubresource(texture, 0, ms, 0, desc.Format);
      context->OMSetRenderTargets(0, nullptr, nullptr);
      context->ResolveSubresource(texture, 0, ms, 0, desc.Format);
    }

    assert(g_resolves == 8);
    view->Release();
    ms->Release();

    // Another tool's pointer in the slot is left alone (else the two hooks call each other forever), and the runtime's
    // function is still taken over when such a pointer was there before ours. Neither pointer is ever called
    void** slot = *reinterpret_cast<void***>(context) + 48;
    context->Flush();
    void* runtime = *slot;
    *slot = &g_seen;
    g_kept.keep();
    assert(*slot == &g_seen);
    nier::KeptSlot late;
    assert(late.install(slot, &g_kept));
    *slot = runtime;
    late.keep();
    assert(*slot == &g_kept);
    *slot = runtime;
    texture->Release();
    context->Release();
    device->Release();
  }

  DdsInfo info;

  auto bc1 = dds(256, 256, 9, "DXT1", 0, 43832);
  assert(parseDds(bc1, info) && info.format == DXGI_FORMAT_BC1_UNORM && info.blockBytes == 8);
  assert(info.dataOffset + payload(info) == 43832);

  auto rgba = dds(64, 64, 0, nullptr, 32, 16512);      // mips 0 in the header means one
  assert(parseDds(rgba, info) && info.mips == 1 && info.pixelBytes == 4);
  assert(info.dataOffset + payload(info) == 16512);

  auto font = dds(64, 32, 1, nullptr, 8, 128 + 64 * 32);   // legacy header, alpha only: the game's font
  assert(!parseDds(font, info));                           // 8 bits of something else
  font[80] = 0x2;
  assert(parseDds(font, info) && info.format == DXGI_FORMAT_A8_UNORM && payload(info) == 64 * 32);

  // HD textures: the key is the one remaster/inject.py names the files by, and a fitting file replaces the game's
  {
    std::vector<uint8_t> mip(64 * 64);                      // 256x256 DXT5: 64x64 blocks of 16 bytes
    mip.resize(64 * 64 * 16);
    for (size_t i = 0; i < mip.size(); i++)
      mip[i] = uint8_t(i * 7 + i / 251);
    assert(textureKey(mip.data(), mip.size(), 256, 256) == 0xfcd294999d0a444cull);
    auto game = ddsHeader(DXGI_FORMAT_BC3_UNORM, 256, 256, 1, mip.size());
    std::memcpy(&game[84], "DXT5", 4);                      // the game's files have the legacy header
    std::memcpy(&game[128], mip.data(), mip.size());        // ...so the pixels start at 128
    game.resize(128 + mip.size());

    wchar_t temp[MAX_PATH], file[MAX_PATH + 32];
    ::GetTempPathW(MAX_PATH, temp);
    swprintf(file, MAX_PATH + 32, L"%s%016llx.dds", temp, static_cast<unsigned long long>(0xfcd294999d0a444cull));
    auto write = [&](const std::vector<uint8_t>& d) {
      std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
    };
    size_t mips = 1024 * 1024 + 512 * 512 + 256 * 256;      // BC7: one byte a pixel
    auto ours = ddsHeader(DXGI_FORMAT_BC7_UNORM, 1024, 1024, 3, mips);
    ours[148 + 1024 * 1024] = 42;                           // first byte of the 512 mip
    write(ours);

    auto got = texturePackLoad(game, temp, 512);
    DdsInfo read;
    assert(parseDds(got, read) && read.width == 512 && read.height == 512 && read.mips == 2 && read.format == DXGI_FORMAT_BC7_UNORM);
    assert(got.size() == 148 + 512 * 512 + 256 * 256 && got[148] == 42);
    write(ddsHeader(DXGI_FORMAT_BC7_UNORM, 1024, 512, 1, 1024 * 512));
    assert(texturePackLoad(game, temp, 2048).empty());      // another shape
    write(ddsHeader(DXGI_FORMAT_BC1_UNORM, 256, 256, 1, 64 * 64 * 8));
    assert(texturePackLoad(game, temp, 2048).empty());      // another kind of compression
    write(ddsHeader(DXGI_FORMAT_BC7_UNORM, 256, 256, 0x7FFFFFFFu, 256 * 256));
    assert(texturePackLoad(game, temp, 2048).empty());      // a broken header
    write(ddsHeader(DXGI_FORMAT_BC7_UNORM, 256, 256, 10, 256 * 256 * 2));
    assert(texturePackLoad(game, temp, 2048).empty());      // one mip more than 256x256 has
    ::DeleteFileW(file);
    assert(texturePackLoad(game, temp, 2048).empty());      // no file
    assert(texturePackLoad(got, temp, 2048).empty());       // not one of the game's files (DX10 header)
  }

  // Extra grass: near its plant, at its height and size, the same every time; anything but a plain matrix is no plant
  {
    float plants[32] = { 2, 0, 0, 10, 0, 2, 0, 5, 0, 0, 2, -30, 0, 0, 0, 1,   1, 0, 0, 0, 0, 1, 0, 7, 0, 0, 1, 0, 0, 0, 0, 1 };
    auto more = grassCopies(plants, 2, 1), second = grassCopies(plants, 2, 2);
    assert(more.size() == 32 && second.size() == 32 && more != second && more == grassCopies(plants, 2, 1));
    more.insert(more.end(), second.begin(), second.end());
    for (uint32_t i = 0; i < 4; i++) {
      const float* m = &more[16 * i];
      const float* p = &plants[16 * (i % 2)];
      float away = std::hypot(m[3] - p[3], m[11] - p[11]), size = std::hypot(m[0], m[4], m[8]);
      assert(m[7] == p[7] && m[15] == 1.0f && std::abs(size - p[0]) < 1e-4f && away > 0.49f * p[0] && away < 1.21f * p[0]);
    }
    assert(more[3] != more[35]);                            // the second copy stands elsewhere
    plants[31] = 0.5f;
    assert(grassCopies(plants, 2, 2).empty());
  }

  auto bc7 = dds(4, 4, 1, "DX10", 0, 148 + 16);
  uint32_t fmt = DXGI_FORMAT_BC7_UNORM;
  std::memcpy(&bc7[128], &fmt, 4);
  assert(parseDds(bc7, info) && info.dataOffset == 148 && info.blockBytes == 16 && payload(info) == 16);

  assert(!parseDds(std::vector<uint8_t>(100, 0), info));                        // too short
  auto bad = bc1;
  bad[0] = 'X';
  assert(!parseDds(bad, info));                                                  // not a DDS

  // makeDds: a mapped 3x2 RGBA image with padded rows (pitch 16) becomes a tight one-mip DDS that parses back
  std::vector<uint8_t> image(16 * 2, 0xEE);
  for (uint32_t i = 0; i < 12; i++) { image[i] = uint8_t(i); image[16 + i] = uint8_t(100 + i); }
  auto made = makeDds(DXGI_FORMAT_R8G8B8A8_UNORM, 3, 2, image.data(), 16);
  assert(parseDds(made, info) && info.width == 3 && info.height == 2 && info.mips == 1 && info.pixelBytes == 4);
  assert(made.size() == info.dataOffset + payload(info) && made[148 + 11] == 11 && made[148 + 12] == 100);
  assert(makeDds(DXGI_FORMAT_R8G8B8A8_UNORM, 3, 2, image.data(), 8).empty());    // pitch shorter than a row
  assert(makeDds(DXGI_FORMAT_R10G10B10A2_UNORM, 3, 2, image.data(), 16).empty()); // size unknown here

  // samplerSetFor: tables are shared, free slots are claimed, claimed ones never change
  {
    std::vector<SamplerSet> sets;
    D3D12_SAMPLER_DESC a[16] = { }, b[16] = { };
    a[0].MaxAnisotropy = 1; a[1].MaxAnisotropy = 2;
    b[0].MaxAnisotropy = 9; b[1].MaxAnisotropy = 2;
    uint32_t write;
    assert(samplerSetFor(sets, 1u, a, 2u, write) == 0u && write == 1u);
    assert(samplerSetFor(sets, 3u, a, 2u, write) == 0u && write == 2u);             // slot 1 was free
    assert(samplerSetFor(sets, 2u, b, 2u, write) == 0u && write == 0u);             // differs only in a slot it does not read
    assert(samplerSetFor(sets, 1u, b, 2u, write) == 1u && write == 1u);             // slot 0 differs: a new table
    assert(sets[0].descs[0].MaxAnisotropy == 1u);
    b[0].MaxAnisotropy = 5;
    assert(samplerSetFor(sets, 1u, b, 2u, write) == UINT32_MAX && write == 0u && sets.size() == 2u);   // full
    assert(samplerSetFor(sets, 0u, b, 2u, write) == 0u && write == 0u);             // reads no sampler: any table
  }

  // srvDescFor: D3D11 views onto our copies
  {
    D3D12_SHADER_RESOURCE_VIEW_DESC d;
    const char* why = "";
    D3D11_BUFFER_DESC noBuffer = { };

    // a cube view of a 6-slice texture copied with mip 0 only: all mips -> 1 mip
    D3D12_RESOURCE_DESC cube = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 6, 1, DXGI_FORMAT_BC1_UNORM, { 1, 0 } };
    D3D11_SHADER_RESOURCE_VIEW_DESC cv = { };
    cv.Format = DXGI_FORMAT_BC1_UNORM;
    cv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
    cv.TextureCube.MipLevels = UINT(-1);
    assert(srvDescFor(cv, cube, noBuffer, 0, 0, d, why) == SrvFit::Ok && d.TextureCube.MipLevels == 1);
    cube.DepthOrArraySize = 1;                      // not 6 faces
    assert(srvDescFor(cv, cube, noBuffer, 0, 0, d, why) == SrvFit::Bad);

    // an sRGB view of a typed UNORM copy is viewed in the copy's format
    D3D12_RESOURCE_DESC typedCopy = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 3, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 } };
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = { };
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MostDetailedMip = 1;
    sv.Texture2D.MipLevels = 5;
    assert(srvDescFor(sv, typedCopy, noBuffer, 0, 0, d, why) == SrvFit::Srgb && d.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
    assert(d.Texture2D.MostDetailedMip == 1 && d.Texture2D.MipLevels == 2);   // mips 1..2 of the copy's 3

    // a BC7 view (the HD pack's) of the game's BC1 copy: another format, viewed as the copy's
    D3D12_RESOURCE_DESC bc1Copy = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1, DXGI_FORMAT_BC1_UNORM_SRGB, { 1, 0 } };
    sv.Format = DXGI_FORMAT_BC7_UNORM_SRGB;
    sv.Texture2D.MostDetailedMip = 0;
    assert(srvDescFor(sv, bc1Copy, noBuffer, 0, 0, d, why) == SrvFit::Format && d.Format == DXGI_FORMAT_BC1_UNORM_SRGB);

    // a structured buffer (stride 48) in the ring: the start must be a whole element
    D3D12_RESOURCE_DESC ring = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1u << 20, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 } };
    ring.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D11_BUFFER_DESC sb = { 4800, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
      D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 48 };
    D3D11_SHADER_RESOURCE_VIEW_DESC bv = { };
    bv.Format = DXGI_FORMAT_UNKNOWN;
    bv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    bv.Buffer.FirstElement = 2;
    bv.Buffer.NumElements = 98;
    assert(srvDescFor(bv, ring, sb, 256, 4800, d, why) == SrvFit::Unaligned);
    assert(srvDescFor(bv, ring, sb, 480, 4800, d, why) == SrvFit::Ok && d.Buffer.FirstElement == 12
        && d.Buffer.StructureByteStride == 48 && d.Format == DXGI_FORMAT_UNKNOWN);
    bv.Buffer.NumElements = 99;                     // one element past the 4800 bytes
    assert(srvDescFor(bv, ring, sb, 480, 4800, d, why) == SrvFit::Bad);
  }

  // DXBC: one SHEX chunk with token vs_5_0 (type 1, version 5.0)
  std::vector<uint8_t> bc(64, 0);
  std::memcpy(bc.data(), "DXBC", 4);
  uint32_t one = 1, at = 36, token = 0x10050;
  std::memcpy(&bc[28], &one, 4);
  std::memcpy(&bc[32], &at, 4);
  std::memcpy(&bc[36], "SHEX", 4);
  std::memcpy(&bc[44], &token, 4);
  assert(dxbcVersion(bc.data(), bc.size()) == 0x10050);

  uint32_t wrapped = 0xFFFFFFF8u;                                                    // wrapped past the old check
  std::memcpy(&bc[32], &wrapped, 4);
  assert(dxbcVersion(bc.data(), bc.size()) == 0);
  assert(dxbcVersion(bc.data(), 20) == 0);

  // DXBC signature: an ISGN chunk with POSITION0 (r0, xyz) and TEXCOORD3 (r1, xy)
  {
    std::vector<uint8_t> sig(32 + 4 + 8 + 8 + 2 * 24 + 32, 0);
    auto put = [&](size_t off, uint32_t v) { std::memcpy(&sig[off], &v, 4); };
    std::memcpy(sig.data(), "DXBC", 4);
    put(28, 1);
    put(32, 36);
    std::memcpy(&sig[36], "ISGN", 4);
    size_t data = 44, chunk = sig.size() - data;
    put(40, uint32_t(chunk));
    put(data, 2);
    put(data + 4, 8);
    size_t names = 8 + 2 * 24;
    std::memcpy(&sig[data + names], "POSITION\0TEXCOORD", 18);
    put(data + 8, uint32_t(names));      put(data + 12, 0); put(data + 24, 0); sig[data + 28] = 0x7;
    put(data + 32, uint32_t(names + 9)); put(data + 36, 3); put(data + 48, 1); sig[data + 52] = 0x3;
    DxbcSigElement el[4];
    assert(dxbcSignature(sig.data(), sig.size(), "ISGN", el, 4) == 2);
    assert(!std::strcmp(el[0].name, "POSITION") && el[0].reg == 0 && el[0].mask == 0x7);
    assert(!std::strcmp(el[1].name, "TEXCOORD") && el[1].index == 3 && el[1].reg == 1 && el[1].mask == 0x3);
    assert(dxbcSignature(sig.data(), sig.size(), "OSGN", el, 4) == 0);
    put(data, 1000);                     // more entries than the chunk holds
    assert(dxbcSignature(sig.data(), sig.size(), "ISGN", el, 4) == 0);
  }

  // DXBC use: an RDEF chunk with a constant buffer at b1, a texture at t0 and t5, a sampler at s2 and a UAV at u0
  {
    std::vector<uint8_t> rd(32 + 4 + 8 + 28 + 4 * 32, 0);
    auto put = [&](size_t off, uint32_t v) { std::memcpy(&rd[off], &v, 4); };
    std::memcpy(rd.data(), "DXBC", 4);
    put(28, 1);
    put(32, 36);
    std::memcpy(&rd[36], "RDEF", 4);
    size_t data = 44;
    put(40, uint32_t(rd.size() - data));
    put(data + 8, 4);                                 // four bindings
    put(data + 12, 28);                               // right after the header
    rd[data + 16] = 0; rd[data + 17] = 5;             // shader model 5.0
    struct B { uint32_t type, point, count; } list[4] = { { 0, 1, 1 }, { 2, 0, 1 }, { 3, 2, 1 }, { 2, 5, 1 } };
    for (int i = 0; i < 4; i++) {
      size_t r = data + 28 + i * 32;
      put(r + 4, list[i].type); put(r + 20, list[i].point); put(r + 24, list[i].count);
    }
    put(data + 28 + 3 * 32 + 4, 4);                   // the last one becomes a UAV (u5)
    DxbcUse use;
    assert(dxbcUse(rd.data(), rd.size(), use));
    assert(use.cb == 0x2u && use.srv == 0x1u && use.sampler == 0x4u && use.uav == (1ull << 5));
    put(data + 28 + 20, 0xFFFFFFF0u); put(data + 28 + 24, 20);   // a bind point that would wrap past the mask
    assert(dxbcUse(rd.data(), rd.size(), use) && use.cb == 0u);
    put(data + 28 + 20, 1);
    put(data + 8, 4);
    put(data + 28 + 20, 1);
    put(data + 28 + 24, 1);
    assert(dxbcUse(rd.data(), rd.size(), use));
    assert(use.cb == 0x2u && use.srv == 0x1u && use.sampler == 0x4u);
    put(data + 8, 1000);                              // more bindings than the chunk holds
    assert(!dxbcUse(rd.data(), rd.size(), use));
    put(data + 8, 4);
    rd[data + 16] = 1; rd[data + 17] = 5;             // shader model 5.1: not read
    assert(!dxbcUse(rd.data(), rd.size(), use));
    assert(!dxbcUse(bc.data(), bc.size(), use));        // no RDEF chunk
  }

  // Ring versions keep the ring head 256-aligned (CBVs after a structured buffer) and leave room for the stride
  for (uint32_t stride : { 0u, 1u, 16u, 32u, 48u, 64u, 256u, 260u }) {
    for (uint32_t size : { 1u, 4u, 255u, 256u, 300u, 4800u }) {
      uint64_t span = ringSpan(size, stride);
      assert(span % 256u == 0u && span >= size);
      for (uint64_t head = 0; head < 4096u; head += 256u) {                          // any 256-aligned start
        uint64_t start = stride > 1u ? (head + stride - 1u) / stride * stride : head;
        assert(start + size <= head + span);                                            // moved start still fits
      }
    }
  }

  // Dynamic VB map: only written pages come back, adjacent ones merged, the last clipped to the buffer size
  const uint32_t vbSize = 3u * 4096u + 100u;       // 4 pages, the last one partly past the buffer
  auto mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, vbSize, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
  assert(mem);
  std::vector<ByteRange> ranges;
  writtenRanges(mem, vbSize, ranges);
  assert(ranges.empty());                           // nothing written yet
  mem[10] = 1;
  mem[4096 + 5] = 1;                                // pages 0 + 1 -> one range
  mem[3u * 4096u + 50u] = 1;                        // page 3 -> clipped to 100 bytes
  writtenRanges(mem, vbSize, ranges);
  assert(ranges.size() == 2);
  assert(ranges[0].offset == 0 && ranges[0].size == 2u * 4096u);
  assert(ranges[1].offset == 3u * 4096u && ranges[1].size == 100u);
  writtenRanges(mem, vbSize, ranges);
  assert(ranges.empty());                           // the call reset the watch
  VirtualFree(mem, 0, MEM_RELEASE);

  // The contents kept for a second ring write follow every write, with their alignment; too big a buffer keeps none
  {
    DynamicVersion v;
    std::vector<uint8_t> now(DynamicVersion::ShadowMax + 1u, 7);
    v.keep(now.data(), 96u, 48u);
    assert(v.shadow.size() == 96u && v.align == 48u);
    now[50] = 9;                                    // the game rewrites one part
    v.keep(now.data(), DynamicVersion::ShadowMax, 0u);
    assert(v.shadow.size() == DynamicVersion::ShadowMax && v.shadow[50] == 9 && v.align == 0u);
    v.keep(now.data(), DynamicVersion::ShadowMax + 1u, 0u);
    assert(v.shadow.empty());
  }

  // Dynamic ring: whatever a draw may still read is not written over before the GPU ran that draw's list, even if the
  // frame changed between looking the version up and recording the draw
  for (uint32_t written = 0xFFFFFFF0u, i = 0; i < 40u; i++, written++) {
    for (uint32_t age = 0; ringFresh(written + age, written); age++)
      assert(age + 1u <= RingFrames - FrameSlots);  // at written + RingFrames, lists up to FrameSlots back are done
  }

  // Frame fences (WARP, no GPU needed): a retired resource lives until its frame slot comes round again
  Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
  Microsoft::WRL::ComPtr<IDXGIAdapter> warp;
  Microsoft::WRL::ComPtr<ID3D12Device> device;
  assert(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))));
  frameTraceHangs();
  assert(SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
  frameNext(device.Get(), nullptr, 1);              // frame 1 recording (slot 1)

  D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
  D3D12_RESOURCE_DESC rd = { };
  rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rd.Width = 256;
  rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
  rd.SampleDesc.Count = 1;
  rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Microsoft::WRL::ComPtr<ID3D12Resource> res;
  assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
    IID_PPV_ARGS(&res))));
  ID3D12Resource* raw = res.Get();
  raw->AddRef();                                    // our own reference, to watch the count
  frameRetire(std::move(res));                      // retired during frame 1

  // The GPU marks how far it is in a frame: the hang report names the draw by them
  {
    auto open = frameList();
    for (uint32_t i = 0; i < 3; i++)
      frameNote({ i, 0u, 3u, 1u });
  }
  uint64_t frame1 = frameFence();
  uint32_t finished = 0, started = 0;
  assert(frameMarks(1, finished, started) && finished == 0 && started == 0);   // recorded, not run yet
  frameNext(device.Get(), nullptr, 2);
  for (int i = 0; i < 200 && !frameDone(frame1); i++)
    Sleep(10);
  assert(frameMarks(1, finished, started) && finished == 3 && started == 3);
  frameNext(device.Get(), nullptr, 3);
  raw->AddRef();
  assert(raw->Release() == 2);                      // slot 1 not reused yet: still kept
  frameNext(device.Get(), nullptr, 4);              // slot 1 again: waits for frame 1's fence, hands its garbage to the free thread
  for (int i = 0; i < 200; i++) {                   // the free thread is quick, but not instant: wait for it (2 s at most)
    raw->AddRef();
    if (raw->Release() == 1)
      break;
    Sleep(10);
  }
  assert(raw->Release() == 0);                      // ours was the last reference

  // The preview window: a list with a copy shows exactly one image, a list without one shows none
  {
    D3D12_RESOURCE_DESC pd = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS, { 1, 0 } };
    Microsoft::WRL::ComPtr<ID3D12Resource> picture, other, wrongFmt;
    assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
      IID_PPV_ARGS(&picture))));
    pd.Width = 32;
    assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
      IID_PPV_ARGS(&other))));
    pd.Format = DXGI_FORMAT_R32_FLOAT;
    assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
      IID_PPV_ARGS(&wrongFmt))));
    uint32_t frame = 5;
    auto copy = [](ID3D12Resource* r) { auto open = frameList(); return previewCopy(open.list, open.queue, r); };
    assert(!copy(picture.Get()));                   // off
    previewSet(true);
    bool ready = false;
    for (int i = 0; i < 300 && !(ready = copy(picture.Get())); i++)
      Sleep(10);
    assert(ready && !copy(picture.Get()) && previewShown() == 0);   // once per list, shown only when it is submitted
    frameNext(device.Get(), nullptr, frame++);
    assert(previewShown() == 1);
    frameNext(device.Get(), nullptr, frame++);      // no copy in that one
    assert(previewShown() == 1 && !copy(wrongFmt.Get()));
    // A second size resizes the swap chain and is shown
    assert(copy(other.Get()));
    frameNext(device.Get(), nullptr, frame++);
    assert(previewShown() == 2);
    for (int i = 0; i < 20; i++) {                  // resizes back and runs more frames than images
      assert(copy(picture.Get()));
      frameNext(device.Get(), nullptr, frame++);
    }
    assert(previewShown() == 22 && device->GetDeviceRemovedReason() == S_OK);
    Sleep(300);
    assert(!previewVisible());                      // pictures keep coming, but another program has the focus
    HWND w = FindWindowW(L"NierEnginePreview", L"NieR DX12");
    assert(w && GetWindow(w, GW_OWNER) && w != GetForegroundWindow());   // scripts and the game's focus are left alone
    previewSet(false);
    assert(!copy(picture.Get()));
  }

  // Colour comparison: each channel on its own, small steps pass, alpha does not count
  auto same = [](DXGI_FORMAT f, uint64_t x, uint64_t y) {
    const TexelLayout& l = *texelLayout(f);
    float a[3], b[3];
    readTexel(reinterpret_cast<const uint8_t*>(&x), l, a);
    readTexel(reinterpret_cast<const uint8_t*>(&y), l, b);
    return sameTexel(a, b, l);
  };
  constexpr auto rgba8 = DXGI_FORMAT_R8G8B8A8_UNORM, hdr = DXGI_FORMAT_R11G11B10_FLOAT, half4 = DXGI_FORMAT_R16G16B16A16_FLOAT;
  assert(same(rgba8, 0xFF102030u, 0x00112231u) && !same(rgba8, 0xFF102030u, 0xFF102330u) && !same(rgba8, 0x000100u, 0x0000FFu));
  assert(same(hdr, 0x3C0u, 0x3C2u) && !same(hdr, 0x3C0u, 0x3C3u));                       // red, 1.0 and up
  assert(same(hdr, 0x1E0u << 22, 0x1E1u << 22) && !same(hdr, 0x1E0u << 22, 0x1E2u << 22));   // blue
  assert(same(half4, 0x3C0000003C00ull, 0xFFFF3C0000003C00ull) && !same(half4, 0x3C0000003C00ull, 0x380000003C00ull)
    && !same(half4, 0x3C00u, 0xBC00u) && !same(half4, 0x7E00u, 0x3C00u) && same(half4, 0x7E00u, 0x7E01u));   // alpha, blue, sign, NaN
  assert(same(DXGI_FORMAT_R8_UNORM, 0xFF80u, 0x0081u) && !same(DXGI_FORMAT_R8_UNORM, 0x80u, 0x90u));
  assert(same(DXGI_FORMAT_R16_FLOAT, 0xFFFF3C00u, 0x3C01u) && !same(DXGI_FORMAT_R16G16_FLOAT, 0xFFFF3C00u, 0x3C01u));
  assert(!same(DXGI_FORMAT_R32_FLOAT, 0x3F800000u, 0x3F900000u) && !texelLayout(DXGI_FORMAT_D32_FLOAT));
  float rgb[3];
  const uint32_t oneTwoHalf = 0x3C0u | 0x400u << 11 | 0x1C0u << 22;
  readTexel(reinterpret_cast<const uint8_t*>(&oneTwoHalf), *texelLayout(hdr), rgb);
  assert(rgb[0] == 1.0f && rgb[1] == 2.0f && rgb[2] == 0.5f);

  testTables(device.Get(), warp.Get());
  testShaders();

  // The game's occlusion query counted on our draws: its own D3D11 draws nothing here, as when they are left out
  {
    static bool answering = false;
    Microsoft::WRL::ComPtr<ID3D11Device> d11;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    assert(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11, nullptr, &context)));
    occlusionWatch(context.Get(), [] { return true; }, [] { return answering; });
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION };
    Microsoft::WRL::ComPtr<ID3D11Query> query;
    assert(SUCCEEDED(d11->CreateQuery(&qd, &query)));

    // 64x64 pixels, no target and no depth: every one passes
    const char* hlsl = "float4 vs(uint i : SV_VertexID) : SV_Position { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }"
      "void ps() { }";
    Microsoft::WRL::ComPtr<ID3DBlob> vs, ps, blob;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    D3D12_ROOT_SIGNATURE_DESC empty = { };
    assert(SUCCEEDED(D3DCompile(hlsl, std::strlen(hlsl), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, nullptr)));
    assert(SUCCEEDED(D3DCompile(hlsl, std::strlen(hlsl), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, nullptr)));
    assert(SUCCEEDED(D3D12SerializeRootSignature(&empty, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)));
    assert(SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = { };
    gd.pRootSignature = root.Get();
    gd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    gd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    gd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
    gd.SampleMask = ~0u;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.SampleDesc.Count = 1;
    assert(SUCCEEDED(device->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&pso))));
    auto draw = [&] {
      auto open = frameList();
      const D3D12_VIEWPORT v = { 0, 0, 64, 64, 0, 1 };
      const D3D12_RECT r = { 0, 0, 64, 64 };
      open.list->SetGraphicsRootSignature(root.Get());
      open.list->SetPipelineState(pso.Get());
      open.list->RSSetViewports(1, &v);
      open.list->RSSetScissorRects(1, &r);
      open.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      open.list->DrawInstanced(3, 1, 0, 0);
    };
    uint32_t frame = 30u;
    auto run = [&] {
      const uint64_t submitted = frameFence();
      frameNext(device.Get(), nullptr, frame++);

      for (int i = 0; i < 200 && !frameDone(submitted); i++)
        Sleep(10);

      assert(frameDone(submitted));
    };
    UINT64 count = 77u;
    auto get = [&] { return context->GetData(query.Get(), &count, sizeof(count), D3D11_ASYNC_GETDATA_DONOTFLUSH); };
    auto ask = [&] {
      HRESULT hr = S_FALSE;

      for (int i = 0; i < 200 && (hr = context->GetData(query.Get(), &count, sizeof(count), 0)) == S_FALSE; i++)
        Sleep(10);

      assert(hr == S_OK);
    };
    frameNext(device.Get(), nullptr, frame++);

    // Game draws left out: its GetData gets our count, and only once our frame ran
    answering = true;
    context->Begin(query.Get());
    draw();
    context->End(query.Get());
    assert(get() == S_FALSE);
    run();
    ask();
    assert(count == 64u * 64u);

    // The game draws: its own count stays (nothing here), ours is only compared
    answering = false;
    occlusionReport(0);
    context->Begin(query.Get());
    draw();
    context->End(query.Get());
    run();
    ask();
    assert(count == 0u);
    uint64_t differ = 0;
    assert(occlusionReport(0, &differ) == 1u && differ == 1u);   // the game 0, ours 64x64

    // Nothing drawn inside the query: both count 0, no difference
    context->Begin(query.Get());
    context->End(query.Get());
    run();
    ask();
    assert(occlusionReport(0, &differ) == 1u && differ == 0u);

    // The game has D3D11's count before our frame was even submitted: still compared, once ours arrives
    context->Begin(query.Get());
    draw();
    context->End(query.Get());
    ask();
    assert(occlusionReport(0) == 0u);
    run();
    assert(occlusionReport(0) == 1u);

    // Ours never arrives (nothing submitted): after 1000 asks the game gets D3D11's answer, it never waits for ever
    answering = true;
    context->Begin(query.Get());
    draw();
    context->End(query.Get());

    for (int i = 0; i < 1000; i++)
      assert(get() == S_FALSE);

    count = 77u;
    ask();
    assert(count == 0u);
    run();

    // A frame change inside a query: that frame still runs (the query ended before it has its count), D3D11 answers
    answering = true;
    Microsoft::WRL::ComPtr<ID3D11Query> other;
    assert(SUCCEEDED(d11->CreateQuery(&qd, &other)));
    context->Begin(other.Get());
    draw();
    context->End(other.Get());
    context->Begin(query.Get());
    run();
    context->End(query.Get());
    ask();
    assert(count == 0u && !frameStopped() && SUCCEEDED(device->GetDeviceRemovedReason()));
    assert(context->GetData(other.Get(), &count, sizeof(count), 0) == S_OK && count == 64u * 64u);
  }

  // A frame with a command DX12 refuses (rows of a multisampled target) is left out: the device and later frames live on,
  // and its picture does not count as shown
  {
    Microsoft::WRL::ComPtr<ID3D12Resource> ms, buffer;
    D3D12_HEAP_PROPERTIES gpu = { D3D12_HEAP_TYPE_DEFAULT }, back = { D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC md = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, 64u, 64u, 1u, 1u, hdr, { 4u, 0u }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
    D3D12_RESOURCE_DESC bd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0u, 65536u, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, { 1u, 0u }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    assert(SUCCEEDED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&ms))));
    assert(SUCCEEDED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer))));
    D3D12_TEXTURE_COPY_LOCATION dst = { buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, src = { ms.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    dst.PlacedFootprint.Footprint = { hdr, 64u, 1u, 1u, 256u };
    D3D12_BOX row = { 0u, 32u, 0u, 64u, 33u, 1u };
    Microsoft::WRL::ComPtr<ID3D12Resource> picture;
    D3D12_RESOURCE_DESC pd = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS, { 1, 0 } };
    assert(SUCCEEDED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&picture))));
    auto copy = [&] { auto open = frameList(); return previewCopy(open.list, open.queue, picture.Get()); };
    const uint64_t shown = previewShown();
    previewSet(true);
    assert(copy());
    frameList().list->CopyTextureRegion(&dst, 0, 0, 0, &src, &row);
    frameNext(device.Get(), nullptr, 8);
    assert(previewShown() == shown && copy());
    frameNext(device.Get(), nullptr, 9);
    assert(previewShown() == shown + 1u);
    previewSet(false);
    {
      auto open = frameList();
      frameNote({ 1u, 0u, 3u, 1u });                // the hang marks go on the new list too
    }
    const uint64_t noted = frameFence();
    frameNext(device.Get(), nullptr, 10);

    for (int i = 0; i < 200 && !frameDone(noted); i++)
      Sleep(10);

    assert(frameMarks(0, finished, started) && finished == 1u && started == 1u);

    // A value copied on our list reads back once its frame ran
    Microsoft::WRL::ComPtr<ID3D12Resource> source;
    D3D12_HEAP_PROPERTIES up = { D3D12_HEAP_TYPE_UPLOAD };
    D3D12_RESOURCE_DESC four = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 4, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
      D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    assert(SUCCEEDED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &four, D3D12_RESOURCE_STATE_GENERIC_READ,
      nullptr, IID_PPV_ARGS(&source))));
    void* bytes = nullptr;
    assert(SUCCEEDED(source->Map(0, nullptr, &bytes)));
    *static_cast<uint32_t*>(bytes) = 1234u;
    nier::FrameValue value;
    uint32_t read = 0;
    {
      auto open = frameList();
      value = nier::frameCopyValue(source.Get());
    }
    assert(value.fence && !nier::frameReadValue(value, &read, 1));     // not submitted yet

    for (uint32_t f = 11; f < 16u; f++) {
      frameNext(device.Get(), nullptr, f);
      assert(frameList().list);
    }

    for (int i = 0; i < 200 && !frameDone(value.fence); i++)
      Sleep(10);

    assert(nier::frameReadValue(value, &read, 1) && read == 1234u);

    // Ring wrap-around: filling past 65536 words invalidates the first copy while the newest copy reads back right
    constexpr uint32_t Chunk = 4096u;
    D3D12_RESOURCE_DESC chunkDesc = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, Chunk * sizeof(uint32_t), 1, 1, 1,
      DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    Microsoft::WRL::ComPtr<ID3D12Resource> big;
    assert(SUCCEEDED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &chunkDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
      nullptr, IID_PPV_ARGS(&big))));
    void* bigBytes = nullptr;
    assert(SUCCEEDED(big->Map(0, nullptr, &bigBytes)));
    auto* words = static_cast<uint32_t*>(bigBytes);
    words[0] = 5678u;
    words[Chunk - 1u] = 9012u;
    nier::FrameValue wrappedVal;
    {
      auto open = frameList();
      assert(!nier::frameCopyValue(big.Get(), 0, 0).fence);
      assert(!nier::frameCopyValue(big.Get(), 0, 100000u).fence);
      for (uint32_t i = 0; i < 17u; i++)
        wrappedVal = nier::frameCopyValue(big.Get(), 0, Chunk);
    }
    frameNext(device.Get(), nullptr, 16u);
    for (int i = 0; i < 200 && !frameDone(wrappedVal.fence); i++)
      Sleep(10);
    uint32_t gotChunk[Chunk] = { };
    assert(!nier::frameReadValue(value, &read, 1));                    // overwritten by wrap-around
    assert(nier::frameReadValue(wrappedVal, gotChunk, Chunk) && gotChunk[0] == 5678u && gotChunk[Chunk - 1u] == 9012u);
    assert(!frameStopped() && SUCCEEDED(device->GetDeviceRemovedReason()));
  }

  // A removed device: the hang report runs through (no log file here), a healthy queue does not count as stopped
  Microsoft::WRL::ComPtr<ID3D12Device5> device5;
  assert(!frameStopped() && SUCCEEDED(device.As(&device5)));
  nier::GameDraws draws;
  draws.step(true, 1u);
  assert(draws.leftOut());
  device5->RemoveDevice();
  assert(FAILED(device->GetDeviceRemovedReason()));
  frameLogHang(device.Get(), { { 1u, 0u, 3u, 1u } }, 0u);
  frameNext(device.Get(), nullptr, 16);
  frameNext(device.Get(), nullptr, 17);
  assert(frameStopped() && !frameList().list);    // noticed, though every fence of a removed device counts as passed
  assert(!draws.leftOut());                       // the game draws again, without another step
  Sleep(200);                                     // its hang report, on a thread of its own

  std::puts("parsers_test: all checks passed");
  return 0;
}
