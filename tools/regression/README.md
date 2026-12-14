# Regression suite (release gate)

Scripted end-to-end flows that run the real firmware in the simulator, with
the X3/X4 heap, Wi-Fi/TLS and network-speed model on
(`docs/simulator-device-limits.md`). Every pull request runs it, and
`storyteller-firmware.yml` publishes a release only when it passes
(`.github/workflows/regression.yml`).

```bash
PLATFORMIO_BUILD_FLAGS="-Wno-narrowing -D__LINUX__" pio run -e simulator   # Linux flags, see build docs
python3 tools/regression/run.py                     # all gate scenarios, about 3 minutes
python3 tools/regression/run.py storyteller-*       # some scenarios
python3 tools/regression/run.py --list
python3 tools/regression/run.py --update-references # accept new screenshots (review the diff first)
```

`regression-out/report.html` shows each scenario's result, its screenshots next
to the references (changed pixels in red), the screen at the moment of a
failure, and a link to the scenario's full serial log. `report.md` is the same
summary as text (CI puts it on the run's summary page).

## What fails a scenario

| Check | Catches |
| --- | --- |
| A `screen`/`wait` step does not happen in time | hangs, flows that end on the wrong screen |
| A `Loading` screen stays up more than 45 s (`--loading-limit`) | the Loading freeze |
| A dialog lists the same button twice in a row (`OK \| OK`) | the doubled OK in the delete dialog |
| `[CRASH]`, `[SIMHEAP] ... failed`, `bad_alloc`, assertion, sanitizer, stack-overflow lines | crashes and device-level out-of-memory (the 700-book crash) |
| `heap-min-free` / `heap-min-block` below the scenario's floor | memory regressions before they become crashes |
| A screenshot that differs from `reference/<scenario>/<name>.png` by more than 0.05% of pixels | layout and drawing regressions |
| The simulator exits with an error | anything else |

A crash also writes `crash-backtrace.txt` (the backtrace resolved with
`addr2line`) next to `serial.log`.

## Scenarios

| Scenario | Flow |
| --- | --- |
| `boot-home` | First boot, What's New, Home; memory after boot |
| `settings-tour` | Every Settings tab and System > Device |
| `library-empty` | Library, Sort and Menu popups |
| `clip-hold-step` | Clipping selection with the buttons: with `Clipping Hold Moves By` set to Paragraph, holding Down jumps paragraph by paragraph, a single press moves one line, and after marking the start a hold ends on the paragraph's last word and saves |
| `clip-hold-page` | The same with `Clipping Hold Moves By` set to Page: the hold ends the selection on the last word of the page, then of the next page (turning to it), and Up comes back a page |
| `clip-hold-paragraph-pages` | Paragraph hold in a book whose paragraphs are spaced, not indented (`clip-paragraphs.epub`): holding Down lands on a paragraph that opens a page after a page break, then on the paragraph after a full-page picture; Up goes back a paragraph, and after marking the start a hold ends on the paragraph's last word and saves |
| `clip-hold-line` | Clipping selection with the default step (Line): holding the front Right button moves the cursor one line at a time instead of word by word, holding Left moves back a line, and after marking the start a hold extends the selection line by line and saves |
| `image-zoom` | EPUB reader with the side Down button set to Full-Page Image: a page without a picture says so, a JPEG picture opens full width in black and white and the button goes back to the page |
| `image-zoom-png` | The same with a PNG picture and grayscale pictures on, checking the decode log and memory floors |
| `library-grid-buttons` | Library grid of 11 recent books: front Left and Right move one book, holding Right jumps a page, the side buttons open Sort and the menu |
| `sleep-wake` | Sleep from Home, wake with Power, back on Home |
| `storyteller-big-download` | A 16 MB book downloads whole, with free memory staying above 100 KB the whole way |
| `storyteller-card-write-fail` | The SD card refuses every write past 10 MB of a 16 MB book: three retries from the last saved byte (after 0.5, 1.5 and 3 seconds), then `The SD card stopped saving the book at 10.0 of 16.0 MB.` Leaving the library deletes the saved part. |
| `storyteller-card-flaky` | The card fails one write every 3 MB of a 16 MB book and recovers each time: the reader carries on after all five failures and saves the book. The download screen shows how much has arrived (`x of 16.0 MB`). |
| `storyteller-card-flaky-download-all` | Download all of seven books, one of them 16 MB, with the card failing a write every 2 MB: all seven are saved, the big one after eight failures |
| `storyteller-description-cover` | The X3/X4 list has no cover column; a book's description page shows its cover beside the title, Next Book shows the next one, and memory stays above the floors |
| `storyteller-description-cover-low-heap` | The same description page with about 80 KB more of the heap taken, as on an X3 with Wi-Fi on (about 40 KB free when the cover converts): the cover must still show, with no `Not enough heap for JPEG decoder` |
| `storyteller-description-info` | A book's description page shows facts from its Storyteller record (status and position, size and pages, series, collections, year and language, tags) beside and under the cover, for a book with a long summary and one with a one-line summary; the 45 KB record streams to the card, and memory stays above the floors |
| `storyteller-description-cover-unsupported` | A server that sends WebP covers: the description page asks once, then lays out without the cover box and does not ask again for the next book |
| `storyteller-200mb-download` | Slow, not in the gate (about 15 minutes): a 200 MB book with a card write failing every 25 MB downloads whole, with memory flat |
| `storyteller-card-write-reselect` | The card refuses four writes past 10 MB, then recovers: Back, then the same book again, carries on at 10 MB and the book is saved whole, with free memory as for a whole download |
| `storyteller-card-write-retry` | As above, but with `Retry` on the error screen (which connects Wi-Fi first in the simulator) |
| `storyteller-browse` | Storyteller root, All books, Collections, Reading status (To read, Reading, Read), Authors |
| `storyteller-download-back-out` | Download all, leave the list, open other lists while it runs; all 16 finish |
| `storyteller-delete-downloaded` | Download a list, Delete downloaded, result dialog, list offers Download all again |
| `storyteller-300-collection` | A 300-book collection in Storyteller's feed shape, paged; Download all; back out |
| `storyteller-10000-books` | 10,000 books in All books: first page and the next page, memory stays flat |
| `storyteller-go-to-page` | Go to page 14 of a 706-book list (the second half of a server page), then the next page and back |
| `storyteller-download-page` | A 40-book collection with covers: Download all takes the 25 books of the page shown, the next page loads mid-download, all 25 finish, the page then offers Delete downloaded |
| `storyteller-open-list` | Up at the top of page 2 turns back a page, Up at the top of page 1 moves to the last row (no search), the menu's Search row opens search, Select opens a book's description, Prev/Next Book, download, hold Select to delete the book |
| `opds-search-row` | A plain OPDS catalog (the mock server, `@opds`): a Search row at the top of page 1 opens search, Up at the top moves to the last row, page 2 has no Search row |
| `storyteller-description-memory` | With covers on, Next Book through a whole 25-book page and Prev Book back, heap checked before and after; a downloaded book's description offers Read |
| `storyteller-download-errors` | A download the server answers with 404: the error screen says the server no longer has the book's file, not just `Download failed` |
| `storyteller-failed-rows` | One book refused during a slow Download all: its row shows `Failed` mid-run and after the run (not `Queued`), and Resume retries it |
| `storyteller-failed-download-all-cursor` | A Download all where every book fails, then Back: the Storyteller menu gains `Resume downloads` and the cursor stays on All books |
| `storyteller-sleep-sync` | Sync on Sleep in a downloaded Storyteller book: the position is sent, `Progress synced` shows, then `Sleeping...` replaces it, then the sleep screen |
| `storyteller-700-paging` (slow) | Every page of a 706-book list forward and back over a server-page boundary, memory stays flat |
| `language-download` | Download Languages > Deutsch from the live GitHub catalog; the reader restarts in German |
| `ota-both-channels` | Check for Updates on Stable and Nightly, download and sha256 check (the firmware's OTA smoke stage) |
| `ota-retry` | Check for Updates against a feed that cannot be reached: `Update failed` offers Retry, and Retry checks again |

Storyteller scenarios start `scripts/mock_storyteller_server.py` on a free
port with the EPUBs in `test/epubs` and link the reader to it.

## Writing a scenario

A `.scn` file is one step per line. The step names are the device rig's
(`tools/device-rig/rig.py`), plus simulator-only steps; the header of
`run.py` lists them all. Typical shape:

```
@tags gate
@storyteller --virtual 40 --page-size 20
screen What's New 30          # wait for text on screen
key BACK
screen Browse Files
key DOWN
key ENTER
shot home                     # compared with reference/<scenario>/home.png
screen-not OK \| OK           # must not be on screen
heap-min-free 50000
```

Prefer `screen` over `sleep`: it waits for what a person would wait for, so
the scenario is neither slow nor flaky. Take `shot`s of screens that do not
change on their own (not of download progress). After a deliberate UI change,
run with `--update-references`, look at the new images, and commit them with
the change.

**Every bug fix adds or extends a scenario that fails without the fix.** That
is what keeps a fixed bug fixed.

`@known-issue <text>` marks a scenario that fails because of a known bug: it is
reported as XFAIL and does not block a release. When it starts passing the run
says so; remove the line then.

## How it drives the simulator

- `scripts/simulator_test_hooks.py` patches the simulator library's input pump
  at build time so it takes commands from a folder (`CROSSINK_SIM_CONTROL`):
  button presses, sleep, quit and screenshots. The runner waits for log lines
  and screen text between presses instead of guessing timings.
- `src/simulator/SimTestHooks.cpp` prints the strings drawn since the last
  clear after each refresh (`[SCREEN] ...`, `CROSSINK_SIM_SCREEN_TEXT=1`),
  writes the last frame shown as an exact 1-bit screenshot, and prints a
  backtrace on a crash (`CROSSINK_SIM_CRASH_TRACE=1`). It allocates nothing,
  so the heap figures stay the device's.
- The simulator library (`uxjulia/crossink-simulator`) is pinned to one commit
  in `platformio.ini`. Before, every build took whatever it was that day.

## What it cannot catch

- Real hardware timing: SD card and Wi-Fi speed are averages, the e-ink panel
  is perfect, and button debounce is skipped.
- Exact memory: the 64-bit build scales heap use by 1.35; borderline cases
  need `pio run -e simulator-c3` (32-bit) or a device.
- A real Storyteller server's quirks beyond what the mock reproduces (for
  example the page-place header on the second page of a long list).
- Deep sleep power, battery, the front light, touch (X3/X4 have none).
- Screen text accumulates since the last full clear, so a popup's text appears
  after the text of the screen under it.

The device rig (`tools/device-rig/`) runs the same step names on a real X3/X4
over USB for those cases.
