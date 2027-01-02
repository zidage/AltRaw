//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QString>
#include <functional>

#include "ui/alcedo_main/album_backend/application_module_host.hpp"

namespace altraw::ui {
/// GUI-thread projection of the build registry. The dialog edits independent changes until Done.
class ExtensionViews final : public QObject {
  Q_OBJECT
  Q_PROPERTY(QString language READ Language NOTIFY languageChanged)
  Q_PROPERTY(QJsonObject catalog READ Catalog NOTIFY changed)
  Q_PROPERTY(QJsonArray packages READ Packages NOTIFY saved)
  Q_PROPERTY(QJsonObject preferences READ Preferences NOTIFY saved)
 public:
  explicit ExtensionViews(ApplicationModuleHost& host);
  QString             Language() const;
  Q_INVOKABLE QString text(QString package, QString key, QString language) const;
  bool                Condition(const QString& name) const;
  QJsonObject         Catalog() const;
  QJsonArray          Packages() const;
  QJsonObject         Preferences() const;
  Q_INVOKABLE QString validate(QString id, QJsonObject values) const;
  Q_INVOKABLE QString reason(QString command) const;
  Q_INVOKABLE void    invoke(QString id, QJsonObject values);
  Q_INVOKABLE void    activate(QString id);
  Q_INVOKABLE QString save(QJsonObject enabled, QJsonObject values, QString index);
  using Processor = std::function<QString(const QJsonObject&)>;
  QMap<QString, Processor> processors;
  QString                  Resolve(const QJsonArray& submitted, bool submit);
 signals:
  void languageChanged();
  void saved();
  void changed();
  void failed(QString message);
  /// Terminal RPC response, independent of the lifetime of the originating view.
  void completed(QString command, QJsonObject result, int code, QString message);
  void openView(QJsonObject view);
  void execute(QString id, QJsonObject values);

 private:
  ApplicationModuleHost& host_;
};
}  // namespace altraw::ui
