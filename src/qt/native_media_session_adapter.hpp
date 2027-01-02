#pragma once
#include "platform/macos/native_playback_owner.hpp"

class QQuickItem;
namespace wam::macos {
NativeMediaSessionPresentationFactory qtNativePresentationFactory(QQuickItem*) noexcept;
}
