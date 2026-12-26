//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// The AI Denoise platform of Windows x64: UtNet2DirectMlSession on the high-performance adapter
// (integration plan, D2, D13).

#include <memory>

#include "decoders/processor/nn/utnet2_directml_session.hpp"
#include "edit/input/ai_denoise_platform.hpp"
#include "vulkan/vulkan_context.hpp"

namespace altraw {
namespace {

class DirectMlAiDenoisePlatform final : public AiDenoisePlatform {
 public:
  [[nodiscard]] auto DeviceKey() -> std::string override { return nn::DirectMlAdapterKey(); }

  auto MemoryOwner(const std::string& device) -> vulkan::RenderMemoryManager* override {
    return &vulkan::VulkanContext::Instance().ProviderMemory(device);
  }
  auto ColdMemory() -> nn::DeviceMemoryState override { return nn::DirectMlColdMemory(); }
  auto TileMemory() const -> std::span<const nn::UtNet2TileMemory> override {
    return nn::UtNet2Spec::kDirectMlTileMemory;
  }

  void               CheckRuntime() override { nn::LoadDirectMlRuntime(); }

  [[nodiscard]] auto CreateSession(const std::filesystem::path& graph_path,
                                   std::string_view /*model_version*/)
      -> std::unique_ptr<nn::UtNet2TileSession> override {
    return std::make_unique<nn::UtNet2DirectMlSession>(graph_path);
  }
};

}  // namespace

auto CreateProductAiDenoisePlatform() -> std::unique_ptr<AiDenoisePlatform> {
  return std::make_unique<DirectMlAiDenoisePlatform>();
}

}  // namespace altraw
