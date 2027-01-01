#pragma once

#include <span>

#include "renderer/sort/OneSweep.h"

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

std::span<const unsigned char> OneSweepDigitBinningShader(OneSweepVariant variant);

}  // namespace directxsplat
