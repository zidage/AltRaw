//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <array>
#include <charconv>
#include <cstring>
#include <stdexcept>
#include <string_view>

#include "vulkan/vulkan_context.hpp"

#ifdef _WIN32
#include <dxgi1_2.h>
#include <wrl/client.h>
#endif

namespace altraw::vulkan {

auto VulkanContext::ProviderMemory(const std::string& device) -> RenderMemoryManager& {
#ifdef _WIN32
  std::array<uint8_t, VK_LUID_SIZE> luid{};
  std::string_view                  label(device);
  if (label.starts_with("directml:")) {
    label.remove_prefix(9);
    unsigned                              index  = 0;
    const auto                            end    = label.data() + label.size();
    const auto                            parsed = std::from_chars(label.data(), end, index);
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1                    desc{};
    if (parsed.ec != std::errc{} || parsed.ptr != end ||
        FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapters1(index, &adapter)) || FAILED(adapter->GetDesc1(&desc)))
      throw std::runtime_error("Unknown DirectML adapter " + device);
    std::memcpy(luid.data(), &desc.AdapterLuid, luid.size());
  } else {
    const auto pos = label.rfind(" (LUID 0x");
    uint64_t   id  = 0;
    if (pos == label.npos || label.size() - pos != 26 || label.back() != ')')
      throw std::runtime_error("Unknown provider device " + device);
    const auto end    = label.data() + label.size() - 1;
    auto       parsed = std::from_chars(end - 16, end, id, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
      throw std::runtime_error("Invalid adapter LUID " + device);
    std::memcpy(luid.data(), &id, luid.size());
  }
  if (capabilities_.luid == luid) return RenderMemory();
  std::lock_guard lock(provider_mutex_);
  uint32_t        count = 0;
  if (vkEnumeratePhysicalDevices(instance_, &count, nullptr) == VK_SUCCESS) {
    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(instance_, &count, devices.data()) == VK_SUCCESS) {
      for (auto gpu : devices) {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        vkGetPhysicalDeviceProperties2(gpu, &properties);
        if (!id.deviceLUIDValid || std::memcmp(id.deviceLUID, luid.data(), luid.size())) continue;
        auto& owner = providers_[gpu];
        if (!owner)
          owner = std::make_unique<RenderMemoryManager>(
              RenderMemory().SharedHost(), gpu, nullptr,
              properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        return *owner;
      }
    }
  }
#elif defined(__APPLE__)
  if (device == "Apple unified memory" && RenderMemory().InspectDeviceLocal().unified)
    return RenderMemory();
#endif
  throw std::runtime_error("Unresolved provider adapter " + device);
}
}  // namespace altraw::vulkan
