//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_metadata_writer.hpp"

#include <QSaveFile>
#include <QString>
#include <fstream>
#include <stdexcept>
#include <utility>

#include "edit/history/pipeline_history_format.hpp"

namespace altraw {
namespace {

/// Replace the destination only after the complete metadata has reached the temporary file.
void SaveMetadata(const std::filesystem::path& path, nlohmann::json& metadata, bool mixer) {
  if (mixer) {
    metadata["project_file_version"]               = kMixerProjectFileVersion;
    metadata["project_file_max_supported_version"] = kMixerProjectFileVersion;
  }
  const auto bytes = metadata.dump(4);
  QSaveFile  output(QString::fromStdU16String(path.u16string()));
  if (!output.open(QIODevice::WriteOnly | QIODevice::Text) ||
      output.write(bytes.data(), static_cast<qint64>(bytes.size())) !=
          static_cast<qint64>(bytes.size()) ||
      !output.commit()) {
    throw std::runtime_error("Failed to write project metadata: " +
                             output.errorString().toStdString());
  }
}

}  // namespace

ProjectMetadataWriter::ProjectMetadataWriter(std::filesystem::path path, bool requires_mixer)
    : path_(std::move(path)), requires_mixer_(requires_mixer) {}

void ProjectMetadataWriter::RequireMixer() {
  std::lock_guard lock(mutex_);
  if (requires_mixer_) return;
  std::ifstream input(path_);
  if (!input) throw std::runtime_error("Cannot read project metadata before writing a Mixer");
  auto metadata = nlohmann::json::parse(input);
  input.close();
  if (!metadata.contains("project_file_version") ||
      !metadata.at("project_file_version").is_string() || !metadata.contains("db_path") ||
      !metadata.at("db_path").is_string()) {
    throw std::runtime_error("Invalid project metadata before writing a Mixer");
  }
  SaveMetadata(path_, metadata, true);
  requires_mixer_ = true;
}

void ProjectMetadataWriter::Write(const std::filesystem::path& path, nlohmann::json metadata,
                                  bool workspace) {
  std::lock_guard lock(mutex_);
  SaveMetadata(path, metadata, requires_mixer_);
  if (workspace) path_ = path;
}

}  // namespace altraw
