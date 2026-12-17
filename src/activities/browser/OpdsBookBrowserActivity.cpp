#include "OpdsBookBrowserActivity.h"

#include <Arduino.h>
#include <FilePublication.h>
#include <FreeInkUIIcon.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#ifdef SIMULATOR
#include <HalGPIO.h>
#endif
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <Memory.h>
#include <OpdsFeedParser.h>
#include <OpdsSearchTemplate.h>
#include <OpenSearchDescParser.h>
#include <StorytellerSync.h>
#include <WiFi.h>
#include <ZipFile.h>
#include <strings.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <utility>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SilentRestart.h"
#include "activities/ActivityManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/TouchHeaderBackButton.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "components/UIThemeTokens.h"
#include "components/UiAppHelpers.h"
#include "components/icons/listIcons.h"
#include "fontIds.h"
#include "network/HttpDownloader.h"
#include "network/HttpRedirectPolicy.h"
#include "storyteller/OpdsBrowserStorytellerDetail.h"
#include "storyteller/OpdsCoverCache.h"
#include "storyteller/OpdsDownloadQueue.h"
#include "util/BookCacheUtils.h"
#include "util/OpdsDownloadFolder.h"
#include "util/OpdsFeedError.h"
#include "util/StringUtils.h"
#include "util/UrlUtils.h"

namespace fui = freeink::ui;

#ifdef SIMULATOR
namespace {
// The simulator shows a built-in demo catalog. CROSSINK_SIM_LIVE_OPDS=1 browses
// the configured server instead (for example a local mock catalog).
bool simulatorDemoCatalog() {
  static const bool demo = std::getenv("CROSSINK_SIM_LIVE_OPDS") == nullptr;
  return demo;
}
}  // namespace
#endif

namespace {
// The "Go to page" row of a long paged list.
constexpr char GOTO_PAGE_HREF[] = "crossink:go-to-page";
// The Search row on page 1 of a catalog that offers search.
constexpr char SEARCH_ROW_HREF[] = "crossink:search";
constexpr size_t OPDS_DOWNLOAD_BUFFER_SIZE = 2048;
// Megabytes to the nearest tenth ("10.4"), without floating-point printf.
void formatMegabytes(char* out, const size_t size, const size_t bytes) {
  const uint64_t tenths = (static_cast<uint64_t>(bytes) * 10 + 512 * 1024) / (1024 * 1024);
  snprintf(out, size, "%u.%u", static_cast<unsigned>(tenths / 10), static_cast<unsigned>(tenths % 10));
}
constexpr fui::ActionId ACTION_ROW = 1;
constexpr fui::ActionId ACTION_SEARCH = 2;
constexpr fui::ActionId ACTION_CANCEL = 3;
constexpr fui::ActionId ACTION_DESCRIPTION = 4;
constexpr int DOWNLOAD_PROGRESS_STEP_PERCENT = 5;
constexpr unsigned long DOWNLOAD_PROGRESS_MIN_UPDATE_MS = 5000;

// Mayberry prefixes folder titles with U+1F4C1 (file folder), which the UI
// fonts lack; show "/name" instead.
void replaceFolderEmoji(std::string& title) {
  constexpr char FOLDER_EMOJI[] = "\xF0\x9F\x93\x81";
  constexpr size_t FOLDER_EMOJI_LEN = sizeof(FOLDER_EMOJI) - 1;
  if (title.compare(0, FOLDER_EMOJI_LEN, FOLDER_EMOJI) != 0) return;
  size_t prefixLen = FOLDER_EMOJI_LEN;
  while (prefixLen < title.size() && title[prefixLen] == ' ') ++prefixLen;
  title.replace(0, prefixLen, "/");
}

}  // namespace

OpdsBookBrowserActivity::OpdsBookBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                 OpdsServer server, const bool storytellerLibrary)
    : Activity("OpdsBookBrowser", renderer, mappedInput),
      buttonNavigator(),
      server(std::move(server)),
      storytellerLibrary(storytellerLibrary),
      uiTarget(makeUiTarget(renderer)),
      app(uiTarget, uiTarget.deviceContext()) {
  authHeaders.set(this->server);
}

void OpdsBookBrowserActivity::onEnter() {
  Activity::onEnter();
  // The download queue lives for one visit: leaving restarts the reader, and
  // books left from an earlier visit (including failed ones) are dropped
  // rather than retried behind the reader's back.
  if (storytellerLibrary && !OpdsDownloadQueue::instance().running()) OpdsDownloadQueue::instance().discard();

  sdFontSystem.releaseLoadedFont(renderer);

  state = BrowserState::CHECK_WIFI;
  entryCount = 0;
  catalogReleasedForDownload = false;
  navigationHistory.clear();
  searchTemplate = "";
  searchDescriptionUrl.clear();
  searchDescriptionTemplate.clear();
  searchDescriptionBase.clear();
  searchBaseUrl.clear();
  currentPath = "";
  selectorIndex = 0;
  errorMessage.clear();
  statusMessage = tr(STR_CHECKING_WIFI);

  uiReady = false;
  visibleRows = 1;
  applySharedUiTheme(app, uiTarget);
  app.on(ACTION_ROW, &OpdsBookBrowserActivity::onRowEvent, this);
  app.on(ACTION_SEARCH, &OpdsBookBrowserActivity::onSearchEvent, this);
  app.on(ACTION_CANCEL, &OpdsBookBrowserActivity::onCancelEvent, this);
  app.on(ACTION_DESCRIPTION, &OpdsBookBrowserActivity::onDescriptionEvent, this);
  app.setScreen(&OpdsBookBrowserActivity::rootScreen, this);
  requestUpdate();

  if (!ensureEntryBuffer()) {
    state = BrowserState::ERROR;
    errorMessage = tr(STR_MEMORY_ERROR);
    requestUpdate();
    return;
  }

#ifdef SIMULATOR
  // Use deterministic catalog data so the UI can be exercised without WiFi or an OPDS server.
  fetchFeed(currentPath);
#else
  checkAndConnectWifi();
#endif
}

void OpdsBookBrowserActivity::onExit() {
  // Let the book in flight unwind (and close its staged file) before the
  // reboot; it stays queued and restarts on Resume.
  if (OpdsDownloadQueue::instance().running()) OpdsDownloadQueue::instance().stop(20000);
  catalogClient.reset();
  discardKeptDownload();
  library::invalidateLibraryIndex();
  Activity::onExit();
  clearEntries();
  entries.reset();
  navigationHistory.clear();

#ifndef SIMULATOR
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
  }
  // OPDS launches from minimal network boot, so restore the full app state
  // even if setup failed before WiFi was started.
  silentRestart();
#endif
}

void OpdsBookBrowserActivity::activateSelected() {
  if (!entries || entryCount == 0 || selectorIndex < 0 || selectorIndex >= static_cast<int>(entryCount)) return;
  auto& entry = entries[selectorIndex];
  if (entry.type == OpdsEntryType::BOOK && storytellerLibrary) {
    // Fork: a Storyteller book opens its description page first, which offers
    // Read, Download or Cancel (queued); holding Select deletes a downloaded one.
    openPublication(entry);
    return;
  }
  if (entry.type == OpdsEntryType::BOOK && downloaded.test(selectorIndex)) {
    // Like Storyteller's own apps: a book already on the card opens. Delete
    // the file to download it again.
    std::string path;
    if (findDownloadedPath(entry, path)) {
      openBook(path);
      return;
    }
    // Mapped but gone from the card (deleted or renamed): download it again.
    requestDownload(entry);
    return;
  }
  if (entry.type == OpdsEntryType::BOOK) {
    if (entry.description[0] || !entry.selfHref.empty() || entry.indirect || entry.unsupportedAcquisition) {
      openPublication(entry);
    } else {
      requestDownload(entry);
    }
    return;
  }
  const bool pageLink =
      (hasPrevPageRow && selectorIndex == 0) || (hasNextPageRow && selectorIndex == static_cast<int>(entryCount) - 1);
  navigateToEntry(entry, pageLink);
}

void OpdsBookBrowserActivity::onRowEvent(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<OpdsBookBrowserActivity*>(user);
  if (self->state != BrowserState::BROWSING) return;
  if (event.value < 0 || event.value >= static_cast<int16_t>(self->entryCount)) return;
  self->selectorIndex = event.value;
  // The tapped row leaves the screen either way (new feed or download view);
  // a lingering tap flash would gray an unrelated row on the next list.
  self->app.clearTapFlash();
  self->activateSelected();
}

void OpdsBookBrowserActivity::onSearchEvent(const fui::ActionEvent&, void* user) {
  auto* self = static_cast<OpdsBookBrowserActivity*>(user);
  if (self->state != BrowserState::BROWSING) return;
  self->app.clearTapFlash();
  self->launchSearch();
}

void OpdsBookBrowserActivity::onCancelEvent(const fui::ActionEvent&, void* user) {
  auto* self = static_cast<OpdsBookBrowserActivity*>(user);
  if (self->state != BrowserState::DOWNLOADING) return;
  self->app.clearTapFlash();
  self->cancelDownload = true;
}

void OpdsBookBrowserActivity::scrollDescription(const int direction) {
  RenderLock lock;
  const int next = scrollListBy(descriptionTop, direction * descriptionRows, descriptionRows,
                                static_cast<int>(descriptionLines.size()));
  if (next != descriptionTop) {
    descriptionTop = next;
    requestUpdate();
  }
}

void OpdsBookBrowserActivity::onDescriptionEvent(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<OpdsBookBrowserActivity*>(user);
  if (self->state != BrowserState::DESCRIPTION) return;
  self->app.clearTapFlash();
  if (event.value == 0)
    self->activateFromDescription();
  else
    self->showAdjacentBook(event.value);
}

void OpdsBookBrowserActivity::loop() {
  if (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased()) lastInputMs = millis();
  if (storytellerLibrary) pollQueue();
#if CROSSINK_OPDS_LIST_COVERS
  if (state == BrowserState::BROWSING && uiReady && coversEnabled()) pumpCovers();
#endif
#if CROSSINK_OPDS_COVERS
  if (state == BrowserState::DESCRIPTION && uiReady) {
    pumpDescriptionToken();
    pumpDescriptionCover();
    pumpDescriptionInfo();
  } else if (state != BrowserState::DESCRIPTION && (descriptionCoverPixels || descriptionInfo)) {
    releaseDescriptionCover();  // only while a description page is open
  }
#endif
  if (state == BrowserState::WIFI_SELECTION || state == BrowserState::SEARCH_INPUT) {
    return;
  }

  if (backReleaseUsed) {
    // The Back release that stopped a request is not a second Back here.
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) return;
    backReleaseUsed = false;
  }

  if (state == BrowserState::DESCRIPTION) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        TouchHeaderBackButton::wasTapped(mappedInput, renderer)) {
      RenderLock lock;
      state = BrowserState::BROWSING;
      uiReady = false;
      descriptionLines.clear();
      requestUpdate();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      activateFromDescription();
      return;
    }
    if (uiReady) {
      const auto snap = touchSnapshotFrom(mappedInput);
      if ((snap.touchPressed || snap.touchReleased) && app.route(snap)) return;
    }
    const auto swipe = mappedInput.wasSwipe();
    if (swipe == MappedInputManager::SwipeDir::Up)
      scrollDescription(1);
    else if (swipe == MappedInputManager::SwipeDir::Down)
      scrollDescription(-1);
    // Fork: the front Previous/Next buttons show the neighbouring book; the
    // side buttons scroll a description longer than the page.
    if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      showAdjacentBook(1);
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      showAdjacentBook(-1);
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Down)) scrollDescription(1);
    if (mappedInput.wasPressed(MappedInputManager::Button::Up)) scrollDescription(-1);
    return;
  }

  if (state == BrowserState::ERROR) {
    int tx = 0;
    int ty = 0;
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(tx, ty)) {
      if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
        if (catalogReleasedForDownload) {
          retryAfterDownloadError();
        } else {
          showLoadingBeforeFetch();
          fetchFeed(currentPath);
        }
      } else {
        launchWifiSelection();
      }
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      navigateBack();
    }
    return;
  }

  if (backAfterCancel) {
    backAfterCancel = false;
    loadCancelled = false;
    navigateBack();
    return;
  }

  if (state == BrowserState::CHECK_WIFI || state == BrowserState::LOADING) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      state == BrowserState::CHECK_WIFI ? onGoHome() : navigateBack();
    }
    return;
  }

  if (state == BrowserState::DOWNLOADING) {
#ifdef SIMULATOR
    if (!simulatorDemoCatalog()) return;
    if (uiReady) {
      const fui::InputSnapshot snap = touchSnapshotFrom(mappedInput);
      if (snap.touchPressed || snap.touchReleased) app.route(snap);
    }
    if (cancelDownload || mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      cancelDownload = false;
      finishDownload({}, HttpDownloader::ABORTED, "");
    }
#endif
    return;
  }

  if (state == BrowserState::BROWSING) {
    if (TouchHeaderBackButton::wasTapped(mappedInput, renderer)) {
      navigateBack();
      return;
    }
    if (confirmLongPressCaptured) {
      // The hold already opened Delete downloaded; its release is not a tap.
      if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
        (void)mappedInput.wasReleased(MappedInputManager::Button::Confirm);
        confirmLongPressCaptured = false;
      }
      return;
    }
    // Holding Select on Download all deletes this list's downloaded books. It
    // fires once the hold is long enough, so there is no need to guess when
    // to let go.
    if (storytellerLibrary && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
        mappedInput.getHeldTime() >= DELETE_ALL_HOLD_MS && entries && selectorIndex >= 0 &&
        selectorIndex < static_cast<int>(entryCount) && entries[selectorIndex].href == DOWNLOAD_ALL_HREF) {
      confirmLongPressCaptured = true;
      confirmDeleteDownloaded();
      return;
    }
    if (storytellerLibrary && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
        mappedInput.getHeldTime() >= DELETE_ALL_HOLD_MS && entries && selectorIndex >= 0 &&
        selectorIndex < static_cast<int>(entryCount) && entries[selectorIndex].type == OpdsEntryType::BOOK &&
        downloaded.test(selectorIndex)) {
      confirmLongPressCaptured = true;
      confirmDeleteBook();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      activateSelected();
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      navigateBack();
    }
    // Up never opens search: paging up past the top of a list only moves the
    // selection (below). Search is a row the reader selects and confirms.

    // Touch goes through the FreeInkApp: render() registered every tap target
    // (rows, header search button); route the snapshot and let the registered
    // handlers dispatch.
    if (uiReady) {
      const fui::InputSnapshot snap = touchSnapshotFrom(mappedInput);
      if (snap.touchPressed || snap.touchReleased) {
        const auto event = app.route(snap);
        // No pressed-state repaint: the render it triggers would drop a slow
        // tap's release inside the uiReady window (tap-to-activate needed two
        // taps), and it costs a second e-ink refresh per tap.
        if (app.invalidated()) requestUpdate();
        if (event) return;  // dispatched to onRowEvent/onSearchEvent
        if (state != BrowserState::BROWSING) return;
      }
    }

    if (entryCount > 0) {
      // Swipes scroll the viewport; the selection stays put (it may scroll
      // off-screen) and button navigation pulls the view back to it.
      const auto swipe = mappedInput.wasSwipe();
      if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
        const int delta = swipe == MappedInputManager::SwipeDir::Up ? visibleRows : -visibleRows;
        const int next = scrollListBy(topIndex, delta, visibleRows, static_cast<int>(entryCount));
        if (next != topIndex) {
          topIndex = next;
          requestUpdate();
        }
        return;
      }

      const auto moveSelection = [this](const int index) {
        selectorIndex = index;
        topIndex = followListSelection(selectorIndex, topIndex, visibleRows, static_cast<int>(entryCount));
        requestUpdate();
      };
      // In a paged list, moving past either end loads the neighbouring page
      // instead of wrapping around this one: a long library otherwise looks
      // like it ends after one page.
      const int lastRow = static_cast<int>(entryCount) - 1;
      int turn = 0;  // +1 next page, -1 previous page
      buttonNavigator.onNextRelease([this, &moveSelection, &turn, lastRow] {
        if (hasNextPageRow && selectorIndex == lastRow) {
          turn = 1;
          return;
        }
        moveSelection(ButtonNavigator::nextIndex(selectorIndex, entryCount));
      });
      buttonNavigator.onPreviousRelease([this, &moveSelection, &turn] {
        if (hasPrevPageRow && selectorIndex == 0) {
          turn = -1;
          return;
        }
        moveSelection(ButtonNavigator::previousIndex(selectorIndex, entryCount));
      });
      buttonNavigator.onNextContinuous([this, &moveSelection, lastRow] {
        // Holding stops on the next-page row; the next release goes on.
        int next = ButtonNavigator::nextPageIndex(selectorIndex, entryCount, visibleRows);
        if (hasNextPageRow && next <= selectorIndex) next = lastRow;
        moveSelection(next);
      });
      buttonNavigator.onPreviousContinuous([this, &moveSelection] {
        int previous = ButtonNavigator::previousPageIndex(selectorIndex, entryCount, visibleRows);
        if (hasPrevPageRow && previous >= selectorIndex) previous = 0;
        moveSelection(previous);
      });
      if (turn != 0) turnFeedPage(turn > 0);
    }
  }
}

bool OpdsBookBrowserActivity::preventAutoSleep() {
  if (OpdsDownloadQueue::instance().running()) return true;
  switch (state) {
    case BrowserState::CHECK_WIFI:
    case BrowserState::WIFI_SELECTION:
    case BrowserState::LOADING:
    case BrowserState::DOWNLOADING:
    case BrowserState::SEARCH_INPUT:
      return true;
    case BrowserState::BROWSING:
    case BrowserState::DESCRIPTION:
    case BrowserState::ERROR:
      return false;
  }
  return false;
}

void OpdsBookBrowserActivity::rootScreen(UiApp::ScreenType& screen, void* user) {
  auto* self = static_cast<OpdsBookBrowserActivity*>(user);
  switch (self->state) {
    case BrowserState::BROWSING:
      self->buildBrowsingScreen(screen);
      break;
    case BrowserState::DESCRIPTION:
      self->buildDescriptionScreen(screen);
      break;
    case BrowserState::DOWNLOADING:
      self->buildDownloadScreen(screen);
      break;
    default:
      self->buildStatusScreen(screen);
      break;
  }
}

// Shared chrome for every state: reserve the firmware's button-hint band and
// draw the themed header (padding, centering, and rule come from the theme).
void OpdsBookBrowserActivity::screenHeader(UiApp::ScreenType& screen, const bool withSearch) {
  screen.takeBottom(static_cast<int16_t>(UITheme::getButtonHintsReserve(renderer)));
  const bool useTouchBackHeader =
      (state == BrowserState::BROWSING || state == BrowserState::DESCRIPTION) && mappedInput.hasTouchHardware();
  if (useTouchBackHeader) {
    const Rect headerRect = TouchHeaderBackButton::headerRect(renderer, mappedInput);
    const auto backLayout = TouchHeaderBackButton::layout(headerRect);
    const bool showSearch = withSearch && !searchTemplate.empty();
    TouchHeaderBackButton::draw(renderer, uiTarget, headerRect, headerText(), false,
                                showSearch ? static_cast<int>(backLayout.iconRect.width + 8) : 0);
    screen.takeTop(static_cast<int16_t>(headerRect.height));

    if (showSearch) {
      fui::ButtonProps search;
      search.action = ACTION_SEARCH;
      search.styles = fui::plainStyles(fui::Paint::solid(fui::Color::Black));
      search.minTouchSize = screen.theme().minTouchSize;
      search.radius = 8;
      const fui::Rect searchRect{static_cast<int16_t>(headerRect.x + headerRect.width - backLayout.iconRect.width),
                                 static_cast<int16_t>(backLayout.iconRect.y),
                                 static_cast<int16_t>(backLayout.iconRect.width),
                                 static_cast<int16_t>(backLayout.iconRect.height)};
      screen.button(search, searchRect);
      // Keep the touch target clear of the divider, but draw the glyph on the
      // shared Back/title baseline instead of at the top of its action lane.
      const int16_t iconX =
          static_cast<int16_t>(searchRect.x + (searchRect.width - TouchHeaderBackButton::ICON_SIZE) / 2);
      const int16_t iconY = static_cast<int16_t>(backLayout.iconRect.y + TouchHeaderBackButton::TITLE_VERTICAL_OFFSET +
                                                 (backLayout.iconRect.height - TouchHeaderBackButton::ICON_SIZE) / 2);
      screen.target().bitmap(
          fui::Rect{iconX, iconY, TouchHeaderBackButton::ICON_SIZE, TouchHeaderBackButton::ICON_SIZE},
          fui::bitmapFromIcon(icon_search_32), fui::BitmapMode::Center, fui::Paint::solid(fui::Color::Black));
    }
  } else {
    fui::HeaderProps header;
    header.title = headerText();
    header.borderEdges = fui::EdgeBottom;
    if (withSearch && !searchTemplate.empty()) {
      header.trailingIcon = fui::bitmapFromIcon(icon_search_32);
      header.trailingAction = ACTION_SEARCH;
      // Optically align the icon with the title glyphs: text hangs low in its
      // line cell by the font's internal leading; drop the button to match.
      const int titleFontId = uiScaleSpec().titleFontId;
      header.actionOffsetY =
          static_cast<int16_t>((renderer.getLineHeight(titleFontId) - renderer.getTextHeight(titleFontId)) / 2);
    }
    screen.header(header);
  }
  // Same breathing room between header and content as the legacy screens.
  screen.spacer(static_cast<int16_t>(UITheme::getInstance().getMetrics().verticalSpacing));
}

void OpdsBookBrowserActivity::buildBrowsingScreen(UiApp::ScreenType& screen) {
  screenHeader(screen, !hasPrevPageRow);

  if (entryCount == 0) {
    screen.centeredText(tr(STR_NO_ENTRIES), screen.theme().bodyText);
    return;
  }

  // Rows are formatted on demand for the visible viewport only, so a redraw
  // never allocates; after a download the heap can be too fragmented for it.
  fui::ListProps props;
  props.rowProvider = &OpdsBookBrowserActivity::provideRow;
  props.rowProviderCtx = this;
  props.count = static_cast<uint16_t>(entryCount);
  props.selectedIndex = static_cast<int16_t>(selectorIndex);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.valueInset = 8;               // air between the nav chevron and the row edge
  const auto rows = configureUiList(props, screen.theme(), screen.body(), UiListRowType::WithSubtitle);
#if CROSSINK_OPDS_LIST_COVERS
  if (coversEnabled()) {
    // A 2:3 cover contained in a square box the height of the row's text.
    const int padding = std::max<int>(props.rowPaddingY, 4);  // -1 means the list default
    coverSize = static_cast<int16_t>(std::min<int>(props.rowHeight - 2 * padding, 80));
    props.iconSize = coverSize;
  }
#endif
  visibleRows = rows > 0 ? rows : 1;
  topIndex = scrollListBy(topIndex, 0, visibleRows, static_cast<int>(entryCount));  // clamp to range
  props.topIndex = static_cast<uint16_t>(topIndex);
  screen.list(props);
}

void OpdsBookBrowserActivity::provideRow(void* user, const uint16_t index, fui::ListItem& item) {
  auto& self = *static_cast<OpdsBookBrowserActivity*>(user);
  const auto& entry = self.entries[index];
  item.label = entry.title.c_str();
  if (entry.type == OpdsEntryType::BOOK && !entry.author.empty()) item.subtitle = entry.author.c_str();
  // The download queue row's second line: book in flight, size and speed.
  if (entry.type == OpdsEntryType::NAVIGATION && entry.href == QUEUE_HREF && !entry.author.empty())
    item.subtitle = entry.author.c_str();
  if (entry.type == OpdsEntryType::BOOK && self.downloaded.test(index)) item.value = tr(STR_DOWNLOADED);
  if (entry.type == OpdsEntryType::BOOK && self.failedRows.test(index)) {
    item.value = tr(STR_DOWNLOAD_FAILED_SHORT);
  } else if (entry.type == OpdsEntryType::BOOK && self.queued.test(index)) {
    item.value = tr(STR_QUEUED);
    const auto& queue = OpdsDownloadQueue::instance();
    if (queue.running() && queue.currentBook() != 0 && self.queuedKeys[index] == queue.currentBook()) {
      // The book in flight: show that it moves, not just that it waits.
      const int percent = queue.bookPercent();
      if (percent < 0) {
        item.value = tr(STR_DOWNLOAD_CONNECTING);
      } else {
        snprintf(self.inFlightLabel.data(), self.inFlightLabel.size(), "%d%%", percent);
        item.value = self.inFlightLabel.data();
      }
    }
  }
  if (entry.type == OpdsEntryType::NAVIGATION) {
    item.value = ">";
    // The server's own count. Storyteller's includes audiobook-only books,
    // which the reader does not list, so it can be higher than the rows inside.
    if (entry.count >= 0) {
      auto& label = self.countLabels[index];
      snprintf(label.data(), label.size(), "(%ld) >", static_cast<long>(entry.count));
      item.value = label.data();
    }
  }
#if CROSSINK_OPDS_LIST_COVERS
  if (self.coversEnabled()) {
    // Blank until its cover arrives, so every title starts at the same x.
    static const uint8_t BLANK[1] = {0};
    item.icon = fui::BitmapRef{BLANK, 1, 1, fui::BitmapFormat::BW1, false};
    for (size_t slot = 0; slot < COVER_SLOTS; ++slot) {
      if (self.coverEntry[slot] == static_cast<int16_t>(index)) item.icon = self.coverRefs[slot];
    }
  }
#endif
  item.actionValue = static_cast<int16_t>(index);
}

void OpdsBookBrowserActivity::buildDescriptionScreen(UiApp::ScreenType& screen) {
  screenHeader(screen, false);
  const auto& book = entries[selectorIndex];
  const auto& theme = screen.theme();
  const int16_t lh = screen.target().lineHeight(theme.bodyText.font);
  const int16_t gap = theme.spaceMd;
  fui::TextStyle title = theme.bodyText;
  title.maxLines = 2;
  // Touch screens get on-screen buttons; button devices already show the same
  // actions in the button hints below, so a second row would only repeat them.
  const bool touchButtons = mappedInput.hasTouchHardware();
  const fui::Rect actions = touchButtons ? screen.takeBottom(theme.rowHeight, gap) : fui::Rect{};
#if CROSSINK_OPDS_COVERS
  // Storyteller books show their cover here, beside the title and author, and
  // only here on the X3/X4 (list covers cost too much memory). The box stays
  // while the cover loads and goes if it fails; a screen too short for it
  // (landscape) keeps the text-only layout.
  const int16_t coverBlock = static_cast<int16_t>(DESCRIPTION_COVER_HEIGHT + gap);
  const int16_t smallLh = screen.target().lineHeight(theme.smallText.font);
  // Facts from `first` on, as full-width lines under what is drawn so far,
  // lined up with what is above them (`inset` from the edge).
  const auto drawFactsBelow = [&](const size_t first, const size_t most, const int16_t inset) {
    char fact[INFO_LINE_BYTES];
    size_t shown = 0;
    while (shown < most && descriptionInfoLine(first + shown, fact, sizeof(fact))) ++shown;
    for (size_t i = 0; i < shown; ++i) {
      descriptionInfoLine(first + i, fact, sizeof(fact));
      screen.target().text(screen.takeTop(smallLh, i + 1 == shown ? gap : 0).inset(fui::Insets{0, inset, 0, inset}),
                           fact, theme.smallText);
    }
  };
  if (descriptionCoverWanted() && screen.body().height >= coverBlock + lh * 4 + theme.rowHeight) {
    const fui::Rect top = screen.takeTop(DESCRIPTION_COVER_HEIGHT, gap).inset(fui::Insets{0, gap, 0, gap});
    const fui::Rect cover{top.x, top.y, DESCRIPTION_COVER_WIDTH, top.height};
    if (descriptionCoverFor == selectorIndex && descriptionCoverPixels) {
      screen.target().bitmap(cover, descriptionCoverRef, fui::BitmapMode::Center);
    }
    // Title and author stacked from the top, to the right of the cover.
    const int16_t textX = static_cast<int16_t>(cover.x + cover.width + gap);
    const int16_t textWidth = static_cast<int16_t>(top.x + top.width - textX);
    title.maxLines = 4;
    const int16_t titleHeight = fui::measureWrappedText(screen.target(), book.title.c_str(), title, textWidth).height;
    screen.target().text(fui::Rect{textX, top.y, textWidth, titleHeight}, book.title.c_str(), title);
    int16_t y = static_cast<int16_t>(top.y + titleHeight + gap);
    if (!book.author.empty()) {
      fui::TextStyle author = theme.smallText;
      author.maxLines = 2;
      const int16_t authorHeight =
          fui::measureWrappedText(screen.target(), book.author.c_str(), author, textWidth).height;
      screen.target().text(fui::Rect{textX, y, textWidth, authorHeight}, book.author.c_str(), author);
      y = static_cast<int16_t>(y + authorHeight + gap);
    }
    // The book's facts (status, size, series, ...) fill the space beside the
    // cover, one short line each; what does not fit goes under the cover, two
    // lines at most, so the summary keeps the rest of the page.
    char fact[INFO_LINE_BYTES];
    size_t index = 0;
    for (; y + smallLh <= top.y + top.height && descriptionInfoLine(index, fact, sizeof(fact)); ++index) {
      screen.target().text(fui::Rect{textX, y, textWidth, smallLh}, fact, theme.smallText);
      y = static_cast<int16_t>(y + smallLh);
    }
    drawFactsBelow(index, 2, gap);  // under the cover
  } else
#endif
  {
    screen.target().text(screen.takeTop(lh * 2, gap), book.title.c_str(), title);
    if (!book.author.empty()) screen.target().text(screen.takeTop(lh, gap), book.author.c_str(), theme.smallText);
#if CROSSINK_OPDS_COVERS
    drawFactsBelow(0, 2, 0);  // under the author, at its edge
#endif
  }
  const fui::Rect body = screen.body().inset(fui::Insets{0, gap, 0, gap});
  if (descriptionWidth != body.width) {
    descriptionLines = renderer.wrappedText(uiScaleSpec().bodyFontId,
                                            (book.unsupportedAcquisition || book.href.empty()) && !book.description[0]
                                                ? tr(STR_NOT_SUPPORTED)
                                                : book.description.data(),
                                            body.width, 64);
    descriptionWidth = body.width;
  }
  descriptionRows = std::max(1, static_cast<int>(body.height / lh));
  descriptionTop = scrollListBy(descriptionTop, 0, descriptionRows, static_cast<int>(descriptionLines.size()));
  for (int row = 0; row < descriptionRows && descriptionTop + row < static_cast<int>(descriptionLines.size()); ++row) {
    screen.target().text(fui::Rect{body.x, static_cast<int16_t>(body.y + row * lh), body.width, lh},
                         descriptionLines[descriptionTop + row].c_str(), theme.bodyText);
  }
  if (!touchButtons) return;
  const int16_t width = actions.width / 3;
  const char* labels[] = {tr(STR_PREV_BOOK), descriptionActionLabel(), tr(STR_NEXT_BOOK)};
  for (int i = 0; i < 3; ++i) {
    fui::ButtonProps button;
    button.label = labels[i];
    button.action = ACTION_DESCRIPTION;
    button.value = i - 1;
    button.enabled = i == 1 ? (!book.unsupportedAcquisition && !book.href.empty()) : adjacentBookIndex(i - 1) >= 0;
    screen.button(button, fui::Rect{static_cast<int16_t>(actions.x + i * width), actions.y, width, actions.height});
  }
}

void OpdsBookBrowserActivity::buildDownloadScreen(UiApp::ScreenType& screen) {
  screenHeader(screen, false);

  // Centered block: status line, book title, progress bar, cancel button.
  const auto& theme = screen.theme();
  fui::TextStyle centered = theme.bodyText;
  centered.align = fui::TextAlign::Center;
  const int16_t lh = screen.target().lineHeight(centered.font);
  const int16_t gap = theme.spaceMd;
  const int16_t barH = 16;
  const int16_t btnH = theme.rowHeight;
  const int16_t blockH = static_cast<int16_t>(lh * 3 + barH + btnH + gap * 4);
  const fui::Rect body = screen.body();
  if (body.height > blockH) screen.spacer(static_cast<int16_t>((body.height - blockH) / 2));

  screen.target().text(screen.takeTop(lh, gap), tr(STR_DOWNLOADING), centered);
  screen.target().text(screen.takeTop(lh, gap), statusMessage.c_str(), centered);

  const fui::Rect bar = screen.takeTop(barH, gap).inset(fui::Insets{0, 50, 0, 50});
  if (downloadTotal > 0) {
    fui::ProgressBarProps progress;
    progress.value = static_cast<int32_t>(downloadProgress);
    progress.max = static_cast<int32_t>(downloadTotal);
    progress.border = fui::Paint::solid(fui::Color::Black);
    progress.borderWidth = 1;
    fui::progressBar(screen.frame(), bar, progress);
  }
  // How much has arrived, as the download queue shows it: "4.4 of 16.5 MB".
  char sizeText[48] = {};
  if (downloadProgress > 0 || downloadTotal > 0) {
    char done[16];
    formatMegabytes(done, sizeof(done), downloadProgress);
    if (downloadTotal > 0) {
      char total[16];
      formatMegabytes(total, sizeof(total), downloadTotal);
      snprintf(sizeText, sizeof(sizeText), tr(STR_DOWNLOAD_SIZE_MB_FORMAT), done, total);
    } else {
      snprintf(sizeText, sizeof(sizeText), tr(STR_DOWNLOAD_SIZE_SO_FAR_MB_FORMAT), done);
    }
  }
  screen.target().text(screen.takeTop(lh, gap), sizeText, centered);

  const fui::Rect btnArea = screen.takeTop(btnH);
  const int16_t btnW = static_cast<int16_t>(btnArea.width / 3);
  fui::ButtonProps cancel;
  cancel.label = tr(STR_CANCEL);
  cancel.action = ACTION_CANCEL;
  screen.button(cancel, fui::Rect{static_cast<int16_t>(btnArea.x + (btnArea.width - btnW) / 2), btnArea.y, btnW, btnH});
}

void OpdsBookBrowserActivity::buildStatusScreen(UiApp::ScreenType& screen) {
  screenHeader(screen, false);

  fui::TextStyle centered = screen.theme().bodyText;
  centered.align = fui::TextAlign::Center;
  if (state == BrowserState::ERROR) {
    const int16_t lh = screen.target().lineHeight(centered.font);
    const int16_t gap = screen.theme().spaceMd;
    const bool showTapHint = mappedInput.hasTouch();
    const fui::Rect body = screen.body();
    // Most errors fit one line; an explanation (an expired link) wraps.
    fui::TextStyle message = centered;
    message.maxLines = 5;
    const int16_t messageH = std::max<int16_t>(
        lh, fui::measureWrappedText(screen.target(), errorMessage.c_str(), message, body.width).height);
    const int16_t blockH = static_cast<int16_t>(lh * (showTapHint ? 2 : 1) + messageH + gap * (showTapHint ? 2 : 1));
    if (body.height > blockH) screen.spacer(static_cast<int16_t>((body.height - blockH) / 2));
    screen.target().text(screen.takeTop(lh, gap), tr(STR_ERROR_MSG), centered);
    screen.target().text(screen.takeTop(messageH, gap), errorMessage.c_str(), message);
    if (showTapHint) screen.target().text(screen.takeTop(lh), tr(STR_TAP_TO_RETRY), centered);
    return;
  }
  // CHECK_WIFI / LOADING (and the brief child-activity handoff states).
  if (state == BrowserState::LOADING) {
    // "Loading", "Loading.", "Loading..", "Loading...": moves about once a
    // second while a request runs, so a slow server does not look frozen.
    std::string text = statusMessage;
    while (!text.empty() && (text.back() == '.' || text.back() == ' ')) text.pop_back();
    const uint8_t dots = loadingTick.load() % 4;
    text.append(dots, '.');
    text.append(3 - dots, ' ');  // keeps the centred text from shifting
    screen.centeredText(text.c_str(), centered);
    return;
  }
  screen.centeredText(statusMessage.c_str(), centered);
}

void OpdsBookBrowserActivity::render(RenderLock&&) {
  renderer.clearScreen();

  MappedInputManager::Labels labels;
  switch (state) {
    case BrowserState::BROWSING: {
      const bool isBook = entryCount > 0 && entries[selectorIndex].type == OpdsEntryType::BOOK;
      // A Storyteller book opens its description page (Download, Read or
      // Cancel there); elsewhere a plain book row downloads straight away.
      const bool downloadsDirectly = isBook && !storytellerLibrary && !downloaded.test(selectorIndex) &&
                                     !entries[selectorIndex].description[0] &&
                                     entries[selectorIndex].selfHref.empty() && !entries[selectorIndex].indirect &&
                                     !entries[selectorIndex].unsupportedAcquisition;
      const char* confirmLabel = downloadsDirectly ? tr(STR_DOWNLOAD) : tr(STR_OPEN);
      labels = mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), confirmLabel, tr(STR_DIR_UP),
                                     tr(STR_DIR_DOWN));
      break;
    }
    case BrowserState::DESCRIPTION:
      labels = mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), descriptionActionLabel(),
                                     adjacentBookIndex(-1) >= 0 ? tr(STR_PREV_BOOK) : "",
                                     adjacentBookIndex(1) >= 0 ? tr(STR_NEXT_BOOK) : "");
      break;
    case BrowserState::DOWNLOADING:
      labels = mappedInput.mapLabels(tr(STR_CANCEL), "", "", "");
      break;
    case BrowserState::ERROR:
      labels = mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), tr(STR_RETRY), "", "");
      break;
    default:
      labels = mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), "", "", "");
      break;
  }
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  uiReady = false;
  renderUiApp(app, uiTarget);
  uiReady = true;
  renderer.displayBuffer(screenTransitionRefresh.modeFor(static_cast<uint8_t>(state)));
}

bool OpdsBookBrowserActivity::pollLoading() {
  if (loadCancelled) return true;
  // The main loop is inside this request, so read the buttons here. Only a
  // release counts: the press and its release are then both used up, and the
  // list that loads next does not see a stray Back.
#ifdef SIMULATOR
  // The simulator keeps button edges for a whole main-loop pass; the device
  // clears them on every update(). This request is inside one long pass, so
  // start a new input frame here as the device would.
  gpio.beginFrame();
#endif
  mappedInput.update();
#ifdef SIMULATOR
  // The simulator shows frames (and takes screenshots) on this thread, which
  // the request is holding: show the Loading dots as the reader would see them.
  display.presentIfNeeded();
#endif
  // One release stops one request: the same release can still read as fresh
  // on the next poll (a follow-up page load) or on the next loop() pass, and
  // would then also leave the list. backReleaseUsed swallows it until Back is
  // seen released-and-idle.
  const bool backReleased = mappedInput.wasReleased(MappedInputManager::Button::Back);
  if (!backReleased) backReleaseUsed = false;
  if (backReleased && !backReleaseUsed) {
    LOG_INF("OPDS", "Back pressed while loading; stopping the request");
    backReleaseUsed = true;
    loadCancelled = true;
    return true;
  }
  const unsigned long now = millis();
  if (now - loadingTickMs >= LOADING_TICK_MS) {
    loadingTickMs = now;
    loadingTick.fetch_add(1);
    // Immediate: a deferred update would wait for this loop() pass to end.
    if (state == BrowserState::LOADING) requestUpdate(true);
  }
  return false;
}

HttpDownloader::DownloadOptions OpdsBookBrowserActivity::catalogRequestOptions(const std::string& authorizationOrigin) {
  HttpDownloader::DownloadOptions options;
  options.transport = HttpDownloader::Transport::WOLFSSL;
  options.authorizationOrigin = authorizationOrigin;
  options.headers = authHeaders.get();
  options.timeoutMs = CATALOG_TIMEOUT_MS;
  options.shouldCancel = [this] { return pollLoading(); };
  return options;
}

void OpdsBookBrowserActivity::showLoadingBeforeFetch() {
  {
    RenderLock lock;
    state = BrowserState::LOADING;
    statusMessage = tr(STR_LOADING);
    clearEntries();
    selectorIndex = 0;
    loadingTickMs = millis();
  }
  if (requestUpdateAndWait() != RequestUpdateResult::Rendered) {
    LOG_ERR("OPDS", "Loading screen could not be rendered before feed fetch");
    requestUpdate(true);
  }
}

void OpdsBookBrowserActivity::fetchFeed(const std::string& path) {
  // Loading is visible; publish the new feed and final state together. The
  // lock is let go while the network request runs (see below), so the
  // Loading screen can still be redrawn.
  std::optional<RenderLock> lock;
  lock.emplace();
  loadCancelled = false;
  if (!ensureEntryBuffer()) {
    state = BrowserState::ERROR;
    errorMessage = tr(STR_MEMORY_ERROR);
    requestUpdate();
    return;
  }

  if (storytellerLibrary && path.empty()) {
    buildStorytellerMenu();
    return;
  }

#ifdef SIMULATOR
  if (simulatorDemoCatalog()) {
    clearEntries();
    searchTemplate = "simulator://search?query={searchTerms}";

    if (path.empty()) {
      appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, "Browse fiction", "", "/fiction", ""});
      appendEntry(OpdsEntry{OpdsEntryType::BOOK, "The Left Hand of Darkness", "Ursula K. Le Guin",
                            "/books/the-left-hand-of-darkness.epub", ""});
      appendEntry(OpdsEntry{OpdsEntryType::BOOK, "A Room of One's Own", "Virginia Woolf",
                            "/books/a-room-of-ones-own.epub", ""});
      appendEntry(OpdsEntry{OpdsEntryType::BOOK, "Frankenstein", "Mary Shelley", "/books/frankenstein.epub", ""});
      snprintf(entries[1].description.data(), entries[1].description.size(), "%s",
               "A visitor to a distant world must learn to understand its people. "
               "This catalog description can be read before choosing Download. "
               "Use the page buttons or swipe to read the rest at larger text sizes.");
    } else {
      appendEntry(
          OpdsEntry{OpdsEntryType::BOOK, "The Dispossessed", "Ursula K. Le Guin", "/books/the-dispossessed.epub", ""});
      appendEntry(OpdsEntry{OpdsEntryType::BOOK, "Kindred", "Octavia E. Butler", "/books/kindred.epub", ""});
      appendEntry(
          OpdsEntry{OpdsEntryType::BOOK, "The Time Machine", "H. G. Wells", "/books/the-time-machine.epub", ""});
    }

    selectorIndex = 0;
    topIndex = 0;
    state = BrowserState::BROWSING;
    requestUpdate();
    return;
  }
#endif

  if (server.url.empty()) {
    state = BrowserState::ERROR;
    errorMessage = tr(STR_NO_SERVER_URL);
    requestUpdate();
    return;
  }

  clearEntries();
  std::string url = UrlUtils::buildUrl(server.url, path);
  const size_t skip = takeSkipMark(url);
  // Keep the normalized server URL alive for the synchronous fetch so
  // HttpDownloader can scope Basic auth even for legacy scheme-less entries.
  const std::string authorizationOrigin = UrlUtils::ensureProtocol(server.url);
  LOG_DBG("OPDS", "Fetching: %s", UrlUtils::forLog(url).c_str());
  OpdsFeedParser parser(entries.get(), pageRows());
  if (storytellerLibrary) parser.setMergeCopies(preferStorytellerEbook);
  parser.setSkipEntries(skip);
  parser.setPreferredLanguage(I18n::getInstance().getCode());
  HttpRequestDiagnostics diagnostics;
  HttpDownloader::Session requestSession;
  std::string finalFeedUrl;
  auto result = HttpDownloader::OK;
  if (parser) {
    HttpDownloader::DownloadOptions downloadOptions = catalogRequestOptions(authorizationOrigin);
    downloadOptions.session = &requestSession;
    downloadOptions.finalUrl = &finalFeedUrl;
    // The render task only draws the Loading screen in this state and does
    // not read the entry array the parser fills, so the request runs without
    // the lock: the dots move and the screen is never stuck mid-request.
    lock.reset();
    {
      OpdsDownloadQueue::NetworkGuard guard{&OpdsBookBrowserActivity::pollLoadingThunk, this};
      // Stop once the page is full: the rest is fetched again, page by page.
      result = guard.cancelled() ? HttpDownloader::ABORTED
                                 : catalogClient.get(
                                       url,
                                       [&parser](const uint8_t* data, const size_t len) {
                                         return parser.write(data, len) == len && !parser.full();
                                       },
                                       server.username, server.password, std::move(downloadOptions), &diagnostics);
    }
    lock.emplace();
  }
  parser.flush();  // Finalize before publishing or discarding the bounded entry array.
  if (loadCancelled) {
    // Back during the request: nothing to show here. loop() leaves the list.
    clearEntries();
    requestSession.reset();
    backAfterCancel = true;
    return;
  }
  if (result != HttpDownloader::OK && parser && parser.full()) {
    LOG_INF("OPDS", "Page full after %zu entries; stopped reading the feed", parser.getEntryCount());
    result = HttpDownloader::OK;
    diagnostics.callbackRejected = false;
  }

  // A parser rejection is the cause of a callback-aborted download, rather
  // than a server/connectivity error. Do not hide it behind the HTTP result.
  if (!parser && (result == HttpDownloader::OK || diagnostics.callbackRejected)) {
    clearEntries();
    state = BrowserState::ERROR;
    if (parser.getErrorReason() == OpdsParserError::BUFFER_MEMORY) {
      errorMessage = tr(STR_OPDS_FEED_BUFFER_MEMORY_ERROR);
    } else if (parser.getErrorReason() == OpdsParserError::PARSER_MEMORY) {
      errorMessage = tr(STR_MEMORY_ERROR);
    } else {
      errorMessage = tr(STR_PARSE_FEED_FAILED);
    }
    requestUpdate();
    return;
  }

  if (result != HttpDownloader::OK) {
    clearEntries();
    state = BrowserState::ERROR;
    switch (classifyFeedFailure(diagnostics,
                                result == HttpDownloader::HTTP_ERROR || result == HttpDownloader::UNAUTHORIZED)) {
      case OpdsFeedError::Unauthorized:
        errorMessage = linkedAccount()           ? tr(STR_STORYTELLER_LINK_EXPIRED)
                       : server.username.empty() ? tr(STR_FEED_LOGIN_REQUIRED)
                                                 : tr(STR_FEED_UNAUTHORIZED);
        break;
      case OpdsFeedError::Forbidden:
        errorMessage = tr(STR_FEED_FORBIDDEN);
        break;
      case OpdsFeedError::Redirected:
        errorMessage = tr(STR_FEED_REDIRECTED);
        break;
      case OpdsFeedError::ServerError:
        errorMessage = tr(STR_FEED_SERVER_ERROR);
        break;
      case OpdsFeedError::Unreachable:
        errorMessage = tr(STR_FEED_UNREACHABLE);
        break;
      default: {
        // The numbers make a report from the device diagnosable without a
        // serial log: the request's result and HTTP status, then the heap
        // (largest free block / free, KB) right after the failure.
        char detail[64];
        snprintf(detail, sizeof(detail), " (%d/%d, %d/%d KB)", static_cast<int>(result), diagnostics.status,
                 static_cast<int>(ESP.getMaxAllocHeap() / 1024), static_cast<int>(ESP.getFreeHeap() / 1024));
        errorMessage = tr(STR_FETCH_FEED_FAILED);
        errorMessage += detail;
        LOG_ERR("OPDS", "Feed failed: result %d, HTTP %d, open %d, tls %d, free %u, largest %u",
                static_cast<int>(result), diagnostics.status, diagnostics.openError, diagnostics.tlsError,
                static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
        break;
      }
    }
    requestUpdate();
    return;
  }

  searchTemplate = parser.getSearchTemplate();
  const std::string& feedBase = finalFeedUrl.empty() ? url : finalFeedUrl;
  searchBaseUrl = feedBase;
  if (searchTemplate.empty() && !parser.getSearchDescriptionUrl().empty()) {
    const auto descriptionUrl = UrlUtils::resolveReference(feedBase, parser.getSearchDescriptionUrl());
    HttpRedirectPolicy::Url feedOrigin, descriptionOrigin;
    // Linked discovery cannot downgrade an HTTPS catalog. Credentials remain
    // scoped to the configured origin, even for a legitimate external descriptor.
    if (!searchDescriptionUrl.empty() && descriptionUrl == searchDescriptionUrl) {
      // Fetched earlier this visit: reuse what it gave instead of another request.
      if (!searchDescriptionTemplate.empty()) {
        searchTemplate = searchDescriptionTemplate;
        searchBaseUrl = searchDescriptionBase;
      }
    } else if (HttpRedirectPolicy::parseUrl(feedBase, feedOrigin) &&
               HttpRedirectPolicy::parseUrl(descriptionUrl, descriptionOrigin) &&
               HttpRedirectPolicy::isAllowedRedirect(feedOrigin, descriptionOrigin)) {
      OpenSearchDescParser description;
      HttpDownloader::DownloadOptions options = catalogRequestOptions(authorizationOrigin);
      options.session = &requestSession;
      options.maxBytes = 16 * 1024;
      std::string finalDescriptionUrl;
      options.finalUrl = &finalDescriptionUrl;
      auto fetched = HttpDownloader::ABORTED;
      lock.reset();  // still the Loading screen: let it redraw (see above)
      {
        OpdsDownloadQueue::NetworkGuard guard{&OpdsBookBrowserActivity::pollLoadingThunk, this};
        if (!guard.cancelled()) {
          fetched = catalogClient.get(
              descriptionUrl,
              [&description](const uint8_t* bytes, size_t size) { return description.write(bytes, size) == size; },
              server.username, server.password, options);
        }
      }
      lock.emplace();
      description.flush();
      if (fetched == HttpDownloader::OK && !description.error() && !description.getTemplate().empty()) {
        const std::string& descriptionBase = finalDescriptionUrl.empty() ? descriptionUrl : finalDescriptionUrl;
        const auto resolved =
            UrlUtils::resolveReference(descriptionBase, expandOpdsSearchTemplate(description.getTemplate(), ""));
        HttpRedirectPolicy::Url target;
        if (HttpRedirectPolicy::parseUrl(resolved, target) &&
            HttpRedirectPolicy::isAllowedRedirect(feedOrigin, target)) {
          searchTemplate = description.getTemplate();
          searchBaseUrl = descriptionBase;
        }
      } else
        LOG_ERR("OPDS", "Linked search description unavailable");
      // Remember a definite answer (a template, or the server's refusal such
      // as Gutenberg's 404) for the visit; a cancelled or dropped fetch is
      // tried again on the next page.
      if (fetched == HttpDownloader::OK || fetched == HttpDownloader::HTTP_ERROR ||
          fetched == HttpDownloader::UNAUTHORIZED) {
        searchDescriptionUrl = descriptionUrl;
        searchDescriptionTemplate = searchTemplate;
        searchDescriptionBase = searchBaseUrl;
      }
    }
  }
  requestSession.reset();
  if (loadCancelled) {
    clearEntries();
    backAfterCancel = true;
    return;
  }
  std::string nextUrl = parser.getNextPageUrl();
  std::string prevUrl = parser.getPrevPageUrl();
  entryCount = parser.getEntryCount();
  const size_t rows = pageRows();
  const int32_t perPage = parser.getItemsPerPage();
  const bool serverPages = !parser.getNextPageUrl().empty() || !parser.getPrevPageUrl().empty();
  // Storyteller pages larger than ours are cut into parts of `rows` books;
  // `page=N` still picks the server page, so any page can be reached.
  const bool storytellerParts = storytellerLibrary && serverPages && perPage > static_cast<int32_t>(rows);
  // A feed longer than one page of entries, from a server that sent it all
  // at once (or a server page larger than ours): page through it here.
  if (skip > 0) {
    prevUrl = withSkipMark(url, skip > rows ? skip - rows : 0);
  } else if (storytellerParts && !prevUrl.empty()) {
    // Back from a server page's first part goes to the last part of the
    // page before it, which is a full page of perPage books.
    const size_t lastPart = (static_cast<size_t>(perPage) - 1) / rows * rows;
    prevUrl = withSkipMark(UrlUtils::resolveReference(feedBase, prevUrl), lastPart);
  }
  if (parser.full()) nextUrl = withSkipMark(url, skip + entryCount);
  for (size_t i = 0; i < entryCount; ++i) {
    if (entries[i].type == OpdsEntryType::NAVIGATION) replaceFolderEmoji(entries[i].title);
  }
  if (parser.wasTruncated()) {
    LOG_DBG("OPDS", "Feed truncated to %zu entries", entryCount);
  }
  pageItems = entryCount;
  feedTotal = parser.getTotalResults();
  // A page cut here can be reached directly only when the server sent the
  // whole list; Storyteller's own pages by their page number.
  const bool cutHere = skip > 0 || parser.full();
  if (storytellerLibrary && serverPages && (!cutHere || storytellerParts)) {
    pageJump = PageJump::PageParam;
  } else if (cutHere) {
    pageJump = serverPages ? PageJump::None : PageJump::Skip;
  } else {
    pageJump = storytellerLibrary && serverPages ? PageJump::PageParam : PageJump::None;
  }
  if (skip > 0) {
    pageFirstItem = skip;  // a page this reader cut from one long list: exact
  } else if (prevUrl.empty()) {
    pageFirstItem = 0;
  }
  if (!nextUrl.empty()) fullPageItems = std::max(fullPageItems, pageItems);
  // A server that pages the list itself and says its page size (Storyteller
  // sends opensearch:itemsPerPage) places this page exactly: rows can be fewer
  // than the server's items (books this reader leaves out or merges), which
  // made page 2 of 994 read "50-98" and the page count 21 instead of 20.
  serverPageSize = 0;
  serverPage = 1;
  if ((skip == 0 || storytellerParts) && serverPages && perPage > 0) {
    serverPageSize = static_cast<size_t>(perPage);
    serverPage = pageNumberIn(url);
    fullPageItems = std::min(serverPageSize, rows);
    pageFirstItem = static_cast<size_t>(serverPage - 1) * serverPageSize + skip;
  }
  LOG_INF("OPDS", "Page: items %zu-%zu of %ld%s", pageFirstItem + 1, pageFirstItem + pageItems,
          static_cast<long>(feedTotal), nextUrl.empty() ? " (last)" : "");

  if (!prevUrl.empty()) {
    hasPrevPageRow = true;
    for (size_t i = entryCount; i > 0; --i) {
      entries[i] = std::move(entries[i - 1]);
    }
    entries[0] = OpdsEntry{OpdsEntryType::NAVIGATION,
                           std::string(mappedInput.resolveLabel(mappedInput.withPreviousPageArrow(tr(STR_PREV_PAGE)))),
                           "", prevUrl, ""};
    entryCount++;
  }
  if (!nextUrl.empty()) {
    hasNextPageRow = appendEntry(OpdsEntry{
        OpdsEntryType::NAVIGATION,
        std::string(mappedInput.resolveLabel(mappedInput.withNextPageArrow(tr(STR_NEXT_PAGE)))), "", nextUrl, ""});
    if (!hasNextPageRow) LOG_DBG("OPDS", "No room for next-page entry");
  }

  if (!autoEnterTitle.empty()) {
    // Stay on the loading screen; navigateToEntry() fetches the match next.
    const std::string wanted = std::move(autoEnterTitle);
    autoEnterTitle.clear();
    for (size_t i = 0; i < entryCount; ++i) {
      if (entries[i].type == OpdsEntryType::NAVIGATION && strcasecmp(entries[i].title.c_str(), wanted.c_str()) == 0) {
        autoEnterHref = UrlUtils::resolveReference(feedBase, entries[i].href);
        return;
      }
    }
    LOG_INF("OPDS", "No \"%s\" entry in this feed", wanted.c_str());
    clearEntries();
  }
  addGoToPageRow();
  addSearchRow();
  if (storytellerLibrary) {
    markDownloadedEntries();
    addDownloadAllRow();
  }
#if CROSSINK_OPDS_COVERS
  listHasBooks = false;
  for (size_t i = 0; i < entryCount && !listHasBooks; ++i) listHasBooks = entries[i].type == OpdsEntryType::BOOK;
#endif

  selectorIndex = 0;
  topIndex = 0;
  state = entryCount == 0 ? BrowserState::ERROR : BrowserState::BROWSING;
  if (entryCount == 0) errorMessage = tr(STR_NO_ENTRIES);
  requestUpdate();
}

bool OpdsBookBrowserActivity::ensureEntryBuffer() {
  if (entries) return true;
  entries = makeUniqueNoThrow<OpdsEntry[]>(entryCapacity());
  if (!entries) LOG_ERR("OPDS", "Cannot allocate catalog (%zu bytes)", sizeof(OpdsEntry) * entryCapacity());
  return entries != nullptr;
}

void OpdsBookBrowserActivity::clearEntries() {
  // The app's interaction table still references the old row indices until
  // the next render, so stop routing touches while clearing the backing data.
  uiReady = false;
  // A failed fetch can populate slots before entryCount is published. Clear
  // the full bounded array so partial-feed strings cannot survive a retry.
  // Assigning an empty entry would keep each string's heap buffer (a move
  // from an empty, inline string copies into the old buffer), so the
  // largest title, link and id ever read stayed allocated in every slot.
  // Swapping the entry out hands those buffers to `gone`, which frees them.
  for (size_t i = 0; entries && i < entryCapacity(); ++i) {
    OpdsEntry gone;  // takes the row's strings and frees them at the end of this pass
    std::swap(entries[i], gone);
  }
  entryCount = 0;
  downloaded.reset();
  queued.reset();
  failedRows.reset();
#if CROSSINK_OPDS_COVERS
  resetCovers();
#endif
  hasPrevPageRow = false;
  hasNextPageRow = false;
}

bool OpdsBookBrowserActivity::appendEntry(OpdsEntry&& entry) {
  if (!entries || entryCount >= entryCapacity()) return false;
  entries[entryCount++] = std::move(entry);
  return true;
}

void OpdsBookBrowserActivity::navigateToEntry(const OpdsEntry& entry, const bool pageLink) {
  if (storytellerLibrary && entry.href == QUEUE_HREF) {
    auto& queue = OpdsDownloadQueue::instance();
    if (!queue.running()) {
      startQueue();
      return;
    }
    auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_STOP_DOWNLOADS), "");
    if (!dialog) return;
    startActivityForResult(std::move(dialog), [this](const ActivityResult& result) {
      if (!result.isCancelled) {
        // Stop clears the queue: the book in flight is abandoned and the
        // waiting ones dropped, so nothing is left to resume.
        auto& queue = OpdsDownloadQueue::instance();
        if (queue.stop(20000)) queue.discard();
        RenderLock lock;
        if (currentPath.empty()) {
          buildStorytellerMenu();
        } else {
          markDownloadedEntries();
        }
      }
      requestUpdate();
    });
    return;
  }
  if (storytellerLibrary && entry.href == DOWNLOAD_ALL_HREF) {
    startDownloadAll();
    return;
  }
  if (entry.href == GOTO_PAGE_HREF) {
    launchGoToPage();
    return;
  }
  if (storytellerLibrary && entry.href == DELETE_DOWNLOADED_HREF) {
    confirmDeleteDownloaded();
    return;
  }
  if (entry.href == SEARCH_ROW_HREF || (storytellerLibrary && entry.href == STORYTELLER_SEARCH_HREF)) {
    launchSearch();
    return;
  }
  if (storytellerLibrary && entry.href == STORYTELLER_READING_HREF) {
    // Back returns to the menu, not to the intermediate status list.
    pushHistory();
    currentPath = server.url + "/statuses";
    autoEnterTitle = STORYTELLER_READING_STATUS;
    autoEnterHref.clear();
    showLoadingBeforeFetch();
    fetchFeed(currentPath);
    autoEnterTitle.clear();  // a failed fetch returns before consuming it
    if (!autoEnterHref.empty()) {
      currentPath = std::move(autoEnterHref);
      autoEnterHref.clear();
      fetchFeed(currentPath);
    }
    return;
  }
  // Pagination stays in the same catalog; Back should return to its parent.
  const bool forward = pageLink && hasNextPageRow && selectorIndex == static_cast<int>(entryCount) - 1;
  if (pageLink) {
    // The page's place in the list, for the header; fetchFeed() corrects it
    // when the page says (a first page, or a page this reader cut).
    if (forward) {
      pageFirstItem += pageItems;
    } else {
      const size_t step = fullPageItems ? fullPageItems : pageRows();
      pageFirstItem = pageFirstItem > step ? pageFirstItem - step : 0;
    }
  } else {
    pushHistory();
    pageFirstItem = 0;
    fullPageItems = 0;
  }
  // Resolve to a full URL so sub-sub-navigation retains parent path context
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  currentPath = UrlUtils::resolveReference(feedUrl, entry.href);

  showLoadingBeforeFetch();
  fetchFeed(currentPath);
  if (!pageLink) return;
  RenderLock lock;
  if (state != BrowserState::BROWSING || entryCount == 0) return;
  // Down from the end of a page continues on the next one's first row; Up
  // from the top of a page continues on the previous one's last row.
  selectorIndex = forward ? firstContentRow() : lastContentRow();
  topIndex = followListSelection(selectorIndex, 0, visibleRows, static_cast<int>(entryCount));
  requestUpdate();
}

size_t OpdsBookBrowserActivity::takeSkipMark(std::string& url) {
  const size_t at = url.find(SKIP_MARK);
  if (at == std::string::npos) return 0;
  const size_t skip = std::strtoul(url.c_str() + at + sizeof(SKIP_MARK) - 1, nullptr, 10);
  url.erase(at);
  return skip;
}

std::string OpdsBookBrowserActivity::withSkipMark(const std::string& url, const size_t skip) {
  if (skip == 0) return url;
  char mark[40];
  snprintf(mark, sizeof(mark), "%s%zu", SKIP_MARK, skip);
  return url + mark;
}

void OpdsBookBrowserActivity::pushHistory() {
  const bool valid = entries && selectorIndex >= 0 && selectorIndex < static_cast<int>(entryCount);
  navigationHistory.push_back({currentPath, selectorIndex, topIndex,
                               valid ? entries[selectorIndex].href : std::string(), pageFirstItem, fullPageItems});
}

int OpdsBookBrowserActivity::firstContentRow() const {
  int row = hasPrevPageRow ? 1 : 0;
  while (row < static_cast<int>(entryCount) &&
         (entries[row].href == DOWNLOAD_ALL_HREF || entries[row].href == DELETE_DOWNLOADED_HREF ||
          entries[row].href == GOTO_PAGE_HREF || entries[row].href == SEARCH_ROW_HREF)) {
    ++row;
  }
  return std::min(row, std::max(0, static_cast<int>(entryCount) - 1));
}

int OpdsBookBrowserActivity::pageCount() const {
  if (feedTotal < 0 || fullPageItems == 0) return 0;
  if (pageJump == PageJump::PageParam && serverPageSize > 0) {
    // Full server pages give partsPerServerPage() pages each; the last one
    // only as many as its books fill.
    const size_t total = static_cast<size_t>(feedTotal);
    const size_t rest = total % serverPageSize;
    const size_t pages = total / serverPageSize * partsPerServerPage() + (rest + pageRows() - 1) / pageRows();
    return static_cast<int>(std::max<size_t>(pages, 1));
  }
  const size_t pages = (static_cast<size_t>(feedTotal) + fullPageItems - 1) / fullPageItems;
  return static_cast<int>(std::max<size_t>(pages, 1));
}

int OpdsBookBrowserActivity::currentPageNumber() const {
  if (pageJump == PageJump::PageParam && serverPageSize > 0) {
    const size_t part = (pageFirstItem - static_cast<size_t>(serverPage - 1) * serverPageSize) / pageRows();
    return static_cast<int>(static_cast<size_t>(serverPage - 1) * partsPerServerPage() + part) + 1;
  }
  return fullPageItems ? static_cast<int>(pageFirstItem / fullPageItems) + 1 : 1;
}

bool OpdsBookBrowserActivity::pageUrl(const int page, std::string& url) const {
  if (page < 1) return false;
  switch (pageJump) {
    case PageJump::None:
      return false;
    case PageJump::Skip:
      url = currentPath;
      takeSkipMark(url);
      url = withSkipMark(url, static_cast<size_t>(page - 1) * pageRows());
      return true;
    case PageJump::PageParam: {
      // Storyteller's page links differ only in `page=N` (none on page 1).
      if (!hasNextPageRow && !hasPrevPageRow) return false;
      const std::string& link = hasNextPageRow ? entries[entryCount - 1].href : entries[0].href;
      url = UrlUtils::resolveReference(UrlUtils::buildUrl(server.url, currentPath), link);
      takeSkipMark(url);
      // Page N of this reader is a part of server page S when the server's
      // pages are larger than ours.
      const size_t parts = serverPageSize > 0 ? partsPerServerPage() : 1;
      const int serverPageNumber = static_cast<int>(static_cast<size_t>(page - 1) / parts) + 1;
      const size_t partSkip = static_cast<size_t>(page - 1) % parts * pageRows();
      char number[12];
      snprintf(number, sizeof(number), "%d", serverPageNumber);
      size_t at = url.find("?page=");
      if (at == std::string::npos) at = url.find("&page=");
      if (at != std::string::npos) {
        at += 6;
        size_t end = at;
        while (end < url.size() && url[end] >= '0' && url[end] <= '9') ++end;
        url.replace(at, end - at, number);
      } else {
        const size_t fragment = url.find('#');
        const size_t insertAt = fragment == std::string::npos ? url.size() : fragment;
        const bool hasQuery = url.find('?') < insertAt;
        url.insert(insertAt, std::string(hasQuery ? "&page=" : "?page=") + number);
      }
      url = withSkipMark(url, partSkip);
      return true;
    }
  }
  return false;
}

void OpdsBookBrowserActivity::addGoToPageRow() {
  if (pageJump == PageJump::None || (!hasPrevPageRow && !hasNextPageRow)) return;
  if (entryCount >= entryCapacity()) return;
  char label[64];
  const int pages = pageCount();
  if (pages > 0) {
    snprintf(label, sizeof(label), tr(STR_OPDS_GO_TO_PAGE_FORMAT), std::min(currentPageNumber(), pages), pages);
  } else {
    snprintf(label, sizeof(label), "%s", tr(STR_OPDS_GO_TO_PAGE));
  }
  const size_t at = hasPrevPageRow ? 1 : 0;  // a previous-page row stays first
  for (size_t i = entryCount; i > at; --i) entries[i] = std::move(entries[i - 1]);
  entries[at] = OpdsEntry{OpdsEntryType::NAVIGATION, label, "", GOTO_PAGE_HREF, ""};
  entryCount++;
}

void OpdsBookBrowserActivity::addSearchRow() {
  // Storyteller keeps its Search row in the menu; a plain catalog gets one at
  // the top of the first page of each list that offers search. The slot is
  // the one a Storyteller list uses for Download all, so capacity is unchanged.
  if (storytellerLibrary || !searchOnFirstPage() || entryCount == 0 || entryCount >= entryCapacity()) return;
  for (size_t i = entryCount; i > 0; --i) entries[i] = std::move(entries[i - 1]);
  entries[0] = OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_SEARCH), "", SEARCH_ROW_HREF, ""};
  entryCount++;
}

void OpdsBookBrowserActivity::launchGoToPage() {
  state = BrowserState::SEARCH_INPUT;
  requestUpdate();
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_OPDS_GO_TO_PAGE), "", 6);
  if (!keyboard) {
    LOG_ERR("OPDS", "Cannot open the page number keyboard");
    state = BrowserState::BROWSING;
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    state = BrowserState::BROWSING;
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    const std::string& text = std::get<KeyboardResult>(result.data).text;
    char* end = nullptr;
    const long page = std::strtol(text.c_str(), &end, 10);
    if (text.empty() || page < 1 || (end && *end != '\0')) {
      LOG_INF("OPDS", "Go to page: \"%s\" is not a page number", text.c_str());
      requestUpdate();
      return;
    }
    goToPage(static_cast<int>(std::min<long>(page, 1000000)));
  });
}

void OpdsBookBrowserActivity::goToPage(int page) {
  const int pages = pageCount();
  if (pages > 0) page = std::min(page, pages);
  std::string url;
  if (!pageUrl(page, url)) {
    requestUpdate();
    return;
  }
  const size_t step = fullPageItems ? fullPageItems : pageRows();
  pageFirstItem = static_cast<size_t>(page - 1) * step;
  LOG_INF("OPDS", "Go to page %d of %d", page, pages);
  currentPath = std::move(url);
  showLoadingBeforeFetch();
  fetchFeed(currentPath);
  RenderLock lock;
  if (state != BrowserState::BROWSING || entryCount == 0) return;
  selectorIndex = firstContentRow();
  topIndex = followListSelection(selectorIndex, 0, visibleRows, static_cast<int>(entryCount));
  requestUpdate();
}

int OpdsBookBrowserActivity::pageNumberIn(const std::string& url) {
  // Storyteller's page links: `page=N`, none on page 1.
  size_t at = url.find("?page=");
  if (at == std::string::npos) at = url.find("&page=");
  if (at == std::string::npos) return 1;
  const long page = strtol(url.c_str() + at + 6, nullptr, 10);
  return page >= 1 && page <= 1000000 ? static_cast<int>(page) : 1;
}

int OpdsBookBrowserActivity::lastContentRow() const {
  const int row = static_cast<int>(entryCount) - (hasNextPageRow ? 2 : 1);
  return std::max(row, firstContentRow());
}

void OpdsBookBrowserActivity::turnFeedPage(const bool forward) {
  if (forward ? !hasNextPageRow : !hasPrevPageRow) return;
  const int row = forward ? static_cast<int>(entryCount) - 1 : 0;
  // Copy: loading the page clears the entry it came from.
  const OpdsEntry link = entries[row];
  selectorIndex = row;
  navigateToEntry(link, true);
}

void OpdsBookBrowserActivity::navigateBack() {
  catalogReleasedForDownload = false;
  if (navigationHistory.empty()) {
    if (confirmLeaveWhileDownloading()) return;
    onGoHome();
  } else {
    HistoryEntry parent = std::move(navigationHistory.back());
    navigationHistory.pop_back();
    currentPath = std::move(parent.path);
    pageFirstItem = parent.pageFirstItem;
    fullPageItems = parent.fullPageItems;
    showLoadingBeforeFetch();
    fetchFeed(currentPath);
    RenderLock lock;
    if (state != BrowserState::BROWSING || entryCount == 0) return;
    // The feed is fetched again, so a changed list only clamps the old row.
    selectorIndex = std::clamp(parent.selectorIndex, 0, static_cast<int>(entryCount) - 1);
    if (!parent.selectedHref.empty() && entries[selectorIndex].href != parent.selectedHref) {
      for (size_t i = 0; i < entryCount; ++i) {
        if (entries[i].href == parent.selectedHref) {
          selectorIndex = static_cast<int>(i);
          break;
        }
      }
    }
    topIndex = scrollListBy(parent.topIndex, 0, visibleRows, static_cast<int>(entryCount));
    topIndex = followListSelection(selectorIndex, topIndex, visibleRows, static_cast<int>(entryCount));
    requestUpdate();
  }
}

bool OpdsBookBrowserActivity::loadPublication(OpdsEntry& book, const std::string& url) {
  auto detail = makeUniqueNoThrow<OpdsEntry>();
  auto parser = detail ? makeUniqueNoThrow<OpdsJsonParser>(detail.get(), 1, true) : nullptr;
  if (!parser) {
    LOG_ERR("OPDS", "Cannot allocate publication parser");
    return false;
  }
  parser->setPreferredLanguage(I18n::getInstance().getCode());
  const std::string authorizationOrigin = UrlUtils::ensureProtocol(server.url);
  HttpDownloader::DownloadOptions options = catalogRequestOptions(authorizationOrigin);
  size_t received = 0;
  loadCancelled = false;
  OpdsDownloadQueue::NetworkGuard guard{&OpdsBookBrowserActivity::pollLoadingThunk, this};
  // Back stops the request; the details screen then shows what the list had.
  const auto result = guard.cancelled() ? HttpDownloader::ABORTED
                                        : catalogClient.get(
                                              url,
                                              [&](const uint8_t* data, size_t length) {
                                                // A metadata document is small; do not accept an unbounded mistaken
                                                // download.
                                                if (length > 256 * 1024 - received) return false;
                                                received += length;
                                                return parser->write(data, length) == length;
                                              },
                                              server.username, server.password, std::move(options));
  parser->flush();
  loadCancelled = false;
  if (result != HttpDownloader::OK || parser->error() || parser->getEntryCount() != 1) {
    LOG_ERR("OPDS", "Failed to load publication details");
    return false;
  }
  if (!detail->title.empty()) book.title = std::move(detail->title);
  if (!detail->author.empty()) book.author = std::move(detail->author);
  if (detail->description[0]) book.description = detail->description;
  if (!detail->href.empty()) {
    book.href = UrlUtils::resolveReference(url, detail->href);
    book.indirect = detail->indirect;
    book.unsupportedAcquisition = detail->unsupportedAcquisition;
  }
  book.selfHref.clear();
  return true;
}

void OpdsBookBrowserActivity::openPublication(OpdsEntry& book) {
  if (!book.selfHref.empty()) {
    const std::string url = UrlUtils::resolveReference(UrlUtils::buildUrl(server.url, currentPath), book.selfHref);
    {
      RenderLock lock;
      state = BrowserState::LOADING;
      statusMessage = tr(STR_LOADING);
      uiReady = false;
    }
    requestUpdateAndWait();
    loadPublication(book, url);  // without the lock, so Loading can redraw
  }
  RenderLock lock;
  descriptionLines.clear();
  descriptionWidth = descriptionTop = 0;
  state = BrowserState::DESCRIPTION;
  uiReady = false;
  requestUpdate();
}

void OpdsBookBrowserActivity::requestDownload(const OpdsEntry& selectedBook) {
  if (selectedBook.unsupportedAcquisition || selectedBook.href.empty()) return;
  if (storytellerLibrary && !selectedBook.indirect) {
    // Read-aloud or audio only: the reader never downloads those (a read-aloud
    // copy is often hundreds of MB). Say so even while the queue runs.
    std::string ebookUrl = selectedBook.href;
    if (!StorytellerSync::keepEbookOnly(ebookUrl)) {
      RenderLock lock;
      state = BrowserState::ERROR;
      errorMessage = tr(STR_STORYTELLER_NO_EBOOK);
      requestUpdate();
      return;
    }
  }
  if (storytellerLibrary && !selectedBook.indirect) {
    // A copy saved before the letter folders, or by hand, sits in the top
    // folder with no download record. Look there for this one pick (one
    // lookup; Download all skips it to keep large folders unread) and record it.
    // A top-folder file whose name the map gives to another book is that book.
    std::string legacy;
    if (legacyStorytellerPath(selectedBook, legacy) && !nameTakenByAnotherBook(selectedBook, legacy) &&
        Storage.exists(legacy.c_str())) {
      StorytellerSync::rememberDownload(selectedBook.href, legacy);
      {
        RenderLock lock;
        refreshMappedBooks();
        markDownloadedEntries();
        if (state == BrowserState::DESCRIPTION) state = BrowserState::BROWSING;
      }
      offerToOpen(legacy, selectedBook.title);
      return;
    }
  }
  if (storytellerLibrary && OpdsDownloadQueue::instance().running()) {
    // One transfer at a time: the worker takes it next (and publication
    // recovery below must not run under its in-flight file).
    if (!selectedBook.indirect && queueBook(selectedBook, UrlUtils::buildUrl(server.url, currentPath), true)) {
      RenderLock lock;
      if (state == BrowserState::DESCRIPTION) state = BrowserState::BROWSING;
      markDownloadedEntries();
      requestUpdate();
    }
    return;
  }
  auto resolved = makeUniqueNoThrow<OpdsEntry>();
  if (!resolved) {
    LOG_ERR("OPDS", "Cannot allocate selected publication");
    return;
  }
  *resolved = selectedBook;
  if (resolved->indirect) {
    {
      RenderLock lock;
      state = BrowserState::LOADING;
      statusMessage = tr(STR_LOADING);
      uiReady = false;
    }
    requestUpdateAndWait();
    RenderLock lock;
    std::string baseUrl = UrlUtils::buildUrl(server.url, currentPath);
    for (int hop = 0; resolved->indirect && hop < 4; ++hop) {
      const std::string url = UrlUtils::resolveReference(baseUrl, resolved->href);
      if (!loadPublication(*resolved, url)) break;
      baseUrl = url;
    }
    if (resolved->indirect || resolved->unsupportedAcquisition || resolved->href.empty()) {
      state = BrowserState::ERROR;
      errorMessage = tr(STR_NOT_SUPPORTED);
      requestUpdate();
      return;
    }
  }
  const auto& book = *resolved;
  std::string path;
  if (!bookPath(book, path)) {
    LOG_ERR("OPDS", "Invalid download folder");
    RenderLock lock;
    state = BrowserState::ERROR;
    errorMessage = tr(STR_OPDS_INVALID_FOLDER);
    requestUpdate();
    return;
  }
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  DownloadRequest request{UrlUtils::resolveReference(feedUrl, book.href), book.title, std::move(path), book.author};
  if (storytellerLibrary && !StorytellerSync::keepEbookOnly(request.url)) {
    // Read-aloud or audio only: nothing the reader should download.
    RenderLock lock;
    state = BrowserState::ERROR;
    errorMessage = tr(STR_STORYTELLER_NO_EBOOK);
    requestUpdate();
    return;
  }
  if (server.useServerFilename) {
    downloadBook(std::move(request));
    return;
  }
  // Recover an interrupted replacement before deciding whether the book exists.
  if (!FilePublication::recover()) {
    state = BrowserState::ERROR;
    errorMessage = tr(STR_DOWNLOAD_FAILED);
    requestUpdate();
    return;
  }
  if (!Storage.exists(request.filename.c_str())) {
    downloadBook(std::move(request));
    return;
  }
  if (storytellerLibrary) {
    // This book's file is already on the card (saved before the download map
    // knew it, or the map was cleared): record it and open it rather than
    // asking to download the same book over itself.
    StorytellerSync::rememberDownload(request.url, request.filename);
    {
      RenderLock lock;
      refreshMappedBooks();
      markDownloadedEntries();
      if (state == BrowserState::DESCRIPTION) state = BrowserState::BROWSING;
    }
    openBook(request.filename);
    return;
  }
  // Copy the destination before moving the request (argument evaluation order).
  const std::string destination = request.filename;
  confirmDownload(std::move(request), destination);
}

void OpdsBookBrowserActivity::confirmDownload(DownloadRequest request, const std::string& destination) {
  RenderLock lock;
  state = BrowserState::BROWSING;
  auto dialog =
      makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, std::string(tr(STR_REPLACE)) + "?", destination);
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate overwrite dialog");
    state = BrowserState::ERROR;
    errorMessage = tr(STR_MEMORY_ERROR);
    requestUpdate();
    return;
  }
  // A refreshed catalog may reorder or remove rows. Approval must still apply
  // to the original URL and filename, never the book now at the same index.
  startActivityForResult(std::move(dialog),
                         [this, request = std::move(request), destination](const ActivityResult& result) mutable {
                           if (result.isCancelled) {
                             requestUpdate();
                             return;
                           }
                           downloadBook(std::move(request), destination);
                         });
}

void OpdsBookBrowserActivity::downloadBook(DownloadRequest request, const std::string& approvedPath) {
  // The same book carries on from its saved part; any other book's is dropped.
  if (keptDownload.bytes == 0 || keptRequest.url != request.url || keptRequest.filename != request.filename) {
    discardKeptDownload();
  }
  keptRequest = {};
  keptApprovedPath.clear();
  {
    RenderLock lock;
    state = BrowserState::DOWNLOADING;
    statusMessage = request.title;
    downloadProgress = downloadTotal = 0;
    cancelDownload = false;
    goHomeAfterCancel = false;
    downloadSelectorIndex = selectorIndex;
    downloadTopIndex = topIndex;
    catalogReleasedForDownload = true;
    clearEntries();
    // clearEntries() alone leaves the fixed entry/description array allocated.
    entries.reset();
    std::vector<std::string>().swap(descriptionLines);
    descriptionWidth = descriptionTop = 0;
  }
  requestUpdate(true);

#ifdef SIMULATOR
  if (simulatorDemoCatalog()) {
    downloadProgress = 1;
    downloadTotal = 2;
    requestUpdate(true);
    return;
  }
#endif

  // This temporary is intentionally retained until downloadToFile returns;
  // DownloadOptions borrows it to avoid copying the server URL per transfer.
  const std::string authorizationOrigin = UrlUtils::ensureProtocol(server.url);
  // The request path was resolved before any overwrite prompt. Never re-read
  // the global setting here or a retry could create a different directory.
  const std::string downloadFolder = FsHelpers::extractFolderPath(request.filename);
  if (downloadFolder != "/" && !Storage.mkdir(downloadFolder.c_str()) && !Storage.exists(downloadFolder.c_str())) {
    LOG_ERR("OPDS", "Could not create download folder %s", downloadFolder.c_str());
    RenderLock lock;
    state = BrowserState::ERROR;
    errorMessage = tr(STR_DOWNLOAD_FAILED);
    requestUpdate();
    return;
  }

  LOG_DBG("OPDS", "Downloading: %s -> %s", UrlUtils::forLog(request.url).c_str(), request.filename.c_str());

  bool cancelRequested = false;
  auto pollCancel = [this, &cancelRequested] {
    if (cancelRequested || cancelDownload) {
      cancelRequested = true;
      return true;
    }
    mappedInput.update();
    if (mappedInput.wasHomeGesture()) {
      goHomeAfterCancel = true;
      cancelRequested = true;
    }
    if (mappedInput.isPressed(MappedInputManager::Button::Back) ||
        mappedInput.wasPressed(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      cancelRequested = true;
    }
    if (uiReady) {
      const fui::InputSnapshot snap = touchSnapshotFrom(mappedInput);
      if (snap.touchPressed || snap.touchReleased) app.route(snap);
    }
    // app.route() can set cancelDownload through onCancelEvent() during this poll.
    // cppcheck-suppress knownConditionTrueFalse
    return cancelRequested || cancelDownload;
  };
  HttpDownloader::DownloadOptions downloadOptions;
  downloadOptions.shouldCancel = pollCancel;
  downloadOptions.bufferSize = OPDS_DOWNLOAD_BUFFER_SIZE;
  downloadOptions.reserveFullRecord = true;
  downloadOptions.transport = HttpDownloader::Transport::WOLFSSL;
  downloadOptions.authorizationOrigin = authorizationOrigin;
  downloadOptions.headers = authHeaders.get();
  downloadOptions.cookies = catalogClient.cookies();
  downloadOptions.stageAsPart = true;
  std::string resolvedPath;
  downloadOptions.useServerFilename = server.useServerFilename;
  downloadOptions.overwriteApprovedPath = approvedPath;
  downloadOptions.resolvedPath = &resolvedPath;
  downloadOptions.checkFreeSpace = true;
  HttpDownloader::FailureInfo failure;
  downloadOptions.failure = &failure;
  downloadOptions.resumePoint = &keptDownload;
  downloadOptions.validate = [](const std::string& path) {
    ZipFile zip(path);
    size_t size = 0;
    return zip.getInflatedFileSize("META-INF/container.xml", &size) && size > 0;
  };
  int lastRenderedPercent = -1;
  unsigned long lastProgressUpdateMs = 0;

  const auto result = HttpDownloader::downloadToFile(
      request.url, request.filename,
      [this, &lastRenderedPercent, &lastProgressUpdateMs](const size_t downloaded, const size_t total) {
        downloadProgress = downloaded;
        downloadTotal = total;
        const int percent = total > 0 ? static_cast<int>(static_cast<uint64_t>(downloaded) * 100 / total) : 0;
        const unsigned long now = millis();
        if (percent >= 100 || lastRenderedPercent < 0 ||
            percent >= lastRenderedPercent + DOWNLOAD_PROGRESS_STEP_PERCENT ||
            now - lastProgressUpdateMs >= DOWNLOAD_PROGRESS_MIN_UPDATE_MS) {
          lastRenderedPercent = percent;
          lastProgressUpdateMs = now;
          requestUpdate(true);
        }
      },
      &cancelRequested, server.username, server.password, downloadOptions);

  if (result != HttpDownloader::OK || failure.cardWriteFailures > 0) {
    // Kept on the card for a look afterwards; the battery is in it because a
    // low cell under Wi-Fi load is one suspect for failed SD writes.
    const char* step = result == HttpDownloader::FILE_ERROR ? HttpDownloader::lastFileErrorStep() : "";
    appendDownloadLog(
        "single %s: error %d%s%s at %u of %u B, card fails %u (err 0x%02X/0x%02X), battery %u%%, rssi %d, free %u",
        request.title.c_str(), static_cast<int>(result), *step ? " sd " : "", step,
        static_cast<unsigned>(failure.received), static_cast<unsigned>(failure.total),
        static_cast<unsigned>(failure.cardWriteFailures), static_cast<unsigned>(failure.cardErrorCode),
        static_cast<unsigned>(failure.cardErrorData & 0xFF), static_cast<unsigned>(powerManager.getBatteryPercentage()),
        WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0, static_cast<unsigned>(ESP.getFreeHeap()));
  }
  if (keptDownload.bytes > 0) {
    // Part of the book is saved: Retry downloads this same book again from there.
    keptRequest = request;
    keptApprovedPath = approvedPath;
  }
  // The downloader has closed TLS and file handles before the catalog reload.
  finishDownload(std::move(request), result, resolvedPath, failure);
}

void OpdsBookBrowserActivity::retryAfterDownloadError() {
  if (keptDownload.bytes == 0 || keptRequest.url.empty()) {
    restoreCatalogAfterDownload();
    return;
  }
  // Download the book that failed again, carrying on from the part already saved.
  DownloadRequest again = keptRequest;  // a copy: downloadBook matches it against keptRequest
  const std::string approved = keptApprovedPath;
  downloadBook(std::move(again), approved);
}

void OpdsBookBrowserActivity::discardKeptDownload() {
  if (keptDownload.bytes > 0 && !keptDownload.path.empty() && Storage.exists(keptDownload.path.c_str())) {
    if (Storage.remove(keptDownload.path.c_str())) {
      LOG_INF("OPDS", "Removed the saved part of a failed download (%zu bytes)", keptDownload.bytes);
    } else {
      LOG_ERR("OPDS", "Could not remove a kept partial download");
    }
  }
  keptDownload = {};
  keptRequest = {};
  keptApprovedPath.clear();
}

void OpdsBookBrowserActivity::setDownloadFailedMessage(const HttpDownloader::FailureInfo& failure) {
  char text[160];
  switch (failure.cause) {
    case HttpDownloader::FailureCause::UNREACHABLE:
      errorMessage = tr(STR_DOWNLOAD_FAILED_UNREACHABLE);
      return;
    case HttpDownloader::FailureCause::NOT_FOUND:
      errorMessage = tr(STR_DOWNLOAD_FAILED_NOT_FOUND);
      return;
    case HttpDownloader::FailureCause::SERVER_ERROR:
      snprintf(text, sizeof(text), tr(STR_DOWNLOAD_FAILED_SERVER_FORMAT), failure.status);
      errorMessage = text;
      return;
    case HttpDownloader::FailureCause::HTTP_STATUS:
      snprintf(text, sizeof(text), tr(STR_DOWNLOAD_FAILED_HTTP_FORMAT), failure.status);
      errorMessage = text;
      return;
    case HttpDownloader::FailureCause::CONNECTION_LOST:
      errorMessage = tr(STR_DOWNLOAD_FAILED_CONNECTION_LOST);
      return;
    case HttpDownloader::FailureCause::DAMAGED:
      errorMessage = tr(STR_DOWNLOAD_FAILED_DAMAGED);
      return;
    case HttpDownloader::FailureCause::NONE:
      break;
  }
  errorMessage = tr(STR_DOWNLOAD_FAILED);
}

void OpdsBookBrowserActivity::setCardFailedMessage(const char* step, const HttpDownloader::FailureInfo& failure) {
  // Which SD step failed (HttpDownloader::lastFileErrorStep), in the reader's
  // words; a write says how far the book got, as a card that stops at the same
  // point every time is a different problem from one that fails at random.
  const auto is = [step](const char* name) { return step && strcmp(step, name) == 0; };
  if (is("write") || is("sync")) {
    char got[16];
    formatMegabytes(got, sizeof(got), failure.received);
    char text[160];
    if (failure.total > 0) {
      char of[16];
      formatMegabytes(of, sizeof(of), failure.total);
      snprintf(text, sizeof(text), tr(STR_DOWNLOAD_FAILED_CARD_WRITE_FORMAT), got, of);
    } else {
      snprintf(text, sizeof(text), tr(STR_DOWNLOAD_FAILED_CARD_WRITE_AT_FORMAT), got);
    }
    errorMessage = text;
  } else if (is("open") || is("stage") || is("partial") || is("recover")) {
    errorMessage = tr(STR_DOWNLOAD_FAILED_CARD_CREATE);
  } else if (is("close")) {
    errorMessage = tr(STR_DOWNLOAD_FAILED_CARD_FINISH);
  } else if (is("publish")) {
    errorMessage = tr(STR_DOWNLOAD_FAILED_CARD_MOVE);
  } else {
    errorMessage = tr(STR_DOWNLOAD_FAILED);
  }
  LOG_ERR("OPDS", "Download not saved: SD step %s at %zu of %zu bytes", step && *step ? step : "?", failure.received,
          failure.total);
}

void OpdsBookBrowserActivity::finishDownload(DownloadRequest request, const HttpDownloader::DownloadError result,
                                             const std::string& resolvedPath,
                                             const HttpDownloader::FailureInfo& failure) {
  if (result == HttpDownloader::OK) {
    // A book from Storyteller's catalog keeps its Storyteller id for progress sync.
    StorytellerSync::rememberDownload(request.url, resolvedPath);
    if (!clearBookCachePreservingUserState(resolvedPath, true)) {
      LOG_ERR("OPDS", "File saved but cache refresh failed: %s", resolvedPath.c_str());
      RenderLock lock;
      state = BrowserState::ERROR;
      errorMessage = tr(STR_DOWNLOAD_FAILED);
      requestUpdate();
      return;
    }
    // A book picked on its own shows in the Library (its history) right away;
    // Download all does not add its books, so a whole shelf does not bury it.
    RECENT_BOOKS.addOrUpdateBook(resolvedPath, request.title, request.author, "");
    restoreCatalogAfterDownload();
    if (storytellerLibrary && state == BrowserState::BROWSING) offerToOpen(resolvedPath, request.title);
  } else if (result == HttpDownloader::FILE_EXISTS) {
    restoreCatalogAfterDownload();
    if (state == BrowserState::BROWSING) confirmDownload(std::move(request), resolvedPath);
  } else if (result == HttpDownloader::ABORTED) {
    LOG_INF("OPDS", "Download cancelled");
    if (goHomeAfterCancel) {
      onGoHome();
      return;
    }
    mappedInput.suppressNextBackRelease();
    restoreCatalogAfterDownload();
  } else {
    RenderLock lock;
    state = BrowserState::ERROR;
    if (result == HttpDownloader::INSUFFICIENT_SPACE) {
      errorMessage = tr(STR_SD_CARD_FULL);
    } else if (result == HttpDownloader::UNAUTHORIZED) {
      errorMessage = linkedAccount() ? tr(STR_STORYTELLER_LINK_EXPIRED) : tr(STR_FEED_UNAUTHORIZED);
    } else if (result == HttpDownloader::HTTP_ERROR) {
      setDownloadFailedMessage(failure);
    } else if (result == HttpDownloader::FILE_ERROR) {
      setCardFailedMessage(HttpDownloader::lastFileErrorStep(), failure);
    } else {
      errorMessage = tr(STR_DOWNLOAD_FAILED);
    }
    requestUpdate();
  }
}

#if CROSSINK_OPDS_COVERS

#endif

void OpdsBookBrowserActivity::restoreCatalogAfterDownload() {
  showLoadingBeforeFetch();
  fetchFeed(currentPath);
  RenderLock lock;
  if (state != BrowserState::BROWSING) return;  // Keep the fetch/allocation error and Retry path.
  selectorIndex = std::clamp(downloadSelectorIndex, 0, static_cast<int>(entryCount) - 1);
  topIndex = scrollListBy(downloadTopIndex, 0, visibleRows, static_cast<int>(entryCount));
  catalogReleasedForDownload = false;
  uiReady = false;
  requestUpdate();
}

void OpdsBookBrowserActivity::launchSearch() {
  state = BrowserState::SEARCH_INPUT;
  requestUpdate();

  auto keyboard = std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_SEARCH));
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    state = BrowserState::BROWSING;
    if (!result.isCancelled) {
      performSearch(std::get<KeyboardResult>(result.data).text);
    } else {
      requestUpdate();
    }
  });
}

void OpdsBookBrowserActivity::performSearch(const std::string& query) {
  if (query.empty() || searchTemplate.empty()) {
    state = BrowserState::BROWSING;
    requestUpdate();
    return;
  }

  const std::string expanded = expandOpdsSearchTemplate(searchTemplate, opdsPercentEncode(query));
  const std::string feedUrl =
      searchBaseUrl.empty() ? UrlUtils::buildUrl(UrlUtils::ensureProtocol(server.url), currentPath) : searchBaseUrl;
  const std::string url = UrlUtils::resolveReference(feedUrl, expanded);

  pushHistory();
  currentPath = url;

  showLoadingBeforeFetch();
  fetchFeed(url);
}

void OpdsBookBrowserActivity::checkAndConnectWifi() {
  if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
    showLoadingBeforeFetch();
    fetchFeed(currentPath);
    return;
  }
  launchWifiSelection();
}

void OpdsBookBrowserActivity::launchWifiSelection() {
  state = BrowserState::WIFI_SELECTION;
  requestUpdate();

  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) { onWifiSelectionComplete(!result.isCancelled); });
}

void OpdsBookBrowserActivity::onWifiSelectionComplete(const bool connected) {
  if (connected) {
    if (catalogReleasedForDownload) {
      retryAfterDownloadError();
    } else {
      showLoadingBeforeFetch();
      fetchFeed(currentPath);
    }
  } else {
    // Leave WiFi up; onExit's silent reboot handles teardown without fragmenting.
    state = BrowserState::ERROR;
    errorMessage = tr(STR_CONNECTION_FAILED);
    requestUpdate();
  }
}
