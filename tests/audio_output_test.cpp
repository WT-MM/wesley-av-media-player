// The Audio menu's output device choice (src/qt/audio_output.hpp) against
// the fake device list: System Default, a chosen device, removal and return,
// the saved choice absent at launch, and a hostile list.
#include "qt/audio_output.hpp"

#include <QCoreApplication>
#include <QStringList>

#include "support/expect.hpp"

namespace {

using wam::qt::AudioOutputDevice;
using wam::qt::AudioOutputModel;
using wam::qt::FakeAudioDevices;

struct Probe {
  QStringList notices;
  int outputs = 0;
  int selections = 0;
  void watch(AudioOutputModel &model) {
    QObject::connect(&model, &AudioOutputModel::notice, [this](const QString &t) { notices.append(t); });
    QObject::connect(&model, &AudioOutputModel::outputChanged, [this] { ++outputs; });
    QObject::connect(&model, &AudioOutputModel::selectionChanged, [this] { ++selections; });
  }
};

void withoutSystem() {
  AudioOutputModel model(nullptr, {}, {});
  EXPECT(model.devices().isEmpty() && model.mpvDevice() == QStringLiteral("auto") && model.nativeDevice() == 0);
}

void chooseRemoveReturn() {
  auto fake = std::make_unique<FakeAudioDevices>();
  FakeAudioDevices *devices = fake.get();
  devices->devices = {{QStringLiteral("A"), QStringLiteral("Speakers")}, {QStringLiteral("B"), QStringLiteral("Headphones")}};
  AudioOutputModel model(std::move(fake), {}, {});
  EXPECT(model.devices().isEmpty()); // System Default has no reason to query the HAL yet.
  devices->set(devices->devices);
  EXPECT(model.devices().isEmpty()); // No hotplug listener before the menu opens.
  model.startMonitoring();
  Probe probe;
  probe.watch(model);
  EXPECT(model.devices().size() == 2 && model.defaultName() == QStringLiteral("Speakers"));
  EXPECT(model.mpvDevice() == QStringLiteral("auto"));

  model.select(QStringLiteral("B"));
  EXPECT(model.selectedUid() == QStringLiteral("B") && model.mpvDevice() == QStringLiteral("coreaudio/B"));
  EXPECT(probe.selections == 1 && probe.outputs == 1 && probe.notices.isEmpty());
  model.select(QStringLiteral("nope"));
  EXPECT(model.selectedUid() == QStringLiteral("B") && probe.selections == 1); // unknown: ignored

  devices->set({{QStringLiteral("A"), QStringLiteral("Speakers")}}); // B unplugged
  EXPECT(model.selectedMissing() && model.mpvDevice() == QStringLiteral("auto") && probe.outputs == 2);
  EXPECT(probe.notices.size() == 1 && probe.notices[0].startsWith(QStringLiteral("“Headphones” is not connected")));
  EXPECT(model.selectedUid() == QStringLiteral("B")); // the choice is kept
  devices->set({{QStringLiteral("A"), QStringLiteral("Speakers")}}); // no change: no second notice
  EXPECT(probe.notices.size() == 1 && probe.outputs == 2);

  devices->set({{QStringLiteral("A"), QStringLiteral("Speakers")}, {QStringLiteral("B"), QStringLiteral("Headphones")}});
  EXPECT(!model.selectedMissing() && model.mpvDevice() == QStringLiteral("coreaudio/B") && probe.outputs == 3);
  EXPECT(probe.notices.size() == 2 && probe.notices[1] == QStringLiteral("Playing through “Headphones”."));

  model.select({});
  EXPECT(model.selectedUid().isEmpty() && model.mpvDevice() == QStringLiteral("auto") && probe.selections == 2);
}

void savedChoiceAbsentAtLaunch() {
  auto fake = std::make_unique<FakeAudioDevices>();
  fake->devices = {{QStringLiteral("A"), QStringLiteral("Speakers")}};
  AudioOutputModel model(std::move(fake), QStringLiteral("B"), QStringLiteral("Headphones"));
  EXPECT(model.selectedMissing() && model.selectedName() == QStringLiteral("Headphones") &&
         model.mpvDevice() == QStringLiteral("auto"));
}

void realDefaultBindsOnlyThroughTheResolver() {
  auto fake = std::make_unique<FakeAudioDevices>();
  fake->devices = {{QString::fromLatin1(FakeAudioDevices::kRealDefaultUid), QStringLiteral("Default")},
                   {QStringLiteral("X"), QStringLiteral("Other")}};
  fake->resolveRealDefault = [] { return 42u; };
  AudioOutputModel model(std::move(fake), {}, {});
  Probe probe;
  probe.watch(model);
  // Finding out which device the default is must not re-open what plays on it.
  model.startMonitoring();
  EXPECT(model.mpvDevice() == QStringLiteral("auto") && model.nativeDevice() == 42 && probe.outputs == 0);
  auto *devices = static_cast<FakeAudioDevices *>(model.system());
  devices->set({{QStringLiteral("X"), QStringLiteral("Other")}});
  EXPECT(probe.outputs == 1 && model.nativeDevice() == 0);
  devices->set({{QString::fromLatin1(FakeAudioDevices::kRealDefaultUid), QStringLiteral("Default")},
                {QStringLiteral("X"), QStringLiteral("Other")}});
  model.select(QStringLiteral("X"));
  EXPECT(model.nativeDevice() == 0); // a fake device is never a real id
  model.select(QString::fromLatin1(FakeAudioDevices::kRealDefaultUid));
  EXPECT(model.nativeDevice() == 42);
}

void hostileList() {
  auto fake = std::make_unique<FakeAudioDevices>();
  for (int i = 0; i < 100; ++i)
    fake->devices.push_back({QStringLiteral("u%1").arg(i % 80), QStringLiteral("dev\n\t%1").arg(i)});
  fake->devices.push_back({QString(), QStringLiteral("no uid")});
  AudioOutputModel model(std::move(fake), {}, {});
  model.startMonitoring();
  const QVariantList list = model.devices();
  EXPECT(list.size() == int(wam::qt::kMaximumAudioOutputDevices));
  QStringList uids;
  for (const QVariant &entry : list) {
    const QVariantMap device = entry.toMap();
    uids.append(device.value(QStringLiteral("uid")).toString());
    const QString name = device.value(QStringLiteral("name")).toString();
    EXPECT(!name.contains(QLatin1Char('\n')) && !name.contains(QLatin1Char('\t')) && !name.isEmpty());
  }
  uids.removeDuplicates();
  EXPECT(uids.size() == list.size() && !uids.contains(QString()));
}

} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  withoutSystem();
  chooseRemoveReturn();
  savedChoiceAbsentAtLaunch();
  realDefaultBindsOnlyThroughTheResolver();
  hostileList();
  return failures == 0 ? 0 : 1;
}
