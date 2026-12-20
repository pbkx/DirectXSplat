#include <doctest/doctest.h>

#include <string>

#include "directxsplat/settings.h"

namespace directxsplat {

TEST_CASE("RenderType string conversions are lowercase") {
  CHECK(std::string(RenderTypeLabel(RenderType::Color)) == "color");
  CHECK(std::string(RenderTypeLabel(RenderType::Alpha)) == "alpha");
  CHECK(std::string(RenderTypeLabel(RenderType::Depth)) == "depth");
}

TEST_CASE("RenderSettings defaults match UI defaults") {
  const RenderSettings settings{};

  CHECK(settings.renderType == RenderType::Color);
  CHECK(settings.backgroundColor.x == doctest::Approx(0.0f));
  CHECK(settings.backgroundColor.y == doctest::Approx(0.0f));
  CHECK(settings.backgroundColor.z == doctest::Approx(0.0f));
  CHECK_FALSE(settings.gammaCorrection);
  CHECK(settings.antialiasing);
  CHECK(settings.antialiasingStrength == doctest::Approx(1.0f));
  CHECK(settings.fastCulling);
  CHECK_FALSE(settings.collectProjectionHistograms);
}

}  // namespace directxsplat
