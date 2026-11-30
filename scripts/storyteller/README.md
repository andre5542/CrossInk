# Storyteller test kit

Tools for testing CrossInk's Storyteller support (sync, library browser,
background downloads, covers) in the simulator. `../mock_storyteller_server.py`
is a small stand-in server. The scripts here target a real Storyteller.

| File | Use |
| --- | --- |
| `make_test_books.py OUT` | Three plain EPUB3 books with several chapters. |
| `make_more_books.py OUT` | 55 extra books (a second OPDS page), a Unicode/`&` title, a book with no author, and a read-aloud EPUB with media overlays. Each book goes in its own folder, which Storyteller's scanner requires. |
| `make_cover_books.py OUT` | 8 books with JPEG covers (needs Pillow). |
| `start_dev_server.sh` | Starts Storyteller's dev server on :8001 (`STORYTELLER_DIR=...`). |
| `create_admin.ts` | Creates the first admin, `reader` / `secret`. |
| `slow_proxy.py PORT DELAY` | Proxy to :8001 that delays each response, so background work can be watched. |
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
6. Create the admin with `create_admin.ts`.
7. Add a watch folder with `POST /api/v2/import-rules {"kind":"watch","path":...}`,
   then `POST /api/v2/books/scan`.

Seed the simulated SD card with `/.crosspoint/koreader.json`. The `password`
field can be plain text; the firmware obfuscates it on the next save:

```json
{"cfgVersion":3,"username":"reader","password":"secret","serverUrl":"http://127.0.0.1:8001","serverType":3,"matchMethod":0,"sendMetadata":true,"syncBehavior":0}
```

Then run the simulator with `CROSSINK_SIM_LIVE_OPDS=1` and open File Transfer > Storyteller.

## Findings worth knowing

- Storyteller sends every cover variant as WebP (or AVIF), whatever the request asks for, though the OPDS feed says `image/jpeg`.
- OPDS lists each format of a book as its own entry with the same `urn:uuid`. The read-aloud copy is titled `<title> (readaloud)` and contains the whole narration.
- `GET /api/v3/books/<id>/progress?format=ebook` for a read-aloud-only book returns 500 rather than 404.
