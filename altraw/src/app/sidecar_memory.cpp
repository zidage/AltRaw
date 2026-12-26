//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/sidecar_memory.hpp"

#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "vulkan/vulkan_context.hpp"

namespace altraw {
namespace {
constexpr uint64_t MiB = 1ULL << 20;
// DirectML estimates for the fixed model inputs. The decoder includes its four point-count
// sessions. The execution measurements and margins are in the render memory plan.
struct Model {
  std::string_view role;
  uint64_t         device, host, unified;
};
constexpr std::array<Model, 5> models{{{"subject", 400, 352, 608},
                                       {"encoder", 240, 240, 352},
                                       {"head", 64, 64, 96},
                                       {"sky_head", 96, 112, 144},
                                       {"decoder", 544, 256, 640}}};
}  // namespace

SidecarMemory::SidecarMemory(Resolve resolve) : resolve_(std::move(resolve)) {
  if (!resolve_)
    resolve_ = [](const std::string& device) -> Manager& {
      return vulkan::VulkanContext::Instance().ProviderMemory(device);
    };
}

void SidecarMemory::Select(const SegmentationStatus& status) {
  if (!status.status.ok || !status.loaded || status.model_set_id != "alcedo-ai-mask-v1" ||
      status.backend != "onnxruntime-directml" || !status.device.starts_with("directml:"))
    throw std::runtime_error("Unresolved AI Mask memory for " + status.backend + " " +
                             status.device + " " + status.model_set_id + " " + status.status.error);
  mask_device_ = &resolve_(status.device);
  for (const auto& model : status.models)
    if (model.device != status.device) throw std::runtime_error("Unresolved AI Mask model adapter");
}

void SidecarMemory::StartImage(const SegmentationRgb8Image& image, bool cached) {
  if (!mask_device_) throw std::runtime_error("Unknown AI Mask provider");
  if (!image.width && !image.height && cached) return;
  if (!image.width || !image.height || image.width > 4096 || image.height > 4096)
    throw std::runtime_error("Unresolved AI Mask input extent");
  // Four keyed entries survive EndSession. Bound each by the maximum RGB8 image, the
  // encoder features, task alpha grids and crops. Unkeyed pixels use their actual size.
  const uint64_t pixels = cached ? 48 * MiB : 3ULL * image.width * image.height;
  auto           claim  = mask_device_->ReserveLocal("AI Mask session", 0, pixels + 96 * MiB);
  image_                = claim.CommitExternal();
}

void SidecarMemory::ConfirmCache(const SegmentationStatus& status) {
  // Until a reply confirms replacement, the old entries and incoming pixels overlap.
  if (!status.status.ok) {
    if (image_) cached_.push_back(std::move(image_));
    return;
  }
  if (cached_.size() < status.cached_image_count && image_) cached_.push_back(std::move(image_));
  if (cached_.size() > status.cached_image_count) cached_.resize(status.cached_image_count);
  image_.reset();
}

void SidecarMemory::EndImage() { image_.reset(); }
void SidecarMemory::Unloaded() {
  image_.reset();
  cached_.clear();
  models_      = {};
  loading_     = {};
  workspace_   = {};
  mask_device_ = nullptr;
}

void SidecarMemory::BeginMask(std::optional<SegmentationTask> task) {
  if (!mask_device_) throw std::runtime_error("Unknown AI Mask provider");
  if (workspace_) throw std::runtime_error("Unconfirmed AI Mask task completion");
  using enum SegmentationTask;
  const bool       people = task == kPeople || task == kPerson;
  const std::array needed{task.has_value() && task != kSky, !task || people || task == kSky, people,
                          task == kSky, !task};
  // S3OD and the encoder return scratch after each run. A resident model can need
  // the full workspace again on the next image.
  const uint64_t   temporary = needed[0] ? 1152 : 832;
  // A unified heap already incurs the corresponding RAM charge in the manager.
  const bool       unified   = mask_device_->InspectDeviceLocal().unified;
  const auto       local     = [&](const Model& m) { return unified ? m.unified : m.device; };
  const auto       shared    = [&](const Model& m) { return unified ? 0 : m.host; };
  uint64_t         device = 0, host = 256;
  for (size_t i = 0; i < models.size(); ++i) {
    if (!needed[i] || models_[i]) continue;
    device += local(models[i]);
    host += shared(models[i]);
  }
  // Check the whole operation first. A request that cannot fit on its own must not
  // report that another one of its models is keeping the device busy.
  auto total = mask_device_->ReserveLocal("AI Mask", (device + temporary) * MiB, host * MiB);
  std::array<Manager::Reservation, 5> pending;
  for (size_t i = 0; i < models.size(); ++i) {
    if (!needed[i] || models_[i]) continue;
    const auto&      model = models[i];
    const std::array ranges{
        vulkan::RenderMemoryDemand{mask_device_->LocalHeap(), local(model) * MiB},
        vulkan::RenderMemoryDemand{{}, shared(model) * MiB, 1, vulkan::HostUse::Normal}};
    auto result =
        mask_device_->TryReserve("AI Mask " + std::string(model.role), ranges, total.Pending());
    if (!result.reservation) throw std::runtime_error(result.Diagnostic());
    pending[i] = std::move(result.reservation);
  }
  workspace_ = std::move(total);
  loading_   = std::move(pending);
}

void SidecarMemory::FinishMask(const SegmentationStatus* failure) {
  for (size_t i = 0; i < models.size(); ++i) {
    if (!loading_[i]) continue;
    if (failure && failure->status.ok &&
        std::ranges::find(failure->models, models[i].role, &SegmentationModelResidency::role) ==
            failure->models.end())
      loading_[i] = {};
    else
      models_[i] = loading_[i].CommitExternal();
  }
  if (!failure || failure->status.ok) workspace_ = {};
}

auto SidecarMemory::Semantic(const AiSidecarRuntimeModelInfo& model, size_t count, bool text)
    -> std::unique_lock<std::mutex> {
  const bool jina = model.profile_id == "jina-clip-v2-int8-multilingual";
  if ((text && !jina) || !count || model.provider == "cpu" || model.provider == "mock") return {};
  const bool mobile = model.profile_id == "mobileclip2-s2-en";
  const bool siglip = model.profile_id == "siglip2-b32-256-multilingual";
  auto       device = model.provider;
  if (device == "directml") device = "directml:0";
  if (!device.starts_with("directml:") || (!mobile && !jina && !siglip) ||
      model.image_size != (jina ? 512u : 256u) ||
      count > (text     ? 64
               : jina   ? 4
               : mobile ? 64
                        : 32))
    throw std::runtime_error("Unresolved semantic memory for " + model.profile_id + " " + device +
                             " batch " + std::to_string(count));
  auto&            manager    = resolve_(device);
  const bool       unified    = manager.InspectDeviceLocal().unified;
  const uint64_t   device_mib = jina ? 1152 + 480 * count : mobile ? 320 + 48 * count : 640;
  // On a unified adapter both parts of the provider estimate use the same heap.
  const uint64_t   bytes      = MiB * (device_mib + (unified ? 512 : 0));
  std::unique_lock lock(semantic_mutex_);
  if (bytes <= semantic_bytes_) return lock;
  auto claim = manager.ReserveLocal("Semantic " + model.profile_id, bytes - semantic_bytes_,
                                    semantic_bytes_ || unified ? 0 : 512 * MiB);
  encoder_.push_back(claim.CommitExternal());
  semantic_bytes_ = bytes;
  return lock;
}

auto SidecarMemory::ReadStatus(AiSidecarRuntimeRemoteStatus& status,
                               const std::function<bool()>&  query) -> bool {
  // The read must also be inside the critical section. Otherwise an old idle reply
  // can discard a new charge after a concurrent inference finishes.
  std::unique_lock lock(semantic_mutex_, std::try_to_lock);
  if (!query()) return false;
  if (!lock) return true;
  for (const auto& encoder : status.encoders) {
    if ((encoder.encoder == "image" || encoder.encoder == "multimodal") && !encoder.loaded) {
      encoder_.clear();
      semantic_bytes_ = 0;
    }
  }
  return true;
}
}  // namespace altraw
