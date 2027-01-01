// Today's demuxer and the copies that mpegts_sample_builder.mm makes, without
// CoreMedia: gather into a workspace, size the repacked unit, repack it into a
// block of its own.
#include "seam.hpp"

#include "media/mpegts_demuxer.hpp"

#include <vector>

namespace {

using namespace tsr;
using namespace wam::media::mpegts;

class TodayLanes final : public Lanes {
 public:
  TodayLanes(std::shared_ptr<const MpegTsPreparedAsset> asset, const MpegTsGenerationPlan& plan)
      : asset_(std::move(asset)), cursors_{asset_->makeAudioCursor(plan), asset_->makeVideoCursor(plan)} {
    for (const auto& track : asset_->descriptor()->tracks) {
      if (track.kind == MediaTrackKind::Video) codec_ = track.codec;
    }
  }

  Got next(bool video, Unit& unit, CancellationToken cancellation) override {
    auto& cursor = cursors_[video ? 1 : 0];
    if (!cursor) return Got::End;
    // A gather that failed is made again by the next call.
    auto& held = held_[video ? 1 : 0];
    if (!held) {
      const auto read = cursor->readNext(cancellation);
      if (std::holds_alternative<MpegTsCursorEnd>(read)) return Got::End;
      if (std::holds_alternative<MpegTsCursorCancelled>(read)) return Got::Cancelled;
      if (const auto* failure = std::get_if<MpegTsCursorFailure>(&read)) return fail(failure->error, failure->message);
      held = std::get<MpegTsCompressedSample>(read);
    }
    const auto& sample = *held;
    unit = {sample.presentationTime, sample.decodeTime, sample.duration, sample.keyFrame, sample.decodableFromCold, false, {}};
    const bool repack = video && (codec_ == MediaCodec::H264 || codec_ == MediaCodec::Hevc);
    auto& block = blocks_[video ? 1 : 0];
    auto& gathered = repack ? workspace_ : block;
    if (gathered.size() < sample.payloadBytes || !repack) gathered.resize(sample.payloadBytes);
    const std::span<std::byte> bytes(gathered.data(), sample.payloadBytes);
    MediaRefusalClass why = MediaRefusalClass::None;
    if (!asset_->copyAccessUnit(sample, bytes, cancellation, &why)) {
      return why == MediaRefusalClass::Cancelled ? Got::Cancelled : fail(why, "gather");
    }
    if (repack) {
      const std::size_t size = annexBToAvccSize(bytes, codec_);
      if (size == 0) return fail(MediaRefusalClass::InvalidContainer, "no NAL unit");
      block.resize(size);
      if (annexBToAvcc(bytes, block, codec_) != size) return fail(MediaRefusalClass::InvalidContainer, "repack");
    }
    unit.bytes = block;
    held.reset();
    return Got::Unit;
  }

 private:
  Got fail(MediaRefusalClass why, std::string text) {
    error = why;
    message = std::move(text);
    return Got::Failed;
  }

  std::shared_ptr<const MpegTsPreparedAsset> asset_;
  std::unique_ptr<MpegTsCursor> cursors_[2];
  std::optional<MpegTsCompressedSample> held_[2];
  MediaCodec codec_{MediaCodec::Unknown};
  std::vector<std::byte> workspace_;
  std::vector<std::byte> blocks_[2];
};

class TodayAsset final : public Asset {
 public:
  explicit TodayAsset(std::shared_ptr<const MpegTsPreparedAsset> asset) : asset_(std::move(asset)) {}
  std::unique_ptr<Lanes> seek(MediaTime target, MediaSeekMode mode, CancellationToken cancellation) override {
    const auto plan = asset_->planGeneration(target, mode, cancellation);
    error = plan.error;
    message = plan.message;
    return plan.plan ? std::make_unique<TodayLanes>(asset_, *plan.plan) : nullptr;
  }
  MediaTime duration() const override { return asset_->descriptor()->duration; }
  bool hasAudio() const override { return asset_->descriptor()->selectedAudio.has_value(); }

 private:
  std::shared_ptr<const MpegTsPreparedAsset> asset_;
};

class Today final : public Implementation {
  static std::unique_ptr<Asset> opened(const MpegTsPrepareOutcome& outcome, MediaRefusalClass& error, std::string& message) {
    error = outcome.error;
    message = outcome.message;
    return outcome.asset ? std::make_unique<TodayAsset>(outcome.asset) : nullptr;
  }
  std::unique_ptr<Asset> open(const std::string& path, MediaRefusalClass& error, std::string& message) override {
    return opened(prepareMpegTsLocalFile(path, {}), error, message);
  }
  std::unique_ptr<Asset> open(std::shared_ptr<SeekableByteReader> reader, CancellationToken cancellation, MediaRefusalClass& error,
                              std::string& message) override {
    return opened(prepareMpegTs(std::move(reader), "trial.ts", {}, cancellation), error, message);
  }
};

}  // namespace

tsr::Implementation* implementation() {
  static Today today;
  return &today;
}
