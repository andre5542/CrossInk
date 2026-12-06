#include "OpdsBookBrowserActivity.h"

#include <Arduino.h>
#include <FilePublication.h>
#include <FreeInkUIIcon.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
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
#include "network/OpdsCoverCache.h"
#include "network/OpdsDownloadQueue.h"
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
constexpr size_t OPDS_DOWNLOAD_BUFFER_SIZE = 2048;
constexpr fui::ActionId ACTION_ROW = 1;
constexpr fui::ActionId ACTION_SEARCH = 2;
constexpr fui::ActionId ACTION_CANCEL = 3;
constexpr fui::ActionId ACTION_DESCRIPTION = 4;
constexpr int DOWNLOAD_PROGRESS_STEP_PERCENT = 5;
constexpr unsigned long DOWNLOAD_PROGRESS_MIN_UPDATE_MS = 5000;

bool isStorytellerEbook(const OpdsEntry& entry) {
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  return StorytellerSync::parseDownloadLink(entry.href, uuid, format) && std::strcmp(format, "ebook") == 0;
}

// Storyteller lists each copy of a book (read-aloud, ebook) as its own entry
// with the same id, so a page of 50 books can hold more than 50 entries. Fold
// the copies into one row and download the plain ebook when there is one.
bool preferStorytellerEbook(const OpdsEntry& kept, const OpdsEntry& next) {
  return !isStorytellerEbook(kept) && isStorytellerEbook(next);
}
// Storyteller menu rows that are not plain catalog links.
constexpr char STORYTELLER_SEARCH_HREF[] = "crossink:storyteller-search";
constexpr char STORYTELLER_READING_HREF[] = "crossink:storyteller-reading";
constexpr char DOWNLOAD_ALL_HREF[] = "crossink:download-all";
constexpr char QUEUE_HREF[] = "crossink:download-queue";
// Download all follows next-page links to the end of the catalog. These only
// stop a runaway feed: the queue counts books in 16 bits, and 5000 pages is
// 250,000 books at Storyteller's default 50 a page.
constexpr int DOWNLOAD_ALL_MAX_PAGES = 5000;
constexpr size_t DOWNLOAD_ALL_MAX_QUEUED = 60000;

bool isStorytellerEbookLink(const std::string& href) { return href.find("format=ebook") != std::string::npos; }
// Storyteller's built-in status (STATUS_READING in its web app); it sets a
// book to this status when progress is first uploaded.
constexpr char STORYTELLER_READING_STATUS[] = "Reading";

std::string buildBookFilenameBase(const OpdsEntry& book, const OpdsFilenameFormat format) {
  if (book.author.empty()) return book.title;
  if (book.title.empty()) return book.author;
  if (format == OpdsFilenameFormat::TITLE_AUTHOR) return book.title + " - " + book.author;
  return book.author + " - " + book.title;
}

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

// Storyteller books go to <folder>/<letter>/, so no folder holds a whole
// library: FAT finds a name by reading its folder from the start. The letter
// is the file name's first (the author's, by default): A-Z, accented Latin
// letters under their base letter, digits under "0-9", the rest under "#".
const char* storytellerShard(const std::string& filename) {
  static const char* const LETTERS[] = {"A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
                                        "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z"};
  // U+00C0..U+00FF (UTF-8 C3 80..C3 BF) to a base letter, 0 for none.
  static const char LATIN1[] = "AAAAAAACEEEEIIIIDNOOOOO\0OUUUUYTSaaaaaaaceeeeiiiidnooooo\0ouuuuyty";
  if (filename.empty()) return "#";
  unsigned char c = static_cast<unsigned char>(filename[0]);
  if (c == 0xC3 && filename.size() > 1) {
    const unsigned char next = static_cast<unsigned char>(filename[1]);
    if (next >= 0x80 && next <= 0xBF) c = static_cast<unsigned char>(LATIN1[next - 0x80]);
  }
  if (c >= 'a' && c <= 'z') c = static_cast<unsigned char>(c - 'a' + 'A');
  if (c >= 'A' && c <= 'Z') return LETTERS[c - 'A'];
  if (c >= '0' && c <= '9') return "0-9";
  return "#";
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

  sdFontSystem.releaseLoadedFont(renderer);

  state = BrowserState::CHECK_WIFI;
  entryCount = 0;
  catalogReleasedForDownload = false;
  navigationHistory.clear();
  searchTemplate = "";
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
  if (entry.type == OpdsEntryType::BOOK && storytellerLibrary && queued.test(selectorIndex)) {
    // Waiting in (or being saved by) the background queue: offer to cancel it.
    confirmCancelQueued(entry);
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
    self->scrollDescription(event.value);
}

void OpdsBookBrowserActivity::loop() {
  if (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased()) lastInputMs = millis();
  if (storytellerLibrary) pollQueue();
#if CROSSINK_OPDS_COVERS
  if (state == BrowserState::BROWSING && uiReady && coversEnabled()) pumpCovers();
#endif
  if (state == BrowserState::WIFI_SELECTION || state == BrowserState::SEARCH_INPUT) {
    return;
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
    buttonNavigator.onNext([this] { scrollDescription(1); });
    buttonNavigator.onPrevious([this] { scrollDescription(-1); });
    return;
  }

  if (state == BrowserState::ERROR) {
    int tx = 0;
    int ty = 0;
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(tx, ty)) {
      if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
        if (catalogReleasedForDownload) {
          restoreCatalogAfterDownload();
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
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      activateSelected();
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      navigateBack();
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      if (!searchTemplate.empty() && selectorIndex == 0) launchSearch();
    }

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
      buttonNavigator.onNextRelease(
          [this, &moveSelection] { moveSelection(ButtonNavigator::nextIndex(selectorIndex, entryCount)); });
      buttonNavigator.onPreviousRelease(
          [this, &moveSelection] { moveSelection(ButtonNavigator::previousIndex(selectorIndex, entryCount)); });
      buttonNavigator.onNextContinuous([this, &moveSelection] {
        moveSelection(ButtonNavigator::nextPageIndex(selectorIndex, entryCount, visibleRows));
      });
      buttonNavigator.onPreviousContinuous([this, &moveSelection] {
        moveSelection(ButtonNavigator::previousPageIndex(selectorIndex, entryCount, visibleRows));
      });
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
  screenHeader(screen, true);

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
#if CROSSINK_OPDS_COVERS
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
  if (entry.type == OpdsEntryType::BOOK && self.downloaded.test(index)) item.value = tr(STR_DOWNLOADED);
  if (entry.type == OpdsEntryType::BOOK && self.queued.test(index)) item.value = tr(STR_QUEUED);
  if (entry.type == OpdsEntryType::NAVIGATION) {
    item.value = ">";
    if (entry.count >= 0) {
      auto& label = self.countLabels[index];
      snprintf(label.data(), label.size(), "(%ld) >", static_cast<long>(entry.count));
      item.value = label.data();
    }
  }
#if CROSSINK_OPDS_COVERS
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
  screen.target().text(screen.takeTop(lh * 2, gap), book.title.c_str(), title);
  if (!book.author.empty()) screen.target().text(screen.takeTop(lh, gap), book.author.c_str(), theme.smallText);
  const fui::Rect actions = screen.takeBottom(theme.rowHeight, gap);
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
  const int16_t width = actions.width / 3;
  const char* labels[] = {tr(STR_PREV_PAGE), descriptionActionLabel(), tr(STR_NEXT_PAGE)};
  for (int i = 0; i < 3; ++i) {
    fui::ButtonProps button;
    button.label = labels[i];
    button.action = ACTION_DESCRIPTION;
    button.value = i - 1;
    button.enabled = i == 1 ? (!book.unsupportedAcquisition && !book.href.empty())
                            : (i == 0 ? descriptionTop > 0
                                      : descriptionTop + descriptionRows < static_cast<int>(descriptionLines.size()));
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
  const int16_t blockH = static_cast<int16_t>(lh * 2 + barH + btnH + gap * 3);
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
  screen.centeredText(statusMessage.c_str(), centered);
}

void OpdsBookBrowserActivity::render(RenderLock&&) {
  renderer.clearScreen();

  MappedInputManager::Labels labels;
  switch (state) {
    case BrowserState::BROWSING: {
      const bool alreadyDownloaded = entryCount > 0 && downloaded.test(selectorIndex);
      const bool waiting = entryCount > 0 && storytellerLibrary && queued.test(selectorIndex) &&
                           entries[selectorIndex].type == OpdsEntryType::BOOK;
      const char* confirmLabel =
          waiting ? tr(STR_CANCEL)
          : (entryCount > 0 && !alreadyDownloaded && entries[selectorIndex].type == OpdsEntryType::BOOK &&
             !entries[selectorIndex].description[0] && entries[selectorIndex].selfHref.empty() &&
             !entries[selectorIndex].indirect && !entries[selectorIndex].unsupportedAcquisition)
              ? tr(STR_DOWNLOAD)
              : tr(STR_OPEN);
      const char* searchLabel = (!searchTemplate.empty() && selectorIndex == 0) ? tr(STR_SEARCH) : tr(STR_DIR_UP);
      labels =
          mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), confirmLabel, searchLabel, tr(STR_DIR_DOWN));
      break;
    }
    case BrowserState::DESCRIPTION:
      labels = mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), descriptionActionLabel(),
                                     tr(STR_PREV_PAGE), tr(STR_NEXT_PAGE));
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

void OpdsBookBrowserActivity::showLoadingBeforeFetch() {
  {
    RenderLock lock;
    state = BrowserState::LOADING;
    statusMessage = tr(STR_LOADING);
    clearEntries();
    selectorIndex = 0;
  }
  if (requestUpdateAndWait() != RequestUpdateResult::Rendered) {
    LOG_ERR("OPDS", "Loading screen could not be rendered before feed fetch");
    requestUpdate(true);
  }
}

void OpdsBookBrowserActivity::fetchFeed(const std::string& path) {
  RenderLock lock;  // Loading is visible; publish the new feed and final state together.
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
  const std::string url = UrlUtils::buildUrl(server.url, path);
  // Keep the normalized server URL alive for the synchronous fetch so
  // HttpDownloader can scope Basic auth even for legacy scheme-less entries.
  const std::string authorizationOrigin = UrlUtils::ensureProtocol(server.url);
  LOG_DBG("OPDS", "Fetching: %s", UrlUtils::forLog(url).c_str());
  OpdsFeedParser parser(entries.get(), MAX_OPDS_FEED_ENTRIES);
  if (storytellerLibrary) parser.setMergeCopies(preferStorytellerEbook);
  parser.setPreferredLanguage(I18n::getInstance().getCode());
  HttpRequestDiagnostics diagnostics;
  HttpDownloader::Session requestSession;
  std::string finalFeedUrl;
  auto result = HttpDownloader::OK;
  if (parser) {
    HttpDownloader::DownloadOptions downloadOptions;
    downloadOptions.transport = HttpDownloader::Transport::WOLFSSL;
    downloadOptions.authorizationOrigin = authorizationOrigin;
    downloadOptions.headers = authHeaders.get();
    downloadOptions.session = &requestSession;
    downloadOptions.finalUrl = &finalFeedUrl;
    OpdsDownloadQueue::NetworkGuard guard;
    result = catalogClient.get(
        url, [&parser](const uint8_t* data, const size_t len) { return parser.write(data, len) == len; },
        server.username, server.password, std::move(downloadOptions), &diagnostics);
  }
  parser.flush();  // Finalize before publishing or discarding the bounded entry array.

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
        errorMessage = linkedAccount() ? tr(STR_STORYTELLER_LINK_EXPIRED) : tr(STR_FEED_UNAUTHORIZED);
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
      default:
        errorMessage = tr(STR_FETCH_FEED_FAILED);
        break;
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
    if (HttpRedirectPolicy::parseUrl(feedBase, feedOrigin) &&
        HttpRedirectPolicy::parseUrl(descriptionUrl, descriptionOrigin) &&
        HttpRedirectPolicy::isAllowedRedirect(feedOrigin, descriptionOrigin)) {
      OpenSearchDescParser description;
      HttpDownloader::DownloadOptions options;
      options.transport = HttpDownloader::Transport::WOLFSSL;
      options.authorizationOrigin = authorizationOrigin;
      options.headers = authHeaders.get();
      options.session = &requestSession;
      options.maxBytes = 16 * 1024;
      std::string finalDescriptionUrl;
      options.finalUrl = &finalDescriptionUrl;
      OpdsDownloadQueue::NetworkGuard guard;
      const auto fetched = catalogClient.get(
          descriptionUrl,
          [&description](const uint8_t* bytes, size_t size) { return description.write(bytes, size) == size; },
          server.username, server.password, options);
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
    }
  }
  requestSession.reset();
  const auto& nextUrl = parser.getNextPageUrl();
  const auto& prevUrl = parser.getPrevPageUrl();
  entryCount = parser.getEntryCount();
  for (size_t i = 0; i < entryCount; ++i) {
    if (entries[i].type == OpdsEntryType::NAVIGATION) replaceFolderEmoji(entries[i].title);
  }
  if (parser.wasTruncated()) {
    LOG_DBG("OPDS", "Feed truncated to %zu entries", entryCount);
  }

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

void OpdsBookBrowserActivity::buildStorytellerMenu() {
  clearEntries();
  // Catalog links are absolute so they resolve the same from any feed.
  const std::string& base = server.url;
  auto& queue = OpdsDownloadQueue::instance();
  char queueLabel[64] = {};
  if (queue.running()) {
    snprintf(queueLabel, sizeof(queueLabel), tr(STR_DOWNLOADS_PROGRESS_FORMAT),
             static_cast<int>(queue.done() + queue.failed()), static_cast<int>(queue.total()));
  } else if (const size_t left = queue.remaining()) {
    snprintf(queueLabel, sizeof(queueLabel), tr(STR_RESUME_DOWNLOADS_FORMAT), static_cast<int>(left));
  }
  if (queueLabel[0]) appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, queueLabel, "", QUEUE_HREF, ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_SEARCH), "", STORYTELLER_SEARCH_HREF, ""});
  appendEntry(
      OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_CURRENTLY_READING), "", STORYTELLER_READING_HREF, ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_RECENTLY_ADDED), "",
                        base + "/books?sort=createdAt&order=desc", ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_ALL_BOOKS), "",
                        base + "/books?sort=title&order=asc", ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_COLLECTIONS), "", base + "/collections", ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_LIBRARY_SERIES), "", base + "/series", ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_AUTHORS), "", base + "/authors", ""});
  // The header search works from the menu without loading a feed first.
  searchTemplate = base + "/search?query={searchTerms}";
  searchBaseUrl = base;
  selectorIndex = 0;
  topIndex = 0;
  state = BrowserState::BROWSING;
  requestUpdate();
}

bool OpdsBookBrowserActivity::destinationPath(const OpdsEntry& book, std::string& path) const {
  if (!OpdsDownloadFolder::normalize(OpdsDownloadFolder::effective(server.downloadFolder, SETTINGS.opdsDownloadFolder),
                                     path)) {
    return false;
  }
  const std::string filename = StringUtils::sanitizeFilename(buildBookFilenameBase(book, server.filenameFormat));
  if (storytellerLibrary) {
    // The card's top folder is the default for OPDS downloads; a Storyteller
    // library gets its own folder there, split by letter.
    if (path.empty() || path == "/") path = STORYTELLER_FOLDER;
    path += '/';
    path += storytellerShard(filename);
  }
  if (path != "/") path += '/';
  path += filename;
  path += ".epub";
  return true;
}

bool OpdsBookBrowserActivity::legacyStorytellerPath(const OpdsEntry& book, std::string& path) const {
  // Where Storyteller downloads went before the letter folders.
  if (!OpdsDownloadFolder::normalize(OpdsDownloadFolder::effective(server.downloadFolder, SETTINGS.opdsDownloadFolder),
                                     path)) {
    return false;
  }
  if (path != "/") path += '/';
  path += StringUtils::sanitizeFilename(buildBookFilenameBase(book, server.filenameFormat));
  path += ".epub";
  return true;
}

namespace {
uint32_t queuedPathKey(const char* path, const size_t length) {
  uint32_t hash = 2166136261u;  // FNV-1a
  for (size_t i = 0; i < length; ++i) hash = (hash ^ static_cast<uint8_t>(path[i])) * 16777619u;
  return hash;
}

// FAT matches names regardless of ASCII case, so names and paths are compared
// case-folded: "x.epub" and "X.epub" are the same file on the card.
uint32_t foldedKey(const char* text, const size_t length) {
  uint32_t hash = 2166136261u;  // FNV-1a
  for (size_t i = 0; i < length; ++i) {
    char c = text[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
  }
  return hash;
}
uint32_t foldedKey(const std::string& text) { return foldedKey(text.c_str(), text.size()); }

const char* baseName(const std::string& path) {
  const size_t slash = path.rfind('/');
  return path.c_str() + (slash == std::string::npos ? 0 : slash + 1);
}

// Grows `keys` by one slot when the heap allows: std::vector aborts when
// growth fails, so check the largest free block first. Doubling keeps the
// number of reallocations (and fragments) small.
template <typename T>
bool reserveOneMore(std::vector<T>& keys) {
  if (keys.size() < keys.capacity()) return true;
  const size_t next = keys.capacity() < 256 ? 256 : keys.capacity() * 2;
  if (ESP.getMaxAllocHeap() < next * sizeof(T) + 4096) return false;
  keys.reserve(next);
  return true;
}

uint32_t mappedBookKey(const char* uuid, const char* format);

// Which book a download link names: its Storyteller id and format (the same
// book under any feed URL), or for another catalog the resolved URL itself.
uint32_t bookKeyForUrl(const std::string_view url) {
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  if (StorytellerSync::parseDownloadLink(url, uuid, format)) return mappedBookKey(uuid, format);
  return queuedPathKey(url.data(), url.size());
}

// " [1a2b3c4d]" before ".epub": the first digits of the Storyteller id, so the
// second book with a name always gets the same one.
void addBookTag(const std::string& url, std::string& path) {
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  char tag[16];
  if (StorytellerSync::parseDownloadLink(url, uuid, format)) {
    snprintf(tag, sizeof(tag), " [%.8s]", uuid);
  } else {
    snprintf(tag, sizeof(tag), " [%08lx]", static_cast<unsigned long>(queuedPathKey(url.c_str(), url.size())));
  }
  const size_t dot = path.rfind('.');
  path.insert(dot == std::string::npos || dot < path.rfind('/') + 1 ? path.size() : dot, tag);
}

uint32_t mappedBookKey(const char* uuid, const char* format) {
  uint32_t hash = 2166136261u;
  auto mix = [&hash](const char* text) {
    for (; *text; ++text) {
      hash ^= static_cast<uint8_t>(*text);
      hash *= 16777619u;
    }
  };
  mix(uuid);
  mix("\t");
  mix(format);
  return hash;
}
}  // namespace

void OpdsBookBrowserActivity::refreshMappedBooks() {
  if (!mapIndexOk) return;
  struct Added {
    OpdsBookBrowserActivity& self;
    bool full = false;
  } added{*this};
  const size_t before = mappedBooks.size();
  const size_t namesBefore = mappedNames.size();
  mapOffset = StorytellerSync::forEachMappedBook(
      mapOffset,
      [](const char* uuid, const char* format, const char* fileName, void* context) {
        auto& a = *static_cast<Added*>(context);
        if (a.full) return;
        if (!reserveOneMore(a.self.mappedBooks) || (*fileName && !reserveOneMore(a.self.mappedNames))) {
          LOG_ERR("OPDS", "Download index full at %u books; checking files instead",
                  static_cast<unsigned>(a.self.mappedBooks.size()));
          a.full = true;
          return;
        }
        const uint32_t book = mappedBookKey(uuid, format);
        a.self.mappedBooks.push_back(book);
        if (*fileName) a.self.mappedNames.push_back(NameOwner{foldedKey(fileName, std::strlen(fileName)), book});
      },
      &added);
  if (added.full) {
    mapIndexOk = false;
    std::vector<uint32_t>().swap(mappedBooks);
    std::vector<NameOwner>().swap(mappedNames);
    return;
  }
  // The visitor above grows both vectors through a void* context, which
  // cppcheck cannot follow.
  // cppcheck-suppress knownConditionTrueFalse
  if (mappedBooks.size() != before) {
    std::sort(mappedBooks.begin(), mappedBooks.end());
    mappedBooks.erase(std::unique(mappedBooks.begin(), mappedBooks.end()), mappedBooks.end());
  }
  // cppcheck-suppress knownConditionTrueFalse
  if (mappedNames.size() != namesBefore) {
    // Stable: for a name mapped more than once, the newest line stays last
    // and wins (a file saved again, or replaced, belongs to its newest book).
    std::stable_sort(mappedNames.begin(), mappedNames.end());
    auto out = mappedNames.begin();
    for (auto it = mappedNames.begin(); it != mappedNames.end();) {
      auto next = it + 1;
      while (next != mappedNames.end() && next->name == it->name) ++next;
      *out++ = *(next - 1);
      it = next;
    }
    mappedNames.erase(out, mappedNames.end());
  }
}

void OpdsBookBrowserActivity::noteMappedBook(const uint32_t book, const uint32_t name) {
  if (!mapIndexOk) return;
  // Reserve before searching: growing a vector moves it.
  if (!std::binary_search(mappedBooks.begin(), mappedBooks.end(), book) && reserveOneMore(mappedBooks)) {
    mappedBooks.insert(std::lower_bound(mappedBooks.begin(), mappedBooks.end(), book), book);
  }
  const NameOwner owner{name, book};
  auto named = std::lower_bound(mappedNames.begin(), mappedNames.end(), owner);
  if (named != mappedNames.end() && named->name == name) {
    named->book = book;
  } else if (reserveOneMore(mappedNames)) {
    mappedNames.insert(std::lower_bound(mappedNames.begin(), mappedNames.end(), owner), owner);
  }
}

bool OpdsBookBrowserActivity::nameTakenByAnotherBook(const OpdsEntry& book, const std::string& path) const {
  if (!storytellerLibrary || !mapIndexOk || mappedNames.empty()) return false;
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  if (!StorytellerSync::parseDownloadLink(book.href, uuid, format)) return false;
  const char* name = baseName(path);
  const NameOwner wanted{foldedKey(name, std::strlen(name)), 0};
  const auto owner = std::lower_bound(mappedNames.begin(), mappedNames.end(), wanted);
  return owner != mappedNames.end() && owner->name == wanted.name && owner->book != mappedBookKey(uuid, format);
}

bool OpdsBookBrowserActivity::bookPath(const OpdsEntry& book, std::string& path) const {
  if (!destinationPath(book, path)) return false;
  if (nameTakenByAnotherBook(book, path)) addBookTag(book.href, path);
  return true;
}

bool OpdsBookBrowserActivity::isMappedBook(const char* uuid, const char* format) const {
  return std::binary_search(mappedBooks.begin(), mappedBooks.end(), mappedBookKey(uuid, format));
}

bool OpdsBookBrowserActivity::isMappedBook(const OpdsEntry& entry) const {
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  return StorytellerSync::parseDownloadLink(entry.href, uuid, format) && isMappedBook(uuid, format);
}

void OpdsBookBrowserActivity::markDownloadedEntries() {
  // A book counts as downloaded when the sync map has it (every Storyteller
  // download is recorded there), so a page needs no file lookups. Opening it
  // checks the file; a deleted book then downloads again.
  downloaded.reset();
  queued.reset();
  if (server.useServerFilename) return;  // the name is only known after download
  refreshMappedBooks();
  // Queued rows are matched by book, not by file name: a different book with
  // the same title and author is not this one.
  std::vector<uint32_t> books(entryCount);
  std::bitset<OPDS_BROWSER_ENTRY_CAPACITY> missing;
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  for (size_t i = 0; i < entryCount; ++i) {
    const auto& entry = entries[i];
    if (entry.type != OpdsEntryType::BOOK || entry.unsupportedAcquisition) continue;
    if (mapIndexOk && isMappedBook(entry)) {
      downloaded.set(i);
      continue;
    }
    std::string path;
    if (!mapIndexOk && bookPath(entry, path) && Storage.exists(path.c_str())) {
      downloaded.set(i);
      continue;
    }
    if (entry.href.empty()) continue;
    books[i] = bookKeyForUrl(UrlUtils::resolveReference(feedUrl, entry.href));
    missing.set(i);
  }
  if (missing.none() || OpdsDownloadQueue::instance().remaining() == 0) return;
  // One pass over the queue marks every waiting row on this page.
  struct Marks {
    const std::vector<uint32_t>& books;
    const std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& missing;
    std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& queued;
  } marks{books, missing, queued};
  OpdsDownloadQueue::instance().forEachQueued(
      [](const char* url, const size_t urlLength, const char*, size_t, void* context) {
        auto& m = *static_cast<Marks*>(context);
        const uint32_t book = bookKeyForUrl(std::string_view(url, urlLength));
        for (size_t i = 0; i < m.books.size(); ++i) {
          if (m.missing.test(i) && m.books[i] == book) m.queued.set(i);
        }
      },
      &marks);
}

bool OpdsBookBrowserActivity::ensureEntryBuffer() {
  if (entries) return true;
  entries = makeUniqueNoThrow<OpdsEntry[]>(OPDS_BROWSER_ENTRY_CAPACITY);
  if (!entries) LOG_ERR("OPDS", "Cannot allocate catalog (%zu bytes)", sizeof(OpdsEntry) * OPDS_BROWSER_ENTRY_CAPACITY);
  return entries != nullptr;
}

void OpdsBookBrowserActivity::clearEntries() {
  // The app's interaction table still references the old row indices until
  // the next render, so stop routing touches while clearing the backing data.
  uiReady = false;
  // A failed fetch can populate slots before entryCount is published. Clear
  // the full bounded array so partial-feed strings cannot survive a retry.
  for (size_t i = 0; entries && i < OPDS_BROWSER_ENTRY_CAPACITY; ++i) {
    entries[i] = OpdsEntry{};
  }
  entryCount = 0;
  downloaded.reset();
  queued.reset();
#if CROSSINK_OPDS_COVERS
  resetCovers();
#endif
  hasPrevPageRow = false;
  hasNextPageRow = false;
}

bool OpdsBookBrowserActivity::appendEntry(OpdsEntry&& entry) {
  if (!entries || entryCount >= OPDS_BROWSER_ENTRY_CAPACITY) return false;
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
      // The book in flight stays queued and starts over on Resume.
      if (!result.isCancelled) OpdsDownloadQueue::instance().requestStop();
      requestUpdate();
    });
    return;
  }
  if (storytellerLibrary && entry.href == DOWNLOAD_ALL_HREF) {
    startDownloadAll();
    return;
  }
  if (storytellerLibrary && entry.href == STORYTELLER_SEARCH_HREF) {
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
  if (!pageLink) pushHistory();
  // Resolve to a full URL so sub-sub-navigation retains parent path context
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  currentPath = UrlUtils::resolveReference(feedUrl, entry.href);

  showLoadingBeforeFetch();
  fetchFeed(currentPath);
}

void OpdsBookBrowserActivity::pushHistory() { navigationHistory.push_back({currentPath, selectorIndex, topIndex}); }

void OpdsBookBrowserActivity::navigateBack() {
  catalogReleasedForDownload = false;
  if (navigationHistory.empty()) {
    onGoHome();
  } else {
    HistoryEntry parent = std::move(navigationHistory.back());
    navigationHistory.pop_back();
    currentPath = std::move(parent.path);
    showLoadingBeforeFetch();
    fetchFeed(currentPath);
    RenderLock lock;
    if (state != BrowserState::BROWSING || entryCount == 0) return;
    // The feed is fetched again, so a changed list only clamps the old row.
    selectorIndex = std::clamp(parent.selectorIndex, 0, static_cast<int>(entryCount) - 1);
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
  HttpDownloader::DownloadOptions options;
  options.transport = HttpDownloader::Transport::WOLFSSL;
  const std::string authorizationOrigin = UrlUtils::ensureProtocol(server.url);
  options.authorizationOrigin = authorizationOrigin;
  options.headers = authHeaders.get();
  size_t received = 0;
  OpdsDownloadQueue::NetworkGuard guard;
  const auto result = catalogClient.get(
      url,
      [&](const uint8_t* data, size_t length) {
        // A metadata document is small; do not accept an unbounded mistaken download.
        if (length > 256 * 1024 - received) return false;
        received += length;
        return parser->write(data, length) == length;
      },
      server.username, server.password, std::move(options));
  parser->flush();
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
    RenderLock lock;
    loadPublication(book, url);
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
  downloadOptions.stageAsPart = true;
  std::string resolvedPath;
  downloadOptions.useServerFilename = server.useServerFilename;
  downloadOptions.overwriteApprovedPath = approvedPath;
  downloadOptions.resolvedPath = &resolvedPath;
  downloadOptions.checkFreeSpace = true;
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

  // The downloader has closed TLS and file handles before the catalog reload.
  finishDownload(std::move(request), result, resolvedPath);
}

void OpdsBookBrowserActivity::finishDownload(DownloadRequest request, const HttpDownloader::DownloadError result,
                                             const std::string& resolvedPath) {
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
    errorMessage = result == HttpDownloader::INSUFFICIENT_SPACE                ? tr(STR_SD_CARD_FULL)
                   : result == HttpDownloader::UNAUTHORIZED && linkedAccount() ? tr(STR_STORYTELLER_LINK_EXPIRED)
                                                                               : tr(STR_DOWNLOAD_FAILED);
    requestUpdate();
  }
}

int OpdsBookBrowserActivity::preferredCopy(const size_t index) const {
  const auto& entry = entries[index];
  if (entry.type != OpdsEntryType::BOOK || entry.unsupportedAcquisition || entry.indirect || entry.href.empty()) {
    return -1;
  }
  if (entry.id.empty() || isStorytellerEbookLink(entry.href)) return static_cast<int>(index);
  // Storyteller lists a book once per format under one id. A read-aloud EPUB
  // carries the whole narration (often hundreds of MB) and syncs no better.
  for (size_t j = 0; j < entryCount; ++j) {
    if (j != index && entries[j].type == OpdsEntryType::BOOK && entries[j].id == entry.id &&
        isStorytellerEbookLink(entries[j].href)) {
      return static_cast<int>(j);
    }
  }
  return static_cast<int>(index);
}

void OpdsBookBrowserActivity::addDownloadAllRow() {
  // Author, collection and series lists hold only folders; their later pages
  // do too, so there is nothing to download from them.
  bool hasBooks = false;
  for (size_t i = 0; i < entryCount && !hasBooks; ++i) hasBooks = entries[i].type == OpdsEntryType::BOOK;
  if (!hasBooks) return;
  size_t missing = 0;
  for (size_t i = 0; i < entryCount; ++i) {
    if (preferredCopy(i) != static_cast<int>(i)) continue;  // not a book, or another copy of one
    bool onCard = downloaded.test(i) || queued.test(i);
    for (size_t j = 0; j < entryCount && !onCard; ++j) {
      onCard = j != i && entries[j].type == OpdsEntryType::BOOK && !entries[j].id.empty() &&
               entries[j].id == entries[i].id && (downloaded.test(j) || queued.test(j));
    }
    if (!onCard) ++missing;
  }
  // Later pages may still hold missing books, so offer the row whenever the
  // feed continues; on a single page, only when it saves a step.
  if (!hasNextPageRow && missing < 2) return;
  if (entryCount >= OPDS_BROWSER_ENTRY_CAPACITY) return;
  const size_t at = hasPrevPageRow ? 1 : 0;  // a previous-page row stays first
  for (size_t i = entryCount; i > at; --i) {
    entries[i] = std::move(entries[i - 1]);
    downloaded[i] = downloaded[i - 1];
    queued[i] = queued[i - 1];
  }
  char label[64];
  if (hasNextPageRow) {
    snprintf(label, sizeof(label), "%s", tr(STR_DOWNLOAD_ALL));
  } else {
    snprintf(label, sizeof(label), tr(STR_DOWNLOAD_ALL_FORMAT), static_cast<int>(missing));
  }
  entries[at] = OpdsEntry{OpdsEntryType::NAVIGATION, label, "", DOWNLOAD_ALL_HREF, ""};
  downloaded[at] = false;
  queued[at] = false;
  entryCount++;
}

bool OpdsBookBrowserActivity::queueBook(const OpdsEntry& book, const std::string& feedUrl, const bool chosen) {
  std::string path;
  if (!bookPath(book, path)) return false;
  // On the card already: the sync map says so (no directory scan per book).
  // Without the index, ask the card; a copy the map does not know about is
  // found by the worker (FILE_EXISTS) and mapped then.
  // A book the reader picked is queued regardless: it may be mapped but gone.
  if (!chosen && (mapIndexOk ? isMappedBook(book) : Storage.exists(path.c_str()))) return false;
  const std::string url = UrlUtils::resolveReference(feedUrl, book.href);
  const uint32_t key = bookKeyForUrl(url);
  const uint32_t pathKey = foldedKey(path);
  // Already waiting in the queue? And is its path taken by a different book
  // waiting there (same title and author)? Download all uses what it read
  // once per run; a picked book reads the queue file (one pass).
  bool waiting = false;
  bool pathTaken = false;
  if (!chosen) {
    waiting = std::binary_search(queuedBooks.begin(), queuedBooks.end(), key);
    const auto owner = std::lower_bound(queuedPaths.begin(), queuedPaths.end(), NameOwner{pathKey, 0});
    pathTaken = owner != queuedPaths.end() && owner->name == pathKey && owner->book != key;
  } else {
    struct Search {
      uint32_t book, path;
      bool waiting, pathTaken;
    } search{key, pathKey, false, false};
    OpdsDownloadQueue::instance().forEachQueued(
        [](const char* queuedUrl, const size_t urlLength, const char* queuedPath, const size_t pathLength,
           void* context) {
          auto& s = *static_cast<Search*>(context);
          const uint32_t book = bookKeyForUrl(std::string_view(queuedUrl, urlLength));
          if (book == s.book) {
            s.waiting = true;
          } else if (foldedKey(queuedPath, pathLength) == s.path) {
            s.pathTaken = true;
          }
        },
        &search);
    waiting = search.waiting;
    pathTaken = search.pathTaken;
  }
  if (waiting) return false;
  if (pathTaken) addBookTag(url, path);
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  if (!chosen && !pathTaken && !topFolderNames.empty()) {
    // Copied to the top folder by hand, or saved there before the letter
    // folders: keep that copy and record it, as picking the book does.
    std::string legacy;
    if (legacyStorytellerPath(book, legacy) && !nameTakenByAnotherBook(book, legacy) &&
        std::binary_search(topFolderNames.begin(), topFolderNames.end(),
                           foldedKey(baseName(legacy), std::strlen(baseName(legacy)))) &&
        Storage.exists(legacy.c_str())) {
      StorytellerSync::rememberDownload(url, legacy);
      noteMappedBook(key, foldedKey(baseName(legacy), std::strlen(baseName(legacy))));
      LOG_INF("OPDS", "Download all: %s is already in the top folder", legacy.c_str());
      return false;
    }
  }
  if (!chosen && mapIndexOk && StorytellerSync::parseDownloadLink(book.href, uuid, format) &&
      std::strcmp(format, "readaloud") == 0 && isMappedBook(uuid, "ebook")) {
    return false;  // the plain ebook of this book is on the card
  }
  // Storyteller names the read-aloud copy "<title> (readaloud)"; skip it when
  // the plain ebook is already on the card.
  static constexpr char SUFFIX[] = " (readaloud)";
  constexpr size_t SUFFIX_LEN = sizeof(SUFFIX) - 1;
  if (!chosen && book.title.size() > SUFFIX_LEN &&
      book.title.compare(book.title.size() - SUFFIX_LEN, SUFFIX_LEN, SUFFIX) == 0) {
    OpdsEntry plain;
    plain.title = book.title.substr(0, book.title.size() - SUFFIX_LEN);
    plain.author = book.author;
    std::string plainPath;
    if (!mapIndexOk && destinationPath(plain, plainPath) && Storage.exists(plainPath.c_str())) return false;
  }
  if (!OpdsDownloadQueue::instance().append(url, path, book.title)) return false;
  if (!chosen) {
    // Later pages of this run see it as queued too. Without room, a repeat
    // costs one request (the worker replaces the file with the same book).
    // Reserve first: growing the vector moves it, so search afterwards.
    if (reserveOneMore(queuedBooks)) {
      queuedBooks.insert(std::lower_bound(queuedBooks.begin(), queuedBooks.end(), key), key);
    }
    const NameOwner owner{foldedKey(path), key};
    if (reserveOneMore(queuedPaths)) {
      queuedPaths.insert(std::upper_bound(queuedPaths.begin(), queuedPaths.end(), owner), owner);
    }
  }
  return true;
}

void OpdsBookBrowserActivity::readTopFolderNames() {
  // One read of the top folder per Download all, instead of a lookup per
  // book (FAT reads a folder from its start to find a name).
  topFolderNames.clear();
  std::string folder;
  if (!OpdsDownloadFolder::normalize(OpdsDownloadFolder::effective(server.downloadFolder, SETTINGS.opdsDownloadFolder),
                                     folder)) {
    return;
  }
  if (folder.empty()) folder = "/";
  auto dir = Storage.open(folder.c_str());
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return;
  }
  // A FAT long name is at most 255 bytes; one buffer for the whole listing.
  char name[256];
  for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    const size_t length = entry.getName(name, sizeof(name));
    const bool isFolder = entry.isDirectory();
    entry.close();
    if (isFolder || length == 0 || length >= sizeof(name) - 1 ||
        !FsHelpers::hasEpubExtension(std::string_view(name, length))) {
      continue;
    }
    if (!reserveOneMore(topFolderNames)) {
      LOG_ERR("OPDS", "Top folder list full at %u books", static_cast<unsigned>(topFolderNames.size()));
      break;
    }
    topFolderNames.push_back(foldedKey(name, length));
  }
  dir.close();
  std::sort(topFolderNames.begin(), topFolderNames.end());
  topFolderNames.erase(std::unique(topFolderNames.begin(), topFolderNames.end()), topFolderNames.end());
  LOG_INF("OPDS", "Download all: %u books in %s", static_cast<unsigned>(topFolderNames.size()), folder.c_str());
}

void OpdsBookBrowserActivity::startDownloadAll() {
  // Walk this feed and every page after it, queueing one copy of each book
  // that is not on the card. Pages load into the entry buffer, so the page on
  // screen is fetched again at the end.
  struct Pending {
    OpdsEntry book;
    std::string feedUrl;
    bool set = false;
  };
  auto pending = makeUniqueNoThrow<Pending>();
  if (!pending || !ensureEntryBuffer()) {
    LOG_ERR("OPDS", "Cannot allocate Download all state");
    return;
  }
  size_t added = 0;
  auto flush = [&]() {
    if (pending->set && queueBook(pending->book, pending->feedUrl)) ++added;
    pending->set = false;
  };
  refreshMappedBooks();
  queuedBooks.clear();
  queuedPaths.clear();
  OpdsDownloadQueue::instance().forEachQueued(
      [](const char* url, const size_t urlLength, const char* path, const size_t pathLength, void* context) {
        auto& self = *static_cast<OpdsBookBrowserActivity*>(context);
        // A path left out only costs one request: the worker finds the file.
        if (!reserveOneMore(self.queuedBooks) || !reserveOneMore(self.queuedPaths)) return;
        const uint32_t book = bookKeyForUrl(std::string_view(url, urlLength));
        self.queuedBooks.push_back(book);
        self.queuedPaths.push_back(NameOwner{foldedKey(path, pathLength), book});
      },
      this);
  std::sort(queuedBooks.begin(), queuedBooks.end());
  std::stable_sort(queuedPaths.begin(), queuedPaths.end());
  if (storytellerLibrary) readTopFolderNames();
  const std::string authorizationOrigin = UrlUtils::ensureProtocol(server.url);
  std::string url = UrlUtils::buildUrl(server.url, currentPath);
  auto failure = HttpDownloader::OK;
  bool queueFull = false;
  int page = 1;
  for (; !url.empty(); ++page) {
    if (page > DOWNLOAD_ALL_MAX_PAGES || OpdsDownloadQueue::instance().remaining() >= DOWNLOAD_ALL_MAX_QUEUED) {
      LOG_ERR("OPDS", "Download all: the queue is full at page %d", page);
      queueFull = true;
      break;
    }
    {
      RenderLock lock;
      state = BrowserState::LOADING;
      char status[64];
      snprintf(status, sizeof(status), tr(STR_PREPARING_DOWNLOADS_FORMAT), page);
      statusMessage = status;
      clearEntries();
    }
    requestUpdateAndWait();
    OpdsFeedParser parser(entries.get(), MAX_OPDS_FEED_ENTRIES);
    parser.setMergeCopies(preferStorytellerEbook);
    auto result = HttpDownloader::OK;
    if (parser) {
      HttpDownloader::DownloadOptions options;
      options.transport = HttpDownloader::Transport::WOLFSSL;
      options.authorizationOrigin = authorizationOrigin;
      options.headers = authHeaders.get();
      OpdsDownloadQueue::NetworkGuard guard;
      result = catalogClient.get(
          url, [&parser](const uint8_t* data, const size_t len) { return parser.write(data, len) == len; },
          server.username, server.password, std::move(options));
    }
    parser.flush();
    if (!parser || result != HttpDownloader::OK) {
      LOG_ERR("OPDS", "Download all stopped at page %d", page);
      failure = result != HttpDownloader::OK ? result : HttpDownloader::HTTP_ERROR;
      break;
    }
    const size_t count = parser.getEntryCount();
    for (size_t i = 0; i < count; ++i) {
      auto& entry = entries[i];
      if (entry.type != OpdsEntryType::BOOK || entry.unsupportedAcquisition || entry.indirect || entry.href.empty()) {
        continue;
      }
      // Formats of one book are listed next to each other, sometimes across
      // a page break: hold each book until the next one shows a new id.
      if (pending->set && !entry.id.empty() && entry.id == pending->book.id) {
        if (isStorytellerEbookLink(entry.href) && !isStorytellerEbookLink(pending->book.href)) {
          pending->book = std::move(entry);
          pending->feedUrl = url;
        }
        continue;
      }
      flush();
      pending->book = std::move(entry);
      pending->feedUrl = url;
      pending->set = true;
    }
    const std::string& next = parser.getNextPageUrl();
    std::string nextUrl = next.empty() ? std::string{} : UrlUtils::resolveReference(url, next);
    // A feed whose next page is itself, or an empty page that still links
    // on, would loop: that is the end of the catalog.
    if (nextUrl == url || (count == 0 && !nextUrl.empty())) {
      LOG_ERR("OPDS", "Download all: page %d leads nowhere new; stopping", page);
      nextUrl.clear();
    }
    url = std::move(nextUrl);
    mappedInput.update();
    if (mappedInput.isPressed(MappedInputManager::Button::Back)) {
      LOG_INF("OPDS", "Download all: stopped collecting at page %d", page);
      mappedInput.suppressNextBackRelease();
      break;
    }
  }
  flush();
  pending.reset();
  std::vector<uint32_t>().swap(queuedBooks);
  std::vector<NameOwner>().swap(queuedPaths);
  std::vector<uint32_t>().swap(topFolderNames);
  LOG_INF("OPDS", "Download all queued %u books", static_cast<unsigned>(added));
  if (OpdsDownloadQueue::instance().remaining() > 0) startQueue();
  showLoadingBeforeFetch();
  fetchFeed(currentPath);
  if (failure == HttpDownloader::OK && !queueFull) return;
  RenderLock lock;
  if (failure == HttpDownloader::UNAUTHORIZED && linkedAccount()) {
    state = BrowserState::ERROR;
    errorMessage = tr(STR_STORYTELLER_LINK_EXPIRED);
    requestUpdate();
    return;
  }
  if (failure != HttpDownloader::OK && added == 0) {
    state = BrowserState::ERROR;
    errorMessage = tr(STR_FETCH_FEED_FAILED);
    requestUpdate();
    return;
  }
  if (state != BrowserState::BROWSING) return;  // the catalog itself did not load; that error shows
  // Stopped part way: say so, rather than leave the reader to find the
  // missing books. Download all again skips the ones queued now.
  char body[192];
  if (queueFull) {
    snprintf(body, sizeof(body), tr(STR_DOWNLOAD_ALL_QUEUE_FULL_FORMAT), static_cast<int>(added));
  } else {
    snprintf(body, sizeof(body), tr(STR_DOWNLOAD_ALL_PAGE_FAILED_FORMAT), page, static_cast<int>(added));
  }
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_DOWNLOAD_ALL_STOPPED), body);
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate the Download all notice");
    return;
  }
  dialog->setOptionLabels(StrId::STR_OK, queueFull ? StrId::STR_OK : StrId::STR_RETRY);
  startActivityForResult(std::move(dialog), [this, queueFull](const ActivityResult& result) {
    if (result.isCancelled || queueFull) {
      requestUpdate();
      return;
    }
    startDownloadAll();
  });
}

void OpdsBookBrowserActivity::startQueue() {
  auto& queue = OpdsDownloadQueue::instance();
  if (queue.running()) return;
  linkExpiredShown = false;
  if (!queue.start(server)) LOG_ERR("OPDS", "Download queue did not start");
  shownQueueRunning = !queue.running();  // force pollQueue() to refresh
}

void OpdsBookBrowserActivity::pollQueue() {
  auto& queue = OpdsDownloadQueue::instance();
  const bool running = queue.running();
  if (!running && !linkExpiredShown && queue.authRejected() && linkedAccount()) {
    // The run stopped on an expired link (it can end before the first poll).
    // The books stay queued; Resume works once the reader is linked again.
    linkExpiredShown = true;
    RenderLock lock;
    if (state == BrowserState::BROWSING || state == BrowserState::DESCRIPTION) {
      state = BrowserState::ERROR;
      errorMessage = tr(STR_STORYTELLER_LINK_EXPIRED);
      requestUpdate();
    }
    return;
  }
  const uint32_t generation = queue.generation();
  if (running == shownQueueRunning && generation == shownQueueGeneration) return;
  // Start, stop and finish show at once; progress waits for a quiet moment.
  const unsigned long now = millis();
  if (running == shownQueueRunning &&
      (now - queueRefreshedMs < QUEUE_REFRESH_MS || now - lastInputMs < INPUT_IDLE_MS)) {
    return;
  }
  queueRefreshedMs = now;
  shownQueueRunning = running;
  shownQueueGeneration = generation;
  RenderLock lock;
  if (state != BrowserState::BROWSING) {
    requestUpdate();
    return;
  }
  if (currentPath.empty()) {
    const int keep = selectorIndex;
    buildStorytellerMenu();
    selectorIndex = std::clamp(keep, 0, static_cast<int>(entryCount) - 1);
  } else {
    markDownloadedEntries();
  }
  requestUpdate();
}

const char* OpdsBookBrowserActivity::headerText() {
  const char* name = !server.name.empty() ? server.name.c_str() : tr(STR_OPDS_BROWSER);
  const auto& queue = OpdsDownloadQueue::instance();
  if (!storytellerLibrary || !queue.running()) return name;
  snprintf(headerTitle.data(), headerTitle.size(), "%s  %u/%u", name,
           static_cast<unsigned>(queue.done() + queue.failed()), static_cast<unsigned>(queue.total()));
  return headerTitle.data();
}

#if CROSSINK_OPDS_COVERS
void OpdsBookBrowserActivity::resetCovers() {
  coverEntry.fill(-1);
  coverFailed.reset();
  coversDirty = false;
  listHasBooks = false;
}

void OpdsBookBrowserActivity::pumpCovers() {
  if (coverSize <= 0 || !entries) return;  // not laid out yet
  const int boxWidth = coverSize * 2 / 3;
  if (static_cast<size_t>((boxWidth + 7) / 8) * coverSize > COVER_BYTES) return;
  if (!coverPixels) {
    coverPixels = makeUniqueNoThrow<uint8_t[]>(COVER_SLOTS * COVER_BYTES);
    if (!coverPixels) {
      LOG_ERR("OPDS", "Cannot allocate cover slots (%u bytes)", static_cast<unsigned>(COVER_SLOTS * COVER_BYTES));
      listHasBooks = false;  // text-only list
      return;
    }
  }
  const int first = topIndex;
  const int last = std::min(static_cast<int>(entryCount), topIndex + visibleRows);
  int target = -1;
  {
    RenderLock lock;  // render() reads the slots through provideRow()
    // Release the slots of rows that scrolled out of view.
    std::replace_if(
        coverEntry.begin(), coverEntry.end(),
        [first, last](const int16_t entry) { return entry >= 0 && (entry < first || entry >= last); }, -1);
    for (int i = first; i < last && target < 0; ++i) {
      const auto& entry = entries[i];
      if (entry.type != OpdsEntryType::BOOK || entry.thumbnailHref.empty() || coverFailed.test(i)) continue;
      if (std::find(coverEntry.begin(), coverEntry.end(), static_cast<int16_t>(i)) == coverEntry.end()) target = i;
    }
  }
  if (target < 0) {
    // Page complete: one repaint for the covers that arrived since the last.
    if (coversDirty) {
      coversDirty = false;
      coversPaintedMs = millis();
      requestUpdate();
    }
    return;
  }
  const auto free = std::find(coverEntry.begin(), coverEntry.end(), static_cast<int16_t>(-1));
  if (free == coverEntry.end()) return;
  const size_t slot = static_cast<size_t>(free - coverEntry.begin());

  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  const std::string url = UrlUtils::resolveReference(feedUrl, entries[target].thumbnailHref);
  const std::string path = OpdsCoverCache::pathFor(url, boxWidth, coverSize);
  bool ok = Storage.exists(path.c_str());
  if (!ok && millis() - lastInputMs < COVER_FETCH_IDLE_MS) return;  // fetch once the buttons rest
  if (!ok) {
    auto result = OpdsCoverCache::FetchResult::FAILED;
    {
      OpdsDownloadQueue::NetworkGuard guard{OpdsDownloadQueue::NetworkGuard::NoWait{}};
      if (guard.busy()) return;  // the worker is mid-book over TLS: try this cover later
      result = OpdsCoverCache::fetch(url, path, boxWidth, coverSize, server.username, server.password,
                                     UrlUtils::ensureProtocol(server.url), authHeaders.get());
    }
    ok = result == OpdsCoverCache::FetchResult::OK;
    // A book without a cover is normal; only real failures count.
    if (result != OpdsCoverCache::FetchResult::NO_COVER) coverFailures = ok ? 0 : coverFailures + 1;
    if (result == OpdsCoverCache::FetchResult::UNSUPPORTED || coverFailures >= COVER_MAX_FAILURES) {
      // Every other cover would fail the same way: stop asking and draw the
      // list as text. Covers already on the card stay unused until next time.
      LOG_INF("OPDS", "Covers off for this visit (%s)",
              result == OpdsCoverCache::FetchResult::UNSUPPORTED ? "not supported by the server" : "repeated failures");
      {
        RenderLock lock;
        coversOff = true;
        coverEntry.fill(-1);
      }
      requestUpdate();
      return;
    }
  }
  uint16_t width = 0;
  uint16_t height = 0;
  // The slot is unreferenced (-1) until published below, so it can be filled
  // without the render lock.
  uint8_t* pixels = &coverPixels[slot * COVER_BYTES];
  ok = ok && OpdsCoverCache::loadBw1(path, pixels, COVER_BYTES, width, height);
  {
    RenderLock lock;
    if (target >= static_cast<int>(entryCount)) return;  // the list changed meanwhile
    if (!ok) {
      coverFailed.set(target);
      return;
    }
    coverRefs[slot] = fui::BitmapRef{pixels, width, height, fui::BitmapFormat::BW1, false};
    coverEntry[slot] = static_cast<int16_t>(target);
    coversDirty = true;
  }
  // A slow connection still shows progress now and then.
  if (millis() - coversPaintedMs > 2500) {
    coversDirty = false;
    coversPaintedMs = millis();
    requestUpdate();
  }
}
#endif

void OpdsBookBrowserActivity::offerToOpen(const std::string& path, const std::string& title) {
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_OPEN_DOWNLOADED_BOOK), title);
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate open-book dialog");
    return;  // the book is saved; staying in the catalog is fine
  }
  dialog->setOptionLabels(StrId::STR_STAY_HERE, StrId::STR_OPEN);
  startActivityForResult(std::move(dialog), [this, path](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    openBook(path);
  });
}

void OpdsBookBrowserActivity::openBook(const std::string& path) {
  // A restart skips onExit: stop the background downloads first, or the
  // worker dies mid-write and can leave the queue unreadable (then deleted).
  if (OpdsDownloadQueue::instance().running()) OpdsDownloadQueue::instance().stop(20000);
#ifdef SIMULATOR
  activityManager.goToReader(path, true);
#else
  // Leave the network boot straight into the reader, as File Transfer does.
  APP_STATE.openEpubPath = path;
  if (!APP_STATE.saveToFile() || !silentRestartToReader()) {
    LOG_ERR("OPDS", "Cannot reopen into %s", path.c_str());
    onGoHome();
  }
#endif
}

bool OpdsBookBrowserActivity::findDownloadedPath(const OpdsEntry& book, std::string& path) const {
  if (bookPath(book, path) && Storage.exists(path.c_str())) return true;
  if (!storytellerLibrary) return false;
  if (legacyStorytellerPath(book, path) && !nameTakenByAnotherBook(book, path) && Storage.exists(path.c_str())) {
    return true;
  }
  // Saved under another name (an older name format, or "~<id>" for a second
  // book with the same title): the download map has the name it was saved as.
  struct Lookup {
    const char* uuid;
    const char* format;
    std::string fileName;
  } lookup{nullptr, nullptr, {}};
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  if (!StorytellerSync::parseDownloadLink(book.href, uuid, format)) return false;
  lookup.uuid = uuid;
  lookup.format = format;
  StorytellerSync::forEachMappedBook(
      0,
      [](const char* mappedUuid, const char* mappedFormat, const char* fileName, void* context) {
        auto& l = *static_cast<Lookup*>(context);
        if (*fileName && std::strcmp(mappedUuid, l.uuid) == 0 && std::strcmp(mappedFormat, l.format) == 0) {
          l.fileName = fileName;  // the newest line wins
        }
      },
      &lookup);
  if (lookup.fileName.empty()) return false;
  std::string folder;
  if (!OpdsDownloadFolder::normalize(OpdsDownloadFolder::effective(server.downloadFolder, SETTINGS.opdsDownloadFolder),
                                     folder)) {
    return false;
  }
  if (folder.empty() || folder == "/") folder = STORYTELLER_FOLDER;
  path = folder + '/' + storytellerShard(lookup.fileName) + '/' + lookup.fileName;
  if (Storage.exists(path.c_str())) return true;
  if (!legacyStorytellerPath(book, folder)) return false;
  path = FsHelpers::extractFolderPath(folder);
  if (path != "/") path += '/';
  path += lookup.fileName;
  return Storage.exists(path.c_str());
}

void OpdsBookBrowserActivity::confirmCancelQueued(const OpdsEntry& book) {
  const std::string url = UrlUtils::resolveReference(UrlUtils::buildUrl(server.url, currentPath), book.href);
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_CANCEL_DOWNLOAD), book.title);
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate cancel-download dialog");
    return;
  }
  dialog->setOptionLabels(StrId::STR_KEEP_DOWNLOADING, StrId::STR_CANCEL_DOWNLOAD_ACTION);
  startActivityForResult(std::move(dialog), [this, url](const ActivityResult& result) {
    if (!result.isCancelled && !OpdsDownloadQueue::instance().cancel(url)) {
      LOG_INF("OPDS", "Nothing to cancel for %s", UrlUtils::forLog(url).c_str());
    }
    RenderLock lock;
    if (currentPath.empty()) {
      buildStorytellerMenu();
    } else {
      markDownloadedEntries();
    }
    requestUpdate();
  });
}

void OpdsBookBrowserActivity::activateFromDescription() {
  if (!entries || selectorIndex < 0 || selectorIndex >= static_cast<int>(entryCount)) return;
  const auto& book = entries[selectorIndex];
  std::string path;
  if (downloaded.test(selectorIndex) && findDownloadedPath(book, path)) {
    openBook(path);
    return;
  }
  if (storytellerLibrary && queued.test(selectorIndex)) {
    {
      RenderLock lock;
      state = BrowserState::BROWSING;
      uiReady = false;
      descriptionLines.clear();
    }
    confirmCancelQueued(book);
    return;
  }
  requestDownload(book);
}

const char* OpdsBookBrowserActivity::descriptionActionLabel() const {
  if (entryCount > 0 && selectorIndex >= 0 && selectorIndex < static_cast<int>(entryCount)) {
    if (downloaded.test(selectorIndex)) return tr(STR_OPEN);
    if (storytellerLibrary && queued.test(selectorIndex)) return tr(STR_CANCEL);
  }
  return tr(STR_DOWNLOAD);
}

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
      restoreCatalogAfterDownload();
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
