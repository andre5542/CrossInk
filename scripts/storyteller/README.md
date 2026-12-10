# Storyteller test kit

Tools for testing CrossInk's Storyteller support (sync, account linking,
library browser, background downloads, covers) in the simulator. `../mock_storyteller_server.py`
is a small stand-in server. The scripts here target a real Storyteller.

The stand-in server also covers Link with code (approved at once), paging
(`--page-size N`, `--virtual N` extra books for long catalogs), a page that
fails once (`--fail-page N`), two books with one title and author (a file
named `Title - Author~2.epub`), an expired link
(`curl -X POST http://127.0.0.1:8001/mock/expire-tokens`), a re-imported book
that gets a new id (`curl -X POST http://127.0.0.1:8001/mock/reimport/<uuid>`),
a link approval whose reply is lost (`--lose-link-replies N`, with
`--pending-polls N` to keep each code waiting first), and Authors, Collections
and Series lists (paged with `--page-size`).

| File | Use |
| --- | --- |
| `make_test_books.py OUT` | Three plain EPUB3 books with several chapters. |
| `make_more_books.py OUT` | 55 extra books (a second OPDS page), a Unicode/`&` title, a book with no author, and a read-aloud EPUB with media overlays. Each book goes in its own folder, which Storyteller's scanner requires. |
| `make_cover_books.py OUT` | 8 books with JPEG covers (needs Pillow). |
| `start_dev_server.sh` | Starts Storyteller's dev server on :8001 (`STORYTELLER_DIR=...`). |
| `create_admin.ts` | Creates the first admin, `reader` / `secret`. |
| `approve_device.ts CODE [deny]` | Approves (or denies) a "Link with code" request for `reader`, as Storyteller's `/device` page does. Run it like `create_admin.ts`. |
| `slow_proxy.py PORT [DELAY] [--rate KBPS] [--drop-at F]` | Proxy to :8001 that delays each response, can send bodies at reader Wi-Fi speed, and can cut the first large book download once at a fraction (Wi-Fi drop). |
| `simrun.sh` | Runs the simulator with scripted keys and screenshots (see the header). |
| `mdns-lwip-check/` | Checks that the Storyteller+ relay's mDNS replies pass lwIP's `dns_recv()` rules. |

## Real Storyteller, dev mode (no Docker)

1. Use Node 24: Storyteller needs `AsyncDisposableStack`.
2. Install dependencies with Yarn 4.18: `yarn workspaces focus @storyteller/web`, with
   `ONNXRUNTIME_NODE_INSTALL=skip`. Behind a proxy that blocks nodejs.org, set
   `npm_config_nodedir` to the local Node install for the native modules.
3. Build every `libraries/*` package: `yarn workspace @storyteller/<name> build`.
   `yarn dev:libs` builds only epub and align, and the progress API needs epubcfi,
   crengine-xpointer and the rest.
4. Put a stub `readium` on PATH (`exec sleep infinity`) unless you need the web reader.
5. Load `applications/web/.env.development`, then run `start_dev_server.sh`.
   For imports of a few thousand books, set `NODE_OPTIONS=--max-old-space-size=2048`
   first; the dev server can otherwise be killed for using too much memory.
6. Create the admin with `create_admin.ts`.
7. Add a watch folder with `POST /api/v2/import-rules {"kind":"watch","path":...}`,
   then `POST /api/v2/books/scan`.

Seed the simulated SD card with `/.crosspoint/koreader.json`. The `password`
field can be plain text; the firmware obfuscates it on the next save:

```json
{"cfgVersion":3,"username":"reader","password":"secret","serverUrl":"http://127.0.0.1:8001","serverType":3,"matchMethod":0,"sendMetadata":true,"syncBehavior":0}
```

Then run the simulator with `CROSSINK_SIM_LIVE_OPDS=1` and open File Transfer > Storyteller.

To test **Link with code**, leave `username` and `password` empty, copy a
`wifi.json` into the card's `.crosspoint/`, and open Settings > System > Sync
Server > Link with code. The simulator logs `Link code XXXX-XXXX`; approve it
with `approve_device.ts XXXX-XXXX`. The token lands in `koreader.json` as
`token_obf`.

## Simulator notes

- `pio run -e simulator` matches the X3/X4 build: covers in JPEG or PNG only.
  `pio run -e simulator-webp` adds the X4 Classic's WebP decoder.
- The simulator has no button capture task, so key presses sent while the
  firmware is blocked (a network request, a page build) are lost. Hold keys
  for 200-300 ms and leave a few seconds after anything that loads.
- File Transfer > Storyteller opens in the same process, but Link with code,
  Authenticate and Sync Book restart into a network boot: drive those with
  `CROSSPOINT_SIM_INPUT_SCRIPT_AFTER_REBOOT`. A second restart (back to the
  reader or home) runs without a script.
- The reader menu reopens on the tab used last, so menu key sequences depend
  on the card's state. The reader logs `Reading stats loaded: ...` each time a
  book opens, which is an easy way to compare stats before and after a sync.

## Findings worth knowing

- Storyteller sends every cover variant as WebP (or AVIF), whatever the request asks for, though the OPDS feed says `image/jpeg`. The `fix/opds-jpeg-covers` branch of andre5542/storyteller makes OPDS thumbnails ask for `format=jpeg` and serves JPEG.
- Device sign-in (`/api/v2/device/start`, `/token`) returns a 30-day session token. A dev server started with `-H 0.0.0.0` puts `http://0.0.0.0:8001/device` in the link address; the firmware shows the address it used instead.
- OPDS lists each format of a book as its own entry with the same `urn:uuid`. The read-aloud copy is titled `<title> (readaloud)` and contains the whole narration.
- `GET /api/v3/books/<id>/progress?format=ebook` for a read-aloud-only book returns 500 rather than 404.
