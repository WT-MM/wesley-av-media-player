#include "../src/qt/editor_clip_model.hpp"
#include <cstdio>

namespace wam::qt {
int maps = 0;
QVariantMap editorClipMap(const editor::Timeline&, const editor::Clip& c) {
  ++maps;
  return {{"id", c.id}, {"out", qlonglong(c.out)}};
}
}

int main() {
  using namespace wam;
  editor::Timeline timeline;
  auto& track = timeline.tracks.emplace_back();
  track.id = 1;
  for (int i = 0; i < 20000; ++i)
    track.clips.push_back(editor::Clip{std::uint32_t(i + 2), 1, 0, editor::kTicksPerSecond,
                                       2 * i * editor::kTicksPerSecond});
  qt::ClipLaneModel lane(timeline, 1, nullptr);
  int resets = 0, changes = 0;
  QObject::connect(&lane, &QAbstractItemModel::modelReset, [&] { ++resets; });
  QObject::connect(&lane, &QAbstractItemModel::dataChanged, [&] { ++changes; });
  lane.update(0);
  lane.setSpan(0, 16, 50);
  if (lane.rowCount() != 9 || qt::maps != 9) return 1;
  qt::maps = 0;
  lane.setSpan(0.1, 16.1, 50);
  if (qt::maps) {
    std::fprintf(stderr, "%d unchanged delegates rebuilt while scrolling\n", qt::maps);
    return 4;
  }
  track.clips[3].out /= 2;
  lane.update(0);
  if (changes != 1 || resets) return 2;
  qt::maps = 0;
  lane.setSpan(0, 40000, 800. / 40000);
  const auto values = lane.blocks().size();
  if (lane.rowCount() || qt::maps || values > 2 * 801 || lane.spanCount() != 20000 || resets) {
    std::fprintf(stderr, "%lld overview values for 800 pixels, %d full rows, %d model resets\n",
                 static_cast<long long>(values), qt::maps, resets);
    return 3;
  }
}
