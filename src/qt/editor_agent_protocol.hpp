#pragma once
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace wam::agent {
inline QJsonObject error(const QString &code, const QString &message) {
  return {{"ok", false}, {"error", QJsonObject{{"code", code}, {"message", message}}}};
}
inline QJsonObject result(QJsonValue value = true) { return {{"ok", true}, {"result", value}}; }
// The same signatures drive offline discovery and server-side validation.
// A trailing '?' marks an optional argument.
inline const QJsonObject &commands() {
  static const QJsonObject table{
      {"summary", QJsonObject{}},
      {"tracks", QJsonObject{}},
      {"clips", QJsonObject{{"track?", "id"}}},
      {"markers", QJsonObject{}},
      {"playhead", QJsonObject{}},
      {"selection", QJsonObject{}},
      {"seek", QJsonObject{{"at", "seconds"}}},
      {"select", QJsonObject{{"ids", "id[]"}}},
      {"add-marker", QJsonObject{{"at", "seconds"}, {"name?", "text"}, {"colour?", "colour"}}},
      {"insert-clip", QJsonObject{{"source", "id"}, {"track", "id"}, {"at", "seconds"}}},
      {"move-clip", QJsonObject{{"id", "id"}, {"track", "id"}, {"at", "seconds"}}},
      {"trim-clip", QJsonObject{{"id", "id"}, {"edge", "start|end"}, {"at", "seconds"}}},
      {"delete-clip", QJsonObject{{"id", "id"}, {"ripple?", "boolean"}}},
      {"set-clip-property", QJsonObject{{"id", "id"},
                                        {"property", "label|speed|gainDb|fadeIn|fadeOut|opacity|scale|x|y"},
                                        {"value", "number"}}},
      {"undo", QJsonObject{}},
      {"redo", QJsonObject{}},
      {"save", QJsonObject{{"path?", "path"}}},
      {"export-start", QJsonObject{{"path", "path"}}}};
  return table;
}
inline QJsonObject help() {
  return {
      {"version", 1},
      {"usage", "wamctl COMMAND '[JSON argument object]'"},
      {"transport", "WAM_EDITOR_SOCKET; one newline-delimited JSON request/response per connection"},
      {"ids", "Positive integer IDs from summary.sources, tracks or clips; track means stable track ID"},
      {"units", "Seconds from timeline start, rounded to project frames. Clip in/out are source seconds."},
      {"types", "id[] is a list of clip IDs; ? means optional; | separates choices; colour is 0..7; path is absolute"},
      {"properties", QJsonObject{{"speed", "25..400 percent"},
                                 {"gainDb", "-60..12 dB"},
                                 {"label", "integer 0..7"},
                                 {"opacity", "0..1"},
                                 {"scale", "0.05..4"},
                                 {"x", "-1..1"},
                                 {"y", "-1..1"},
                                 {"fadeIn", "seconds"},
                                 {"fadeOut", "seconds"}}},
      {"response",
       "Success has ok=true and result; failure has ok=false and error.{code,message}, with nonzero exit status"},
      {"history", "Each successful edit or workspace write adds one shared Undo step. Save restores a checkpoint; "
                  "export withdraws a job. Delivered files persist."},
      {"results",
       QJsonObject{{"summary", "Project metadata, sources, counts, history, exportSuffix and exports"},
                   {"tracks", "Tracks with stable id, name, kind, lock and switches"},
                   {"clips", "Clips with id, source, track, position, duration, in/out and properties"},
                   {"markers", "Markers ordered by timeline seconds; clip=0 denotes a timeline marker"},
                   {"playhead", "Timeline seconds"},
                   {"selection", "Selected clip IDs"},
                   {"insert-clip", "New primary clip ID; ripple insert includes linked audio"},
                   {"export-start", "Queue receipt with id and state; path must end in summary.exportSuffix"},
                   {"other writes", "true"}}},
      {"commands", commands()}};
}
} // namespace wam::agent
