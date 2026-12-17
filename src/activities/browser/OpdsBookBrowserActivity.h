#pragma once

#ifndef CROSSINK_OPDS_LIST_COVERS
#define CROSSINK_OPDS_LIST_COVERS 0
#endif

#include <FreeInkApp.h>
#include <FreeInkUIGfxRenderer.h>
#include <OpdsParser.h>

#include <array>
#include <atomic>
#include <bitset>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "OpdsServerStore.h"
#include "activities/Activity.h"
#include "activities/ScreenTransitionRefresh.h"
#include "network/HttpDownloader.h"
#include "network/OpdsCatalogClient.h"
#include "storyteller/OpdsAuthHeaders.h"
#include "storyteller/StorytellerBookInfo.h"
#include "util/ButtonNavigator.h"

/**
 * Activity for browsing and downloading books from an OPDS server.
 * Supports navigation through catalog hierarchy and downloading EPUBs.
 */
class OpdsBookBrowserActivity final : public Activity {
 public:
  enum class BrowserState {
    CHECK_WIFI,
    WIFI_SELECTION,
    LOADING,
    BROWSING,
    DESCRIPTION,
    DOWNLOADING,
    ERROR,
    SEARCH_INPUT
  };

  // `storytellerLibrary` opens on a Storyteller menu (Search, Currently Reading,
  // Recently Added, ...) over Storyteller's OPDS catalog instead of its root.
  explicit OpdsBookBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, OpdsServer server,
                                   bool storytellerLibrary = false);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
#ifdef SIMULATOR
  friend struct OpdsCatalogSmokeTest;
#endif

  // Own only the selected book metadata while the full catalog is released.
  // The extra title copy is parser-bounded to 160 bytes and must outlive an
  // overwrite callback; URL/filename storage was already needed for downloads.
  struct DownloadRequest {
    std::string url;
    std::string title;
    std::string filename;
    std::string author;  // for the Library's history after a single download
  };

  // FreeInkUI app runtime for the browsing screen: owns the interaction table,
  // routes touch snapshots, and dispatches row/search actions to the static
  // handlers below. 24 interaction slots cover the densest page (Small scale,
  // ~12 rows) plus the header's search button, with headroom.
  using UiApp = freeink::ui::FreeInkApp<24, 6>;

  ButtonNavigator buttonNavigator;
  BrowserState state = BrowserState::LOADING;
  ScreenTransitionRefresh screenTransitionRefresh;
  std::unique_ptr<OpdsEntry[]> entries;
  // A full page of entries plus the previous-page, Go to page, Download all
  // and next-page rows.
  static constexpr size_t OPDS_BROWSER_ENTRY_CAPACITY = MAX_OPDS_FEED_ENTRIES + 4;
  // Storyteller lists show 25 books a page whatever the server's page size
  // (Storyteller's default is 50): a server page is cut into parts here, so
  // the entry array, its strings and the covers of one page take about half
  // the heap, and a page read stops once 25 books are in.
  static constexpr size_t STORYTELLER_PAGE_ROWS = 25;
  // Books a page shows (the parser's capacity) and the entry array's size.
  size_t pageRows() const { return storytellerLibrary ? STORYTELLER_PAGE_ROWS : MAX_OPDS_FEED_ENTRIES; }
  size_t entryCapacity() const { return pageRows() + 4; }
  // 848 bytes owned by this activity; reused each render rather than allocated on the task stack.
  std::array<std::array<char, 16>, OPDS_BROWSER_ENTRY_CAPACITY> countLabels{};
  size_t entryCount = 0;
  // A URL fragment (never sent to the server) on page rows of a feed that
  // overflowed the entry buffer: how many of its entries to skip.
  static constexpr char SKIP_MARK[] = "#crossink-skip=";
  static size_t takeSkipMark(std::string& url);
  static std::string withSkipMark(const std::string& url, size_t skip);
  bool hasPrevPageRow = false;
  bool hasNextPageRow = false;
  // Where the shown page sits in a long paged list, for the header's
  // "51-100 of 1000": the items before it, the items it holds (control rows
  // excluded), the largest page seen (a step back is one full page), and the
  // feed's own total, or -1 when it does not say.
  size_t pageFirstItem = 0;
  size_t pageItems = 0;
  size_t fullPageItems = 0;
  int32_t feedTotal = -1;
  // The server's own page size when it says (opensearch:itemsPerPage), else 0.
  size_t serverPageSize = 0;
  // Storyteller: the server page (its `page=N`) the shown page is cut from.
  int serverPage = 1;
  // Pages of pageRows() one server page is cut into (1 when it fits).
  size_t partsPerServerPage() const {
    return serverPageSize > pageRows() ? (serverPageSize + pageRows() - 1) / pageRows() : 1;
  }
  static int pageNumberIn(const std::string& url);
  // Index range of the page's own rows: after a previous-page row and the
  // Download all row, before the next-page row.
  int firstContentRow() const;
  int lastContentRow() const;
  // Loads the next (or previous) page of the list, selecting its first (or
  // last) row, so Down/Up run through a long list without wrapping.
  void turnFeedPage(bool forward);
  // How "Go to page" reaches page N of the shown list: by cutting it here
  // (a server that sends the whole list at once), or by Storyteller's
  // `page=N` parameter. None for other servers' page links.
  enum class PageJump : uint8_t { None, Skip, PageParam };
  PageJump pageJump = PageJump::None;
  int pageCount() const;  // 0 when the list's length is unknown
  int currentPageNumber() const;
  bool pageUrl(int page, std::string& url) const;
  void addGoToPageRow();
  void launchGoToPage();
  void goToPage(int page);
  // Each parent feed with the row that was selected in it, so Back returns
  // to the same place in the list.
  struct HistoryEntry {
    std::string path;
    int selectorIndex;
    int topIndex;
    // The selected row's link: rows can shift (the Storyteller menu gains or
    // loses its download queue row), so Back looks the row up by link first.
    std::string selectedHref;
    size_t pageFirstItem;
    size_t fullPageItems;
  };
  std::vector<HistoryEntry> navigationHistory;
  void pushHistory();
  std::string currentPath;
  std::string searchTemplate;
  std::string searchBaseUrl;  // Final feed/descriptor URL; templates remain unencoded until expansion.
  // The last linked OpenSearch description fetched this visit and what it gave
  // (an empty template: it failed). Catalogs such as Project Gutenberg link the
  // same description from every page, and a 404 one cost a TLS handshake per
  // page; a few short strings held for the visit avoid that.
  std::string searchDescriptionUrl;
  std::string searchDescriptionTemplate;
  std::string searchDescriptionBase;
  int selectorIndex = 0;
  std::string errorMessage;
  std::string statusMessage;
  size_t downloadProgress = 0;
  size_t downloadTotal = 0;

  OpdsCatalogClient catalogClient;
  OpdsServer server;            // Copied at construction — safe even if the store changes during browsing
  OpdsAuthHeaders authHeaders;  // bearer token header when the server has one
  const bool storytellerLibrary;
  // Storyteller's "Reading" status has a per-server id: Currently Reading
  // fetches the status list, then opens the entry with this title.
  std::string autoEnterTitle;
  std::string autoEnterHref;
  // Rows whose book is already on the SD card (Storyteller library only).
  std::bitset<OPDS_BROWSER_ENTRY_CAPACITY> downloaded;
  // Storyteller books already downloaded, as sorted FNV-1a keys of
  // "uuid\tformat" from the sync map (4 bytes a book, read incrementally from
  // mapOffset). Checking the card instead would cost one directory scan per
  // row, which on FAT grows with every book in the download folder.
  std::vector<uint32_t> mappedBooks;
  // Which book each downloaded file name belongs to (the newest map line wins),
  // sorted by name key: 8 bytes a book. Two books can share a title and author,
  // and so a file name; the second one is saved under a name of its own.
  struct NameOwner {
    uint32_t name;
    uint32_t book;
    bool operator<(const NameOwner& other) const { return name < other.name; }
  };
  std::vector<NameOwner> mappedNames;
  // Download all only, read once per run and freed at the end: the books
  // already in the queue (so a second Download all, or one during downloads,
  // does not queue them again), the paths they take (so a different book with
  // the same file name gets its own name instead of being skipped or
  // overwriting it), and the EPUB names in the top folder (books copied there
  // by hand, or saved before the letter folders), all as sorted key hashes.
  std::vector<uint32_t> queuedBooks;
  std::vector<NameOwner> queuedPaths;
  std::vector<uint32_t> topFolderNames;
  size_t mapOffset = 0;
  bool mapIndexOk = true;  // false after an allocation failure: use file lookups
  void refreshMappedBooks();
  bool isMappedBook(const OpdsEntry& entry) const;
  bool isMappedBook(const char* uuid, const char* format) const;
  // Records a mapping made during Download all, before the map is read again.
  void noteMappedBook(uint32_t book, uint32_t name);
  // True when the sync map gives `fileName` to a book other than `book`.
  bool nameTakenByAnotherBook(const OpdsEntry& book, const std::string& path) const;
  // Where `book` is saved: destinationPath(), with the book's id added to the
  // file name when another book already has that name.
  bool bookPath(const OpdsEntry& book, std::string& path) const;
  void readTopFolderNames();
  bool linkedAccount() const { return storytellerLibrary && !server.bearerToken.empty(); }
  // Rows waiting in the background download queue (Storyteller library only).
  std::bitset<OPDS_BROWSER_ENTRY_CAPACITY> queued;
  // Rows whose download failed in this run, or in the last one (then kept
  // queued for Resume): they show Failed instead of Queued.
  std::bitset<OPDS_BROWSER_ENTRY_CAPACITY> failedRows;
  // Last queue progress shown; loop() refreshes badges when it changes.
  uint32_t shownQueueGeneration = 0;
  // Book in flight and its progress (in 10% steps) as last drawn.
  uint32_t shownQueueBook = 0;
  int shownQueuePercentStep = -1;
  // Per row: keyFor() of the queued URL, to find the book in flight.
  std::array<uint32_t, OPDS_BROWSER_ENTRY_CAPACITY> queuedKeys{};
  std::array<char, 16> inFlightLabel{};
  bool shownQueueRunning = false;
  bool linkExpiredShown = false;  // the queue stopped on an expired link, already said
  // Badge refreshes while the queue runs: each is a full-list e-ink update,
  // so at most this often, and not while the buttons are in use.
  static constexpr unsigned long QUEUE_REFRESH_MS = 8000;
  static constexpr unsigned long INPUT_IDLE_MS = 1500;
  static constexpr unsigned long DELETE_ALL_HOLD_MS = 1000;
  // Set once a Select hold opened Delete downloaded, until Select is let go.
  bool confirmLongPressCaptured = false;
  unsigned long queueRefreshedMs = 0;
  unsigned long lastInputMs = 0;
  std::array<char, 48> headerTitle{};
#if CROSSINK_OPDS_COVERS
  // Covers for the visible book rows: a slot per visible row, filled one per
  // loop() pass from the SD cache or the server. ~10 KB while browsing.
  static constexpr size_t COVER_SLOTS = 16;
  static constexpr size_t COVER_BYTES = 7 * 80;  // up to 56x80 px, 1 bit each
  std::unique_ptr<uint8_t[]> coverPixels;
  std::array<int16_t, COVER_SLOTS> coverEntry{};
  std::array<freeink::ui::BitmapRef, COVER_SLOTS> coverRefs{};
  std::bitset<OPDS_BROWSER_ENTRY_CAPACITY> coverFailed;
  int16_t coverSize = 0;  // square icon box per row, set by the layout
  bool listHasBooks = false;
  bool coversDirty = false;
  unsigned long coversPaintedMs = 0;
  // Network fetches wait until the buttons have been idle this long, so
  // scrolling stays responsive; covers already on the card load at once.
  static constexpr unsigned long COVER_FETCH_IDLE_MS = 1500;
  // Off for the rest of this visit once the server sends covers this build
  // cannot decode, or after COVER_MAX_FAILURES failures in a row.
  bool coversOff = false;
  uint8_t coverFailures = 0;
  static constexpr uint8_t COVER_MAX_FAILURES = 3;
  void resetCovers();
#if CROSSINK_OPDS_LIST_COVERS
  // List rows draw covers only where CROSSINK_OPDS_LIST_COVERS is set (the
  // X4 Classic); the X3/X4 show the cover on the book's description page only.
  bool coversEnabled() const { return storytellerLibrary && listHasBooks && !coversOff; }
  void pumpCovers();
#endif

  // The cover on a book's description page: one at a time, about 2.7 KB,
  // allocated when the page opens and freed when it closes.
  static constexpr int16_t DESCRIPTION_COVER_WIDTH = 120;
  static constexpr int16_t DESCRIPTION_COVER_HEIGHT = 180;
  static constexpr size_t DESCRIPTION_COVER_BYTES = (DESCRIPTION_COVER_WIDTH / 8) * DESCRIPTION_COVER_HEIGHT;
  std::unique_ptr<uint8_t[]> descriptionCoverPixels;
  freeink::ui::BitmapRef descriptionCoverRef{};
  int16_t descriptionCoverFor = -1;                                 // entry whose cover is loaded
  int16_t descriptionCoverTried = -1;                               // entry whose cover failed or is missing
  static constexpr unsigned long DESCRIPTION_COVER_IDLE_MS = 1000;  // fetch once the buttons rest
  static constexpr size_t DESCRIPTION_COVER_MIN_BLOCK = 48 * 1024;  // below this, free the catalog connection
  bool descriptionCoverWanted() const;
  void pumpDescriptionCover();
  void releaseDescriptionCover();

  // A few facts from the book's own Storyteller record (size, reading status,
  // series, collections, ...): one request per book opened, after its cover.
  // About 300 bytes while a description page is open, freed with the cover.
  std::unique_ptr<StorytellerBookInfo::Info> descriptionInfo;
  int16_t descriptionInfoFor = -1;     // entry whose facts are loaded
  int16_t descriptionInfoTried = -1;   // entry whose record failed or held nothing
  bool descriptionInfoOff = false;     // the server refused a record: no more this visit
  bool descriptionTokenTried = false;  // signed in once for the record's bearer token
  bool descriptionInfoWanted() const;
  void pumpDescriptionToken();
  void pumpDescriptionInfo();
  // Line `index` of the facts (most useful first) into `out`; false past the last.
  static constexpr size_t INFO_LINE_BYTES = 112;
  bool descriptionInfoLine(size_t index, char* out, size_t size) const;
#endif

  freeink::ui::GfxRendererTarget uiTarget;  // must precede `app`: the app holds a reference to it
  UiApp app;
  // render() rebuilds the app's interaction table; loop() only routes touch
  // snapshots against it while this is true (the two run on different tasks).
  std::atomic<bool> uiReady{false};
  int visibleRows = 1;  // rows per page at the current scale; set by the screen builder
  // Wrapped only when a preview opens or its available width changes.
  std::vector<std::string> descriptionLines;
  int descriptionWidth = 0;
  int descriptionTop = 0;
  int descriptionRows = 1;
  int topIndex = 0;  // viewport scroll position, decoupled from the selection
  // Read by HttpDownloader between chunks; set by the Cancel button handler or
  // a Back press, both pumped from the download's progress callback.
  bool cancelDownload = false;
  // A blocking downloader consumes the one-shot Home event itself. Defer the
  // activity exit until HttpDownloader has unwound and closed the partial file.
  bool goHomeAfterCancel = false;
  bool catalogReleasedForDownload = false;
  int downloadSelectorIndex = 0;
  int downloadTopIndex = 0;
  // A failed download's part already on the card (lost connection or a card
  // that stopped saving), with the book it belongs to. Retry, or picking the
  // same book again, carries on from it; another book's download or leaving
  // the browser deletes it, so at most one such file is ever kept.
  HttpDownloader::ResumePoint keptDownload;
  DownloadRequest keptRequest;
  std::string keptApprovedPath;

  // Single screen fn dispatching on `state`: every state shares the themed
  // header and gets built through FreeInkUI.
  static void rootScreen(UiApp::ScreenType& screen, void* user);
  static void onRowEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onSearchEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onCancelEvent(const freeink::ui::ActionEvent& event, void* user);
  void screenHeader(UiApp::ScreenType& screen, bool withSearch);
  void buildBrowsingScreen(UiApp::ScreenType& screen);
  static void provideRow(void* user, uint16_t index, freeink::ui::ListItem& item);
  static void onDescriptionEvent(const freeink::ui::ActionEvent& event, void* user);
  void scrollDescription(int direction);
  void buildDescriptionScreen(UiApp::ScreenType& screen);
  void buildDownloadScreen(UiApp::ScreenType& screen);
  void buildStatusScreen(UiApp::ScreenType& screen);
  void activateSelected();

  void checkAndConnectWifi();
  void launchWifiSelection();
  void onWifiSelectionComplete(bool connected);
  void showLoadingBeforeFetch();
  void fetchFeed(const std::string& path);
  // Polled while a catalog request runs (between reads, while connecting and
  // while waiting for the download queue to let go of the network): Back
  // stops the request, and the Loading text's dots move so the reader can
  // see it is still working. Returns true once Back was pressed.
  bool pollLoading();
  static bool pollLoadingThunk(void* self) { return static_cast<OpdsBookBrowserActivity*>(self)->pollLoading(); }
  // Options for one catalog page or search request, with pollLoading() as the
  // cancel hook. `authorizationOrigin` is borrowed and must outlive the call.
  HttpDownloader::DownloadOptions catalogRequestOptions(const std::string& authorizationOrigin);
  // Back stopped a catalog request: leave this list (as Back would have, had
  // the page loaded) once the request has unwound.
  bool loadCancelled = false;
  bool backAfterCancel = false;
  bool backReleaseUsed = false;
  std::atomic<uint8_t> loadingTick{0};
  unsigned long loadingTickMs = 0;
  static constexpr unsigned long LOADING_TICK_MS = 1200;
  // Catalog pages give up sooner than book downloads: a dead server or lost
  // Wi-Fi shows an error with Retry instead of a long wait.
  static constexpr uint32_t CATALOG_TIMEOUT_MS = 20000;
  bool ensureEntryBuffer();
  void clearEntries();
  bool appendEntry(OpdsEntry&& entry);
  void navigateToEntry(const OpdsEntry& entry, bool pageLink);
  void navigateBack();
  bool loadPublication(OpdsEntry& book, const std::string& url);
  void openPublication(OpdsEntry& book);
  bool destinationPath(const OpdsEntry& book, std::string& path) const;
  bool legacyStorytellerPath(const OpdsEntry& book, std::string& path) const;
  static constexpr const char* STORYTELLER_FOLDER = "/Storyteller";
  void buildStorytellerMenu();
  void markDownloadedEntries();
  void markQueuedRows(const std::vector<uint32_t>& books, const std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& missing);
  void markFailedRows(const std::vector<uint32_t>& books, const std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& missing);
  void addDownloadAllRow();
  // After queue changes: re-mark the rows and rebuild the Download all row.
  void refreshDownloadAllRow();
  // Index of the copy Download all takes for the book at `index` (the plain
  // ebook when Storyteller lists both formats), or -1 to skip the row.
  int preferredCopy(size_t index) const;
  void startDownloadAll();
  // Delete all (hold Select on Download all, or the Delete downloaded row):
  // the books of this list, across its pages, that are on the card.
  void confirmDeleteDownloaded();
  // Fork: holding Select on a downloaded Storyteller book deletes that book.
  void confirmDeleteBook();
  // Fork: the description page's Previous/Next show the neighbouring book of
  // the page; only that book's description is laid out (entries hold each
  // book's short preview already, so nothing else is loaded).
  int adjacentBookIndex(int direction) const;
  void showAdjacentBook(int direction);
  // Walks this list's pages; counts (and with `remove`, deletes) its books
  // that are on the card. False when a page could not be loaded.
  bool walkDownloadedBooks(bool remove, size_t& count);
  // The file name the download map recorded for this book ("" when none).
  bool mappedFileName(const OpdsEntry& book, std::string& name) const;
  // Books of this list that sync matched to a book already on the card, in a
  // folder of the reader's own (not where downloads go): found by name.
  // Returns false when the walk was stopped or failed. `found` gets full
  // paths and `foundNames` the matching names as recorded; the names that are
  // nowhere on the card stay in `names`.
  bool findBooksElsewhere(std::vector<std::string>& names, std::vector<std::string>& found,
                          std::vector<std::string>& foundNames);
  // Says how many books Download all skipped for having no plain ebook.
  void showSkippedNoEbook(size_t count);
  // `chosen`: the reader picked this copy, so a read-aloud EPUB is queued even
  // when the plain ebook is already on the card (Download all skips it).
  bool queueBook(const OpdsEntry& book, const std::string& feedUrl, bool chosen = false);
  void startQueue();
  void pollQueue();
  const char* headerText();
  void offerToOpen(const std::string& path, const std::string& title);
  void openBook(const std::string& path);
  // Where a downloaded book is on the card: its usual path, the top folder,
  // or the file name the download map recorded for it. False when gone.
  bool findDownloadedPath(const OpdsEntry& book, std::string& path) const;
  // Asks, then removes a waiting (or in-flight) book from the download queue.
  void confirmCancelQueued(const OpdsEntry& book);
  // Back out of the library while the queue runs: asks before stopping it.
  // True when the question is up (the caller leaves it to the answer).
  bool confirmLeaveWhileDownloading();
  // The description screen's main button: Open, Cancel (queued) or Download.
  void activateFromDescription();
  const char* descriptionActionLabel() const;
  void requestDownload(const OpdsEntry& book);
  void confirmDownload(DownloadRequest request, const std::string& destination);
  void downloadBook(DownloadRequest request, const std::string& approvedPath = "");
  void finishDownload(DownloadRequest request, HttpDownloader::DownloadError result, const std::string& resolvedPath,
                      const HttpDownloader::FailureInfo& failure = {});
  // The error screen's words for a failed download: why, where it is known.
  void setDownloadFailedMessage(const HttpDownloader::FailureInfo& failure);
  // The error screen's words for a download the SD card did not save.
  void setCardFailedMessage(const char* step, const HttpDownloader::FailureInfo& failure);
  void restoreCatalogAfterDownload();
  void discardKeptDownload();
  // Retry on a failed download's error screen: the same book again from its
  // saved part when one is kept, otherwise back to the catalog.
  void retryAfterDownloadError();
  void launchSearch();
  // Fork: search is offered on a list's first page only; later pages start
  // with the previous-page row.
  bool searchOnFirstPage() const { return !searchTemplate.empty() && !hasPrevPageRow; }
  void addSearchRow();
  void performSearch(const std::string& query);
  bool preventAutoSleep() override;
};
