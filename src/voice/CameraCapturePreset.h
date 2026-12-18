#pragma once

// Which capture size the macOS camera asks for, given the user's
// cameraMaxWidth. Kept out of MacCameraCapturer.mm so it can be tested.
//
// The encoder only ever scales DOWN, so the capture must be at least as
// wide as the limit: a smaller one caps the picture whatever the setting
// says.

namespace campreset {

enum class Size { Vga, Hd720, Hd1080 };

inline Size forMaxWidth(int maxWidth)
{
    if (maxWidth <= 640) return Size::Vga;
    if (maxWidth <= 1280) return Size::Hd720;
    return Size::Hd1080;
}

} // namespace campreset
