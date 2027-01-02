//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

// GUI session tests. ApplicationModuleHost runs with the headless sink in this process, opens a
// CI RAW file in the editor, and serves a `gui` automation session: agent commands, the user
// adapters, and the notifications of a watching socket client meet in one editor session.

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/editor_session_types.hpp"
#include "automation/automation_protocol.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "ui/album_backend_test_fixture.hpp"
#include "ui/alcedo_main/album_backend/agent_control_owner.hpp"
#include "ui/alcedo_main/album_backend/editor_node_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_scope_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_session_controller.hpp"
#include "ui/alcedo_main/automation/automation_host_session.hpp"
#include "ui/alcedo_main/automation/headless_frame_sink.hpp"
#include "ui/alcedo_main/automation/headless_host.hpp"
#include "ui/editor_rhi/editor_backend.hpp"

namespace altraw::automation {
namespace {

using ui::ApplicationModuleHost;

auto CollectCiRawFiles() -> std::vector<std::filesystem::path> {
  const std::filesystem::path        root{std::string(TEST_IMG_PATH) + "/ci_rawfiles"};
  std::vector<std::filesystem::path> paths;
  if (std::filesystem::exists(root)) {
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
      if (entry.is_regular_file() && is_supported_file(entry.path())) {
        paths.push_back(entry.path());
      }
    }
  }
  std::sort(paths.begin(), paths.end());
  return paths;
}

template <class Predicate>
auto WaitUntil(Predicate&& predicate, std::chrono::milliseconds timeout) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate() && std::chrono::steady_clock::now() < deadline) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

class AutomationGuiSessionFixture : public ui::test::ApplicationModuleHostTestFixture {
 protected:
  /// Supply verified test packages before the session and its editor are constructed.
  virtual auto Packages() -> ApplicationModuleHost::PackageServiceFactories { return {}; }

  void SetUp() override {
    ApplicationModuleHostTestFixture::SetUp();
    if (!editor_rhi::IsVulkanEditorAvailableInThisBuild()) {
      GTEST_SKIP() << "no editor backend is available on this platform";
    }
    const auto raw_files = CollectCiRawFiles();
    ASSERT_FALSE(raw_files.empty()) << "the CI RAW files are missing under " << TEST_IMG_PATH;
    const QString backend_error = StartHeadlessEditorBackend();
    ASSERT_TRUE(backend_error.isEmpty()) << backend_error.toStdString();

    sink_ = std::make_unique<HeadlessFrameSink>();
    host_ = std::make_unique<ApplicationModuleHost>(
        nullptr, ApplicationModuleHost::LifecycleObserver{}, Packages());
    host_->project()->SetRuntimeAcceleratorPreference(AcceleratorBackendPreference::Vulkan);
    // The GUI viewport receives its frames through the scope tap; route the headless sink the
    // same way so the scope controller sees the frames of this session.
    ui::EditorScopeController* scope = host_->editor_session()->scope_controller();
    scope->SetDownstreamSink(sink_.get());
    ASSERT_TRUE(
        host_->editor_session()->BindHeadlessPresentationSink(scope->frame_sink(), 1280, 720));
    ASSERT_TRUE(CreateTestProject(*host_));

    host_->import_export()->StartImport(ui::test::PathsToQStringList({raw_files.front()}));
    ASSERT_TRUE(WaitUntil([&] { return !host_->import_export()->ImportRunning(); },
                          std::chrono::minutes(2)));
    ASSERT_EQ(host_->import_export()->ImportFailed(), 0);
    ASSERT_TRUE(WaitUntil([&] { return !host_->library()->Thumbnails().isEmpty(); },
                          std::chrono::seconds(30)));
    const QVariantMap item     = host_->library()->Thumbnails().front().toMap();
    const uint        element  = item.value("elementId").toUInt();
    const uint        image_id = item.value("imageId").toUInt();
    ASSERT_NE(element, 0U);
    host_->workspace_router()->OpenEditor(element, image_id);
    ASSERT_TRUE(WaitUntil(
        [&] {
          return host_->editor_session_service()->state() == EditorSessionState::Interactive &&
                 host_->editor_session()->can_edit();
        },
        std::chrono::minutes(2)))
        << "state " << EditorSessionStateName(host_->editor_session_service()->state());

    ASSERT_TRUE(session_dir_.isValid());
    AutomationHostSessionOptions options;
    options.host_mode    = QStringLiteral("gui");
    options.session_name = QStringLiteral("gui");
    options.session_dir  = session_dir_.path();
    session_             = std::make_unique<AutomationHostSession>(host_.get(), std::move(options));
    QString error;
    ASSERT_TRUE(session_->Start(&error)) << error.toStdString();
  }

  void TearDown() override {
    if (session_) {
      session_->Stop();
      session_.reset();
    }
    if (host_) {
      host_->Shutdown();
      host_.reset();
    }
    sink_.reset();
    ApplicationModuleHostTestFixture::TearDown();
  }

  /// Dispatches one request through the session registry, the path of every socket request.
  auto Call(const QString& method, QJsonObject params = {}) -> std::optional<AutomationResponse> {
    auto              response = std::make_shared<std::optional<AutomationResponse>>();
    AutomationRequest request{QJsonValue(++next_id_), method, std::move(params)};
    session_->registry().Dispatch(request,
                                  AutomationReply(request.id, [response](AutomationResponse value) {
                                    *response = std::move(value);
                                  }));
    const QDeadlineTimer deadline(120000);
    while (!response->has_value() && !deadline.hasExpired()) {
      QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 50);
    }
    return *response;
  }

  auto Result(const QString& method, QJsonObject params = {}) -> QJsonObject {
    const auto response = Call(method, std::move(params));
    if (!response.has_value()) {
      ADD_FAILURE() << method.toStdString() << " did not answer";
      return {};
    }
    if (response->error.has_value()) {
      ADD_FAILURE() << method.toStdString()
                    << " failed: " << response->error->message.toStdString();
      return {};
    }
    return response->result.toObject();
  }

  auto ErrorCode(const QString& method, QJsonObject params = {}) -> std::optional<int> {
    const auto response = Call(method, std::move(params));
    if (!response.has_value() || !response->error.has_value()) {
      return std::nullopt;
    }
    return static_cast<int>(response->error->code);
  }

  QTemporaryDir                          session_dir_;
  std::unique_ptr<HeadlessFrameSink>     sink_;
  std::unique_ptr<ApplicationModuleHost> host_;
  std::unique_ptr<AutomationHostSession> session_;
  int                                    next_id_ = 0;
};

}  // namespace
}  // namespace altraw::automation
