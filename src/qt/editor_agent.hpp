#pragma once
#include <QLocalServer>
#include <QTemporaryDir>
#include <optional>
#include <string>
#include <string_view>

namespace wam::qt {
class EditorController;
class EditorAgent final : public QObject {
public:
  explicit EditorAgent(EditorController &editor);
  std::optional<std::string> restore(std::string_view record);
  QString path() const { return server_.isListening() ? server_.fullServerName() : QString{}; }

private:
  QJsonObject selectionRecord() const;
  QJsonObject saveRecord() const;
  void record(const QJsonObject &inverse);
  QJsonObject execute(const QJsonObject &request);
  EditorController &editor_;
  QTemporaryDir directory_;
  QLocalServer server_;
};
} // namespace wam::qt
