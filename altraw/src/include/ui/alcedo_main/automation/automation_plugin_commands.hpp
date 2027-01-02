//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once
#include "ui/alcedo_main/album_backend/application_module_host.hpp"
#include "ui/alcedo_main/automation/automation_command_registry.hpp"

namespace altraw::automation {
/// Evaluate a named condition against live owners on the session thread.
bool ExtensionCondition(ui::ApplicationModuleHost& host, const QString& name);
/// Bind built-in packages to the session. The host outlives the registry.
bool RegisterPluginCommands(AutomationCommandRegistry& registry, ui::ApplicationModuleHost& host,
                            QString* error);
}  // namespace altraw::automation
