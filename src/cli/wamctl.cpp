#include "qt/editor_agent_protocol.hpp"
#include <QCoreApplication>
#include <QLocalSocket>
#include <cstdio>

using namespace wam::agent;
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  const QStringList args = app.arguments().mid(1);
  auto print = [](const QJsonObject &reply, int status) {
    const auto data = QJsonDocument(reply).toJson(QJsonDocument::Compact);
    std::fwrite(data.constData(), 1, size_t(data.size()), stdout);
    std::putchar('\n');
    return status;
  };
  if (args == QStringList{"help"} || args == QStringList{"help", "--json"})
    return print(help(), 0);
  if (args.empty() || args.size() > 2 || !commands().contains(args.front()))
    return print(error("usage", "See wamctl help --json"), 2);
  QJsonObject fields;
  if (args.size() == 2) {
    const auto doc = QJsonDocument::fromJson(args[1].toUtf8());
    if (!doc.isObject())
      return print(error("invalid_arguments", "Expected one JSON object"), 2);
    fields = doc.object();
  }
  const auto path = qEnvironmentVariable("WAM_EDITOR_SOCKET");
  if (path.isEmpty())
    return print(error("unavailable", "WAM_EDITOR_SOCKET is unset"), 1);
  QLocalSocket socket;
  socket.connectToServer(path);
  if (!socket.waitForConnected(3000))
    return print(error("unavailable", socket.errorString()), 1);
  const auto req =
      QJsonDocument(QJsonObject{{"command", args.front()}, {"args", fields}}).toJson(QJsonDocument::Compact) + '\n';
  socket.write(req);
  while (socket.bytesToWrite() && socket.waitForBytesWritten(5000)) {
  }
  QByteArray reply;
  while (!reply.endsWith('\n')) {
    reply += socket.readAll();
    if (reply.endsWith('\n'))
      break;
    if (!socket.waitForReadyRead(30000))
      return print(error("connection_lost", "No complete reply; inspect state before retrying a write"), 1);
  }
  const auto doc = QJsonDocument::fromJson(reply);
  if (!doc.isObject())
    return print(error("invalid_reply", "Expected a JSON response"), 1);
  return print(doc.object(), doc.object()["ok"].toBool() ? 0 : 1);
}
