//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// The memory free of VulkanBackend after the queued work of every render thread (#1397).
// MoltenVK names each device-address buffer of the device in each dispatch that uses device
// addresses, in Metal command buffers that do not retain them: memory that one backend freed
// after its own batches stopped a running command buffer of another backend (InvalidResource,
// VK_ERROR_DEVICE_LOST). Each test runs with the validation layer.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>

#include "edit/runtime/vulkan/vulkan_kernel_dispatch.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan/vulkan_test_fill_kernels.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {

using vulkan_workspace_test::VulkanWorkspaceFixture;
namespace fill = vulkan::test_fill_kernels;

/// Sets `FreesMemoryAfterQueuedWork` for the scope and sets the earlier value again after it.
class FreeAfterQueuedWorkScope {
 public:
  explicit FreeAfterQueuedWorkScope(bool on)
      : context_(vulkan::VulkanContext::Instance()),
        earlier_(context_.FreesMemoryAfterQueuedWork()) {
    context_.SetFreesMemoryAfterQueuedWork(on);
  }
  ~FreeAfterQueuedWorkScope() { context_.SetFreesMemoryAfterQueuedWork(earlier_); }
  FreeAfterQueuedWorkScope(const FreeAfterQueuedWorkScope&)                    = delete;
  auto operator=(const FreeAfterQueuedWorkScope&) -> FreeAfterQueuedWorkScope& = delete;

 private:
  vulkan::VulkanContext& context_;
  bool                   earlier_;
};

/// A timeline semaphore of the pipeline device that the host signals.
class HostSemaphore {
 public:
  HostSemaphore() : context_(vulkan::VulkanContext::Instance()) {
    VkSemaphoreTypeCreateInfo type{};
    type.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    info.pNext = &type;
    EXPECT_EQ(Functions().vkCreateSemaphore(Device(), &info, nullptr, &semaphore_), VK_SUCCESS);
  }
  ~HostSemaphore() {
    // A submission that waits for the semaphore must not stay: the device waits for it at the end.
    Open();
    (void)Functions().vkDeviceWaitIdle(Device());
    Functions().vkDestroySemaphore(Device(), semaphore_, nullptr);
  }
  HostSemaphore(const HostSemaphore&)                    = delete;
  auto operator=(const HostSemaphore&) -> HostSemaphore& = delete;

  /// Submits a batch without commands that waits for the semaphore.
  void SubmitWait() {
    VkSemaphoreSubmitInfo wait{};
    wait.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    wait.semaphore = semaphore_;
    wait.value     = 1;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 submit{};
    submit.sType                    = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.waitSemaphoreInfoCount   = 1;
    submit.pWaitSemaphoreInfos      = &wait;
    context_.SubmitToPipelineQueue(submit, VK_NULL_HANDLE);
  }

  void Open() {
    if (open_) {
      return;
    }
    VkSemaphoreSignalInfo signal{};
    signal.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
    signal.semaphore = semaphore_;
    signal.value     = 1;
    EXPECT_EQ(Functions().vkSignalSemaphore(Device(), &signal), VK_SUCCESS);
    open_ = true;
  }

  /// Signals the semaphore and waits until the pipeline device is idle.
  void OpenAndWaitIdle() {
    Open();
    EXPECT_EQ(Functions().vkDeviceWaitIdle(Device()), VK_SUCCESS);
  }

 private:
  [[nodiscard]] auto Functions() const -> const VolkDeviceTable& {
    return context_.PipelineDeviceFunctions();
  }
  [[nodiscard]] auto Device() const -> VkDevice { return context_.PipelineQueue().device; }

  vulkan::VulkanContext& context_;
  VkSemaphore            semaphore_ = VK_NULL_HANDLE;
  bool                   open_      = false;
};

TEST_F(VulkanWorkspaceFixture, DeferredFreeCannotFundANewBlock) {
  auto&                    context = vulkan::VulkanContext::Instance();
  auto&                    manager = context.RenderMemory();
  FreeAfterQueuedWorkScope delay(true);
  VulkanBackend            backend;
  backend.SetManagedAllocations(true);
  constexpr std::uint64_t bytes  = 64ull << 20;
  const auto              before = manager.InspectDeviceLocal();
  {
    vulkan::VulkanBlockRequest frame("Export");
    vulkan::VulkanBlockRequest::ReserveFrame(bytes, 0, 0);
    auto       buffer = backend.CreateBuffer(bytes);
    const auto live   = manager.InspectDeviceLocal();
    ASSERT_EQ(live.committed, before.committed + bytes);
    ASSERT_EQ(live.pending, before.pending);
    HostSemaphore semaphore;
    semaphore.SubmitWait();
    buffer.Reset();
    ASSERT_EQ(context.MemoryWaitingForQueuedWork(), 1u);
    EXPECT_EQ(manager.InspectDeviceLocal().committed, live.committed);
    ASSERT_EQ(backend.AllocationTotals().live_bytes, 0u);
    // Charge the rest to another client, leaving half a plane available for the frame.
    const auto limits = manager.InspectDeviceLocal();
    const auto room =
        limits.unified ? std::min(limits.headroom, limits.host_headroom) : limits.headroom;
    ASSERT_TRUE(room && *room > bytes);
    auto       preview = manager.ReserveLocal("Preview", *room - bytes / 2);
    const auto check   = [&] {
      vulkan::VulkanBlockRequest::RecheckFrame("Export / Display", bytes, 0, 0);
    };
    try {
      check();
      FAIL() << "An unfinished submission still owns this allocation";
    } catch (const std::runtime_error& e) {
      const std::string diagnostic = e.what();
      EXPECT_NE(diagnostic.find("Export / Display"), std::string::npos) << diagnostic;
      EXPECT_NE(diagnostic.find("Busy with Preview"), std::string::npos) << diagnostic;
      EXPECT_NE(diagnostic.find("deficit"), std::string::npos);
    }
    EXPECT_EQ(context.MemoryWaitingForQueuedWork(), 1u);
    EXPECT_EQ(manager.InspectDeviceLocal().committed, live.committed);
    EXPECT_EQ(backend.MallocCount(), 1u);
    semaphore.OpenAndWaitIdle();
    preview = {};
    ASSERT_NO_THROW(check());
    EXPECT_EQ(context.MemoryWaitingForQueuedWork(), 0u);
    const auto released = manager.InspectDeviceLocal();
    EXPECT_EQ(released.committed, before.committed);
    EXPECT_EQ(released.pending, before.pending + bytes);
    auto next = backend.CreateBuffer(bytes);
    EXPECT_EQ(manager.InspectDeviceLocal().pending, before.pending);
    EXPECT_EQ(backend.MallocCount(), 2u);
  }
  const auto after = manager.InspectDeviceLocal();
  EXPECT_EQ(after.committed, before.committed);
  EXPECT_EQ(after.pending, before.pending);
  EXPECT_EQ(after.pending_host, before.pending_host);
}

TEST_F(VulkanWorkspaceFixture, FreedMemoryStaysUntilEachEarlierSubmissionOfTheQueueIsComplete) {
  auto&                    context = vulkan::VulkanContext::Instance();
  FreeAfterQueuedWorkScope free_after(true);
  HostSemaphore            semaphore;
  semaphore.SubmitWait();
  ASSERT_EQ(context.MemoryWaitingForQueuedWork(), 0U);

  // A backend without a batch of its own frees at once by its rule; the context keeps the memory
  // for the submission of another owner.
  VulkanBackend backend;
  auto          buffer = backend.CreateBuffer(std::size_t{1} << 20);
  buffer.Reset();
  EXPECT_EQ(context.MemoryWaitingForQueuedWork(), 1U);
  context.FreeCompletedMemory();
  EXPECT_EQ(context.MemoryWaitingForQueuedWork(), 1U);

  semaphore.OpenAndWaitIdle();
  context.FreeCompletedMemory();
  EXPECT_EQ(context.MemoryWaitingForQueuedWork(), 0U);
}

TEST_F(VulkanWorkspaceFixture, FreedMemoryGoesAtOnceWhenTheDriverNeedsNoWait) {
  auto&                    context = vulkan::VulkanContext::Instance();
  FreeAfterQueuedWorkScope free_after(false);
  HostSemaphore            semaphore;
  semaphore.SubmitWait();

  VulkanBackend backend;
  auto          buffer = backend.CreateBuffer(std::size_t{1} << 20);
  buffer.Reset();
  EXPECT_EQ(context.MemoryWaitingForQueuedWork(), 0U);
  semaphore.OpenAndWaitIdle();
}

// The case of #1397: a dispatch with device addresses is in flight on one backend while another
// backend frees memory of its own (a 45 MP plane has memory of its own; 256 MiB is above half of
// the 256 MiB VMA block). Without the wait, MoltenVK loses the device in the Wait.
TEST_F(VulkanWorkspaceFixture, MemoryThatAnotherBackendFreesStaysUntilARunningDispatchCompletes) {
  constexpr std::uint32_t kCount           = 65535U * fill::kFillBufferGroupSize;
  constexpr std::size_t   kOwnMemoryBytes  = std::size_t{256} << 20;
  constexpr int           kDispatches      = 32;
  VulkanRenderDevice      running;
  auto&                   backend          = running.Workspace().Device();
  auto&                   command_context  = running.CommandContext();
  VulkanBackend           other;
  auto                    target = backend.CreateBuffer(std::size_t{kCount} * sizeof(std::uint32_t));

  for (std::uint32_t round = 0; round < 3; ++round) {
    auto freed = other.CreateBuffer(kOwnMemoryBytes);
    for (int i = 0; i < kDispatches; ++i) {
      fill::FillBufferPushConstants push;
      push.output = target.DeviceAddress();
      push.count  = kCount;
      push.value  = round * 100U + static_cast<std::uint32_t>(i);
      RecordKernelDispatch(backend, command_context, fill::FillBufferDescriptor(), {},
                           PushConstantBytes(push),
                           WorkgroupsCovering(kCount, 1, fill::kFillBufferGroupSize, 1));
    }
    backend.Submit(command_context);
    freed.Reset();
    ASSERT_NO_THROW(backend.Wait(command_context)) << "round " << round;

    std::array<std::uint32_t, 4> head{};
    backend.DownloadBufferRange(target, 0, std::as_writable_bytes(std::span(head)),
                                command_context);
    const std::uint32_t last = round * 100U + kDispatches - 1;
    for (const std::uint32_t value : head) {
      EXPECT_EQ(value, last) << "round " << round;
    }
  }
}

}  // namespace
}  // namespace altraw
