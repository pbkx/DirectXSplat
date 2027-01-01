#include <doctest/doctest.h>
#include <imgui.h>
#include <imgui_internal.h>

#include "ui/UiLayer.h"

namespace {

void CreateUiContext() {
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.DisplaySize = ImVec2(1600.0f, 1000.0f);
  unsigned char* pixels = nullptr;
  int width = 0;
  int height = 0;
  io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
}

}  // namespace

TEST_CASE("FormatPinnedVisible formats percentage") {
  CHECK(directxsplat::FormatPinnedVisible(25, 100) == "visible      : 25 splats (25.00%)");
}

TEST_CASE("FormatPinnedVisible handles zero total") {
  CHECK(directxsplat::FormatPinnedVisible(0, 0) == "visible      : 0 splats (0.00%)");
}

TEST_CASE("Pinned stats formatting matches compact metrics") {
  CHECK(directxsplat::FormatPinnedFps(60.0f) == "fps          : 60.000");
  CHECK(directxsplat::FormatPinnedSize(1600, 900) == "size         : 1600 x 900");
  CHECK(directxsplat::FormatPinnedSplats(42) == "splats       : 42");
}

TEST_CASE("Infinite far restores the last finite far clip and preserves a snapped view") {
  CreateUiContext();
  directxsplat::UiLayer ui;
  directxsplat::UiActions actions{};
  directxsplat::RenderSettings settings{};
  directxsplat::CameraController camera;
  directxsplat::UiFrameData frame{};
  frame.settings = &settings;
  frame.camera = &camera;

  ImGui::NewFrame();
  ImGui::Begin("DirectXSplatControls");
  ImGui::GetStateStorage()->SetInt(ImGui::GetID("Camera"), 1);
  const ImGuiID infiniteFar = ImGui::GetID("Infinite far");
  ImGui::End();
  ImGui::Render();

  auto toggle = [&]() {
    ImGui::ActivateItemByID(infiniteFar);
    ImGui::NewFrame();
    ui.Render(frame, actions);
    ImGui::Render();
  };
  directxsplat::CameraParams loaded{};
  loaded.width = 64;
  loaded.height = 64;
  loaded.intrinsic = {64.0f, 0.0f, 32.0f, 0.0f, 64.0f, 32.0f, 0.0f, 0.0f, 1.0f};
  loaded.extrinsic = {
      1.0f, 0.0f, 0.0f, 0.0f,
      0.0f, -1.0f, 0.0f, 0.0f,
      0.0f, 0.0f, 1.0f, 0.0f,
      0.0f, 0.0f, 0.0f, 1.0f,
  };
  camera.SnapToCameraParams(loaded);
  const auto view = camera.ViewMatrix();
  toggle();
  CHECK(camera.State().farPlane == 1000.0f);
  CHECK(camera.HasMatrixOverride());
  CHECK(camera.ViewMatrix().m == view.m);

  camera.SetClipPlanes(camera.State().nearPlane, 250.0f);
  toggle();
  CHECK(camera.State().farPlane == directxsplat::kDefaultCameraFarPlane);
  CHECK(camera.ViewMatrix().m == view.m);
  camera.SetClipPlanes(camera.State().nearPlane, 2.0f * directxsplat::kDefaultCameraFarPlane);
  toggle();
  CHECK(camera.State().farPlane == 250.0f);
  CHECK(camera.ViewMatrix().m == view.m);
  ImGui::DestroyContext();
}

TEST_CASE("Viewer requests projection histograms only while Statistics is expanded") {
  CreateUiContext();

  directxsplat::UiLayer ui;
  directxsplat::UiActions actions{};
  directxsplat::RenderSettings settings{};
  directxsplat::CameraController camera;
  directxsplat::UiFrameData frame{};
  frame.settings = &settings;
  frame.camera = &camera;
  for (bool expanded : {false, true, false, true}) {
    ImGui::NewFrame();
    ImGui::Begin("DirectXSplatStats");
    ImGui::GetStateStorage()->SetInt(ImGui::GetID("Statistics"), expanded ? 1 : 0);
    ImGui::End();
    ui.Render(frame, actions);
    ImGui::Render();
    CHECK(settings.collectProjectionHistograms == expanded);
  }
  ImGui::DestroyContext();
}
