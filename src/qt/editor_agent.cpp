#include "editor_agent.hpp"
#include "editor_agent_protocol.hpp"
#include "editor_controller.hpp"
#include <QDir>
#include <QFileInfo>
#include <QLocalSocket>
#include <QSet>
#include <QTimer>
#include <QUuid>
#include <cmath>
#include <sys/stat.h>

namespace wam::qt {
using namespace wam::agent;
namespace ed = wam::editor;
namespace {
constexpr int requestLimit = 64 * 1024;
bool valid(const QJsonValue &v, const QString &type) {
  const double n = v.toDouble();
  if (type == "id")
    return v.isDouble() && n == v.toInt(-1) && n > 0;
  if (type == "seconds")
    return v.isDouble() && n >= 0 && n <= ed::toSeconds(ed::kMaximumTicks);
  if (type == "colour")
    return v.isDouble() && n == v.toInt(-1) && n >= 0 && n <= 7;
  if (type == "id[]") {
    if (!v.isArray())
      return false;
    for (const auto &id : v.toArray())
      if (!valid(id, "id"))
        return false;
    return true;
  }
  if (type == "text")
    return v.isString() && v.toString().size() <= 256 && !v.toString().contains(QChar::Null);
  if (type == "path")
    return v.isString() && QDir::isAbsolutePath(v.toString()) && !v.toString().contains(QChar::Null);
  if (type == "number")
    return v.isDouble() && std::isfinite(n);
  if (type == "boolean")
    return v.isBool();
  return v.isString() && type.split('|').contains(v.toString());
}
} // namespace

EditorAgent::EditorAgent(EditorController &editor)
    : QObject(&editor), editor_(editor), directory_(QDir::tempPath() + "/wam-XXXXXX") {
  if (!directory_.isValid())
    return;
  server_.setSocketOptions(QLocalServer::UserAccessOption);
  const auto name = directory_.filePath("editor.sock");
  if (!server_.listen(name))
    return;
  if (::chmod(QFile::encodeName(name).constData(), 0600) < 0) {
    server_.close();
    return;
  }
  connect(&server_, &QLocalServer::newConnection, this, [this] {
    while (auto *client = server_.nextPendingConnection()) {
      client->setReadBufferSize(requestLimit + 1);
      connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
      // Only live clients have a deadline. The listening socket has no timer.
      QTimer::singleShot(30000, client, [client] { client->abort(); });
      auto receive = [this, client] {
        if (client->property("answered").toBool())
          return;
        if (client->bytesAvailable() <= requestLimit && !client->canReadLine())
          return;
        client->setProperty("answered", true);
        auto reply = error("invalid_request", "Expected one JSON object followed by newline (64 KiB maximum)");
        if (client->bytesAvailable() <= requestLimit) {
          const auto doc = QJsonDocument::fromJson(client->readAll().trimmed());
          if (doc.isObject())
            reply = execute(doc.object());
        }
        client->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
        client->disconnectFromServer();
      };
      connect(client, &QLocalSocket::readyRead, client, receive);
      receive();
    }
  });
}

QJsonObject EditorAgent::selectionRecord() const {
  return {
      {"op", "select"}, {"ids", QJsonArray::fromVariantList(editor_.selection())}, {"primary", editor_.selectedClip()}};
}

QJsonObject EditorAgent::saveRecord() const {
  return {{"op", "checkpoint"},
          {"path", editor_.project_path_},
          {"saved", QString::fromStdString(ed::serialize(editor_.saved_))}};
}

void EditorAgent::record(const QJsonObject &inverse) {
  editor_.project_.recordWorkspace(QJsonDocument(inverse).toJson(QJsonDocument::Compact).toStdString());
  emit editor_.timelineChanged();
}

// Reversible workspace operations use the same bounded history as timeline
// edits. The returned record is the inverse of the state actually restored.
std::optional<std::string> EditorAgent::restore(std::string_view bytes) {
  const auto record = QJsonDocument::fromJson(QByteArray::fromRawData(bytes.data(), qsizetype(bytes.size()))).object();
  const auto op = record["op"].toString();
  auto &e = editor_;
  QJsonObject inverse;
  if (op == "seek") {
    inverse = {{"op", "seek"}, {"at", e.playhead()}};
    e.setPlayhead(record["at"].toDouble());
  } else if (op == "select") {
    inverse = selectionRecord();
    std::vector<std::uint32_t> ids;
    for (const auto &id : record["ids"].toArray())
      if (e.project_.clip(id.toInt()))
        ids.push_back(id.toInt());
    const int primary = record["primary"].toInt();
    e.replaceSelection(std::move(ids), e.project_.clip(primary) ? primary : 0);
  } else if (op == "checkpoint") {
    auto saved = ed::parse(record["saved"].toString().toStdString());
    if (!saved)
      return std::nullopt;
    inverse = saveRecord();
    e.saved_ = std::move(*saved);
    e.project_path_ = record["path"].toString();
    if (!e.dirty())
      e.clearAutosave();
    else
      e.autosaved_revision_ = 0;
    emit e.projectChanged();
  } else if (op == "withdraw") {
    const auto id = record["id"].toString();
    auto it = std::find_if(e.queue_.begin(), e.queue_.end(), [&](const auto &job) { return job.requestId == id; });
    if (it == e.queue_.end()) {
      inverse = {{"op", "cleared"}}; // Already removed by the UI's Clear Finished command.
    } else {
      const int index = int(it - e.queue_.begin());
      inverse = {{"op", "enqueue"},           {"id", id},           {"path", it->destination.toLocalFile()},
                 {"preset", int(it->preset)}, {"state", it->state}, {"message", it->message},
                 {"progress", it->progress},  {"index", index}};
      if (it->state == "running" || it->state == "waiting")
        inverse.insert("project", QString::fromStdString(ed::serialize(it->timeline)));
      if (e.queue_running_ == index) {
        e.cancelExport();
        e.queue_running_ = -1;
      } else if (e.queue_running_ > index)
        --e.queue_running_;
      e.queue_.erase(it);
      emit e.exportQueueChanged();
    }
  } else if (op == "enqueue") {
    EditorController::QueuedExport job;
    job.requestId = record["id"].toString();
    job.destination = QUrl::fromLocalFile(record["path"].toString());
    job.preset = static_cast<ed::TimelinePreset>(record["preset"].toInt());
    job.state = record["state"].toString();
    job.progress = record["progress"].toDouble();
    job.message = record["message"].toString();
    if (job.state == "running" || job.state == "waiting") {
      if (QFileInfo::exists(job.destination.toLocalFile())) {
        e.setStatus(tr("The export destination is now occupied."));
        return std::nullopt;
      }
      auto snapshot = ed::parse(record["project"].toString().toStdString());
      if (!snapshot)
        return std::nullopt;
      job.timeline = std::move(*snapshot);
      job.state = "waiting";
      job.progress = 0;
    }
    inverse = {{"op", "withdraw"}, {"id", job.requestId}};
    int index = std::clamp(record["index"].toInt(), 0, int(e.queue_.size()));
    if (e.queue_running_ >= index)
      ++e.queue_running_;
    e.queue_.insert(e.queue_.begin() + index, std::move(job));
    emit e.exportQueueChanged();
    if (!e.exporting())
      e.startQueued();
  } else if (op == "cleared")
    inverse = record;
  else
    return std::nullopt;
  return QJsonDocument(inverse).toJson(QJsonDocument::Compact).toStdString();
}

QJsonObject EditorAgent::execute(const QJsonObject &request) {
  const auto cmd = request["command"].toString();
  if (!commands().contains(cmd))
    return error("unknown_command", "See wamctl help --json");
  if (request.size() != 2 || !request["args"].isObject())
    return error("invalid_request", "Expected command and args");
  const auto args = request["args"].toObject();
  const auto spec = commands()[cmd].toObject();
  auto remaining = args;
  for (auto it = spec.begin(); it != spec.end(); ++it) {
    auto key = it.key();
    const bool optional = key.endsWith('?');
    if (optional)
      key.chop(1);
    if (optional && !remaining.contains(key))
      continue;
    if (!valid(remaining.take(key), it.value().toString()))
      return error("invalid_arguments", "Expected " + it.value().toString() + " for " + key);
  }
  if (!remaining.empty())
    return error("invalid_arguments", "Unexpected argument " + remaining.keys().first());

  auto &e = editor_;
  const auto &t = e.project_.timeline();
  const auto at = args["at"].toDouble();
  const int id = args["id"].toInt();
  const auto *clip = e.project_.clip(id);
  if (id && !clip)
    return error("missing_clip", "Unknown clip ID");
  int track = -1;
  if (args.contains("track")) {
    for (size_t i = 0; i < t.tracks.size(); ++i)
      if (t.tracks[i].id == unsigned(args["track"].toInt()))
        track = int(i);
    if (track < 0)
      return error("missing_track", "Unknown track ID");
  }
  if (cmd == "summary") {
    int clipCount = 0;
    for (const auto &lane : t.tracks)
      clipCount += int(lane.clips.size());
    return result(QJsonObject{{"name", e.projectName()},
                              {"path", e.project_path_},
                              {"duration", e.duration()},
                              {"width", t.width},
                              {"height", t.height},
                              {"trackCount", int(t.tracks.size())},
                              {"clipCount", clipCount},
                              {"frameDuration", e.frameDuration()},
                              {"dirty", e.dirty()},
                              {"canUndo", e.canUndo()},
                              {"canRedo", e.canRedo()},
                              {"exportSuffix", e.exportSuffix()},
                              {"sources", QJsonArray::fromVariantList(e.media())},
                              {"exports", QJsonArray::fromVariantList(e.exportQueue())}});
  }
  if (cmd == "tracks")
    return result(QJsonArray::fromVariantList(e.trackSummaries()));
  if (cmd == "clips") {
    QJsonArray rows;
    for (size_t i = 0; i < t.tracks.size(); ++i) {
      if (track >= 0 && int(i) != track)
        continue;
      for (const auto &c : t.tracks[i].clips)
        rows.append(QJsonObject{{"id", int(c.id)},
                                {"track", int(t.tracks[i].id)},
                                {"source", int(c.media)},
                                {"in", ed::toSeconds(c.in)},
                                {"out", ed::toSeconds(c.out)},
                                {"position", ed::toSeconds(c.start)},
                                {"duration", ed::toSeconds(c.duration())},
                                {"link", int(c.link)},
                                {"label", int(c.label)},
                                {"speed", c.speed * 100.0 / ed::kSpeedUnity},
                                {"gainDb", c.gain_cdb / 100.0},
                                {"fadeIn", ed::toSeconds(c.fade_in)},
                                {"fadeOut", ed::toSeconds(c.fade_out)},
                                {"x", double(c.pos_x) / ed::kPlacementUnity},
                                {"y", double(c.pos_y) / ed::kPlacementUnity},
                                {"scale", double(c.scale) / ed::kPlacementUnity},
                                {"opacity", double(c.opacity) / ed::kPlacementUnity}});
    }
    return result(rows);
  }
  if (cmd == "markers")
    return result(QJsonArray::fromVariantList(e.markers()));
  if (cmd == "playhead")
    return result(e.playhead());
  if (cmd == "selection")
    return result(QJsonArray::fromVariantList(e.selection()));

  bool ok = false;
  if (cmd == "seek" || cmd == "select") {
    if (cmd == "seek" && at > e.duration())
      return error("out_of_range", "Seek exceeds timeline duration");
    const auto before = cmd == "select" ? selectionRecord() : QJsonObject{{"op", "seek"}, {"at", e.playhead()}};
    if (cmd == "seek")
      e.setPlayhead(at);
    else {
      QSet<std::uint32_t> seen;
      std::vector<std::uint32_t> ids;
      std::uint32_t primary = 0;
      for (const auto &v : args["ids"].toArray()) {
        primary = v.toInt();
        const auto *c = e.project_.clip(primary);
        if (!c)
          return error("missing_clip", "Unknown clip ID");
        for (auto candidate : {primary, c->link})
          if (candidate && !seen.contains(candidate)) {
            ids.push_back(candidate);
            seen.insert(candidate);
          }
      }
      e.replaceSelection(std::move(ids), primary);
    }
    record(before);
    return result();
  }
  if (clip && clip->link &&
      (cmd == "move-clip" || cmd == "trim-clip" || (cmd == "set-clip-property" && args["property"] == "speed")) &&
      !e.editable(clip->link))
    return error("locked", "The linked clip is on a locked track");
  if (cmd == "add-marker") {
    const auto tick = ed::snapToFrame(at, t.rate);
    for (const auto &m : t.markers)
      if (m.at == tick)
        return error("occupied", "A timeline marker already occupies this frame");
    ok = e.setMarker(at, args["colour"].toInt(), args["name"].toString());
  } else if (cmd == "insert-clip") {
    if (!t.findMedia(args["source"].toInt()))
      return error("missing_source", "Unknown source ID");
    // Insert exactly as a ripple-mode drop, irrespective of the current toolbar mode.
    ok = e.placeMedia(args["source"].toInt(), track, at, false);
    if (ok)
      return result(e.selectedClip());
  } else if (cmd == "move-clip") {
    ok = !t.tracks[track].flags.locked && e.moveClip(id, track, at);
  } else if (cmd == "trim-clip") {
    ok = args["edge"] == "start" ? e.trimClipStart(id, at) : e.trimClipEnd(id, at);
  } else if (cmd == "delete-clip") {
    std::vector<std::uint32_t> ids{unsigned(id)};
    if (clip->link)
      ids.push_back(clip->link);
    ok = e.removeClips(ids, args["ripple"].toBool());
  } else if (cmd == "set-clip-property") {
    const auto key = args["property"].toString();
    const double v = args["value"].toDouble();
    if (key == "speed")
      ok = v >= 25 && v <= 400 && e.setClipSpeed(id, v);
    else if (key == "label")
      ok = v >= 0 && v <= 7 && std::floor(v) == v && e.setClipLabel(id, int(v));
    else if (key == "gainDb" || key == "fadeIn" || key == "fadeOut") {
      const double gain = key == "gainDb" ? v : clip->gain_cdb / 100.0;
      const double in = key == "fadeIn" ? v : ed::toSeconds(clip->fade_in);
      const double out = key == "fadeOut" ? v : ed::toSeconds(clip->fade_out);
      ok = gain >= -60 && gain <= 12 && in >= 0 && out >= 0 && in + out <= ed::toSeconds(clip->duration()) &&
           e.setClipSound(id, gain, in, out);
    } else {
      const double unit = ed::kPlacementUnity;
      const double x = key == "x" ? v : clip->pos_x / unit, y = key == "y" ? v : clip->pos_y / unit;
      const double scale = key == "scale" ? v : clip->scale / unit,
                   opacity = key == "opacity" ? v : clip->opacity / unit;
      ok = std::abs(x) <= 1 && std::abs(y) <= 1 && scale >= 0.05 && scale <= 4 && opacity >= 0 && opacity <= 1 &&
           e.setClipPlacement(id, x, y, scale, opacity);
    }
  } else if (cmd == "undo" || cmd == "redo") {
    ok = e.stepHistory(cmd == "redo");
  } else if (cmd == "save" || cmd == "export-start") {
    const auto path = args.contains("path") ? args["path"].toString() : e.project_path_;
    if (path.isEmpty())
      return error("invalid_path", "Supply an absolute path for an untitled project");
    const QFileInfo dest(path);
    if (!dest.dir().exists() || dest.isDir())
      return error("invalid_path", "Choose a file in an existing folder");
    if (ed::serialize(t).size() > ed::kMaximumProjectBytes)
      return error("project_too_large", "Timeline exceeds the project file size limit");
    if (cmd == "save") {
      if (args.contains("path") && dest.suffix() != "wamedit")
        return error("invalid_path", "Expected a .wamedit file");
      const auto before = saveRecord();
      ok = e.saveProjectAs(QUrl::fromLocalFile(path));
      if (ok)
        record(before);
    } else {
      if (dest.exists() || !path.endsWith(e.exportSuffix(), Qt::CaseInsensitive) || !e.duration())
        return error("invalid_export",
                     "Expected a nonempty timeline and a new output file ending in " + e.exportSuffix());
      for (const auto &job : e.queue_)
        if ((job.state == "waiting" || job.state == "running") && QFileInfo(job.destination.toLocalFile()) == dest)
          return error("occupied", "An export is already targeting this file");
      e.exportTo(QUrl::fromLocalFile(path));
      if (e.queue_.back().state == "failed") {
        e.queue_.pop_back();
        emit e.exportQueueChanged();
        return error("export_failed", e.status());
      }
      const auto token = QUuid::createUuid().toString(QUuid::WithoutBraces);
      e.queue_.back().requestId = token;
      record({{"op", "withdraw"}, {"id", token}});
      return result(QJsonObject{{"id", token}, {"state", e.queue_.back().state}});
    }
  }
  return ok ? result() : error("rejected", "The editor could not apply " + cmd + " to the current project");
}
} // namespace wam::qt
