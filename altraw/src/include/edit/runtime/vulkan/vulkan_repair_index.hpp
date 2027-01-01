//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include "edit/graph/pipeline_document.hpp"
#include "edit/input/prepared_raw_input.hpp"
#include "edit/runtime/content_key.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"

namespace altraw {

/// Check a completed entry without binding it, for admission and encoding.
[[nodiscard]] auto ResidentRepair(VulkanRenderWorkspace& workspace, const RepairOperation& op,
                                  const RepairRead& read, ContentKey input) -> bool;

/// Prepare the tile lists and missing results. Keep the returned buffer through the dispatch.
/// The backend retires it after GPU use. A failed solve publishes no new entry.
[[nodiscard]] auto BindVulkanRepairs(VulkanRenderDevice& device, const ExecutionPlan& plan,
                                     const PreparedRawInput& input,
                                     const PipelineDocument& document) -> VulkanBackend::Buffer;
}  // namespace altraw
