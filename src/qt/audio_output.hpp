#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace wam::qt {

// One audio output device: CoreAudio's persistent UID and its name.
struct AudioOutputDevice {
  QString uid;
  QString name;
  bool operator==(const AudioOutputDevice &) const = default;
};

// The platform's output devices (src/qt/macos/audio_devices.mm), behind a
// seam so tests run against FakeAudioDevices and never touch the real
// audio configuration.
class AudioDeviceSystem {
public:
  virtual ~AudioDeviceSystem() = default;
  // Devices with output streams, in the system's order, at most
  // kMaximumAudioOutputDevices.
  [[nodiscard]] virtual std::vector<AudioOutputDevice> outputDevices() const = 0;
  // The current system default output's UID, empty when unknown.
  [[nodiscard]] virtual QString defaultOutputUid() const = 0;
  // The CoreAudio AudioDeviceID for `uid`, 0 when it is not present.
  [[nodiscard]] virtual std::uint32_t deviceId(const QString &uid) const = 0;
  // `changed` runs on the GUI thread whenever the device list or the
  // default output changes (devices arriving or leaving).
  virtual void watch(std::function<void()> changed) = 0;
};

inline constexpr std::size_t kMaximumAudioOutputDevices = 64;

// null where the platform has none to offer (the model then lists only
// System Default).
[[nodiscard]] std::unique_ptr<AudioDeviceSystem> makeSystemAudioDevices();

// Test launches: devices are whatever the `audiodevices` seam verb says.
// No fake device is ever bound to real hardware: deviceId answers 0, except
// that kRealDefaultUid resolves (through `resolveRealDefault`) to the
// device the system already plays through, so a round can exercise the
// native HAL binding without moving any audio anywhere new.
class FakeAudioDevices final : public AudioDeviceSystem {
public:
  static constexpr const char *kRealDefaultUid = "wam-test-real-default";
  std::vector<AudioOutputDevice> outputDevices() const override { return devices; }
  QString defaultOutputUid() const override {
    return devices.empty() ? QString() : devices.front().uid;
  }
  std::uint32_t deviceId(const QString &uid) const override {
    return uid == QLatin1String(kRealDefaultUid) && resolveRealDefault ? resolveRealDefault() : 0;
  }
  std::function<std::uint32_t()> resolveRealDefault;
  void watch(std::function<void()> changed) override { changed_ = std::move(changed); }
  void set(std::vector<AudioOutputDevice> next) {
    devices = std::move(next);
    if (changed_)
      changed_();
  }
  std::vector<AudioOutputDevice> devices;

private:
  std::function<void()> changed_;
};

// The app's output device choice: System Default (follows the system's
// default as it changes) or one device by UID. A chosen device that leaves
// is followed by System Default with a notice, and taken back when it
// returns; the choice itself is kept (by UID, with its name for the menu).
class AudioOutputModel final : public QObject {
  Q_OBJECT
  // [{uid, name}] of the present devices, in system order.
  Q_PROPERTY(QVariantList devices READ devices NOTIFY changed)
  // The choice: empty for System Default.
  Q_PROPERTY(QString selectedUid READ selectedUid NOTIFY changed)
  Q_PROPERTY(QString selectedName READ selectedName NOTIFY changed)
  // True when the chosen device is not here (playing through the default).
  Q_PROPERTY(bool selectedMissing READ selectedMissing NOTIFY changed)
  // The system default's name, for "System Default (MacBook Speakers)".
  Q_PROPERTY(QString defaultName READ defaultName NOTIFY changed)

public:
  AudioOutputModel(std::unique_ptr<AudioDeviceSystem> system, QString uid,
                   QString name, QObject *parent = nullptr);

  [[nodiscard]] QVariantList devices() const;
  [[nodiscard]] QString selectedUid() const { return selected_uid_; }
  [[nodiscard]] QString selectedName() const { return selected_name_; }
  [[nodiscard]] bool selectedMissing() const { return missing_; }
  [[nodiscard]] QString defaultName() const;
  // mpv's audio-device and the effective native AudioDeviceID (0 if unknown).
  // The ID detects a moved default even when mpvDevice() stays "auto".
  [[nodiscard]] QString mpvDevice() const;
  [[nodiscard]] std::uint32_t nativeDevice() const { return native_device_; }
  [[nodiscard]] AudioDeviceSystem *system() const noexcept { return system_.get(); }

  // "" chooses System Default. An unknown UID is ignored.
  Q_INVOKABLE void select(const QString &uid);
  // Lists the devices and follows them from now on. Called once the first file
  // has loaded, or when the Output Device menu first opens.
  Q_INVOKABLE void startMonitoring();

signals:
  void changed();
  // The device the engines should use changed (choice, removal, return).
  void outputChanged();
  // The choice changed (to persist it).
  void selectionChanged();
  void notice(const QString &text);

private:
  void refresh();
  void settle(bool announce, bool learning = false);

  std::unique_ptr<AudioDeviceSystem> system_;
  std::vector<AudioOutputDevice> devices_;
  QString default_uid_;
  QString selected_uid_;
  QString selected_name_;
  bool missing_ = false;
  QString active_uid_;
  std::uint32_t native_device_ = 0;
  // False until the first read: a saved device absent at launch is
  // followed quietly.
  bool settled_ = false;
};

} // namespace wam::qt
