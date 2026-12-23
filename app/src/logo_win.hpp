#pragma once

#include "win_prelude.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <vector>

namespace touchfc {

// One layer of the logo, from a PNG embedded in the exe (RCDATA): cropped to
// its visible pixels, with a mip chain built on the CPU. ImGui's DX11 sampler
// reads mip 0 only (MaxLOD 0), so each level has its own SRV and the caller
// picks the one nearest the drawn size. Load once, at start-up.
struct LogoLayer {
  std::vector<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> mips;
  std::vector<int> mip_h;
  int w = 0, h = 0;  // level 0: the crop
  int x = 0, y = 0;  // crop origin on the source canvas, so layers line up
  bool ok() const { return !mips.empty(); }
  // Smallest level still at least `px` tall on screen.
  ID3D11ShaderResourceView* pick(float px) const;
};

bool load_logo_layer(ID3D11Device* device, int resource_id, LogoLayer& out);

}  // namespace touchfc
