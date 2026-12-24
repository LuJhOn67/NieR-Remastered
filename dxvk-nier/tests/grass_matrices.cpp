// Does the extra grass of our DXVK fork use the matrices the game has just written? A big object is drawn on the left, then
// the SAME constant buffer is mapped again with two small plants on the right. Extra copies on the left = old matrices.
// And do the copies keep the game's instance numbers? A plant's pixel shader reads its colour by that number, and the game
// filled only its own: a number past them paints wrong colours.
// cl /EHsc /O2 grass_matrices.cpp /link d3d11.lib d3dcompiler.lib, then run it next to our d3d11.dll, dxgi.dll and a nier_mod.ini with grassDensity=3
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <vector>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { HRESULT h = (x); if (FAILED(h)) { printf("FAILED %s %08lx\n", #x, h); return 2; } } while (0)
int main() {
  ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
  char path[MAX_PATH]; GetModuleFileNameA(GetModuleHandleA("d3d11.dll"), path, MAX_PATH);
  const char* code =
    "cbuffer c : register(b11) { float4 m[4096]; };"
    "struct O { float4 p : SV_Position; nointerpolation uint i : ID; };"
    "O vs(float3 p : POSITION, uint i : SV_InstanceID) { float4 q = float4(p, 1); O o = { float4(dot(m[i*4], q), dot(m[i*4+1], q), .5, 1), i }; return o; }"
    "float4 ps(O o) : SV_Target { return float4(1, o.i >= 2, 0, 1); }";   // green: a number the game never used
  ComPtr<ID3DBlob> v, p; CHECK(D3DCompile(code, strlen(code), 0, 0, 0, "vs", "vs_5_0", 0, 0, &v, 0)); CHECK(D3DCompile(code, strlen(code), 0, 0, 0, "ps", "ps_5_0", 0, 0, &p, 0));
  ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11InputLayout> il;
  CHECK(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), 0, &vs)); CHECK(dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), 0, &ps));
  D3D11_INPUT_ELEMENT_DESC el = { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
  CHECK(dev->CreateInputLayout(&el, 1, v->GetBufferPointer(), v->GetBufferSize(), &il));
  auto buffer = [&](UINT size, UINT bind, const void* data, ComPtr<ID3D11Buffer>& b) {
    D3D11_BUFFER_DESC d = { size, data ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DYNAMIC, bind, data ? 0u : UINT(D3D11_CPU_ACCESS_WRITE) }; D3D11_SUBRESOURCE_DATA s = { data };
    return dev->CreateBuffer(&d, data ? &s : nullptr, &b); };
  float tri[] = { -1, -1, 0, 1, -1, 0, 0, 1, 0 }; std::vector<uint16_t> idx; for (int i = 0; i < 1002; i++) idx.push_back(uint16_t(i % 3));   // over 1000 indices: no extra copies
  ComPtr<ID3D11Buffer> vb, ib, cb; CHECK(buffer(sizeof(tri), D3D11_BIND_VERTEX_BUFFER, tri, vb)); CHECK(buffer(UINT(idx.size() * 2), D3D11_BIND_INDEX_BUFFER, idx.data(), ib)); CHECK(buffer(65536, D3D11_BIND_CONSTANT_BUFFER, nullptr, cb));
  D3D11_TEXTURE2D_DESC td = { 512, 256, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET }; ComPtr<ID3D11Texture2D> rt, st; ComPtr<ID3D11RenderTargetView> rtv;
  CHECK(dev->CreateTexture2D(&td, 0, &rt)); CHECK(dev->CreateRenderTargetView(rt.Get(), 0, &rtv)); td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; CHECK(dev->CreateTexture2D(&td, 0, &st));
  D3D11_RASTERIZER_DESC rd = { D3D11_FILL_SOLID, D3D11_CULL_NONE }; rd.DepthClipEnable = TRUE; ComPtr<ID3D11RasterizerState> rs; CHECK(dev->CreateRasterizerState(&rd, &rs));
  UINT stride = 12, zero = 0; D3D11_VIEWPORT vp = { 0, 0, 512, 256, 0, 1 };
  ctx->IASetInputLayout(il.Get()); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &zero); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
  ctx->VSSetShader(vs.Get(), 0, 0); ctx->PSSetShader(ps.Get(), 0, 0); ctx->RSSetViewports(1, &vp); ctx->RSSetState(rs.Get()); ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
  auto place = [&](float x, float scale) {   // two instances, one above the other
    D3D11_MAPPED_SUBRESOURCE m; ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m); float* r = static_cast<float*>(m.pData); memset(r, 0, 65536);
    for (int i = 0; i < 2; i++, r += 16) { r[0] = r[5] = r[10] = scale; r[15] = 1; r[3] = x; r[7] = i ? .4f : -.4f; }
    ctx->Unmap(cb.Get(), 0); ctx->VSSetConstantBuffers(11, 1, cb.GetAddressOf()); };
  int left = 0, right = 0, past = 0; auto count = [&]() {
    ctx->CopyResource(st.Get(), rt.Get()); D3D11_MAPPED_SUBRESOURCE m; if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return; left = right = 0;
    for (int y = 0; y < 256; y++) for (int x = 0; x < 512; x++) { const uint8_t* c = static_cast<uint8_t*>(m.pData) + y * m.RowPitch + x * 4; if (c[0]) (x < 256 ? left : right)++; if (c[1]) past++; } ctx->Unmap(st.Get(), 0); };
  float black[4] = {}; int bad = 0, extra = 0, alone = 0;
  for (int n = 0; n < 100; n++) {
    ctx->ClearRenderTargetView(rtv.Get(), black); place(.6f, .05f); ctx->DrawIndexedInstanced(1002, 2, 0, 0, 0); count(); alone = right;   // the plants alone
    place(-.5f, .4f); ctx->DrawIndexed(1002, 0, 0); count();
    ctx->ClearRenderTargetView(rtv.Get(), black); place(.6f, .05f); ctx->DrawIndexedInstanced(3, 2, 0, 0, 0); count();
    if (left) bad++; if (right > alone) extra++;
    if (!n) printf("%s\n  first try: plants alone %d pixels, with extra copies %d, where the big object was %d\n", path, alone, right, left);
  }
  bool good = !bad && extra == 100 && !past;
  printf("  100 tries: extra copies by the plants %d, copies with the OLD object's matrix %d, pixels with a number past the game's %d -> %s\n", extra, bad, past, good ? "GOOD" : "BAD");
  return !good;
}
