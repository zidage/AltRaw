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
void SaveMetadata(const std::filesystem::path& path, nlohmann::json& metadata,
                  std::string_view required) {
  if (!required.empty()) {
    metadata["project_file_version"]               = required;
    metadata["project_file_max_supported_version"] = required;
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

ProjectMetadataWriter::ProjectMetadataWriter(std::filesystem::path path, std::string_view version)
    : path_(std::move(path)),
      required_version_(version == kRepairProjectFileVersion  ? kRepairProjectFileVersion
                        : version == kMixerProjectFileVersion ? kMixerProjectFileVersion
                                                              : std::string_view{}) {}

void ProjectMetadataWriter::Require(ProjectFeature feature) {
  std::lock_guard lock(mutex_);
  const auto      required =
      feature == ProjectFeature::Repairs ? kRepairProjectFileVersion : kMixerProjectFileVersion;
  if (required_version_ == kRepairProjectFileVersion || required_version_ == required) return;
  std::ifstream input(path_);
  if (!input) throw std::runtime_error("Cannot read project metadata before writing edit history");
  auto metadata = nlohmann::json::parse(input);
  input.close();
  if (!metadata.contains("project_file_version") ||
      !metadata.at("project_file_version").is_string() || !metadata.contains("db_path") ||
      !metadata.at("db_path").is_string()) {
    throw std::runtime_error("Invalid project metadata before writing edit history");
  }
  SaveMetadata(path_, metadata, required);
  required_version_ = required;
}

void ProjectMetadataWriter::Write(const std::filesystem::path& path, nlohmann::json metadata,
                                  bool workspace) {
  std::lock_guard lock(mutex_);
  SaveMetadata(path, metadata, required_version_);
  if (workspace) path_ = path;
}

}  // namespace altraw
