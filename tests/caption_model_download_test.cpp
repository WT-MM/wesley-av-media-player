// The better model's download, against a small server in this process.
#include "qt/caption_model_download.hpp"
#include "support/expect.hpp"
#include "support/process_wait.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QEventLoop>
#include <QNetworkProxy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

// One file over HTTP, in the ways a real server lets a download down.
struct Server {
  QByteArray body;
  bool ranges = true;     // Answers "Range" with the rest only.
  bool redirects = false; // Sends every caller to another address first.
  QByteArray elsewhere = "/elsewhere";
  int status = 200;
  qint64 sends = -1;      // Breaks off after this many bytes.
  bool hangs = false;     // Sends those, then nothing, with the line open.
  QList<QByteArray> asked;
  QTcpServer server;

  Server() {
    for (int i = 0; body.size() < 3'000'000; ++i)
      body += QByteArray::number(i);
    require(server.listen(QHostAddress::LocalHost), "the test server could not listen");
    QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
      QTcpSocket *const socket = server.nextPendingConnection();
      QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { answer(socket); });
      QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    });
  }
  QUrl url() const { return QUrl(QStringLiteral("http://127.0.0.1:%1/model.bin").arg(server.serverPort())); }

  void answer(QTcpSocket *socket) {
    const QByteArray request = socket->readAll();
    asked << request;
    if (redirects && !request.startsWith("GET /elsewhere")) {
      socket->write("HTTP/1.1 302 Found\r\nLocation: " + elsewhere + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
      return socket->disconnectFromHost();
    }
    qint64 from = 0;
    if (const auto at = request.toLower().indexOf("range: bytes="); ranges && at >= 0)
      from = request.mid(at + 13, request.indexOf('-', at) - at - 13).toLongLong();
    const QByteArray rest = body.mid(from);
    const QByteArray line = QByteArray::number(status != 200 ? status : from > 0 ? 206 : 200);
    socket->write("HTTP/1.1 " + line + " Answer\r\nContent-Length: " + QByteArray::number(rest.size()) +
                  "\r\nConnection: close\r\n\r\n");
    socket->write(rest.left(sends < 0 ? rest.size() : sends));
    if (!hangs)
      socket->disconnectFromHost();
  }
};

template <typename Predicate> bool pump(Predicate predicate) {
  return waitUntil([&] {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    return predicate();
  }, 20s);
}

std::string readFile(const fs::path &path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), {}};
}

struct Scene {
  QTemporaryDir directory;
  fs::path folder = fs::path(directory.path().toStdString()) / "not made yet" / "models";
  fs::path file = folder / "model.bin", part = folder / "model.bin.part";
  Server server;
  wam::qt::CaptionModel model{QStringLiteral("model.bin"), server.url(), server.body.size(),
                              QCryptographicHash::hash(server.body, QCryptographicHash::Sha256).toHex()};
  std::unique_ptr<wam::qt::CaptionModelDownload> download = open();

  std::unique_ptr<wam::qt::CaptionModelDownload> open() const {
    return std::make_unique<wam::qt::CaptionModelDownload>(model, folder);
  }
  void run() {
    download->download();
    expect(pump([&] { return !download->downloading(); }), "the download did not end");
  }
};

void whole() {
  Scene scene;
  auto &download = *scene.download;
  expect(!download.installed() && download.progress() == 0 && scene.server.asked.isEmpty() && !fs::exists(scene.folder),
         "nothing happens before it is asked for");
  scene.server.redirects = true;
  bool partly = false;
  QObject::connect(&download, &wam::qt::CaptionModelDownload::changed, [&] {
    partly |= download.downloading() && download.progress() > 0;
    expect(!fs::exists(scene.file) || !download.downloading() || download.verifying(), "it has no name before it is checked");
  });
  download.download();
  download.download();
  expect(pump([&] { return !download.downloading(); }), "the download did not end");
  expect(download.installed() && download.error().isEmpty() && partly, "it arrives: " + download.error().toStdString());
  expect(readFile(scene.file) == scene.server.body.toStdString() && !fs::exists(scene.part), "whole, and nothing beside it");
  expect(scene.server.asked.size() == 2, "a second click does not start a second download");
  for (const QByteArray &request : scene.server.asked)
    for (const QByteArray &line : request.toLower().trimmed().split('\n').sliced(1)) {
      const QByteArray header = line.trimmed();
      expect(header.startsWith("host:") || header.startsWith("connection:") || header == "user-agent: wam" ||
                 header == "accept-language: *" || header == "accept-encoding: identity",
             "a request says nothing about the user: " + header.toStdString());
    }
  expect(scene.open()->installed(), "the next launch finds it");
  download.remove();
  expect(!download.installed() && !fs::exists(scene.file) && download.progress() == 0, "and it can be deleted");
}

// A lost connection, a closed lid, a quit: it goes on from where it was.
void resumed() {
  for (const bool ranges : {true, false}) {
    Scene scene;
    scene.server.sends = 1'000'000;
    scene.run();
    // How much of the last packet arrived before the line broke is up to the
    // system.
    const auto kept = fs::exists(scene.part) ? fs::file_size(scene.part) : 0;
    expect(!scene.download->installed() && !fs::exists(scene.file) && kept > 0 && kept <= 1'000'000 &&
               scene.download->error().contains("stopped"), "what arrived is kept, and it says so");
    scene.download = scene.open();
    expect(scene.download->progress() > 0 && !scene.download->downloading(), "the next launch knows, and waits");
    scene.server.sends = -1;
    scene.server.ranges = ranges;
    scene.run();
    expect(scene.server.asked.last().toLower().contains("range: bytes=" + QByteArray::number(qint64(kept)) + "-"),
           "only the rest is asked for");
    expect(scene.download->installed() && readFile(scene.file) == scene.server.body.toStdString(),
           ranges ? "and it is whole" : "a server that sends everything again is fine too");
  }
}

void cancelled() {
  Scene scene;
  scene.server.sends = 1'000'000;
  scene.server.hangs = true;
  scene.download->download();
  expect(pump([&] { return scene.download->progress() > 0.3; }), "the download did not begin");
  const auto asked = std::chrono::steady_clock::now();
  scene.download->cancel();
  expect(pump([&] { return !scene.download->downloading(); }) && std::chrono::steady_clock::now() - asked < 2s,
         "a cancel ends it at once");
  expect(scene.download->error().isEmpty() && fs::exists(scene.part) && !scene.download->installed(), "without a complaint");
  // Quitting in the middle waits for nothing either.
  scene.download->download();
  expect(pump([&] { return scene.server.asked.size() == 2; }), "the download did not go on");
  const auto quit = std::chrono::steady_clock::now();
  scene.download.reset();
  expect(std::chrono::steady_clock::now() - quit < 2s && !fs::exists(scene.file) && fs::exists(scene.part),
         "a quit leaves no broken model");
  scene.open()->remove();
  expect(!fs::exists(scene.part), "what there is of it can be deleted");
}

void refused() {
  {
    Scene scene;
    scene.server.body[2'000'000] = '?';
    scene.run();
    expect(!scene.download->installed() && !fs::exists(scene.file) && !fs::exists(scene.part) &&
               scene.download->error().contains("damaged"), "a file with another checksum is never used");
  }
  {
    Scene scene;
    scene.server.body += "more";
    scene.run();
    expect(!scene.download->installed() && scene.download->error().contains("different file"), "nor one of another size");
  }
  {
    Scene scene;
    scene.server.status = 404;
    scene.run();
    expect(!scene.download->error().isEmpty() && (!fs::exists(scene.part) || fs::file_size(scene.part) == 0),
           "an error page is not a model");
  }
  {
    Scene scene;
    scene.server.server.close();
    scene.run();
    expect(!scene.download->error().isEmpty() && !scene.download->installed(), "offline is said");
  }
  {
    Scene scene;
    scene.model.bytes = qint64(1) << 60;
    scene.download = scene.open();
    scene.run();
    expect(scene.download->error().contains("not enough room") && scene.server.asked.isEmpty(),
           "a full disk is noticed before anything is fetched");
  }
  {
    Scene scene;
    fs::create_directories(scene.folder.parent_path());
    std::ofstream(scene.folder) << "in the way";
    scene.run();
    expect(scene.download->error().contains("could not be saved"), "a folder that cannot be made is said");
  }
}

} // namespace

// Under slow_lookup.cpp, where names ending in ".invalid" are asked of a name
// server that does not answer: 20 seconds each.
std::string lookups() {
  return readFile(std::getenv("WAM_TEST_LOOKUPS"));
}

// Cancels or quits while a host is being looked up, the first one or the one
// the first sends to, and leaves. The process has to end long before the lookup.
int quitDuringLookup(const std::string &when) {
  fs::remove(std::getenv("WAM_TEST_LOOKUPS"));
  Scene scene;
  scene.server.redirects = true;
  scene.server.elsewhere = "http://models.invalid/elsewhere";
  if (when == "first")
    scene.model.url = QUrl(QStringLiteral("https://models.invalid/model.bin"));
  scene.download = scene.open();
  scene.download->download();
  expect(pump([&] { return lookups().find("models.invalid") != std::string::npos; }), "the host was not asked for");
  const auto asked = std::chrono::steady_clock::now();
  if (when == "first") {
    scene.download->cancel();
    expect(pump([&] { return !scene.download->downloading(); }), "the download did not end");
    expect(scene.download->error().isEmpty(), "a cancel needs no message");
  }
  scene.download.reset();
  expect(std::chrono::steady_clock::now() - asked < 2s, "a cancel or a quit waits for no name server");
  return failures == 0 ? 0 : 1;
}

// One lookup for each host: Qt makes none of its own, which exit would wait for.
int countLookups() {
  fs::remove(std::getenv("WAM_TEST_LOOKUPS"));
  Scene scene;
  scene.model.url.setHost(QStringLiteral("localhost"));
  scene.download = scene.open();
  scene.run();
  expect(scene.download->installed(), scene.download->error().toStdString());
  expect(lookups() == "localhost\n", "asked for: " + lookups());
  return failures == 0 ? 0 : 1;
}

// Behind a proxy only the proxy may know the names of hosts outside.
void throughProxy() {
  Scene scene;
  const QUrl server = scene.model.url;
  scene.model.url.setHost(QStringLiteral("models.invalid"));
  scene.model.url.setPort(-1);
  QNetworkProxy::setApplicationProxy(
      QNetworkProxy(QNetworkProxy::HttpProxy, server.host(), static_cast<quint16>(server.port())));
  scene.download = scene.open();
  scene.run();
  QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
  expect(scene.download->installed() && scene.server.asked.size() == 1,
         "a proxy finds the host: " + scene.download->error().toStdString());
}

// --fetch FOLDER: the real model from the real server, by hand. Killed and
// started again, it goes on from where it was.
int fetchRealModel(const fs::path &folder) {
  wam::qt::CaptionModelDownload download(wam::qt::betterCaptionModel(), folder);
  int shown = -1;
  const auto show = [&] {
    if (const int percent = static_cast<int>(download.progress() * 100); percent != std::exchange(shown, percent))
      std::cout << percent << "%" << std::endl;
  };
  show();
  const auto started = std::chrono::steady_clock::now();
  QObject::connect(&download, &wam::qt::CaptionModelDownload::changed, [&] {
    show();
    if (!download.downloading())
      QCoreApplication::quit();
  });
  download.download();
  if (download.downloading())
    QCoreApplication::exec();
  std::cout << (download.installed() ? "installed" : download.error().toStdString()) << " after "
            << std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count() << " s\n";
  return download.installed() ? 0 : 1;
}

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (argc == 3 && std::string(argv[1]) == "--fetch")
    return fetchRealModel(argv[2]);
  if (argc == 3 && std::string(argv[1]) == "--quit-during-lookup")
    return quitDuringLookup(argv[2]);
  if (argc == 2 && std::string(argv[1]) == "--count-lookups")
    return countLookups();
  const auto &model = wam::qt::betterCaptionModel();
  expect(model.url.scheme() == "https" && model.url.path().contains(model.file) && model.sha256.size() == 64,
         "the real model is pinned and comes over https");
  whole();
  resumed();
  cancelled();
  refused();
  throughProxy();
  if (failures == 0)
    std::cout << "caption model download checks passed\n";
  return failures == 0 ? 0 : 1;
}
