#include "logo_win.hpp"

#include <wincodec.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace touchfc {

using Microsoft::WRL::ComPtr;

namespace {

bool decode_png(const void* data, DWORD n, std::vector<std::uint8_t>& bgra, int& w, int& h) {
  ComPtr<IWICImagingFactory> f;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(f.GetAddressOf()))))
    return false;
  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICFormatConverter> conv;
  if (FAILED(f->CreateStream(stream.GetAddressOf()))) return false;
  if (FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(data)), n))) return false;
  if (FAILED(f->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, dec.GetAddressOf())))
    return false;
  if (FAILED(dec->GetFrame(0, frame.GetAddressOf()))) return false;
  UINT fw = 0, fh = 0;
  if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0 || fw > 8192 || fh > 8192) return false;
  if (FAILED(f->CreateFormatConverter(conv.GetAddressOf()))) return false;
  // Straight (not premultiplied) alpha: what ImGui's blend state expects.
  if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom)))
    return false;
  w = static_cast<int>(fw);
  h = static_cast<int>(fh);
  bgra.resize(static_cast<std::size_t>(w) * h * 4);
  return SUCCEEDED(conv->CopyPixels(nullptr, fw * 4u, static_cast<UINT>(bgra.size()), bgra.data()));
}

// Half size, 2x2 box weighted by alpha so clear pixels lend no colour to the edges.
void halve(const std::vector<std::uint8_t>& src, int w, int h, std::vector<std::uint8_t>& dst, int& dw, int& dh) {
  dw = std::max(1, w / 2);
  dh = std::max(1, h / 2);
  dst.assign(static_cast<std::size_t>(dw) * dh * 4, 0);
  for (int y = 0; y < dh; ++y)
    for (int x = 0; x < dw; ++x) {
      float c[3]{}, a = 0.f;
      for (int sy = 0; sy < 2; ++sy)
        for (int sx = 0; sx < 2; ++sx) {
          const int px = std::min(2 * x + sx, w - 1), py = std::min(2 * y + sy, h - 1);
          const std::uint8_t* p = &src[(static_cast<std::size_t>(py) * w + px) * 4];
          const float pa = p[3];
          for (int k = 0; k < 3; ++k) c[k] += p[k] * pa;
          a += pa;
        }
      std::uint8_t* q = &dst[(static_cast<std::size_t>(y) * dw + x) * 4];
      if (a > 0.f)
        for (int k = 0; k < 3; ++k) q[k] = static_cast<std::uint8_t>(c[k] / a + 0.5f);
      q[3] = static_cast<std::uint8_t>(a / 4.f + 0.5f);
    }
}

}  // namespace

ID3D11ShaderResourceView* LogoLayer::pick(float px) const {
  if (mips.empty()) return nullptr;
  std::size_t k = 0;
  while (k + 1 < mips.size() && static_cast<float>(mip_h[k + 1]) >= px) ++k;
  return mips[k].Get();
}

bool load_logo_layer(ID3D11Device* device, int resource_id, LogoLayer& out) {
  out = LogoLayer{};
  if (!device) return false;
  HMODULE mod = GetModuleHandleW(nullptr);
  HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(resource_id), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
  if (!res) return false;
  HGLOBAL mem = LoadResource(mod, res);
  const void* data = mem ? LockResource(mem) : nullptr;
  const DWORD n = SizeofResource(mod, res);
  if (!data || n == 0) return false;
  std::vector<std::uint8_t> full;
  int fw = 0, fh = 0;
  if (!decode_png(data, n, full, fw, fh)) return false;

  // Crop to the visible pixels.
  int x0 = fw, y0 = fh, x1 = -1, y1 = -1;
  for (int y = 0; y < fh; ++y)
    for (int x = 0; x < fw; ++x)
      if (full[(static_cast<std::size_t>(y) * fw + x) * 4 + 3]) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
      }
  if (x1 < x0) return false;
  const int w = x1 - x0 + 1, h = y1 - y0 + 1;
  std::vector<std::vector<std::uint8_t>> lv(1);
  std::vector<int> lw{w}, lh{h};
  lv[0].resize(static_cast<std::size_t>(w) * h * 4);
  for (int y = 0; y < h; ++y)
    std::memcpy(&lv[0][static_cast<std::size_t>(y) * w * 4], &full[(static_cast<std::size_t>(y0 + y) * fw + x0) * 4],
                static_cast<std::size_t>(w) * 4);
  while (std::max(lw.back(), lh.back()) > 16) {
    std::vector<std::uint8_t> next;
    int nw = 0, nh = 0;
    halve(lv.back(), lw.back(), lh.back(), next, nw, nh);
    lv.push_back(std::move(next));
    lw.push_back(nw);
    lh.push_back(nh);
  }

  const UINT levels = static_cast<UINT>(lv.size());
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = static_cast<UINT>(w);
  desc.Height = static_cast<UINT>(h);
  desc.MipLevels = levels;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_IMMUTABLE;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  std::vector<D3D11_SUBRESOURCE_DATA> init(levels);
  for (UINT k = 0; k < levels; ++k) {
    init[k].pSysMem = lv[k].data();
    init[k].SysMemPitch = static_cast<UINT>(lw[k]) * 4u;
  }
  ComPtr<ID3D11Texture2D> tex;
  if (FAILED(device->CreateTexture2D(&desc, init.data(), tex.GetAddressOf()))) return false;
  for (UINT k = 0; k < levels; ++k) {
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = desc.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = k;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device->CreateShaderResourceView(tex.Get(), &sd, srv.GetAddressOf()))) return false;
    out.mips.push_back(std::move(srv));
    out.mip_h.push_back(lh[k]);
  }
  out.w = w;
  out.h = h;
  out.x = x0;
  out.y = y0;
  return true;
}

}  // namespace touchfc
