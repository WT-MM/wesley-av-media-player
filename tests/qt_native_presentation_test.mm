// Without a display layer the file goes to the compatibility engine, never to
// another native output.
#include "qt/macos/qt_gl_video_item.hpp"
#include "qt/native_media_session_adapter.hpp"
#include "support/expect.hpp"
#include "support/owner_rig.hpp"

#include <QGuiApplication>

int main(int argc, char** argv) {
  const QGuiApplication application(argc, argv);
  wam::macos::QtGlVideoItem item;  // In no window, so there is no view to put a layer under.
  OwnerHost host;
  host.presentation = wam::macos::qtNativePresentationFactory(&item);
  host.open(1);
  expect(host.lastError == wam::macos::NativeOwnerError::PresentationUnavailable,
         "a missing display layer is named");
  expect(!host.sessionHeld() && host.fallbacks == 1,
         "the file opens in the compatibility engine");
  return failures == 0 ? 0 : 1;
}
