//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/ai_mask_segmentation_service.hpp"

#include <optional>
#include <utility>

namespace altraw {
namespace {

constexpr const char* kClosedMessage = "the AI Mask segmentation service is closed";

/// Whether @p task needs the image embedding: Sky reads the encoder outputs, and People and Person
/// read the People list of the people and sky head.
auto TaskEncodes(SegmentationTask task) -> bool {
  return task == SegmentationTask::kSky || task == SegmentationTask::kPeople ||
         task == SegmentationTask::kPerson;
}

}  // namespace

AiMaskSegmentationService::AiMaskSegmentationService(
    std::shared_ptr<void> sidecar_lease, std::unique_ptr<sidecar_client::SegmentationClient> client,
    AiMaskSegmentationTimeouts timeouts, std::shared_ptr<SidecarMemory> memory)
    : memory_(std::move(memory)),
      sidecar_lease_(std::move(sidecar_lease)),
      client_(std::move(client)),
      timeouts_(timeouts) {
  closed_ = client_ == nullptr;
}

AiMaskSegmentationService::~AiMaskSegmentationService() { Close(); }

auto AiMaskSegmentationService::LocalFailure(std::string message) -> SegmentationCallStatus {
  SegmentationCallStatus status;
  status.ok    = false;
  status.error = std::move(message);
  return status;
}

auto AiMaskSegmentationService::LoadModels(const std::filesystem::path& model_directory,
                                           const std::string& device) -> SegmentationCallStatus {
  if (closed_) {
    return LocalFailure(kClosedMessage);
  }
  auto result = client_->LoadModels(model_directory.string(), device, timeouts_.load);
  if (result.ok && memory_) {
    try {
      memory_->Select(Status());
    } catch (const std::exception& error) {
      return LocalFailure(error.what());
    }
  }
  return result;
}

auto AiMaskSegmentationService::Status() -> SegmentationStatus {
  if (closed_) {
    SegmentationStatus status;
    status.status = LocalFailure(kClosedMessage);
    return status;
  }
  return client_->GetStatus(timeouts_.control);
}

auto AiMaskSegmentationService::StartImage(const SegmentationRgb8Image& image,
                                           const std::string&           image_key)
    -> SegmentationSessionResult {
  return StartSession(image, image_key);
}

auto AiMaskSegmentationService::StartCachedImage(const std::string& image_key)
    -> SegmentationSessionResult {
  if (image_key.empty()) {
    SegmentationSessionResult result;
    result.status = LocalFailure("a cached segmentation start needs an image key");
    return result;
  }
  return StartSession(SegmentationRgb8Image{}, image_key);
}

auto AiMaskSegmentationService::StartSession(const SegmentationRgb8Image& image,
                                             const std::string&           image_key)
    -> SegmentationSessionResult {
  SegmentationSessionResult result;
  if (closed_) {
    result.status = LocalFailure(kClosedMessage);
    return result;
  }
  const auto ended = EndImage();
  if (!ended.ok) {
    result.status = ended;
    return result;
  }
  if (memory_) {
    try {
      memory_->StartImage(image, !image_key.empty());
    } catch (const std::exception& error) {
      result.status = LocalFailure(error.what());
      return result;
    }
  }
  result = client_->StartSession(image, image_key, timeouts_.start);
  if (memory_) {
    if (!image_key.empty() && image.width)
      memory_->ConfirmCache(Status());
    else if (!result.status.ok && result.status.status)
      memory_->EndImage();
  }
  if (result.status.ok) {
    session_id_    = result.session_id;
    image_encoded_ = false;
  }
  return result;
}

auto AiMaskSegmentationService::Timeout(std::chrono::milliseconds call, const UsedModels& needed,
                                        bool encodes) const -> std::chrono::milliseconds {
  const bool loads = (needed.encoder && !used_models_.encoder) ||
                     (needed.decoder && !used_models_.decoder) ||
                     (needed.head && !used_models_.head) ||
                     (needed.subject && !used_models_.subject) ||
                     (needed.sky_head && !used_models_.sky_head);
  auto timeout = call;
  if (loads) {
    timeout += timeouts_.load;
  }
  if (encodes && !image_encoded_) {
    timeout += timeouts_.start;
  }
  return timeout;
}

void AiMaskSegmentationService::MarkUsed(const UsedModels& needed, bool encodes) {
  used_models_.encoder  = used_models_.encoder || needed.encoder;
  used_models_.decoder  = used_models_.decoder || needed.decoder;
  used_models_.head     = used_models_.head || needed.head;
  used_models_.subject  = used_models_.subject || needed.subject;
  used_models_.sky_head = used_models_.sky_head || needed.sky_head;
  image_encoded_        = image_encoded_ || encodes;
}

void AiMaskSegmentationService::FinishInference(const SegmentationCallStatus& status) {
  if (!memory_) return;
  if (status.ok)
    memory_->FinishMask();
  else {
    const auto resident = Status();
    memory_->FinishMask(&resident);
  }
}

auto AiMaskSegmentationService::Decode(const SegmentationPrompt& prompt)
    -> SegmentationDecodeResult {
  SegmentationDecodeResult result;
  if (closed_) {
    result.status = LocalFailure(kClosedMessage);
    return result;
  }
  if (session_id_.empty()) {
    result.status = LocalFailure("no segmentation session: start an image first");
    return result;
  }
  const UsedModels needed{.encoder = true, .decoder = true};
  if (memory_) {
    try {
      memory_->BeginMask(std::nullopt);
    } catch (const std::exception& error) {
      result.status = LocalFailure(error.what());
      return result;
    }
  }
  result = client_->Decode(session_id_, prompt, Timeout(timeouts_.decode, needed, true));
  FinishInference(result.status);
  if (result.status.ok) {
    MarkUsed(needed, true);
  }
  return result;
}

auto AiMaskSegmentationService::RunTask(SegmentationTask        task,
                                        std::optional<uint32_t> person_index)
    -> SegmentationTaskResult {
  SegmentationTaskResult result;
  if (closed_) {
    result.status = LocalFailure(kClosedMessage);
    return result;
  }
  if (session_id_.empty()) {
    result.status = LocalFailure("no segmentation session: start an image first");
    return result;
  }
  const bool encodes = TaskEncodes(task);
  UsedModels needed;
  needed.encoder  = encodes;
  needed.head     = task == SegmentationTask::kPeople || task == SegmentationTask::kPerson;
  needed.subject  = task != SegmentationTask::kSky;
  needed.sky_head = task == SegmentationTask::kSky;
  if (memory_) {
    try {
      memory_->BeginMask(task);
    } catch (const std::exception& error) {
      result.status = LocalFailure(error.what());
      return result;
    }
  }
  result =
      client_->RunTask(session_id_, task, person_index, Timeout(timeouts_.task, needed, encodes));
  FinishInference(result.status);
  if (result.status.ok) {
    MarkUsed(needed, encodes);
  }
  return result;
}

auto AiMaskSegmentationService::EndImage() -> SegmentationCallStatus {
  if (closed_) {
    return LocalFailure(kClosedMessage);
  }
  if (session_id_.empty()) {
    SegmentationCallStatus status;
    status.ok = true;
    return status;
  }
  auto status = client_->EndSession(session_id_, timeouts_.control);
  if (status.ok) {
    if (memory_) memory_->EndImage();
    session_id_.clear();
  }
  return status;
}

auto AiMaskSegmentationService::Close() -> SegmentationCallStatus {
  SegmentationCallStatus result;
  result.ok = true;
  if (closed_) {
    sidecar_lease_.reset();
    return result;
  }
  const auto ended    = EndImage();
  const auto unloaded = client_->UnloadModels(timeouts_.control);
  if (memory_ && unloaded.ok) memory_->Unloaded();
  memory_.reset();
  closed_             = true;
  session_id_.clear();
  client_.reset();
  sidecar_lease_.reset();
  if (!ended.ok) {
    return ended;
  }
  return unloaded;
}

}  // namespace altraw
