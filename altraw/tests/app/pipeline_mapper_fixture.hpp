//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <gtest/gtest.h>

#include <filesystem>

#include "app/pipeline_service.hpp"
#include "support/test_temp_directory.hpp"
#include "utils/clock/time_provider.hpp"

namespace altraw {
class PipelineMapperTests : public ::testing::Test {
 protected:
  test::TestTempDirectory temp_dir_;
  std::filesystem::path   db_path_;
  std::filesystem::path   meta_path_;

  void                    SetUp() override {
    TimeProvider::Refresh();
    db_path_   = temp_dir_ / "project.db";
    meta_path_ = temp_dir_ / "project.json";
  }

  void TearDown() override {
    if (std::filesystem::exists(db_path_)) {
      std::filesystem::remove(db_path_);
    }
    if (std::filesystem::exists(meta_path_)) {
      std::filesystem::remove(meta_path_);
    }
  }
};

/// Initialize an imported RGB document in the project.
void InitializeDefaultRoot(PipelineMgmtService& pipelines, sl_element_id_t element_id);
/// Apply a typed batch and advance the working head of the editor lease.
auto CommitOnLease(EditorHistoryLease& lease, const PipelineEditBatch& batch) -> commit_hash_t;
}  // namespace altraw
