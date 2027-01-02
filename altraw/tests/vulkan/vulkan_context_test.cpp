//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// VulkanContext on the GPUs of the local computer. Each test creates the context with the
// validation layer (when it is installed) and checks that the layer reports no error.

#include "vulkan/vulkan_context.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vulkan/macos_host_memory.hpp"
#include "vulkan/render_memory_manager.hpp"
#include "vulkan/vulkan_device_capabilities.hpp"
#include "vulkan/vulkan_requirements.hpp"
#include "vulkan/vulkan_shared_frame_image.hpp"

#if defined(__APPLE__)
#include <dlfcn.h>

#include <alcedo/metal/Metal.hpp>
#endif

namespace altraw::vulkan {
namespace {

// One physical device as a separate instance of the test sees it.
struct LocalDevice {
  std::string             name;
  VkPhysicalDeviceType    type = VK_PHYSICAL_DEVICE_TYPE_OTHER;
  /// The first family with graphics, compute, and timestamps, and its queue count.
  std::optional<uint32_t> pipeline_family;
  uint32_t                pipeline_family_queue_count = 0;
};

// Lists the physical devices through an instance of the test. The test has its own volk copy:
// the context can be a DLL that does not export its volk function pointers.
auto InitializeTestVolk() -> bool {
  if (volkInitialize() == VK_SUCCESS) {
    return true;
  }
#if defined(__APPLE__)
  // The Homebrew loader is outside the dlopen search path; VulkanContext loads it by its full path
  // (MacVulkanLoaderCandidates in vulkan_context.cpp), and so does the test.
  for (const char* library : {"/opt/homebrew/lib/libvulkan.1.dylib",
                              "/usr/local/lib/libvulkan.1.dylib"}) {
    void* handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
      continue;
    }
    auto* get_instance_proc_addr =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(handle, "vkGetInstanceProcAddr"));
    if (get_instance_proc_addr != nullptr) {
      volkInitializeCustom(get_instance_proc_addr);
      return true;
    }
    dlclose(handle);
  }
#endif
  return false;
}

auto ListLocalDevices() -> std::vector<LocalDevice> {
  if (!InitializeTestVolk()) {
    return {};
  }
  VkApplicationInfo application{};
  application.sType      = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  application.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo create_info{};
  create_info.sType            = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  create_info.pApplicationInfo = &application;
  // A portability driver (MoltenVK) is listed only with the portability enumeration, as in
  // VulkanContext.
  uint32_t extension_count     = 0;
  vkEnumerateInstanceExtensionProperties(nullptr, &extension_count, nullptr);
  std::vector<VkExtensionProperties> instance_extensions(extension_count);
  vkEnumerateInstanceExtensionProperties(nullptr, &extension_count, instance_extensions.data());
  const char* portability_enumeration = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
  for (uint32_t index = 0; index < extension_count; ++index) {
    if (std::string_view(instance_extensions[index].extensionName) == portability_enumeration) {
      create_info.enabledExtensionCount   = 1;
      create_info.ppEnabledExtensionNames = &portability_enumeration;
      create_info.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
  }
  VkInstance instance = VK_NULL_HANDLE;
  if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS) {
    volkFinalize();
    return {};
  }
  volkLoadInstanceOnly(instance);

  uint32_t count = 0;
  vkEnumeratePhysicalDevices(instance, &count, nullptr);
  std::vector<VkPhysicalDevice> physical_devices(count);
  vkEnumeratePhysicalDevices(instance, &count, physical_devices.data());

  std::vector<LocalDevice> devices;
  for (const VkPhysicalDevice physical_device : physical_devices) {
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical_device, &properties);
    LocalDevice device;
    device.name           = properties.deviceName;
    device.type           = properties.deviceType;

    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count, families.data());
    constexpr VkQueueFlags kRequired = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    for (uint32_t index = 0; index < family_count; ++index) {
      if ((families[index].queueFlags & kRequired) == kRequired &&
          families[index].timestampValidBits > 0) {
        device.pipeline_family             = index;
        device.pipeline_family_queue_count = families[index].queueCount;
        break;
      }
    }
    devices.push_back(device);
  }
  vkDestroyInstance(instance, nullptr);
  volkFinalize();
  return devices;
}

auto ValidationLayerExpected() -> bool {
  // The Vulkan SDK installs VK_LAYER_KHRONOS_validation and sets VULKAN_SDK.
#if defined(_WIN32)
  char*       value  = nullptr;
  std::size_t length = 0;
  const bool  found  = _dupenv_s(&value, &length, "VULKAN_SDK") == 0 && value != nullptr;
  std::free(value);
  return found;
#else
  return std::getenv("VULKAN_SDK") != nullptr;
#endif
}

auto OptionsWithValidation(std::string device_name_filter) -> VulkanInitializationOptions {
  VulkanInitializationOptions options;
  options.device_name_filter      = std::move(device_name_filter);
  options.enable_validation_layer = true;
  return options;
}

// The device of this run: ALCEDO_VULKAN_DEVICE selects it (for example "Iris" for the Iris Xe
// run), or the default rule without the variable.
auto OptionsOfThisRun() -> VulkanInitializationOptions {
  return OptionsWithValidation(VulkanInitializationOptions::FromEnvironment().device_name_filter);
}

class VulkanContextTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_FALSE(VulkanContext::IsCreated());
    validation_errors_before_ = VulkanContext::ValidationErrorCount();
  }

  void TearDown() override {
    VulkanContext::Destroy();
    EXPECT_FALSE(VulkanContext::IsCreated());
    // Covers the creation and the destruction of the instance and the device.
    EXPECT_EQ(VulkanContext::ValidationErrorCount(),
              validation_errors_before_ + expected_validation_errors_)
        << "The validation layer reported errors; the alcedo.gpu log has the messages.";
  }

  /// The validation errors that a test makes on purpose.
  uint64_t expected_validation_errors_ = 0;

 private:
  uint64_t validation_errors_before_ = 0;
};

TEST_F(VulkanContextTest, CreateOnLocalGpuReportsVulkan13AndAComputeQueue) {
  VulkanContext& context = VulkanContext::Create(OptionsOfThisRun());

  EXPECT_EQ(&VulkanContext::Instance(), &context);
  EXPECT_EQ(context.ValidationLayerEnabled(), ValidationLayerExpected());

  const auto& capabilities = context.Capabilities();
  EXPECT_FALSE(capabilities.name.empty());
  EXPECT_GE(capabilities.api_version, VK_API_VERSION_1_3);
  EXPECT_TRUE(CheckVulkanDeviceRequirements(capabilities).Passed());
  EXPECT_GT(capabilities.device_local_heap_bytes, 0U);

  const auto& queue = context.PipelineQueue();
  EXPECT_NE(queue.device, VK_NULL_HANDLE);
  EXPECT_NE(queue.queue, VK_NULL_HANDLE);
  EXPECT_EQ(queue.queue_index, 0U);
  ASSERT_LT(queue.family_index, capabilities.queue_families.size());
  const auto& family = capabilities.queue_families[queue.family_index];
  EXPECT_NE(family.flags & VK_QUEUE_COMPUTE_BIT, 0U);
  EXPECT_NE(family.flags & VK_QUEUE_GRAPHICS_BIT, 0U);
  EXPECT_GT(family.timestamp_valid_bits, 0U);

  const auto& extensions = context.PipelineDeviceExtensions();
  EXPECT_TRUE(std::is_sorted(extensions.begin(), extensions.end()));
  for (const char* required : kRequiredDeviceExtensions) {
    EXPECT_NE(std::find(extensions.begin(), extensions.end(), required), extensions.end())
        << required;
  }

  // The allocator reads the budget of VK_EXT_memory_budget for the device-local heap.
  ASSERT_NE(context.PipelineAllocator(), VK_NULL_HANDLE);
  const VkPhysicalDeviceMemoryProperties* memory = nullptr;
  vmaGetMemoryProperties(context.PipelineAllocator(), &memory);
  ASSERT_NE(memory, nullptr);
  std::vector<VmaBudget> budgets(memory->memoryHeapCount);
  vmaGetHeapBudgets(context.PipelineAllocator(), budgets.data());
  uint64_t device_local_budget = 0;
  for (uint32_t heap = 0; heap < memory->memoryHeapCount; ++heap) {
    if ((memory->memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
      device_local_budget = std::max<uint64_t>(device_local_budget, budgets[heap].budget);
    }
  }
  EXPECT_GT(device_local_budget, 0U);

  // The device-level functions come from the device table of the context.
  ASSERT_NE(context.PipelineDeviceFunctions().vkQueueWaitIdle, nullptr);
  EXPECT_EQ(context.PipelineDeviceFunctions().vkQueueWaitIdle(queue.queue), VK_SUCCESS);
}

TEST(MacHostMemory, FileCacheCountsSpeculativePagesOnceAndIncludesPurgeableMemory) {
  constexpr uint64_t page = 16384;
  constexpr uint64_t ram  = 512 * page;
  EXPECT_EQ(MacAvailableBytes(ram, page, 64, 32, 160, 0), 192 * page);
  EXPECT_EQ(MacAvailableBytes(ram, page, 64, 32, 160, 16), 208 * page);
  EXPECT_EQ(MacAvailableBytes(ram, page, 64, 64, 64, 0), 64 * page);
  EXPECT_EQ(MacAvailableBytes(ram, page, 0, 0, 256, 0), 256 * page);
  EXPECT_EQ(MacAvailableBytes(ram, page, 64, 0, 0, 0), 64 * page);
}

TEST(MacHostMemory, InconsistentCountersCannotAuthorizeGrowth) {
  constexpr uint64_t page = 16384;
  constexpr uint64_t ram  = 512 * page;
  EXPECT_FALSE(MacAvailableBytes(ram, page, 64, 65, 128, 128));
  EXPECT_FALSE(MacAvailableBytes(ram, page, 64, 32, 16, 128));
  EXPECT_FALSE(MacAvailableBytes(ram, page, 64, 32, 480, 1));
  EXPECT_FALSE(MacAvailableBytes(ram, page, UINT32_MAX, 0, 1, 1));
  EXPECT_FALSE(MacAvailableBytes(ram, 0, 64, 0, 16, 16));
}

TEST_F(VulkanContextTest, ClientsShareReservationsOnTheSelectedDevice) {
  auto& context = VulkanContext::Create(OptionsOfThisRun());
  auto& manager = context.RenderMemory();
  auto& second  = VulkanContext::Instance().RenderMemory();
  ASSERT_EQ(&manager, &second);
  const auto local = manager.DeviceLocalBudget();
  EXPECT_EQ(local.size, context.Capabilities().device_local_heap_bytes);
  ASSERT_TRUE(local.budget);
  EXPECT_GT(*local.budget, 0U);
  const VkPhysicalDeviceMemoryProperties* properties = nullptr;
  vmaGetMemoryProperties(context.PipelineAllocator(), &properties);
  for (uint32_t i = 0; i < properties->memoryHeapCount; ++i) {
    const auto& heap   = properties->memoryHeaps[i];
    const auto  before = manager.Inspect(i);
    EXPECT_EQ(before.heap.size, heap.size);
    EXPECT_EQ(before.pending, 0U);
    if (!(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) || heap.size != local.size) continue;
    ASSERT_TRUE(before.heap.usage);
    ASSERT_TRUE(before.host_headroom.has_value());
    const RenderMemoryDemand byte{.heap = i, .bytes = 1};
    auto                     claim = manager.TryReserve("preview", {&byte, 1});
    if (!before.heap.budget) {
      EXPECT_FALSE(before.headroom);
      EXPECT_EQ(claim.status, MemoryStatus::Unresolved);
      EXPECT_FALSE(claim.reservation);
      return;
    }
    EXPECT_EQ(before.heap.reserve, kDeviceReserveBytes);
    EXPECT_EQ(before.heap.Limit(),
              std::min(heap.size, *before.heap.budget) -
                  std::min({heap.size, *before.heap.budget, kDeviceReserveBytes}));
    const auto& caps = context.Capabilities();
    std::cout << caps.name << " driver "
              << FormatVulkanDriverVersion(caps.vendor_id, caps.driver_version) << " heap " << i
              << " size " << heap.size << " budget " << *before.heap.budget << " usage "
              << *before.heap.usage << " host headroom " << *before.host_headroom << " validation "
              << context.ValidationLayerEnabled() << '\n';
    if (claim.status == MemoryStatus::Fits) {
      EXPECT_EQ(second.Inspect(i).pending, 1U);
      claim.reservation = {};
    } else {
      EXPECT_TRUE(claim.status == MemoryStatus::DeviceLimit ||
                  claim.status == MemoryStatus::HostLimit);
      EXPECT_EQ(claim.deficit, 1U);
    }
    EXPECT_EQ(second.Inspect(i).pending, 0U);
    EXPECT_EQ(second.Inspect(i).committed, 0U);
    return;
  }
  FAIL() << "Missing device-local heap";
}

#ifdef _WIN32
TEST_F(VulkanContextTest, DirectMlResolvesThePhysicalDeviceAndSharesHostReservations) {
  auto&       context = VulkanContext::Create(OptionsOfThisRun());
  auto&       render  = context.RenderMemory();
  const auto& luid    = context.Capabilities().luid;
  uint64_t    id      = 0;
  ASSERT_TRUE(luid);
  std::memcpy(&id, luid->data(), sizeof(id));
  ASSERT_NE(id, 0u);
  EXPECT_EQ(&context.ProviderMemory(std::format("adapter (LUID 0x{:016X})", id)), &render);
  auto& provider = context.ProviderMemory("directml:0");
  auto  claim    = provider.ReserveLocal("sidecar", 4096, 8192);
  EXPECT_EQ(provider.InspectDeviceLocal().pending, 4096u);
  EXPECT_EQ(render.InspectDeviceLocal().pending, &provider == &render ? 4096u : 0u);
  EXPECT_EQ(render.InspectDeviceLocal().pending_host, provider.InspectDeviceLocal().pending_host);
  EXPECT_GE(render.InspectDeviceLocal().pending_host, 8192u);
  EXPECT_THROW((void)context.ProviderMemory("directml:9999"), std::runtime_error);
  EXPECT_THROW((void)context.ProviderMemory("unknown"), std::runtime_error);
}
#endif

TEST_F(VulkanContextTest, DisplayImageDrawsOnlyFromItsOwnPendingFrame) {
  auto&              context = VulkanContext::Create(OptionsOfThisRun());
  auto&              manager = context.RenderMemory();
  constexpr uint64_t bytes   = 16ULL << 20;
  auto               other   = manager.ReserveLocal("Other render", bytes);
  {
    VulkanBlockRequest frame("Interactive render");
    VulkanBlockRequest::ReserveFrame(bytes, 0, 0);
    auto       image = CreateVulkanPipelineFrameImage(context, 1199, 943);
    const auto usage = manager.InspectDeviceLocal();
    EXPECT_GT(image.bytes, 0u);
    EXPECT_EQ(usage.pending, 2 * bytes - (std::min)(bytes, image.bytes));
    EXPECT_GE(usage.committed, image.bytes);
    DestroyVulkanSharedFrameImage(context, image);
  }
  EXPECT_EQ(manager.InspectDeviceLocal().pending, bytes);
}

TEST_F(VulkanContextTest, FrameClaimPaysForVmaGrowthUntilThePhysicalBlockIsFreed) {
  auto&              context = VulkanContext::Create(OptionsOfThisRun());
  auto&              manager = context.RenderMemory();
  constexpr uint64_t bytes   = 4ULL << 20;
  VulkanBlockRequest frame("Export");
  VulkanBlockRequest::ReserveFrame(bytes, 0, 0);
  ASSERT_EQ(manager.InspectDeviceLocal().pending, bytes);
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size  = bytes;
  info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  VmaAllocationCreateInfo allocation{};
  allocation.requiredFlags     = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  allocation.flags             = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
  VkBuffer           buffer    = VK_NULL_HANDLE;
  VmaAllocation      memory    = nullptr;
  const auto         allocator = context.PipelineAllocator();
  VulkanBlockRequest block("Export buffer");
  ASSERT_EQ(block.Check(vmaCreateBuffer(allocator, &info, &allocation, &buffer, &memory, nullptr)),
            VK_SUCCESS);
  const auto usage = manager.InspectDeviceLocal();
  EXPECT_EQ(usage.pending, 0u);
  EXPECT_GE(usage.committed, bytes);
  EXPECT_EQ(usage.committed, manager.DeviceLocalBudget().block_bytes);
  vmaDestroyBuffer(allocator, buffer, memory);
  EXPECT_EQ(manager.InspectDeviceLocal().committed, 0u);
}

TEST_F(VulkanContextTest, DeviceNameFilterSelectsTheMatchingDevice) {
  const auto devices = ListLocalDevices();
  ASSERT_FALSE(devices.empty());

  const std::string default_name = VulkanContext::Create(OptionsOfThisRun()).Capabilities().name;
  VulkanContext::Destroy();

  // Select a device other than the default one when the computer has one with a pipeline queue.
  std::string filter = default_name;
  for (const auto& device : devices) {
    if (device.name != default_name && device.pipeline_family.has_value()) {
      filter = device.name;
      break;
    }
  }

  const VulkanContext& context = VulkanContext::Create(OptionsWithValidation(filter));

  EXPECT_EQ(context.Capabilities().name, filter);
  RecordProperty("default_device", default_name);
  RecordProperty("filtered_device", filter);
}

TEST_F(VulkanContextTest, SingleQueueDeviceGivesThePipelineQueueZeroOfItsGraphicsFamily) {
  const auto devices = ListLocalDevices();
  const auto single_queue_device =
      std::find_if(devices.begin(), devices.end(), [](const LocalDevice& device) {
        return device.pipeline_family.has_value() && device.pipeline_family_queue_count == 1;
      });
  if (single_queue_device == devices.end()) {
    GTEST_SKIP() << "No local device has one queue in its graphics family (Iris Xe has one).";
  }

  const VulkanContext& context =
      VulkanContext::Create(OptionsWithValidation(single_queue_device->name));

  // The pipeline device takes the only queue of the family. The display device of phase VK18
  // (Linux) is a second VkDevice with its own queue 0 (plan decision B5), so no queue is shared.
  EXPECT_EQ(context.Capabilities().name, single_queue_device->name);
  EXPECT_EQ(context.PipelineQueue().family_index, *single_queue_device->pipeline_family);
  EXPECT_EQ(context.PipelineQueue().queue_index, 0U);
  EXPECT_NE(context.PipelineQueue().queue, VK_NULL_HANDLE);
}

TEST_F(VulkanContextTest, FilterThatMatchesNoDeviceThrowsAndLeavesNoContext) {
  try {
    (void)VulkanContext::Create(OptionsWithValidation("no-such-vulkan-device"));
    FAIL() << "Create did not throw.";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("'no-such-vulkan-device' matches no device"),
              std::string::npos)
        << error.what();
  }
  EXPECT_FALSE(VulkanContext::IsCreated());
  EXPECT_THROW((void)VulkanContext::Instance(), std::logic_error);

  // A failed Create leaves nothing behind: a later Create runs again.
  const VulkanContext& context = VulkanContext::Create(OptionsOfThisRun());
  EXPECT_NE(context.PipelineQueue().queue, VK_NULL_HANDLE);
}

TEST_F(VulkanContextTest, InvalidApiUseIsCountedAsAValidationError) {
  const VulkanContext& context = VulkanContext::Create(OptionsOfThisRun());
  if (!context.ValidationLayerEnabled()) {
    GTEST_SKIP() << "VK_LAYER_KHRONOS_validation is not installed.";
  }
  const uint64_t    before = VulkanContext::ValidationErrorCount();

  // A wrong sType is a validation error (VUID-VkFenceCreateInfo-sType-sType). The two structures
  // have the same members (sType, pNext, flags), so the driver creates a normal fence.
  VkFenceCreateInfo info{};
  info.sType               = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  VkFence        fence     = VK_NULL_HANDLE;
  const auto&    functions = context.PipelineDeviceFunctions();
  const VkDevice device    = context.PipelineQueue().device;
  ASSERT_EQ(functions.vkCreateFence(device, &info, nullptr, &fence), VK_SUCCESS);
  functions.vkDestroyFence(device, fence, nullptr);

  EXPECT_GE(VulkanContext::ValidationErrorCount(), before + 1);
  expected_validation_errors_ = VulkanContext::ValidationErrorCount() - before;
}

TEST_F(VulkanContextTest, SecondCreateThrowsAndKeepsTheFirstContext) {
  VulkanContext& first  = VulkanContext::Create(OptionsOfThisRun());
  const VkDevice device = first.PipelineQueue().device;

  EXPECT_THROW((void)VulkanContext::Create(OptionsOfThisRun()), std::logic_error);
  EXPECT_EQ(&VulkanContext::InstanceOrCreate(OptionsWithValidation("no-such-vulkan-device")),
            &first);
  EXPECT_EQ(VulkanContext::Instance().PipelineQueue().device, device);
}

// macOS (phase VK24): the editor display is the MTLDevice of the pipeline device, and a frame
// image is a Metal texture of that device with the size and the format of the image, which Qt
// Quick on Metal imports.
TEST_F(VulkanContextTest, MacOsEditorDisplayExportsTheDeviceAndTheFrameImageTexture) {
#if !defined(__APPLE__)
  GTEST_SKIP() << "The Metal export is the macOS editor display.";
#else
  auto options           = OptionsOfThisRun();
  options.editor_display = true;
  VulkanContext& context = VulkanContext::Create(options);
  ASSERT_TRUE(context.HasEditorDisplay());
  EXPECT_FALSE(context.HasDisplayDevice());
  ASSERT_NE(context.MetalDevice(), nullptr);
  const auto& extensions = context.PipelineDeviceExtensions();
  EXPECT_NE(std::find(extensions.begin(), extensions.end(), "VK_EXT_metal_objects"),
            extensions.end());

  auto image = CreateVulkanSharedFrameImage(context, 37, 21);
  ASSERT_NE(image.pipeline_image, VK_NULL_HANDLE);
  EXPECT_EQ(image.display_image, VK_NULL_HANDLE);
  ASSERT_NE(image.metal_texture, nullptr);
  auto* texture = static_cast<MTL::Texture*>(image.metal_texture);
  EXPECT_EQ(texture->width(), 37U);
  EXPECT_EQ(texture->height(), 21U);
  EXPECT_EQ(texture->pixelFormat(), MTL::PixelFormatRGBA16Float);
  EXPECT_EQ(static_cast<void*>(texture->device()), context.MetalDevice());
  EXPECT_NE(texture->usage() & MTL::TextureUsageShaderRead, 0U);
  // A second export of the same image gives the same texture.
  EXPECT_EQ(context.ExportMetalTexture(image.pipeline_image), image.metal_texture);
  DestroyVulkanSharedFrameImage(context, image);
  EXPECT_EQ(image.pipeline_image, VK_NULL_HANDLE);
#endif
}

}  // namespace
}  // namespace altraw::vulkan
