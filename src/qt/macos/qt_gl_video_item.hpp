#pragma once

#include <vector>

#include <array>

#include "platform/macos/native_video_presenter.hpp"

#include <QQuickItem>
#include <QRectF>
#include <QString>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>

#if defined(WAM_NATIVE_TEST_SEAMS)
struct _CGLContextObject;
#endif

namespace wam::macos {

struct QtGlFatalErrorSerialState;
struct QtGlRenderProgressState;

// Copyable read-only handle for render-thread failure polling. The opaque
// atomic state is shared independently of QObject lifetime; only the
// presenter can publish a new serial.
class QtGlFatalErrorSerialToken final {
 public:
  QtGlFatalErrorSerialToken() noexcept = default;
  [[nodiscard]] std::uint64_t load() const noexcept;

 private:
  explicit QtGlFatalErrorSerialToken(
      std::shared_ptr<const QtGlFatalErrorSerialState> state) noexcept;

  std::shared_ptr<const QtGlFatalErrorSerialState> state_;
  friend class QtGlVideoItem;
};

// Identity supplied by the one-credit native output adapter. Both fields are
// nonzero. deliverySequence is unique for the adapter lifetime; frameSequence is the exact caller-owned
// identity used to reject redraw/PTS substitution as delivery progress.
struct QtGlFrameIdentity {
  std::uint64_t deliverySequence{0};
  std::uint64_t frameSequence{0};
};

// Fence-created draw proof. This means glDrawArrays succeeded, a covering GL
// fence was created and flushed, and the frame generation was still accepted
// when the proof linearized. It does not claim that the GPU fence signalled.
struct QtGlDrawEvent {
  std::uint64_t drawSequence{0};
  std::uint64_t deliverySequence{0};
  std::uint64_t frameSequence{0};
  std::uint64_t generation{0};
  CMTime presentationTime{kCMTimeInvalid};
  CMTime duration{kCMTimeInvalid};
};

// Render-side generation proof. Publication follows suppression of the old
// slot and transfer of every old GL name, fence, and FrameLease to bounded
// retirement ownership. It never waits for the GPU fence to signal.
struct QtGlGenerationInvalidatedEvent {
  std::uint64_t eventSequence{0};
  std::uint64_t generation{0};
};

// Terminal non-draw fact for a tracked delivery whose accounting token or
// IOSurface import was rejected. This is deliberately distinct from a draw
// acknowledgement; the retained previous slot may continue to redraw.
struct QtGlFrameRejectedEvent {
  std::uint64_t eventSequence{0};
  std::uint64_t deliverySequence{0};
  std::uint64_t frameSequence{0};
  std::uint64_t generation{0};
};

// Copyable, read-only access to the allocation-free render mailboxes. Loading
// performs atomic snapshots only and is safe in QQuickWindow::afterRendering.
class QtGlRenderProgressToken final {
 public:
  QtGlRenderProgressToken() noexcept = default;
  [[nodiscard]] std::optional<QtGlDrawEvent> drawAfter(
      std::uint64_t observedSequence) const noexcept;
  [[nodiscard]] std::optional<QtGlGenerationInvalidatedEvent>
  invalidationAfter(std::uint64_t observedSequence) const noexcept;
  [[nodiscard]] std::optional<QtGlFrameRejectedEvent> rejectionAfter(
      std::uint64_t observedSequence) const noexcept;

 private:
  explicit QtGlRenderProgressToken(
      std::shared_ptr<const QtGlRenderProgressState> state) noexcept;

  std::shared_ptr<const QtGlRenderProgressState> state_;
  friend class QtGlVideoItem;
};

struct QtGlVideoItemStats {
  std::uint64_t submittedFrames{0};
  std::uint64_t importedFrames{0};
  std::uint64_t renderedFrames{0};
  std::uint64_t lastRenderedGeneration{0};
  std::uint64_t acceptedGeneration{0};
  std::uint64_t acceptedRenderedFrames{0};
  std::uint64_t fatalErrorSerial{0};
  std::uint64_t lastDrawSequence{0};
  std::uint64_t renderInvalidationSequence{0};
  std::uint64_t renderRejectionSequence{0};
  std::uint64_t backpressuredImports{0};
  std::uint64_t rejectedFrames{0};
  std::uint64_t staleFrames{0};
  std::uint64_t destroyedResourceSets{0};
#if defined(WAM_NATIVE_TEST_SEAMS)
  std::uint64_t textureParameterCalls{0};
  std::uint64_t drawFramebufferBindingQueries{0};
#endif
  std::size_t activeResourceSets{0};
  std::size_t peakActiveResourceSets{0};
  std::size_t pendingRetirements{0};
  OSType lastPixelFormat{0};
  bool exactSourceIOSurface{false};
  bool textureRectangleSupported{false};
  bool textureRgSupported{false};
  bool acceleratedContext{false};
  bool renderedIntoNonDefaultFramebuffer{false};
  bool sawScissorClip{false};
  bool sawStencilClip{false};
  bool retirementFailed{false};
  QString lastError;
};

// Atomic, allocation-free native-memory population facts. This intentionally
// excludes QString diagnostics and cumulative work counters. Quarantine is a
// process-lifetime owner, so its current counts are also its high-water counts.
struct QtGlVideoItemMemoryFacts {
  std::size_t latestFrames{0};
  std::size_t currentResourceSets{0};
  std::size_t peakResourceSets{0};
  std::size_t currentRetirementJobs{0};
  std::size_t peakRetirementJobs{0};
  std::size_t quarantinedFrames{0};
  std::size_t quarantinedResourceSets{0};
  std::size_t quarantinedJobs{0};
  std::size_t poisonedSubsystems{0};
};
static_assert(std::is_trivially_copyable_v<QtGlVideoItemMemoryFacts>);

// Qt Quick integration for IOSurface-backed VideoToolbox output.
// It deliberately uses Qt's existing OpenGL scene-graph backend so the
// shipping libmpv fallback does not need a cross-API copy. The node binds the
// IOSurface's NV12/P010 planes as GL_TEXTURE_RECTANGLE views and converts YUV
// directly into Qt's active render target in one draw.
//
// MpvVideoItem constructs one as its child; it is not registered as a QML type.
// submitTrackedFrame() belongs on the GUI thread. OpenGL imports, draws, fences, and
// destruction happen on the scene-graph render thread or the private shared-
// context retirement service.
class NativeLayerHostView;

class QtGlVideoItem final : public QQuickItem {
  Q_OBJECT

 public:
  struct SharedState;

  // Layer-route geometry. The presentation factory hands over the host view
  // it installed for this item's session; a viewport, once set, confines it
  // (and every later host, e.g. after opening another file) to that
  // rectangle of the window, in the window's logical, top-left coordinates.
  // Without a viewport the host keeps covering its window, as it always has.
  // GUI thread.
  void setLayerHost(const std::shared_ptr<NativeLayerHostView>& host);
  void setLayerViewport(std::optional<QRectF> viewport);
  // Compositing two confined layers (the editor's program viewer): the
  // picture's opacity, and whether this item's host is kept above the
  // window's other hosts. Both carry over to a later host. Defaults (1,
  // false) leave a host exactly as it always was.
  void setLayerOpacity(double opacity);
  void setLayerOnTop(bool on_top);
  // Effects on the layer (the editor's preview): a colour cube (dimension
  // cubed RGB floats; empty = none) and a transform + crop mask (see
  // NativeLayerHostView::setContentTransform; nullopt = none). Carried to
  // later hosts; none by default.
  void setLayerEffects(std::vector<float> cube, int dimension, std::optional<std::array<double, 10>> transform);

  explicit QtGlVideoItem(QQuickItem* parent = nullptr);
  ~QtGlVideoItem() override;

  // Capacity-one GUI-thread handoff with exact output/caller identity: a newer
  // frame replaces a pending frame that has not yet been consumed by the
  // render thread. The last accepted lease is also retained so paused playback
  // survives scene-graph recreation. A successful first draw publishes one
  // event; retained-frame redraws publish none.
  void submitTrackedFrame(FrameLease frame, QtGlFrameIdentity identity);
  // Snapshot the current generation's mailbox on demand before retiring it.
  [[nodiscard]] std::optional<FrameLease> retainNewestFrame() const;
  // Atomically advances the accepted timeline and clears the retained frame.
  // A stale frame submitted by an asynchronous pre-seek callback is rejected,
  // and a recreated scene graph cannot resurrect the old generation.
  void flush(std::uint64_t nextGeneration) noexcept;
  [[nodiscard]] QtGlVideoItemStats stats() const;
  // Safe from GUI, render, or retirement threads: this samples atomics only
  // and does not touch QObject or the GUI-owned latest-frame optional.
  [[nodiscard]] QtGlVideoItemMemoryFacts memoryFacts() const noexcept;
  // Acquire on the item's owning/GUI thread. Copies of the returned token and
  // load() itself are safe on the scene-graph render thread.
  [[nodiscard]] QtGlFatalErrorSerialToken fatalErrorSerialToken()
      const noexcept;
  [[nodiscard]] QtGlRenderProgressToken renderProgressToken()
      const noexcept;
  // Fatal presenter failures are first-wins until consumed. The serial never
  // resets, so a polling controller can distinguish a newly latched failure
  // from an already handled one without allocating on the blank-player path.
  [[nodiscard]] std::optional<QString> takeFatalError();

#if defined(WAM_NATIVE_TEST_SEAMS)
  // Deterministic fail-closed seam for the isolated hardware gate.
  void failNextImportForTesting();
  void failSecondPlaneImportForTesting();
  void failAfterRetirementServiceCreationForTesting();
  void failNextRetirementJobReservationForTesting();
  void failNextRetirementEnqueueForTesting();
  void failNextRetirementWorkerPollForTesting();
  void failAfterFenceCreationForTesting();
  void failNextSynchronizationForTesting();
  void failNextUpdatePaintNodeForTesting();
  // Atomically publishes both sides of the adapter's rejection-versus-flush
  // race without relying on scene-graph scheduling order.
  void publishTrackedRejectionForTesting(
      QtGlFrameIdentity identity, std::uint64_t generation,
      std::uint64_t timelineSerial) noexcept;
  void publishRenderInvalidationForTesting(
      std::uint64_t generation) noexcept;
  void holdRetirementServiceStartingForTesting(bool hold);
  // Exercises the teardown path without depending on GPU scheduling luck.
  void holdRetirementsForTesting(bool hold);
  // Pauses a dequeued retirement after ownership transfer but before either
  // destruction or fail-closed quarantine publication.
  void holdRetirementCompletionForTesting(bool hold) noexcept;
  [[nodiscard]] bool retirementCompletionHeldForTesting() const noexcept;
  [[nodiscard]] static std::size_t quarantinedJobsForTesting() noexcept;
  [[nodiscard]] static std::size_t
  quarantinedResourceSetsForTesting() noexcept;
  [[nodiscard]] static std::size_t
  quarantinedFramesForTesting() noexcept;
  [[nodiscard]] static std::size_t retirementServiceCountForTesting() noexcept;
  [[nodiscard]] static std::size_t
  retirementServiceCapacityForTesting() noexcept;
  [[nodiscard]] static bool nativeGlSubsystemPoisonedForTesting() noexcept;
  [[nodiscard]] std::uint64_t
  transferredCoveringFencesForTesting() const noexcept;
  // The raw GL helpers the hardware gate drives directly.
  [[nodiscard]] static bool deleteVertexArrayInExactOriginForTesting(
      unsigned int* vertexArray, _CGLContextObject* originContext,
      _CGLContextObject* currentContext) noexcept;
  [[nodiscard]] static bool samplerObjectsSupportedByContractForTesting(
      int major, int minor, bool hasArbSamplerObjects) noexcept;
  [[nodiscard]] static bool
  currentContextSupportsSamplerObjectsForTesting() noexcept;
  static void unbindTextureSamplersForTesting(
      bool samplerObjectsSupported) noexcept;
  // Runs body inside the item's save/restore guard for raw GL state.
  static void withRawGlStateForTesting(bool samplerObjectsSupported,
                                       const std::function<void()>& body);
#endif

 protected:
  QSGNode* updatePaintNode(QSGNode* oldNode,
                           UpdatePaintNodeData* data) override;

 private:
  void applyLayerViewport();

  std::shared_ptr<SharedState> state_;
  std::weak_ptr<NativeLayerHostView> layer_host_;
  std::optional<QRectF> layer_viewport_;
  double layer_opacity_ = 1.0;
  bool layer_on_top_ = false;
  std::vector<float> layer_cube_;
  int layer_cube_dimension_ = 0;
  std::optional<std::array<double, 10>> layer_transform_;
  void applyLayerEffects();
};

}  // namespace wam::macos
