//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once
#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QStringList>
#include <functional>

namespace altraw {
/// Build-owned SHA-256 digests keyed by package-relative resource name.
struct ExtensionBuild {
  QString                   id;
  QMap<QString, QByteArray> files;
};

/// Startup discovery and session-thread lookup. No package code runs during discovery.
class ExtensionRegistry {
 public:
  using Check = std::function<bool(const QString&)>;
  /// Production list and installed directory, independent of projects and user settings.
  ExtensionRegistry();
  /// Supply an explicit build list and root for a separate installation.
  ExtensionRegistry(QString root, const QList<ExtensionBuild>& builds);
  /// Includes disabled packages and diagnostics for invalid builds.
  const QMap<QString, QJsonObject>& Packages() const { return packages_; }
  /// Return available entries in host order, including built-in anchors.
  QJsonArray     Entries(const QString& point, const QString& target, const Check& check) const;
  /// Empty for disabled, unknown and processor IDs.
  QJsonObject    Command(const QString& id) const;
  /// Resolve a view or processor by qualified ID, excluding disabled packages.
  QJsonObject    Entry(const QString& id) const;
  /// Apply typed defaults and reject unknown or out-of-range values.
  static QString ValidateValues(const QJsonArray& controls, QJsonObject& values);
  /// Recheck installed bytes and acquire one use until Release. Empty error means success.
  QString Prepare(const QString& id, QJsonObject& values, const Check& check, QByteArray& source);
  void    Release(const QString& package);
  QString        CheckEnabled(const QString& package, bool enabled) const;
  QStringList    Groups() const { return order_.keys(); }
  /// Publish only after all resources pass validation and persistence succeeds.
  QString        ApplyEnabled(const QJsonObject& flags, const std::function<QString()>& save);
  bool           RetainProcessor(const QString& id);
  /// Reject invalid packages and disabling in-use packages.
  bool    SetEnabled(const QString& package, bool enabled);

 private:
  QString                       root_;
  QMap<QString, ExtensionBuild> builds_;
  QMap<QString, QJsonObject>    packages_, commands_, entries_;
  QMap<QString, QStringList>    order_;
  QMap<QString, int>            uses_;
};
}  // namespace altraw
