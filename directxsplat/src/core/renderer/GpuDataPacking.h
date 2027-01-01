#pragma once

#include <algorithm>
#include <cmath>

#include "renderer/diagnostics.h"

namespace directxsplat::renderer_internal {

inline float DecodeScaleValue(float raw) {
  if (!std::isfinite(raw)) {
    return 1e-4f;
  }
  if (raw <= 0.0f) {
    return std::max(std::exp(std::clamp(raw, -14.0f, 8.0f)), 1e-4f);
  }
  return std::max(raw, 1e-4f);
}

}  // namespace directxsplat::renderer_internal
