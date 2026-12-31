//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// SM3.A to SM3.C: the AI Mask tool lifecycle of AiMaskSegmentationService over a fake
// segmentation client.

#include "app/ai_mask_segmentation_service.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace altraw {
namespace {

using CallLog = std::vector<std::string>;

auto Ok() -> SegmentationCallStatus {
  SegmentationCallStatus status;
  status.ok = true;
  return status;
}

auto Failed(std::string message) -> SegmentationCallStatus {
  SegmentationCallStatus status;
  status.ok    = false;
  status.error = std::move(message);
  return status;
}

/// Writes each call into a shared log; answers with configurable results.
class FakeSegmentationClient final : public sidecar_client::SegmentationClient {
 public:
  explicit FakeSegmentationClient(std::shared_ptr<CallLog> log) : log_(std::move(log)) {}

  auto LoadModels(const std::string& model_directory, const std::string& device,
                  std::chrono::milliseconds /*timeout*/) -> SegmentationCallStatus override {
    log_->push_back("load " + model_directory + " " + device);
    return Ok();
  }
  auto UnloadModels(std::chrono::milliseconds /*timeout*/) -> SegmentationCallStatus override {
    log_->push_back("unload");
    return fail_unload_ ? Failed("unload timed out") : Ok();
  }
  auto GetStatus(std::chrono::milliseconds /*timeout*/) -> SegmentationStatus override {
    log_->push_back("status");
    return status_;
  }
  auto StartSession(const SegmentationRgb8Image& image, const std::string& image_key,
                    std::chrono::milliseconds /*timeout*/) -> SegmentationSessionResult override {
    const auto session_id = "s" + std::to_string(++started_);
    log_->push_back("start " + session_id + " " + std::to_string(image.width) + " " +
                    std::to_string(image.pixels.size()) +
                    (image_key.empty() ? std::string{} : " " + image_key));
    SegmentationSessionResult result;
    if (fail_start_) {
      result.status = Failed("encoder failed");
      return result;
    }
    if (image.pixels.empty() && image_key != cached_key_) {
      result.status           = Failed("the segmentation image is not cached");
      result.image_not_cached = true;
      return result;
    }
    result.status     = Ok();
    result.session_id = session_id;
    result.from_cache = image.pixels.empty();
    // The cached image entry is 4096 x 2731.
    result.image_width  = image.pixels.empty() ? 4096 : image.width;
    result.image_height = image.pixels.empty() ? 2731 : image.height;
    return result;
  }
  auto Decode(const std::string& session_id, const SegmentationPrompt& prompt,
              std::chrono::milliseconds timeout) -> SegmentationDecodeResult override {
    log_->push_back("decode " + session_id + " " + std::to_string(prompt.points.size()));
    timeouts_.push_back(timeout);
    return SegmentationDecodeResult{.status = fail_model_calls_ ? Failed("load failed") : Ok()};
  }
  auto EndSession(const std::string& session_id, std::chrono::milliseconds /*timeout*/)
      -> SegmentationCallStatus override {
    log_->push_back("end " + session_id);
    return fail_end_ ? Failed("transport closed") : Ok();
  }
  auto RunTask(const std::string& session_id, SegmentationTask task,
               std::optional<uint32_t> person_index, std::chrono::milliseconds timeout)
      -> SegmentationTaskResult override {
    timeouts_.push_back(timeout);
    if (on_task_) on_task_();
    if (fail_model_calls_) {
      return SegmentationTaskResult{.status = Failed("load failed")};
    }
    std::string entry = "task " + session_id + " " + std::to_string(static_cast<int>(task));
    if (person_index.has_value()) {
      entry += " person " + std::to_string(*person_index);
    }
    log_->push_back(entry);
    return SegmentationTaskResult{.status = Ok(), .found = true};
  }

  std::function<void()>                  on_task_;
  bool                                   fail_unload_ = false;
  SegmentationStatus                     status_{.status       = Ok(),
                                                 .loaded       = true,
                                                 .model_set_id = "alcedo-ai-mask-v1",
                                                 .device       = "directml:0",
                                                 .backend      = "onnxruntime-directml"};
  bool        fail_start_       = false;
  bool        fail_end_         = false;
  /// Decode and RunTask fail, as after a failed model load in the sidecar.
  bool        fail_model_calls_ = false;
  /// The timeout of each Decode and RunTask call, in call order.
  std::vector<std::chrono::milliseconds> timeouts_;
  /// The image key that a key-only start finds in the cache.
  std::string cached_key_ = "cached";

 private:
  std::shared_ptr<CallLog> log_;
  int                      started_ = 0;
};

struct ServiceUnderTest {
  std::shared_ptr<CallLog>                   log    = std::make_shared<CallLog>();
  FakeSegmentationClient*                    client = nullptr;
  std::unique_ptr<AiMaskSegmentationService> service;

  explicit ServiceUnderTest(std::shared_ptr<SidecarMemory> memory = {}) {
    auto fake                           = std::make_unique<FakeSegmentationClient>(log);
    client                              = fake.get();
    // The lease deleter writes into the same log, so the test sees when the lease is released.
    auto                  log_for_lease = log;
    std::shared_ptr<void> lease(new int(0), [log_for_lease](int* token) {
      delete token;
      log_for_lease->push_back("lease released");
    });
    service = std::make_unique<AiMaskSegmentationService>(
        std::move(lease), std::move(fake), AiMaskSegmentationTimeouts{}, std::move(memory));
  }
};

auto Image(uint32_t width) -> SegmentationRgb8Image {
  SegmentationRgb8Image image;
  image.width  = width;
  image.height = 4;
  image.pixels.assign(static_cast<size_t>(width) * 4 * 3, 0);
  return image;
}

class SidecarClaims : public ::testing::Test {
 protected:
  static constexpr uint64_t      MiB = 1ULL << 20;
  vulkan::RenderMemoryBudget     limits;
  vulkan::RenderMemoryManager    manager{vulkan::RenderMemoryManager::CreateHost(), limits};
  std::shared_ptr<SidecarMemory> process = std::make_shared<SidecarMemory>(
      [&](const std::string& device) -> vulkan::RenderMemoryManager& {
        if (device != "directml:0") throw std::runtime_error("unknown adapter");
        return manager;
      });
  ServiceUnderTest tool{process};
  void             SetUp() override {
    limits.heaps[0] = {.size = 8192 * MiB, .budget = 8192 * MiB, .usage = 0};
    limits.host     = {.physical = 16384 * MiB, .available = 8192 * MiB};
    ASSERT_TRUE(tool.service->LoadModels("models").ok);
    ASSERT_TRUE(tool.service->StartImage({4, 4, std::vector<uint8_t>(48)}).status.ok);
  }
  auto Usage() { return manager.InspectDeviceLocal(); }
};

TEST_F(SidecarClaims, SubjectThenPeopleChargesOnlyNewModels) {
  auto&      service = *tool.service;
  const auto run     = [&](SegmentationTask task) { return service.RunTask(task, {}).status.ok; };
  ASSERT_TRUE(run(SegmentationTask::kSubject));
  EXPECT_EQ(Usage().external, 400 * MiB);
  ASSERT_TRUE(run(SegmentationTask::kPeople));
  EXPECT_EQ(Usage().external, 704 * MiB);
  ASSERT_TRUE(run(SegmentationTask::kPeople));
  EXPECT_EQ(Usage().external, 704 * MiB);
  ASSERT_TRUE(run(SegmentationTask::kSky));
  EXPECT_EQ(Usage().external, 800 * MiB);
  ASSERT_TRUE(service.Decode({}).status.ok);
  EXPECT_EQ(Usage().external, 1344 * MiB);
  EXPECT_EQ(Usage().pending, 0u);
  const auto host = Usage().held_host;
  ASSERT_TRUE(service.EndImage().ok);
  EXPECT_LT(Usage().held_host, host);
  EXPECT_EQ(Usage().external, 1344 * MiB);
  ASSERT_TRUE(service.Close().ok);
  EXPECT_EQ(Usage().external, 0u);
  EXPECT_EQ(Usage().held_host, 0u);
}

TEST_F(SidecarClaims, PortraitTasksChargeOneRole) {
  using enum SegmentationTask;
  using namespace std::chrono_literals;
  auto&      service  = *tool.service;
  auto&      client   = *tool.client;
  const auto original = Usage().held_host;
  EXPECT_FALSE(service.RunTask(kSkin, {}).status.ok);
  EXPECT_TRUE(client.timeouts_.empty());
  EXPECT_EQ(Usage().held_host, original);
  EXPECT_EQ(Usage().external, 0u);
  ASSERT_TRUE(service.EndImage().ok);
  client.status_.model_set_id = "alcedo-ai-mask-v2";
  ASSERT_TRUE(service.LoadModels("v2").ok);
  ASSERT_TRUE(service.StartImage(Image(4)).status.ok);
  const auto image = original + 1572864;
  EXPECT_EQ(Usage().held_host, image);

  auto other = manager.ReserveLocal("Export", 7488 * MiB);
  EXPECT_FALSE(service.RunTask(kSkin, {}).status.ok);
  EXPECT_TRUE(client.timeouts_.empty());
  EXPECT_EQ(Usage().pending, 7488 * MiB);
  other           = {};

  bool cold       = true;
  client.on_task_ = [&] {
    const auto usage = Usage();
    EXPECT_EQ(usage.external, cold ? 0u : 128 * MiB);
    EXPECT_EQ(usage.pending, (cold ? 256 : 128) * MiB);
    EXPECT_EQ(usage.pending_host, (cold ? 768 : 128) * MiB);
  };
  client.fail_model_calls_ = true;
  EXPECT_FALSE(service.RunTask(kSkin, {}).status.ok);
  EXPECT_EQ(Usage().pending, 0u);
  EXPECT_EQ(Usage().external, 0u);
  EXPECT_EQ(Usage().held_host, image);
  client.status_.models.push_back({"selfie_multiclass", "directml:0"});
  EXPECT_FALSE(service.RunTask(kSkin, {}).status.ok);
  EXPECT_EQ(Usage().external, 128 * MiB);
  EXPECT_EQ(Usage().held_host, image + 640 * MiB);
  cold                     = false;
  client.fail_model_calls_ = false;
  for (auto task : {kSkin, kFaceSkin, kBodySkin, kHair, kClothes}) {
    ASSERT_TRUE(service.RunTask(task, {}).status.ok);
    EXPECT_EQ(Usage().external, 128 * MiB);
    EXPECT_EQ(Usage().held_host, image + 640 * MiB);
    EXPECT_EQ(Usage().pending, 0u);
    EXPECT_EQ(Usage().pending_host, 0u);
  }
  EXPECT_EQ(client.timeouts_,
            (std::vector<std::chrono::milliseconds>{150s, 150s, 150s, 30s, 30s, 30s, 30s}));
  client.on_task_ = {};
  ASSERT_TRUE(service.RunTask(kSubject, {}).status.ok);
  EXPECT_EQ(client.timeouts_.back(), 150s);
  EXPECT_EQ(Usage().external, 528 * MiB);
  ASSERT_TRUE(service.Close().ok);
  EXPECT_EQ(Usage().held_host, 0u);
  EXPECT_EQ(Usage().external, 0u);
}

TEST_F(SidecarClaims, PortraitCacheChargesOneTensorPerKeyUntilUnload) {
  auto& service = *tool.service;
  ASSERT_TRUE(service.EndImage().ok);
  auto& status        = tool.client->status_;
  status.model_set_id = "alcedo-ai-mask-v2";
  ASSERT_TRUE(service.LoadModels("v2").ok);
  const auto per_key = 144 * MiB + 1572864;
  for (unsigned i = 1; i <= 5; ++i) {
    status.cached_image_count = i < 4 ? i : 4;
    ASSERT_TRUE(service.StartImage(Image(8), std::to_string(i)).status.ok);
    ASSERT_TRUE(service.RunTask(SegmentationTask::kClothes, {}).status.ok);
    ASSERT_TRUE(service.EndImage().ok);
    EXPECT_EQ(Usage().held_host, 640 * MiB + per_key * status.cached_image_count);
  }
  tool.client->cached_key_ = "5";
  ASSERT_TRUE(service.StartCachedImage("5").status.ok);
  EXPECT_EQ(Usage().held_host, 640 * MiB + 4 * per_key);
  ASSERT_TRUE(service.Close().ok);
  EXPECT_EQ(Usage().held_host, 0u);
}

TEST_F(SidecarClaims, CoreMlPortraitUsesOnlyTheUnifiedAdapter) {
  auto memory =
      std::make_shared<SidecarMemory>([&](const std::string& name) -> SidecarMemory::Manager& {
        EXPECT_EQ(name, "Apple unified memory");
        return manager;
      });
  ServiceUnderTest apple(memory);
  auto&            status = apple.client->status_;
  status.model_set_id     = "alcedo-ai-mask-v2";
  status.backend          = "coreml-native";
  status.device           = "coreml-native:all";
  status.models.push_back({"decoder", "coreml-native:cpuonly"});
  EXPECT_FALSE(apple.service->LoadModels("v2").ok);
  limits.unified = true;
  status.models.push_back({"selfie_multiclass", "directml:0"});
  EXPECT_FALSE(apple.service->LoadModels("v2").ok);
  status.models.pop_back();
  ASSERT_TRUE(apple.service->LoadModels("v2").ok);
  ASSERT_TRUE(apple.service->StartImage(Image(4)).status.ok);
  const auto before = Usage().held_host;
  ASSERT_TRUE(apple.service->RunTask(SegmentationTask::kFaceSkin, {}).status.ok);
  EXPECT_EQ(Usage().external, 256 * MiB);
  EXPECT_EQ(Usage().held_host, before + 256 * MiB);
  ASSERT_TRUE(apple.service->Close().ok);
  EXPECT_EQ(Usage().external, 0u);
}

TEST_F(SidecarClaims, InvalidTaskOrPersonIndexCannotDispatch) {
  using enum SegmentationTask;
  for (auto task : {kSkin, kFaceSkin, kBodySkin, kHair, kClothes}) {
    const auto rejected = tool.service->RunTask(task, 0u);
    EXPECT_FALSE(rejected.status.ok);
    EXPECT_NE(rejected.status.error.find("person index"), std::string::npos);
  }
  EXPECT_FALSE(tool.service->RunTask(static_cast<SegmentationTask>(255), {}).status.ok);
  EXPECT_FALSE(tool.service->RunTask(kPerson, {}).status.ok);
  EXPECT_TRUE(tool.client->timeouts_.empty());
  EXPECT_EQ(Usage().external, 0u);
  EXPECT_EQ(Usage().pending, 0u);
  ASSERT_TRUE(tool.service->RunTask(kSubject, {}).status.ok);
}

TEST_F(SidecarClaims, UnifiedMaskResidencyChargesHostMemoryOnce) {
  limits.unified     = true;
  const auto initial = Usage().held_host;
  ASSERT_TRUE(tool.service->RunTask(SegmentationTask::kSubject, {}).status.ok);
  EXPECT_EQ(Usage().external, 608 * MiB);
  EXPECT_EQ(Usage().held_host, initial + 608 * MiB);
  ASSERT_TRUE(tool.service->RunTask(SegmentationTask::kPeople, {}).status.ok);
  EXPECT_EQ(Usage().external, 1056 * MiB);
  EXPECT_EQ(Usage().held_host, initial + 1056 * MiB);
  ASSERT_TRUE(tool.service->Close().ok);
  EXPECT_EQ(Usage().held_host, 0u);
}

TEST_F(SidecarClaims, NewImageReservesScratchEvenWithSubjectResident) {
  auto& service = *tool.service;
  ASSERT_TRUE(service.RunTask(SegmentationTask::kSubject, {}).status.ok);
  tool.client->status_.cached_image_count = 1;
  ASSERT_TRUE(service.StartImage(Image(8), "next").status.ok);
  auto job = manager.ReserveLocal("Export", 6700 * MiB);
  EXPECT_FALSE(service.RunTask(SegmentationTask::kSubject, {}).status.ok);
  EXPECT_EQ(Usage().external, 400 * MiB);
  EXPECT_TRUE(service.HasSession());
  job = {};
  EXPECT_TRUE(service.RunTask(SegmentationTask::kSubject, {}).status.ok);
  const auto cached = Usage().held_host;
  ASSERT_TRUE(service.EndImage().ok);
  EXPECT_EQ(Usage().held_host, cached);
  ASSERT_TRUE(service.StartImage(Image(8), "next").status.ok);
  EXPECT_EQ(Usage().held_host, cached);
  ASSERT_TRUE(service.Close().ok);
  EXPECT_EQ(Usage().held_host, 0u);
}

TEST_F(SidecarClaims, FailedLoadKeepsOnlyReportedRolesUntilConfirmedProcessExit) {
  tool.client->fail_model_calls_ = true;
  tool.client->status_.models.push_back({"encoder", "directml:0"});
  EXPECT_FALSE(tool.service->RunTask(SegmentationTask::kPeople, {}).status.ok);
  EXPECT_EQ(Usage().external, 240 * MiB);
  EXPECT_EQ(Usage().pending, 0u);
  EXPECT_TRUE(tool.service->HasSession());
  tool.client->fail_unload_ = true;
  EXPECT_FALSE(tool.service->Close().ok);
  EXPECT_EQ(Usage().external, 240 * MiB);
  process.reset();
  EXPECT_EQ(Usage().external, 0u);
  EXPECT_EQ(Usage().held_host, 0u);
}

TEST_F(SidecarClaims, LostStatusKeepsThePossibleLoadAndScratchUntilUnload) {
  tool.client->fail_model_calls_ = true;
  tool.client->status_.status    = Failed("status unavailable");
  EXPECT_FALSE(tool.service->Decode({}).status.ok);
  EXPECT_EQ(Usage().external, 784 * MiB);
  EXPECT_EQ(Usage().pending, 832 * MiB);
  EXPECT_TRUE(tool.service->HasSession());
  const auto before = tool.client->timeouts_.size();
  EXPECT_FALSE(tool.service->Decode({}).status.ok);
  EXPECT_EQ(tool.client->timeouts_.size(), before);
  ASSERT_TRUE(tool.service->Close().ok);
  EXPECT_EQ(Usage().external, 0u);
  EXPECT_EQ(Usage().pending, 0u);
  EXPECT_EQ(Usage().held_host, 0u);
}

TEST_F(SidecarClaims, AdmissionFailureKeepsTheSessionAndDoesNotDispatch) {
  auto       busy   = manager.ReserveLocal("Export", 7000 * MiB);
  const auto calls  = tool.log->size();
  const auto result = tool.service->RunTask(SegmentationTask::kSubject, {});
  EXPECT_FALSE(result.status.ok);
  EXPECT_NE(result.status.error.find("Export"), std::string::npos);
  EXPECT_EQ(tool.log->size(), calls);
  EXPECT_EQ(Usage().pending, 7000 * MiB);
  busy = {};
  EXPECT_TRUE(tool.service->RunTask(SegmentationTask::kSubject, {}).status.ok);
  EXPECT_EQ(Usage().external, 400 * MiB);
}

TEST_F(SidecarClaims, SemanticSessionGrowsOnceAndReturnsAfterIdleUnload) {
  AiSidecarRuntimeModelInfo model{
      .profile_id = "mobileclip2-s2-en", .image_size = 256, .provider = "directml:0"};
  AiSidecarRuntimeRemoteStatus idle{.encoders = {{"image", false}}};
  {
    auto use = process->Semantic(model, 1, false);
    EXPECT_EQ(Usage().external, 368 * MiB);
  }
  {
    auto use = process->Semantic(model, 64, false);
    EXPECT_EQ(Usage().external, 3392 * MiB);
  }
  {
    auto use = process->Semantic(model, 1, false);
    EXPECT_EQ(Usage().external, 3392 * MiB);
  }
  ASSERT_FALSE(process->ReadStatus(idle, [] { return false; }));
  EXPECT_EQ(Usage().external, 3392 * MiB);
  ASSERT_TRUE(process->ReadStatus(idle, [] { return true; }));
  EXPECT_EQ(Usage().external, 0u);
  model.provider = "directml:7";
  EXPECT_THROW((void)process->Semantic(model, 1, false), std::runtime_error);
  model.provider = "directml:0";
  EXPECT_THROW((void)process->Semantic(model, 65, false), std::runtime_error);
  EXPECT_EQ(Usage().external, 0u);
}

TEST_F(SidecarClaims, UnifiedSemanticEncoderChargesItsSharedHeapOnce) {
  limits.unified                   = true;
  const auto                before = Usage().held_host;
  AiSidecarRuntimeModelInfo model{
      .profile_id = "siglip2-b32-256-multilingual", .image_size = 256, .provider = "directml:0"};
  {
    auto use = process->Semantic(model, 32, false);
  }
  EXPECT_EQ(Usage().external, 1152 * MiB);
  EXPECT_EQ(Usage().held_host, before + 1152 * MiB);
  AiSidecarRuntimeRemoteStatus idle{.encoders = {{"image", false}}};
  ASSERT_TRUE(process->ReadStatus(idle, [] { return true; }));
  EXPECT_EQ(Usage().held_host, before);
}

TEST_F(SidecarClaims, MultimodalTextChecksTheWholeBatchBeforeLoading) {
  AiSidecarRuntimeModelInfo model{
      .profile_id = "jina-clip-v2-int8-multilingual", .image_size = 512, .provider = "directml:0"};
  EXPECT_THROW((void)process->Semantic(model, 64, true), std::runtime_error);
  EXPECT_EQ(Usage().external, 0u);
  {
    auto use = process->Semantic(model, 8, true);
  }
  EXPECT_EQ(Usage().external, 4992 * MiB);
  {
    auto use = process->Semantic(model, 4, false);
  }
  EXPECT_EQ(Usage().external, 4992 * MiB);
}

TEST_F(SidecarClaims, ColdModelShortageDoesNotReportItsOwnWorkspaceAsBusy) {
  limits.heaps[0].size   = 1400 * MiB;
  limits.heaps[0].budget = 1400 * MiB;
  const auto result      = tool.service->RunTask(SegmentationTask::kSubject, {});
  EXPECT_FALSE(result.status.ok);
  EXPECT_NE(result.status.error.find("DeviceLimit"), std::string::npos);
  EXPECT_EQ(Usage().external, 0u);
  EXPECT_EQ(Usage().pending, 0u);
}

TEST(AiMaskSegmentationServiceTest, StartImageEndsPreviousSession) {
  ServiceUnderTest under_test;
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);
  ASSERT_TRUE(under_test.service->StartImage(Image(16)).status.ok);

  EXPECT_EQ(*under_test.log, (CallLog{"start s1 8 96", "end s1", "start s2 16 192"}));
  EXPECT_TRUE(under_test.service->HasSession());
}

TEST(AiMaskSegmentationServiceTest, StartImageReportsEndFailureWithoutStarting) {
  ServiceUnderTest under_test;
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);
  under_test.client->fail_end_ = true;

  const auto result            = under_test.service->StartImage(Image(16));

  EXPECT_FALSE(result.status.ok);
  EXPECT_EQ(result.status.error, "transport closed");
  EXPECT_EQ(*under_test.log, (CallLog{"start s1 8 96", "end s1"}));
  EXPECT_TRUE(under_test.service->HasSession());
}

TEST(AiMaskSegmentationServiceTest, FailedStartKeepsNoSession) {
  ServiceUnderTest under_test;
  under_test.client->fail_start_ = true;

  EXPECT_FALSE(under_test.service->StartImage(Image(8)).status.ok);
  EXPECT_FALSE(under_test.service->HasSession());
  EXPECT_TRUE(under_test.service->EndImage().ok);
  EXPECT_EQ(*under_test.log, (CallLog{"start s1 8 96"}));
}

TEST(AiMaskSegmentationServiceTest, DecodeWithoutSessionFailsWithoutCall) {
  ServiceUnderTest   under_test;
  SegmentationPrompt prompt;
  prompt.points.push_back({.x = 0.5F, .y = 0.5F, .label = SegmentationPointLabel::kAdd});

  const auto result = under_test.service->Decode(prompt);

  EXPECT_FALSE(result.status.ok);
  EXPECT_TRUE(under_test.log->empty());
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);
  EXPECT_TRUE(under_test.service->Decode(prompt).status.ok);
  EXPECT_EQ(under_test.log->back(), "decode s1 1");
}

TEST(AiMaskSegmentationServiceTest, CloseEndsSessionUnloadsAndReleasesLease) {
  ServiceUnderTest under_test;
  ASSERT_TRUE(under_test.service->LoadModels("models", "directml").ok);
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);

  EXPECT_TRUE(under_test.service->Close().ok);
  EXPECT_EQ(*under_test.log, (CallLog{"load models directml", "start s1 8 96", "end s1", "unload",
                                      "lease released"}));
  EXPECT_TRUE(under_test.service->IsClosed());

  EXPECT_TRUE(under_test.service->Close().ok);
  EXPECT_FALSE(under_test.service->StartImage(Image(8)).status.ok);
  EXPECT_EQ(under_test.log->size(), 5U);
}

TEST(AiMaskSegmentationServiceTest, StatusReadsSidecarUntilClosed) {
  ServiceUnderTest under_test;
  EXPECT_TRUE(under_test.service->Status().status.ok);
  EXPECT_EQ(*under_test.log, (CallLog{"status"}));

  ASSERT_TRUE(under_test.service->Close().ok);
  const auto closed = under_test.service->Status();

  EXPECT_FALSE(closed.status.ok);
  EXPECT_EQ(closed.status.error, "the AI Mask segmentation service is closed");
  EXPECT_EQ(under_test.log->back(), "lease released");
}

TEST(AiMaskSegmentationServiceTest, DestructorClosesService) {
  ServiceUnderTest under_test;
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);

  under_test.client = nullptr;
  under_test.service.reset();

  EXPECT_EQ(*under_test.log, (CallLog{"start s1 8 96", "end s1", "unload", "lease released"}));
}

TEST(AiMaskSegmentationServiceTest, StartImageSendsImageKey) {
  ServiceUnderTest under_test;

  const auto       result = under_test.service->StartImage(Image(8), "photo-a");

  ASSERT_TRUE(result.status.ok);
  EXPECT_FALSE(result.from_cache);
  EXPECT_EQ(*under_test.log, (CallLog{"start s1 8 96 photo-a"}));
}

TEST(AiMaskSegmentationServiceTest, StartCachedImageEndsPreviousSessionAndSendsKeyOnly) {
  ServiceUnderTest under_test;
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);

  const auto result = under_test.service->StartCachedImage("cached");

  ASSERT_TRUE(result.status.ok);
  EXPECT_TRUE(result.from_cache);
  EXPECT_TRUE(under_test.service->HasSession());
  EXPECT_EQ(*under_test.log, (CallLog{"start s1 8 96", "end s1", "start s2 0 0 cached"}));
  ASSERT_TRUE(under_test.service->Decode(SegmentationPrompt{}).status.ok);
  EXPECT_EQ(under_test.log->back(), "decode s2 0");
}

TEST(AiMaskSegmentationServiceTest, StartResultsCarryTheSessionImageSize) {
  ServiceUnderTest under_test;

  const auto       with_pixels = under_test.service->StartImage(Image(8), "photo-a");
  const auto       key_only    = under_test.service->StartCachedImage("cached");

  ASSERT_TRUE(with_pixels.status.ok);
  EXPECT_EQ(with_pixels.image_width, 8U);
  EXPECT_EQ(with_pixels.image_height, 4U);
  ASSERT_TRUE(key_only.status.ok);
  EXPECT_EQ(key_only.image_width, 4096U);
  EXPECT_EQ(key_only.image_height, 2731U);
}

TEST(AiMaskSegmentationServiceTest, StartCachedImageMissKeepsNoSession) {
  ServiceUnderTest under_test;

  const auto       miss = under_test.service->StartCachedImage("photo-b");

  EXPECT_FALSE(miss.status.ok);
  EXPECT_TRUE(miss.image_not_cached);
  EXPECT_FALSE(under_test.service->HasSession());
  // The caller renders the image and starts again with the pixels and the same key.
  ASSERT_TRUE(under_test.service->StartImage(Image(8), "photo-b").status.ok);
  EXPECT_EQ(*under_test.log, (CallLog{"start s1 0 0 photo-b", "start s2 8 96 photo-b"}));
  EXPECT_TRUE(under_test.service->HasSession());
}

TEST(AiMaskSegmentationServiceTest, StartCachedImageWithEmptyKeyFailsWithoutCall) {
  ServiceUnderTest under_test;

  EXPECT_FALSE(under_test.service->StartCachedImage("").status.ok);
  EXPECT_TRUE(under_test.log->empty());
}

TEST(AiMaskSegmentationServiceTest, RunTaskWithoutSessionFailsWithoutCall) {
  ServiceUnderTest under_test;

  const auto       result = under_test.service->RunTask(SegmentationTask::kSky, std::nullopt);

  EXPECT_FALSE(result.status.ok);
  EXPECT_FALSE(result.found);
  EXPECT_TRUE(under_test.log->empty());
  ASSERT_TRUE(under_test.service->Close().ok);
  EXPECT_FALSE(under_test.service->RunTask(SegmentationTask::kSky, std::nullopt).status.ok);
}

TEST(AiMaskSegmentationServiceTest, RunTaskUsesCurrentSession) {
  ServiceUnderTest under_test;
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);
  ASSERT_TRUE(under_test.service->StartImage(Image(16)).status.ok);

  EXPECT_TRUE(under_test.service->RunTask(SegmentationTask::kPerson, 2U).found);
  EXPECT_TRUE(under_test.service->RunTask(SegmentationTask::kSubject, std::nullopt).status.ok);

  EXPECT_EQ(*under_test.log, (CallLog{"start s1 8 96", "end s1", "start s2 16 192",
                                      "task s2 5 person 2", "task s2 1"}));
}

// Issue #1647: the sidecar loads each model at the first call that needs it and encodes the image
// at the first call that needs the embedding, so those calls get the load and start budgets.
TEST(AiMaskSegmentationServiceTest, FirstCallOfEachModelHasTheLoadBudget) {
  using std::chrono::milliseconds;
  ServiceUnderTest under_test;
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);
  auto& service = *under_test.service;
  ASSERT_TRUE(service.RunTask(SegmentationTask::kSubject, std::nullopt).status.ok);
  ASSERT_TRUE(service.RunTask(SegmentationTask::kBackground, std::nullopt).status.ok);
  ASSERT_TRUE(service.Decode(SegmentationPrompt{}).status.ok);
  ASSERT_TRUE(service.Decode(SegmentationPrompt{}).status.ok);
  ASSERT_TRUE(service.RunTask(SegmentationTask::kSky, std::nullopt).status.ok);
  ASSERT_TRUE(service.RunTask(SegmentationTask::kPeople, std::nullopt).status.ok);
  ASSERT_TRUE(service.RunTask(SegmentationTask::kPerson, 0U).status.ok);
  // A new image keeps the loaded models and needs its own embedding.
  ASSERT_TRUE(service.StartImage(Image(16)).status.ok);
  ASSERT_TRUE(service.RunTask(SegmentationTask::kSky, std::nullopt).status.ok);
  ASSERT_TRUE(service.Decode(SegmentationPrompt{}).status.ok);

  EXPECT_EQ(under_test.client->timeouts_,
            (std::vector<milliseconds>{
                milliseconds{150000},  // Subject: loads S3OD
                milliseconds{30000},   // Background: S3OD is loaded
                milliseconds{160000},  // decode: loads the encoder and decoder, encodes
                milliseconds{10000},   // decode
                milliseconds{150000},  // Sky: loads the sky head; the image is encoded
                milliseconds{150000},  // People: loads the people head
                milliseconds{30000},   // Person
                milliseconds{60000},   // Sky on the new image: encodes
                milliseconds{10000},   // decode on the new image
            }));
}

TEST(AiMaskSegmentationServiceTest, FailedCallKeepsTheLoadBudgetForTheNextCall) {
  using std::chrono::milliseconds;
  ServiceUnderTest under_test;
  ASSERT_TRUE(under_test.service->StartImage(Image(8)).status.ok);
  under_test.client->fail_model_calls_ = true;
  EXPECT_FALSE(under_test.service->RunTask(SegmentationTask::kSubject, std::nullopt).status.ok);
  EXPECT_FALSE(under_test.service->Decode(SegmentationPrompt{}).status.ok);
  under_test.client->fail_model_calls_ = false;
  EXPECT_TRUE(under_test.service->RunTask(SegmentationTask::kSubject, std::nullopt).status.ok);
  EXPECT_TRUE(under_test.service->Decode(SegmentationPrompt{}).status.ok);

  EXPECT_EQ(under_test.client->timeouts_,
            (std::vector<milliseconds>{milliseconds{150000}, milliseconds{160000},
                                       milliseconds{150000}, milliseconds{160000}}));
}

}  // namespace
}  // namespace altraw
