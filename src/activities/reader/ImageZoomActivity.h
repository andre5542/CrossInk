#pragma once

#include <Epub/blocks/ImageBlock.h>

#include <atomic>
#include <memory>

#include "activities/Activity.h"

// Shows one picture from the current EPUB page as large as the screen allows.
// It is opened by the Full-page image shortcut and closes on any button or tap,
// so the same hotkey toggles between the picture and the page.
//
// The activity owns a resized copy of the page's ImageBlock. The copy decodes
// from the same extracted image file but keeps its own pixel cache files, so the
// page's cached picture is never rewritten at the bigger size.
class ImageZoomActivity final : public Activity {
 public:
  ImageZoomActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<ImageBlock> image, int x,
                    int y, bool imageGrayscale)
      : Activity("ImageZoom", renderer, mappedInput),
        image(std::move(image)),
        x(x),
        y(y),
        imageGrayscale(imageGrayscale) {}

  bool isReaderActivity() const override { return true; }
  bool allowPowerAsConfirmInReaderMode() const override { return true; }
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

  // Fit a picture of sourceWidth x sourceHeight inside the box, keeping its
  // shape. Small pictures grow to fill the box. Returns false for empty input.
  static bool fitInside(int sourceWidth, int sourceHeight, int boxWidth, int boxHeight, int& outWidth, int& outHeight);

 private:
  void close();

  std::unique_ptr<ImageBlock> image;
  const int x;
  const int y;
  const bool imageGrayscale;
  bool drawn = false;
  std::atomic<bool> drawFailed{false};
  // Buttons held when the picture opened (for example a long-press hotkey)
  // own their release; it must not close the picture straight away.
  bool pendingRelease[MappedInputManager::BUTTON_COUNT] = {};
};
