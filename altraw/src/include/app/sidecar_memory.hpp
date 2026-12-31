//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "sidecar_client/dto/runtime.hpp"
#include "sidecar_client/dto/segmentation.hpp"
#include "vulkan/render_memory_manager.hpp"

namespace altraw {

/// Indices of the independently loaded segmentation models in the sidecar.
enum AiMaskModel : std::size_t {
  kSubjectModel,
  kImageEncoder,
  kPeopleHead,
  kSkyHead,
  kPromptDecoder,
  kSelfieMulticlass,
  kMaskModelCount
};
using AiMaskModels = std::bitset<kMaskModelCount>;

/// Charges of one child process. Only its segmentation worker changes the mask state.
/// The runtime keeps this owner through failed unloads, until the process exits.
class SidecarMemory {
 public:
  using Manager = vulkan::RenderMemoryManager;
  using Resolve = std::function<Manager&(const std::string&)>;
  explicit SidecarMemory(Resolve resolve = {});
  /// Verify the selected provider before admitting images or inference.
  void               Select(const SegmentationStatus& status);
  /// Reserve pixels, embedding and cached outputs. Keep keyed images until confirmed unload.
  void               StartImage(const SegmentationRgb8Image& image, bool cached);
  void               ConfirmCache(const SegmentationStatus& status);
  void               EndImage();
  void               Unloaded();
  /// Acquire model growth and scratch before dispatch. An unavailable status keeps the
  /// possible partial load charged until a later confirmation.
  void               BeginMask(AiMaskModels needed);
  void               FinishMask(const SegmentationStatus* failure = nullptr);
  /// Reserve the high-water size of the resident vision or multimodal session.
  [[nodiscard]] auto Semantic(const AiSidecarRuntimeModelInfo& model, size_t count, bool text)
      -> std::unique_lock<std::mutex>;
  /// The provider reports a completed idle unload.
  auto ReadStatus(AiSidecarRuntimeRemoteStatus& status, const std::function<bool()>& query) -> bool;

 private:
  Resolve                             resolve_;
  enum class PortraitProvider { NoneAvailable, DirectML, CoreML };
  PortraitProvider                                  portrait_    = PortraitProvider::NoneAvailable;
  Manager*                            mask_device_ = nullptr;
  std::array<Manager::Allocation, kMaskModelCount>  models_;
  std::array<Manager::Reservation, kMaskModelCount> loading_;
  Manager::Reservation                workspace_;
  Manager::Allocation                 image_;
  std::vector<Manager::Allocation>    cached_;
  std::mutex                          semantic_mutex_;
  uint64_t                            semantic_bytes_ = 0;
  std::vector<Manager::Allocation>    encoder_;
};
}  // namespace altraw
