#include "qt/audio_output.hpp"

#include <QVariantMap>

#include <algorithm>

namespace wam::qt {

#if !defined(Q_OS_MACOS)
std::unique_ptr<AudioDeviceSystem> makeSystemAudioDevices() { return {}; }
#endif

namespace {

// Device names are the system's, but still text from outside: no control
// characters, bounded.
QString cleanName(const QString &name, const QString &uid) {
  QString out;
  for (const QChar c : name)
    out.append(c.unicode() < 0x20 || c.unicode() == 0x7F ? QChar(u' ') : c);
  out = out.trimmed().left(128);
  return out.isEmpty() ? uid.left(64) : out;
}

} // namespace

AudioOutputModel::AudioOutputModel(std::unique_ptr<AudioDeviceSystem> system,
                                   QString uid, QString name, QObject *parent)
    : QObject(parent), system_(std::move(system)),
      selected_uid_(std::move(uid)), selected_name_(std::move(name)) {
  // System Default is already "auto"/0 on both engines. A saved device,
  // however, must be resolved before the first file can start playing.
  if (!selected_uid_.isEmpty())
    startMonitoring();
}

void AudioOutputModel::startMonitoring() {
  if (settled_)
    return;
  if (system_)
    system_->watch([this] { refresh(); });
  // A saved choice whose device is absent at launch is followed quietly.
  refresh();
}

void AudioOutputModel::refresh() {
  std::vector<AudioOutputDevice> next;
  for (const AudioOutputDevice &device :
       system_ ? system_->outputDevices() : std::vector<AudioOutputDevice>{}) {
    if (next.size() == kMaximumAudioOutputDevices)
      break;
    if (device.uid.isEmpty() || device.uid.size() > 512 ||
        std::any_of(next.begin(), next.end(),
                    [&](const AudioOutputDevice &seen) { return seen.uid == device.uid; }))
      continue;
    next.push_back({device.uid, cleanName(device.name, device.uid)});
  }
  devices_ = std::move(next);
  default_uid_ = system_ ? system_->defaultOutputUid() : QString();
  const bool first = !settled_;
  settled_ = true;
  // Finding out which device System Default is does not move it: what plays
  // already plays there.
  settle(!first, first && selected_uid_.isEmpty());
}

void AudioOutputModel::settle(bool announce, bool learning) {
  const auto found = std::find_if(devices_.begin(), devices_.end(), [this](const AudioOutputDevice &d) {
    return !selected_uid_.isEmpty() && d.uid == selected_uid_;
  });
  const bool present = found != devices_.end();
  if (present)
    selected_name_ = found->name;
  const bool was_missing = missing_;
  missing_ = !selected_uid_.isEmpty() && !present;
  const QString active = present ? selected_uid_ : QString();
  const QString effective = present ? active : default_uid_;
  const std::uint32_t native = system_ && !effective.isEmpty() ? system_->deviceId(effective) : 0;
  if (announce && missing_ && !was_missing)
    emit notice(QStringLiteral("“") + selected_name_ +
                QStringLiteral("” is not connected — playing through System Default."));
  else if (announce && was_missing && present)
    emit notice(QStringLiteral("Playing through “") + selected_name_ + QStringLiteral("”."));
  const bool moved = active != active_uid_ || native != native_device_;
  active_uid_ = active;
  native_device_ = native;
  emit changed();
  if (moved && !learning)
    emit outputChanged();
}

void AudioOutputModel::select(const QString &uid) {
  if (uid == selected_uid_) {
    emit changed(); // re-syncs a menu item that flipped its own check mark
    return;
  }
  if (!uid.isEmpty()) {
    startMonitoring();
    const auto found = std::find_if(devices_.begin(), devices_.end(),
                                    [&](const AudioOutputDevice &d) { return d.uid == uid; });
    if (found == devices_.end()) {
      emit changed();
      return;
    }
    selected_name_ = found->name;
  } else {
    selected_name_.clear();
  }
  selected_uid_ = uid;
  emit selectionChanged();
  settle(false);
}

QVariantList AudioOutputModel::devices() const {
  QVariantList list;
  for (const AudioOutputDevice &device : devices_)
    list.append(QVariantMap{{QStringLiteral("uid"), device.uid}, {QStringLiteral("name"), device.name}});
  return list;
}

QString AudioOutputModel::defaultName() const {
  for (const AudioOutputDevice &device : devices_)
    if (device.uid == default_uid_)
      return device.name;
  return {};
}

QString AudioOutputModel::mpvDevice() const {
  return active_uid_.isEmpty() ? QStringLiteral("auto") : QStringLiteral("coreaudio/") + active_uid_;
}

} // namespace wam::qt
