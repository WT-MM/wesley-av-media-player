// The demuxer of this tree, and the one copy that mpegts_sample_builder.mm
// makes of its units.
#include "seam.hpp"

#include "media/mpegts_demuxer.hpp"

#include <vector>

namespace {

using namespace tsr;
using namespace wam::media::mpegts;

class ShippedLanes final : public Lanes {
 public:
  ShippedLanes(std::shared_ptr<const MpegTsPreparedAsset> asset, const MpegTsGenerationPlan& plan)
      : asset_(std::move(asset)), cursors_{asset_->makeAudioCursor(plan), asset_->makeVideoCursor(plan)} {}

  Got next(bool video, Unit& unit, CancellationToken cancellation) override {
    auto& cursor = cursors_[video ? 1 : 0];
    if (!cursor) return Got::End;
    const auto read = cursor->readNext(cancellation);
    if (std::holds_alternative<MpegTsCursorEnd>(read)) return Got::End;
    if (std::holds_alternative<MpegTsCursorCancelled>(read)) return Got::Cancelled;
    if (const auto* failure = std::get_if<MpegTsCursorFailure>(&read)) {
      error = failure->error;
      message = failure->message;
      return Got::Failed;
    }
    const auto& sample = std::get<MpegTsCompressedSample>(read);
    auto& block = blocks_[video ? 1 : 0];
    block.resize(decoderBytes(sample.bytes, sample.nals));
    copyForDecoder(sample.bytes, sample.nals, block);
    unit = {sample.presentationTime, sample.decodeTime, sample.duration, sample.keyFrame, sample.decodableFromCold, sample.referenceMissing, block};
    return Got::Unit;
  }

 private:
  std::shared_ptr<const MpegTsPreparedAsset> asset_;
  std::unique_ptr<MpegTsCursor> cursors_[2];
  std::vector<std::byte> blocks_[2];
};

class ShippedAsset final : public Asset {
 public:
  explicit ShippedAsset(std::shared_ptr<const MpegTsPreparedAsset> asset) : asset_(std::move(asset)) {}
  std::unique_ptr<Lanes> seek(MediaTime target, MediaSeekMode mode, CancellationToken cancellation) override {
    const auto plan = asset_->planGeneration(target, mode, cancellation);
    error = plan.error;
    message = plan.message;
    return plan.plan ? std::make_unique<ShippedLanes>(asset_, *plan.plan) : nullptr;
  }
  MediaTime duration() const override { return asset_->descriptor()->duration; }
  bool hasAudio() const override { return asset_->descriptor()->selectedAudio.has_value(); }

 private:
  std::shared_ptr<const MpegTsPreparedAsset> asset_;
};

class Shipped final : public Implementation {
  static std::unique_ptr<Asset> opened(const MpegTsPrepareOutcome& outcome, MediaRefusalClass& error, std::string& message) {
    error = outcome.error;
    message = outcome.message;
    return outcome.asset ? std::make_unique<ShippedAsset>(outcome.asset) : nullptr;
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
  static Shipped shipped;
  return &shipped;
}
