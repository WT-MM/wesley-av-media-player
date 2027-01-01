#include "qt/native_media_session_adapter.hpp"
#include "platform/macos/native_layer_host_view.hpp"
#include "platform/macos/native_layer_video_output.hpp"
#include <QQuickItem>
#include <QQuickWindow>

namespace wam::macos {
namespace {
void assignError(std::string* error, const char* message) noexcept {
  if (error && error->empty()) { try { *error = message; } catch (...) {} }
}
// The layer is installed beneath the content view of the window that hosts
// the item's scene; any scene item names that window.
[[nodiscard]] void* qtViewHandleForItem(QQuickItem* videoItem) noexcept {
  if (videoItem == nullptr) {
    return nullptr;
  }
  QQuickWindow* window = videoItem->window();
  if (window == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<void*>(window->winId());
}


NativeMediaSessionPresentation createPresentation(
    void* context, NativeTrackedVideoOutputWakeSeam wake,
    std::string* error) noexcept {
  try {
    // Without a layer the file goes to the compatibility engine.
    std::shared_ptr<NativeLayerHostView> layerHost = NativeLayerHostView::create(
        qtViewHandleForItem(static_cast<QQuickItem*>(context)), error);
    if (layerHost == nullptr) {
      return {};
    }
    auto output = NativeLayerVideoOutput::createTracked(
        layerHost->displayLayer(), wake, error);
    if (output == nullptr) {
      return {};
    }
    return {std::move(output), std::move(layerHost)};
  } catch (...) {
    assignError(error, "Qt presentation construction threw");
    return {};
  }
}
}
NativeMediaSessionPresentationFactory qtNativePresentationFactory(QQuickItem* item) noexcept {
  return {item, &createPresentation};
}
}
