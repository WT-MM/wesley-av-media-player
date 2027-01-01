#include "caption_model_download.hpp"

#include "file_work.hpp"
#include "keep_awake.hpp"
#include "state_store.hpp"

#include <QCryptographicHash>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QHostInfo>
#include <QLocale>
#include <QLockFile>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTimer>

#include <chrono>
#include <functional>
#include <future>
#include <optional>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace wam::qt {
namespace {

// Left free beside the model: a full system disk breaks more than captions.
constexpr qint64 kSpareBytes = 500'000'000;
// No byte for this long is a lost connection.
constexpr int kStallMilliseconds = 30'000;

QString pathText(const std::filesystem::path &path) {
#ifdef _WIN32
  return QString::fromStdWString(path.wstring());
#else
  return QFile::decodeName(path.c_str());
#endif
}

qint64 fileSize(const std::filesystem::path &path) {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  return error ? 0 : static_cast<qint64>(size);
}

std::filesystem::path partOf(std::filesystem::path path) { return path += ".part"; }

QString gigabytes(qint64 bytes) {
  return QLocale::c().toString(static_cast<double>(bytes) / 1e9, 'f', 1) + QStringLiteral("\u00a0GB");
}

// The host Qt will look up to reach `url`: behind a proxy, the proxy.
QString hostToReach(const QUrl &url) {
  const auto proxies = QNetworkProxyFactory::proxyForQuery(QNetworkProxyQuery(url));
  return proxies.isEmpty() || proxies.first().hostName().isEmpty() ? url.host() : proxies.first().hostName();
}

// Whether `host` has an address; nothing after a cancel. Asked on the pool that
// exit does not wait for, because a dead name server answers nobody for a long
// time and exit would wait for a lookup of Qt's own. Qt keeps this answer for a
// minute, so connecting asks nothing more.
std::optional<bool> findHost(const QString &host, const std::atomic<bool> &cancelled) {
  if (!QHostAddress(host).isNull())
    return true;
  const auto found = std::make_shared<std::promise<bool>>();
  auto answer = found->get_future();
  fileWorkPool().start([found, host] {
    found->set_value(QHostInfo::fromName(host).error() == QHostInfo::NoError);
  });
  while (answer.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout)
    if (cancelled)
      return std::nullopt;
  return answer.get();
}

// Fetches what is missing of `part`. Returns why it stopped early; empty when
// the file is whole, and after a cancel.
QString fetch(const CaptionModel &model, const std::filesystem::path &part, const std::atomic<bool> &cancelled,
              const std::function<void(qint64)> &received) {
  const QString broken = QStringLiteral("The download stopped: %1. What has arrived is kept.");
  const auto unknown = [&](const QString &host) {
    return broken.arg(QStringLiteral("%1 was not found. Is this computer online?").arg(host));
  };
  QFile file(pathText(part));
  if (!file.open(QIODevice::ReadWrite) || !file.seek(file.size()))
    return QStringLiteral("The download could not be saved: %1.").arg(file.errorString());
  const qint64 missing = model.bytes - file.size();
  if (missing == 0)
    return {};
  const QStorageInfo disk(pathText(part.parent_path()));
  if (disk.isValid() && disk.bytesAvailable() < missing + kSpareBytes)
    return QStringLiteral("There is not enough room: %1 are needed and %2 are free.")
        .arg(gigabytes(missing + kSpareBytes), gigabytes(disk.bytesAvailable()));

  const QString host = hostToReach(model.url);
  if (const auto found = findHost(host, cancelled); !found.value_or(false))
    return found ? unknown(host) : QString();
  QNetworkAccessManager network;
  QNetworkRequest request(model.url);
  request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);
  // Qt would name itself and the user's language.
  request.setRawHeader("User-Agent", "WAM");
  request.setRawHeader("Accept-Language", "*");
  request.setRawHeader("Accept-Encoding", "identity");
  request.setTransferTimeout(kStallMilliseconds);
  const qint64 start = file.size();
  if (start > 0)
    request.setRawHeader("Range", "bytes=" + QByteArray::number(start) + "-");

  QString problem;
  bool begun = false;
  const std::unique_ptr<QNetworkReply> reply(network.get(request));
  reply->setReadBufferSize(4 << 20); // A slow disk slows the download, not fills the memory.
  const auto stop = [&](const QString &why) {
    problem = why;
    reply->abort();
  };
  const auto take = [&] {
    if (!problem.isEmpty() || reply->error() != QNetworkReply::NoError)
      return;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status != 200 && status != 206)
      return;
    // A server that does not know ranges sends everything again.
    if (!std::exchange(begun, true) && status == 200 && (!file.resize(0) || !file.seek(0)))
      return stop(QStringLiteral("The download could not be saved: %1.").arg(file.errorString()));
    const QByteArray bytes = reply->readAll();
    if (file.pos() + bytes.size() > model.bytes)
      return stop(QStringLiteral("The server sent a different file than WAM expects."));
    if (file.write(bytes) != bytes.size())
      return stop(QStringLiteral("The download could not be saved: %1.").arg(file.errorString()));
    received(file.pos());
  };
  QEventLoop loop;
  // The host answers from another one. Never from https to http.
  QObject::connect(reply.get(), &QNetworkReply::redirected, &loop, [&](const QUrl &url) {
    if (url.scheme() != model.url.scheme() && url.scheme() != QLatin1StringView("https"))
      return stop(broken.arg(QStringLiteral("%1 sent it to an address that is not secure").arg(model.url.host())));
    const QString next = hostToReach(url);
    if (const auto found = findHost(next, cancelled); !found.value_or(false))
      return stop(found ? unknown(next) : QString());
    emit reply->redirectAllowed();
  });
  QObject::connect(reply.get(), &QNetworkReply::readyRead, &loop, take);
  QObject::connect(reply.get(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
  QTimer poll;
  QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
    if (cancelled)
      reply->abort();
  });
  poll.start(50);
  if (!reply->isFinished())
    loop.exec();
  if (cancelled)
    return {};
  take();
  if (!file.flush() && problem.isEmpty())
    problem = QStringLiteral("The download could not be saved: %1.").arg(file.errorString());
  if (!problem.isEmpty())
    return problem;
  if (reply->error() != QNetworkReply::NoError)
    return broken.arg(reply->error() == QNetworkReply::OperationCanceledError
                          ? QStringLiteral("nothing arrived for %1 seconds").arg(kStallMilliseconds / 1000)
                          : reply->errorString());
  return file.size() == model.bytes ? QString()
                                    : broken.arg(QStringLiteral("the connection was closed early"));
}

bool hasChecksum(const std::filesystem::path &path, const QByteArray &sha256, const std::atomic<bool> &cancelled) {
  QFile file(pathText(path));
  if (!file.open(QIODevice::ReadOnly))
    return false;
  QCryptographicHash hash(QCryptographicHash::Sha256);
  QByteArray block(1 << 20, Qt::Uninitialized);
  for (qint64 count; !cancelled && (count = file.read(block.data(), block.size())) > 0;)
    hash.addData(QByteArrayView(block.constData(), count));
#ifndef _WIN32
  // On the disk before it gets its name, or a power cut could leave the name
  // on an empty file.
  ::fsync(file.handle());
#endif
  return hash.result().toHex() == sha256;
}

} // namespace

const CaptionModel &betterCaptionModel() {
  // large-v3-turbo with its f16 weights, as published. The q5_0 variant is
  // 574,041,195 bytes, SHA-256
  // 394221709cd5ad1f40c46e6031ca61bce88931e6e088c188294c6d5a55ffa7e2.
  static const CaptionModel model{
      QStringLiteral("ggml-large-v3-turbo.bin"),
      QUrl(QStringLiteral("https://huggingface.co/ggerganov/whisper.cpp/resolve/"
                          "5359861c739e955e79d9a303bcbc70fb988958b1/ggml-large-v3-turbo.bin")),
      1'624'555'275, "1fc70f774d38eb169993ac391eea357ef47c88757ef72ee5943879b7e8e2bc69"};
  return model;
}

std::filesystem::path captionModelFolder() {
#ifdef __APPLE__
  return ::wam::StateStore::defaultPath().parent_path() / "models";
#else
  // Not beside the settings: on Windows those roam with the user's account.
  const QString data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
#ifdef _WIN32
  return std::filesystem::path(data.toStdWString()) / "WAM" / "models";
#else
  return std::filesystem::path(QFile::encodeName(data).constData()) / "wam" / "models";
#endif
#endif
}

std::filesystem::path CaptionModelDownload::installedModel() {
  const auto path = captionModelFolder() / betterCaptionModel().file.toStdString();
  return fileSize(path) == betterCaptionModel().bytes ? path : std::filesystem::path();
}

CaptionModelDownload::CaptionModelDownload(QObject *parent)
    : CaptionModelDownload(betterCaptionModel(), captionModelFolder(), parent) {}

CaptionModelDownload::CaptionModelDownload(CaptionModel model, std::filesystem::path folder, QObject *parent)
    : QObject(parent), model_(std::move(model)), folder_(std::move(folder)) {
  look();
}

CaptionModelDownload::~CaptionModelDownload() {
  cancel();
  if (thread_)
    thread_->wait();
}

void CaptionModelDownload::look() {
  const auto path = folder_ / model_.file.toStdString();
  installed_ = fileSize(path) == model_.bytes;
  received_ = installed_ ? model_.bytes : fileSize(partOf(path));
}

double CaptionModelDownload::progress() const {
  return std::min(1.0, static_cast<double>(received_) / static_cast<double>(model_.bytes));
}

QString CaptionModelDownload::size() const { return gigabytes(model_.bytes); }

void CaptionModelDownload::download() {
  if (thread_ || installed_)
    return;
  error_.clear();
  cancel_ = std::make_shared<std::atomic<bool>>(false);
  const auto told = std::make_shared<QString>();
  thread_.reset(QThread::create([this, told, cancelled = cancel_, model = model_, folder = folder_] {
    const ::wam::KeepAwake awake;
    const auto path = folder / model.file.toStdString();
    const auto part = partOf(path);
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    // Two copies of WAM would write into each other's file.
    QLockFile lock(pathText(part) + QStringLiteral(".lock"));
    lock.setStaleLockTime(0);
    if (!lock.tryLock(0)) {
      *told = lock.error() == QLockFile::LockFailedError
                  ? QStringLiteral("Another copy of WAM is downloading it already.")
                  : QStringLiteral("The download could not be saved in %1.").arg(pathText(folder));
      return;
    }
    if (fileSize(part) > model.bytes)
      std::filesystem::remove(part, error);
    int percent = -1;
    *told = fetch(model, part, *cancelled, [&](qint64 received) {
      if (const int now = static_cast<int>(received * 1000 / model.bytes); now != std::exchange(percent, now))
        QMetaObject::invokeMethod(this, [this, received] {
          received_ = received;
          emit changed();
        });
    });
    if (!told->isEmpty() || *cancelled)
      return;
    const bool right = hasChecksum(part, model.sha256, *cancelled);
    if (*cancelled)
      return;
    if (!right) {
      std::filesystem::remove(part, error);
      *told = QStringLiteral("The download was damaged, so it was deleted. Please try again.");
      return;
    }
    std::filesystem::rename(part, path, error);
    if (error)
      *told = QStringLiteral("The download could not be put in place: %1.").arg(QString::fromStdString(error.message()));
  }));
  connect(thread_.get(), &QThread::finished, this, [this, told] {
    thread_.release()->deleteLater();
    error_ = *told;
    look();
    emit changed();
  });
  thread_->start(QThread::LowPriority);
  emit changed();
}

void CaptionModelDownload::cancel() {
  if (cancel_)
    *cancel_ = true;
}

void CaptionModelDownload::remove() {
  if (thread_)
    return;
  const auto path = folder_ / model_.file.toStdString();
  std::error_code error, ignored;
  std::filesystem::remove(path, error);
  std::filesystem::remove(partOf(path), ignored);
  error_ = error ? QStringLiteral("The model could not be deleted: %1.").arg(QString::fromStdString(error.message()))
                 : QString();
  look();
  emit changed();
}

} // namespace wam::qt
