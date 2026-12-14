#include "ImageZoomActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>

#include "activities/util/ImageViewerGrayscale.h"
#include "components/UITheme.h"

bool ImageZoomActivity::fitInside(const int sourceWidth, const int sourceHeight, const int boxWidth,
                                  const int boxHeight, int& outWidth, int& outHeight) {
  if (sourceWidth <= 0 || sourceHeight <= 0 || boxWidth <= 0 || boxHeight <= 0) return false;
  // Compare boxWidth / sourceWidth with boxHeight / sourceHeight without
  // floating point: the smaller ratio is the one that fits.
  const int64_t widthLimited = static_cast<int64_t>(boxWidth) * sourceHeight;
  const int64_t heightLimited = static_cast<int64_t>(boxHeight) * sourceWidth;
  if (widthLimited <= heightLimited) {
    outWidth = boxWidth;
    outHeight = static_cast<int>(widthLimited / sourceWidth);
  } else {
    outHeight = boxHeight;
    outWidth = static_cast<int>(heightLimited / sourceHeight);
  }
  outWidth = std::max(1, outWidth);
  outHeight = std::max(1, outHeight);
  return true;
}

void ImageZoomActivity::onEnter() {
  Activity::onEnter();
  for (size_t i = 0; i < MappedInputManager::BUTTON_COUNT; ++i) {
    pendingRelease[i] = mappedInput.isPressed(static_cast<MappedInputManager::Button>(i));
  }
  if (mappedInput.hasTouch()) mappedInput.suppressCurrentTouchContact();
  LOG_INF("ZOOM", "Full-page image %dx%d at (%d,%d) free=%u maxAlloc=%u", image ? image->getWidth() : 0,
          image ? image->getHeight() : 0, x, y, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  requestUpdate();
}

void ImageZoomActivity::close() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}

void ImageZoomActivity::loop() {
  if (drawFailed.load()) {
    close();
    return;
  }
  bool anyReleased = false;
  for (size_t i = 0; i < MappedInputManager::BUTTON_COUNT; ++i) {
    const auto button = static_cast<MappedInputManager::Button>(i);
    if (pendingRelease[i]) {
      if (mappedInput.wasReleased(button) || !mappedInput.isPressed(button)) pendingRelease[i] = false;
      continue;
    }
    if (mappedInput.wasReleased(button)) anyReleased = true;
  }
  int touchX = 0;
  int touchY = 0;
  if (anyReleased || (mappedInput.hasTouch() && mappedInput.wasScreenTapped(touchX, touchY))) {
    close();
  }
}

void ImageZoomActivity::render(RenderLock&&) {
  if (drawn) return;
  drawn = true;
  if (!image) {
    drawFailed.store(true);
    return;
  }

  const bool grayscaleWanted = imageGrayscale && !renderer.isDisplayInverted();
  if (image->needsDecode(grayscaleWanted)) {
    // The first view decodes the picture at the new size, which takes a moment.
    const Rect popup = GUI.drawPopup(renderer, tr(STR_LOADING));
    GUI.fillPopupProgress(renderer, popup, 20);
    // Extract the original picture from the book while the framebuffer is
    // lent out, as the reader does for page pictures. The loan hands back a
    // blank frame; the panel keeps showing the popup meanwhile.
    GfxRenderer::FrameBufferLoan loan(renderer);
    image->prepareCache(grayscaleWanted);
  }

  const auto drawFrame = [this](const bool grayscale, bool /*completeFrame*/) {
    return image->render(renderer, x, y, /*foregroundBlack=*/true, grayscale);
  };

  bool shown = false;
  if (grayscaleWanted) {
    shown = renderImageViewerGrayscale(renderer, drawFrame);
  } else {
    renderer.setRenderMode(GfxRenderer::BW);
    renderer.clearScreen();
    shown = drawFrame(false, true);
    if (shown) renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  }
  if (!shown) {
    LOG_ERR("ZOOM", "Could not draw the full-page image");
    renderer.setRenderMode(GfxRenderer::BW);
    // Rendering runs on its own task; leave the activity from the main loop.
    drawFailed.store(true);
  }
}
