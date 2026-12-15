#include <doctest/doctest.h>
#include <imgui.h>

#include "ui/UiLayer.h"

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

TEST_CASE("Viewer requests projection histograms only while Statistics is expanded") {
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.DisplaySize = ImVec2(1600.0f, 1000.0f);
  unsigned char* pixels = nullptr;
  int width = 0;
  int height = 0;
  io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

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
