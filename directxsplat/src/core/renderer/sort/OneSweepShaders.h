#pragma once

#include <d3d12.h>
#include <dxgi.h>

#include <cstdint>
#include <span>

namespace directxsplat {

namespace embedded {

#include "InitSweep.h"
#include "GlobalHistogram.h"
#include "Scan.h"
#include "DigitBinning1792.h"
#include "DigitBinning1792Native16.h"
#include "DigitBinning2560.h"
#include "DigitBinning2560Native16.h"
#include "DigitBinning3584.h"
#include "DigitBinning3584Native16.h"
#include "DigitBinning7680.h"
#include "DigitBinning7680Native16.h"

}  // namespace embedded

struct OneSweepVariant {
  uint32_t partitionSize = 0;
  std::span<const unsigned char> digitBinning;
};

OneSweepVariant SelectOneSweepVariant(const DXGI_ADAPTER_DESC1& adapter,
                                      D3D_SHADER_MODEL shaderModel,
                                      const D3D12_FEATURE_DATA_D3D12_OPTIONS1& wave,
                                      bool native16);

}  // namespace directxsplat
