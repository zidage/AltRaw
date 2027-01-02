//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <mutex>
#include <string_view>

#include "edit/history/pipeline_history_format.hpp"
#include "json.hpp"

namespace altraw {

/// Serializes metadata replacement with the first Mixer or repair database or journal write.
/// Storage and the editor journal can outlive ProjectService. Neither calls back into it.
/// No operation under this lock may acquire the project database lock.
class ProjectMetadataWriter {
 public:
  ProjectMetadataWriter(std::filesystem::path path, std::string_view version);

  /// Mark the workspace before writing a Mixer or repair. Throw before publication on I/O failure.
  void Require(ProjectFeature feature);

  /// Retain the required version across ordinary saves and package captures. Only a workspace
  /// save changes the destination of subsequent version updates.
  void Write(const std::filesystem::path& path, nlohmann::json metadata, bool workspace);

 private:
  std::mutex            mutex_;
  std::filesystem::path path_;
  std::string_view      required_version_;
};

}  // namespace altraw
