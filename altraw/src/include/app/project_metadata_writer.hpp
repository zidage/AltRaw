//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <mutex>
#include <string>

#include "json.hpp"

namespace altraw {

/// Serializes metadata replacement with the first Mixer database or journal write.
/// Storage and the editor journal can outlive ProjectService. Neither calls back into it.
/// No operation under this lock may acquire the project database lock.
class ProjectMetadataWriter {
 public:
  ProjectMetadataWriter(std::filesystem::path path, bool requires_mixer);

  /// Mark the workspace before writing any Mixer. Throw before publication on I/O failure.
  void RequireMixer();

  /// Retain the required version across ordinary saves and package captures. Only a workspace
  /// save changes the destination of subsequent version updates.
  void Write(const std::filesystem::path& path, nlohmann::json metadata, bool workspace);

 private:
  std::mutex            mutex_;
  std::filesystem::path path_;
  bool                  requires_mixer_;
};

}  // namespace altraw
