#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

#include "directxsplat/settings.h"
#include "directxsplat/vram_format.h"
#include "renderer/diagnostics.h"

namespace directxsplat {
namespace {

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::ostringstream out;
  out << file.rdbuf();
  return out.str();
}

uint32_t ExpectedStride(VramAttributeFormat rgbaFormat, VramAttributeFormat shFormat) {
  const uint32_t rgbaBytes = 4u * AttributeFormatSizeBytes(rgbaFormat);
  const uint32_t shOffset = AlignPackedOffset4(24u + rgbaBytes);
  const uint32_t shBytes = 45u * AttributeFormatSizeBytes(shFormat);
  const uint32_t idOffset = AlignPackedOffset4(shOffset + shBytes);
  return AlignPackedOffset4(idOffset + 8u);
}

}

TEST_CASE("VRAM format stride and shader byte-address limits stay consistent") {
  const std::array<VramAttributeFormat, 3> formats{
      VramAttributeFormat::Float32,
      VramAttributeFormat::Float16,
      VramAttributeFormat::Uint8,
  };

  for (VramAttributeFormat rgbaFormat : formats) {
    for (VramAttributeFormat shFormat : formats) {
      const VramFormatSettings settings{rgbaFormat, shFormat};
      const uint32_t stride = EstimatePackedGaussianStrideBytes(settings);
      CHECK(stride == ExpectedStride(rgbaFormat, shFormat));
      CHECK((stride % 4u) == 0u);
      const uint64_t maxGaussians = std::numeric_limits<uint32_t>::max() / stride;
      CHECK(maxGaussians > 0u);
      CHECK(maxGaussians * stride <= std::numeric_limits<uint32_t>::max());
      CHECK((maxGaussians + 1u) * stride > std::numeric_limits<uint32_t>::max());
    }
  }
}

TEST_CASE("CPU diagnostic parameter block layout remains stable") {
  CHECK(ValidatePipelineParameterBlockLayout(32u, 4u).ok);
  CHECK_FALSE(ValidatePipelineParameterBlockLayout(28u, 4u).ok);
}

TEST_CASE("HLSL keeps the renderer-visible packed Gaussian layout fields") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  const std::string projection =
      ReadTextFile(root / "directxsplat" / "src" / "shaders" / "gaussian_projection.hlsli");

  REQUIRE_FALSE(projection.empty());
  CHECK(projection.find("uint gSceneGaussianStride") != std::string::npos);
  CHECK(projection.find("uint gRgbaOffset") != std::string::npos);
  CHECK(projection.find("uint gShOffset") != std::string::npos);
  CHECK(projection.find("uint gIdOffset") != std::string::npos);
  CHECK(projection.find("return index * gSceneGaussianStride") != std::string::npos);
}

TEST_CASE("Shaders stay final-only") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  for (const char* file : {"gaussian_compute.hlsl", "gaussian_raster.hlsl", "gaussian_projection.hlsli"}) {
    CAPTURE(file);
    const std::string source = ReadTextFile(root / "directxsplat" / "src" / "shaders" / file);
    REQUIRE_FALSE(source.empty());
    CHECK(source.find("gVisualization == 16u") == std::string::npos);
    CHECK(source.find("PSMainDebug") == std::string::npos);
    CHECK(source.find("VSMainDebug") == std::string::npos);
    CHECK(source.find("case 15u") == std::string::npos);
  }
}

TEST_CASE("Renderer residency cache keys include view-space depth convention") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  const std::string renderer =
      ReadTextFile(root / "directxsplat" / "src" / "core" / "renderer" / "Renderer.cpp");

  REQUIRE_FALSE(renderer.empty());
  CHECK(renderer.find("HashBytes(&input.settings.positiveViewSpaceZ") != std::string::npos);
}

TEST_CASE("raw PLY fallback budgets stay bounded") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  const std::string reader =
      ReadTextFile(root / "directxsplat" / "src" / "core" / "io" / "formats" / "ply" / "raw" / "ply_reader.cpp");

  REQUIRE_FALSE(reader.empty());
  CHECK(reader.find("kMaxPlyFileBytes = 256ull * 1024ull * 1024ull") != std::string::npos);
  CHECK(reader.find("kMaxPlyScalarBytes = 256ull * 1024ull * 1024ull") != std::string::npos);
}

TEST_CASE("fast PLY path rejects variable rows before fixed body footprint") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  const std::string loader =
      ReadTextFile(root / "directxsplat" / "src" / "core" / "io" / "formats" / "ply" / "loader.cpp");

  REQUIRE_FALSE(loader.empty());
  const size_t fixedRows = loader.find("Status fixedRowsStatus = ValidateFastPlyFixedRows(header);");
  const size_t bodyOffset = loader.find("const auto bodyOffset = StreamPosBytes(header.bodyOffset);");
  REQUIRE(fixedRows != std::string::npos);
  REQUIRE(bodyOffset != std::string::npos);
  CHECK(fixedRows < bodyOffset);
  CHECK(loader.find("return Status::Error(\"unsupported fast ply path\");") != std::string::npos);
}

TEST_CASE("SOG loader maps log-scale codebooks and quaternion component order") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  const std::string loader =
      ReadTextFile(root / "directxsplat" / "src" / "core" / "io" / "formats" / "sog" / "loader.cpp");

  REQUIRE_FALSE(loader.empty());
  CHECK(loader.find("return Normalize({q[1], q[2], q[3], q[0]});") != std::string::npos);
  CHECK(loader.find("DecodeLogScaleValue(scaleCodebook[scales.value.rgba[o + 0]])") != std::string::npos);
  CHECK(loader.find("DecodeLogScaleValue(scaleCodebook[scales.value.rgba[o + 1]])") != std::string::npos);
  CHECK(loader.find("DecodeLogScaleValue(scaleCodebook[scales.value.rgba[o + 2]])") != std::string::npos);
}

TEST_CASE("background loader worker catches load materialization failures") {
  const std::filesystem::path root = std::filesystem::path(DIRECTXSPLAT_TEST_ASSET_DIR).parent_path().parent_path();
  const std::string loader = ReadTextFile(root / "directxsplat" / "src" / "core" / "io" / "loading.cpp");

  REQUIRE_FALSE(loader.empty());
  CHECK(loader.find("item = makeErrorItem(index, \"scene traversal allocation failed\");") != std::string::npos);
  CHECK(loader.find("item = makeErrorItem(index, \"scene traversal load failed\");") != std::string::npos);
}

}  // namespace directxsplat
