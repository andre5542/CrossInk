#!/usr/bin/env python3
"""Small standard-library Storyteller server for simulator testing.

It covers the parts of the Storyteller API that CrossInk uses:

  POST /api/v2/token                         form login -> bearer token
  GET  /api/v2/books?search=&limit=&offset=  library list (JSON)
  GET  /api/v2/books/<uuid>                  one book's whole record (status, series, collections,
                                              sizes and a ~40 KB ebook manifest; bearer token only, like the real API)
  GET  /api/v2/books/<uuid>/files?format=    book download, Range/If-Range aware (--slow-download S spreads it over S seconds,
                                              --download-status N refuses it, for titles with --download-status-match)
  GET  /api/v3/books/<uuid>/progress?format= reading position (404 when none)
  POST /api/v3/books/<uuid>/progress?format= save a reading position
  GET  /opds/v1, /opds/v1/books              OPDS 1.2 Atom feeds (Basic or bearer)
  GET  /opds/v1/authors, /collections, /series, /statuses   folder lists (navigation only)
  GET  /opds/v1/collections/big/books        --collection N: one large collection in
                                             Storyteller's shape (an ebook and a
                                             readaloud entry per book, summaries,
                                             thumbnails, thr:count on the folder row);
                                             --audio-only K adds K audiobook-only books,
                                             --readaloud-only K adds K read-aloud-only books,
                                             --covers serves a JPEG thumbnail per book
                                             (--webp-covers: a WebP one, as an older server does)
  POST /api/v2/device/start, /device/token   "Link with code" (approved at once;
                                             --pending-polls N waits N polls first;
                                             --lose-link-replies N drops the approving reply)
  GET  /api/v2/user                          who a token belongs to
  POST /mock/expire-tokens                   test hook: every issued token stops working
  POST /mock/reimport/<uuid>                 test hook: the book gets a new uuid, as after a re-import

Every .epub in --books becomes one book. A "~<tag>" at the end of a file name
is left out of the title and author, so "Dune - Frank Herbert~2.epub" is a
second, different book with the same title and author. --page-size splits the
book feed into pages linked by rel="next"; --virtual adds that many extra books
that all serve the first file (for long catalogs).

Response shapes follow the Storyteller web server (applications/web). Every
.epub in --books becomes one book; its uuid is derived from the file name so
it stays the same between runs.

Usage:
  python3 scripts/mock_storyteller_server.py --books ./storyteller-books \
      [--port 8001] [--user reader] [--password secret] \
      [--seed "<file stem>=<progression>=<crengine xpath>"] [--page-size N] [--virtual N] [--fail-page N]
"""

import argparse
import base64
import datetime
import json
import os
import shutil
import re
import sys
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse
from xml.sax.saxutils import escape

STATE_LOCK = threading.Lock()
BOOKS = {}  # uuid -> {"uuid", "title", "author", "path"}
PROGRESS = {}  # (uuid, format) -> progression document
TOKENS = set()
DEVICE_CODES = set()
USED_DEVICE_CODES = set()
PENDING_POLLS = {}  # device code -> polls answered "authorization_pending"
ARGS = None


COVER_CACHE = {}


def cover_jpeg(uid):
    """A 147x225 baseline JPEG that differs per book, as a cover thumbnail."""
    data = COVER_CACHE.get(uid)
    if data is None:
        import io
        from PIL import Image, ImageDraw
        shade = int(uid[:2], 16)
        image = Image.new("RGB", (147, 225), (shade, 255 - shade, (shade * 7) % 256))
        draw = ImageDraw.Draw(image)
        for y in range(0, 225, 12):
            draw.line([(0, y), (146, (y * 3) % 225)], fill=(255 - shade, shade, 90), width=3)
        draw.text((10, 100), uid[:8], fill=(0, 0, 0))
        out = io.BytesIO()
        image.save(out, "JPEG", quality=80)
        data = COVER_CACHE[uid] = out.getvalue()
    return data


def log(msg):
    print(f"[mock-storyteller] {msg}", flush=True)


def book_uuid(stem):
    return str(uuid.uuid5(uuid.NAMESPACE_URL, "storyteller-mock:" + stem))


def load_books(folder):
    for name in sorted(os.listdir(folder)):
        if not name.lower().endswith(".epub"):
            continue
        stem = name[:-5]
        title, _, author = stem.split("~", 1)[0].partition(" - ")
        uid = book_uuid(stem)
        BOOKS[uid] = {
            "uuid": uid,
            "title": title.strip(),
            "author": author.strip() or "Unknown",
            "path": os.path.join(folder, name),
            "stem": stem,
        }


def add_big_book(folder, source, size):
    """A copy of a fixture EPUB with an incompressible stored entry, `size` bytes in all."""
    import zipfile
    path = os.path.join(folder, "Big Book - Fixture Author.epub")
    if not os.path.exists(path):
        shutil.copyfile(source, path)
        pad = max(0, size - os.path.getsize(path) - 200)
        with zipfile.ZipFile(path, "a", compression=zipfile.ZIP_STORED) as z:
            z.writestr("OEBPS/padding.bin", os.urandom(pad))
    stem = "Big Book - Fixture Author"
    uid = book_uuid(stem)
    BOOKS[uid] = {"uuid": uid, "title": "Big Book", "author": "Fixture Author", "path": path, "stem": stem}


def book_json(book):
    # Subset of BookWithRelations: selectAll("book") plus related objects.
    return {
        "uuid": book["uuid"],
        "id": abs(hash(book["uuid"])) % 100000,
        "title": book["title"],
        "subtitle": None,
        "language": "en",
        "authors": [{"uuid": book_uuid("author:" + book["author"]), "name": book["author"], "role": "aut"}],
        "series": [],
        "collections": [],
        "tags": [],
        "ebook": {"uuid": book_uuid("ebook:" + book["stem"]), "filepath": book["path"], "missing": 0},
        "readaloud": None,
        "audiobook": None,
        "position": None,
        "status": None,
    }


def book_record(book):
    """GET /api/v2/books/<uuid>: the book's whole record, as getBook() returns it.

    The facts differ per book (a stable hash of its uuid) so pages show every
    kind: a reading status with a position, series, collections, tags. The
    ebook manifest is padded to about 40 KB, as a real one with a few hundred
    spine items is, so the reader has to stream the record rather than hold it.
    """
    record = book_json(book)
    n = int(book["uuid"][:8], 16)
    statuses = [("Reading", 0.43), ("To read", None), ("Read", 1.0), (None, None)]
    status, progression = statuses[n % len(statuses)]
    record.update({
        "description": "Kept short here; the reader shows the feed's summary.",
        "publicationDate": "%d-04-02" % (1950 + n % 70),
        "language": "en" if n % 3 else "fr",
        "pageCount": 300 + n % 400,
        "rating": None,
        "narrators": [{"uuid": book_uuid("narrator"), "name": "Mock Narrator"}],
        "creators": [],
        "identifiers": [],
        "externalData": [],
        "userBookRating": None,
        "alignmentSummary": None,
    })
    if n % 2 == 0:
        record["series"] = [{"uuid": book_uuid("series"), "name": "The Long Mock Saga", "featured": 1,
                             "position": 1 + n % 7, "createdAt": iso_now(), "updatedAt": iso_now()}]
    names = ["Favourites", "Book club 2026", "Summer reading", "Science fiction", "Gifts from Grandma"]
    record["collections"] = [{"uuid": book_uuid("collection:" + name), "name": name, "description": None,
                              "public": 0, "icon": None, "color": None}
                             for name in names[: n % (len(names) + 1)]]
    record["tags"] = [{"uuid": book_uuid("tag:" + name), "name": name, "icon": None, "color": None}
                      for name in ["adventure", "classic", "space"][: n % 4]]
    if status:
        record["status"] = {"uuid": book_uuid("status:" + status), "name": status, "label": status,
                            "createdAt": iso_now(), "updatedAt": iso_now()}
    if progression is not None:
        record["position"] = {"uuid": book_uuid("position:" + book["uuid"]), "timestamp": 1765700000000,
                              "locator": {"href": "OEBPS/chapter3.xhtml", "type": "application/xhtml+xml",
                                          "locations": {"progression": 0.5, "totalProgression": progression,
                                                        "position": 120}}}
    size = os.path.getsize(book["path"]) if os.path.exists(book["path"]) else 0
    manifest = {"item%04d" % i: {"href": "OEBPS/Text/chapter%04d.xhtml" % i, "mediaType": "application/xhtml+xml",
                                 "properties": []} for i in range(400)}
    record["ebook"].update({"fileSize": size + n % 3 * 1024 * 1024, "pageCount": record["pageCount"],
                            "isEpub2": 0, "fingerprint": book["uuid"], "manifest": manifest})
    return record


def iso_now():
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"


ISO_RE = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?Z$")


def parse_iso(value):
    return datetime.datetime.fromisoformat(value)  # Python 3.11+ accepts the trailing Z


class Handler(BaseHTTPRequestHandler):
    server_version = "MockStoryteller/1.0"

    def log_message(self, fmt, *args):
        log("%s %s" % (self.command, fmt % args))

    # --- helpers -----------------------------------------------------------
    def send_json(self, status, body):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def send_empty(self, status):
        self.send_response(status)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def read_body(self):
        length = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(length) if length else b""

    def authorized(self):
        auth = self.headers.get("Authorization", "")
        if auth.startswith("Bearer "):
            return auth[7:] in TOKENS
        if auth.startswith("Basic "):
            try:
                user, _, password = base64.b64decode(auth[6:]).decode().partition(":")
            except Exception:
                return False
            return user == ARGS.user and password == ARGS.password
        return False

    def require_auth(self, basic_challenge=False, bearer_only=False):
        if not bearer_only and self.authorized():
            return True
        self.send_response(401)
        if basic_challenge:
            self.send_header("WWW-Authenticate", 'Basic realm="Storyteller"')
        self.send_header("Content-Length", "0")
        self.end_headers()
        return False

    # --- routes --------------------------------------------------------------
    def do_POST(self):
        url = urlparse(self.path)
        if url.path == "/api/v2/token":
            form = parse_qs(self.read_body().decode())
            user = (form.get("usernameOrEmail") or [None])[0]
            password = (form.get("password") or [None])[0]
            if user is None or password is None:
                return self.send_empty(400)
            if user != ARGS.user or password != ARGS.password:
                return self.send_empty(401)
            token = str(uuid.uuid4())
            with STATE_LOCK:
                TOKENS.add(token)
            return self.send_json(200, {"access_token": token, "expires_in": 2592000000, "token_type": "bearer"})

        match = re.fullmatch(r"/api/v3/books/([0-9a-f-]{36})/progress", url.path)
        if match:
            if not self.require_auth():
                return
            return self.post_progress(match.group(1), parse_qs(url.query))
        if url.path == "/api/v2/device/start":
            code = str(uuid.uuid4())
            with STATE_LOCK:
                DEVICE_CODES.add(code)
                user_code = f"MOCK-{len(USED_DEVICE_CODES) + len(DEVICE_CODES):04d}"
            base = f"http://127.0.0.1:{ARGS.port}"
            log(f"device link started, user code {user_code}")
            return self.send_json(200, {"device_code": code, "user_code": user_code,
                                        "verification_uri": base + "/device",
                                        "verification_uri_complete": base + "/device?code=" + user_code,
                                        "expires_in": 900, "interval": 1})
        if url.path == "/api/v2/device/token":
            try:
                code = json.loads(self.read_body() or b"{}").get("device_code")
            except ValueError:
                code = None
            with STATE_LOCK:
                pending = code in DEVICE_CODES and PENDING_POLLS.get(code, 0) < ARGS.pending_polls
                if pending:
                    PENDING_POLLS[code] = PENDING_POLLS.get(code, 0) + 1
            if pending:
                return self.send_json(400, {"error": "authorization_pending"})
            with STATE_LOCK:
                known = code in DEVICE_CODES
                used = code in USED_DEVICE_CODES
                DEVICE_CODES.discard(code)
                token = str(uuid.uuid4())
                if known:
                    TOKENS.add(token)
                    USED_DEVICE_CODES.add(code)
                lose = known and ARGS.lose_link_replies > 0
                if lose:
                    ARGS.lose_link_replies -= 1
            if used:
                # Storyteller answers a consumed code with expired_token.
                return self.send_json(400, {"error": "expired_token"})
            if not known:
                return self.send_json(400, {"error": "invalid_grant"})
            if lose:
                # Approved and used up, but the reply never reaches the reader.
                log(f"linked a device with token {token}, dropping the reply")
                self.close_connection = True
                self.connection.shutdown(2)
                return
            log(f"linked a device with token {token}")
            return self.send_json(200, {"access_token": token, "expires_in": 2592000, "token_type": "bearer"})
        match = re.fullmatch(r"/mock/reimport/([0-9a-f-]{36})", url.path)
        if match:
            # As removing a book and importing it again: same file, new uuid,
            # and the old uuid answers 404 from then on.
            with STATE_LOCK:
                book = BOOKS.pop(match.group(1), None)
                if not book:
                    return self.send_empty(404)
                book["uuid"] = str(uuid.uuid4())
                BOOKS[book["uuid"]] = book
                for key in [k for k in PROGRESS if k[0] == match.group(1)]:
                    del PROGRESS[key]
            log(f"re-imported '{book['title']}' as {book['uuid']}")
            return self.send_json(200, {"uuid": book["uuid"]})
        if url.path == "/mock/expire-tokens":
            with STATE_LOCK:
                count = len(TOKENS)
                TOKENS.clear()
            log(f"expired {count} tokens")
            return self.send_json(200, {"expired": count})
        self.send_empty(404)

    def post_progress(self, uid, query):
        fmt = (query.get("format") or [None])[0]
        if fmt not in ("ebook", "audiobook", "readaloud"):
            return self.send_json(400, {"message": "bad format"})
        if uid not in BOOKS:
            return self.send_json(404, {"message": f"Could not find book with id {uid}"})
        try:
            doc = json.loads(self.read_body())
        except ValueError:
            return self.send_json(400, {"message": "invalid json"})
        problems = []
        if not isinstance(doc.get("modified"), str) or not ISO_RE.match(doc["modified"]):
            problems.append("modified must be an ISO datetime ending in Z")
        device = doc.get("device")
        if not isinstance(device, dict) or not isinstance(device.get("name"), str) or \
                not re.match(r"^[a-z][a-z0-9+.-]*://[^/\s]+", str(device.get("id", ""))):
            problems.append("device must be {id: url, name}")
        progression = doc.get("progression")
        if not isinstance(progression, (int, float)) or not 0 <= progression <= 1:
            problems.append("progression must be a number 0..1")
        refs = doc.get("references")
        if not isinstance(refs, list) or not refs or not all(isinstance(r, str) for r in refs):
            problems.append("references must be a non-empty string list")
        if problems:
            log("rejected progress: " + "; ".join(problems))
            return self.send_json(400, {"formErrors": problems})
        with STATE_LOCK:
            current = PROGRESS.get((uid, fmt))
            if current and parse_iso(current["modified"]) > parse_iso(doc["modified"]):
                return self.send_json(409, {"message": "Progression already exists with a later timestamp"})
            stored = {k: doc[k] for k in ("modified", "device", "progression", "references")}
            if "title" in doc:
                stored["title"] = doc["title"]
            PROGRESS[(uid, fmt)] = stored
        log(f"saved progress for '{BOOKS[uid]['title']}': {progression:.4f} {refs}")
        self.send_json(201, stored)

    def do_GET(self):
        url = urlparse(self.path)
        query = parse_qs(url.query)

        if url.path == "/api/v2/books":
            if not self.require_auth():
                return
            books = sorted(BOOKS.values(), key=lambda b: b["title"].lower())
            search = (query.get("search") or [""])[0].lower()
            if search:
                books = [b for b in books if search in b["title"].lower() or search in b["author"].lower()]
            offset = int((query.get("offset") or ["0"])[0])
            limit = int((query.get("limit") or ["0"])[0]) or len(books)
            return self.send_json(200, [book_json(b) for b in books[offset:offset + limit]])

        match = re.fullmatch(r"/api/v2/books/([0-9a-f-]{36})", url.path)
        if match:
            # Like the real server: its JSON API takes a bearer token only;
            # Basic auth works on the OPDS routes (catalog, covers, files).
            if not self.headers.get("Authorization", "").startswith("Bearer "):
                log("book record refused: no bearer token")
                return self.require_auth(bearer_only=True)
            if not self.require_auth():
                return
            book = BOOKS.get(match.group(1))
            if not book:
                return self.send_json(404, {"message": f"Could not find book with id {match.group(1)}"})
            return self.send_json(200, book_record(book))

        match = re.fullmatch(r"/api/v2/books/([0-9a-f-]{36})/cover", url.path)
        if match and (ARGS.covers or ARGS.webp_covers):
            if not self.require_auth():
                return
            # Like the real server: the book's cover URL redirects (307) to the
            # image itself, /api/v2/images/<sha256>?s=<size>&format=jpeg.
            size = max(int((query.get("h") or ["0"])[0] or 0), int((query.get("w") or ["0"])[0] or 0))
            location = "/api/v2/images/%s?s=%d" % (match.group(1).replace("-", ""), size or 256)
            if (query.get("format") or [""])[0] == "jpeg":
                location += "&format=jpeg"
            self.send_response(307)
            self.send_header("Location", location)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        match = re.fullmatch(r"/api/v2/images/([0-9a-f]{32})", url.path)
        if match and (ARGS.covers or ARGS.webp_covers):
            if not self.require_auth():
                return
            uid = match.group(1)
            uid = "-".join([uid[0:8], uid[8:12], uid[12:16], uid[16:20], uid[20:32]])
            # --webp-covers: a server that ignores Accept and sends WebP, which
            # builds without a WebP decoder (the X3/X4) cannot show.
            data = b"RIFF\x24\x00\x00\x00WEBPVP8 " + bytes(28) if ARGS.webp_covers else cover_jpeg(uid)
            self.send_response(200)
            self.send_header("Content-Type", "image/webp" if ARGS.webp_covers else "image/jpeg")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return

        match = re.fullmatch(r"/api/v2/books/([0-9a-f-]{36})/files", url.path)
        if match:
            if not self.require_auth(basic_challenge=True):
                return
            book = BOOKS.get(match.group(1))
            if not book:
                return self.send_json(404, {"message": "Not found"})
            if ARGS.download_status and ARGS.download_status_match in book["title"]:
                return self.send_json(ARGS.download_status, {"message": "Download refused by --download-status"})
            with open(book["path"], "rb") as f:
                data = f.read()
            # Single byte ranges with an ETag/If-Range, as Storyteller's files route serves them.
            stat = os.stat(book["path"])
            etag = '"%x-%x"' % (int(stat.st_mtime), stat.st_size)
            start = 0
            ranged = re.fullmatch(r"bytes=(\d+)-", self.headers.get("Range", "").strip())
            if_range = self.headers.get("If-Range")
            if ranged and (not if_range or if_range == etag):
                start = int(ranged.group(1))
                if start >= len(data):
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{len(data)}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
            total = len(data)
            data = data[start:]
            self.send_response(206 if start else 200)
            self.send_header("Content-Type", "application/epub+zip")
            self.send_header("Content-Disposition", f'attachment; filename="{book["stem"]}.epub"')
            self.send_header("ETag", etag)
            self.send_header("Accept-Ranges", "bytes")
            if start:
                self.send_header("Content-Range", f"bytes {start}-{total - 1}/{total}")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            if ARGS.slow_download > 0:
                # Spread the file over --slow-download seconds so per-book progress can be watched.
                steps = 20
                chunk = max(1, (len(data) + steps - 1) // steps)
                for start in range(0, len(data), chunk):
                    self.wfile.write(data[start:start + chunk])
                    self.wfile.flush()
                    time.sleep(ARGS.slow_download / steps)
            else:
                self.wfile.write(data)
            return

        match = re.fullmatch(r"/api/v3/books/([0-9a-f-]{36})/progress", url.path)
        if match:
            if not self.require_auth():
                return
            fmt = (query.get("format") or [None])[0]
            if fmt not in ("ebook", "audiobook", "readaloud"):
                return self.send_json(400, {"message": "bad format"})
            with STATE_LOCK:
                doc = PROGRESS.get((match.group(1), fmt))
            if not doc:
                return self.send_json(404, {"message": "No progression found"})
            return self.send_json(200, doc)

        if url.path == "/api/v2/user":
            if not self.require_auth():
                return
            return self.send_json(200, {"id": "mock-user", "username": ARGS.user})

        if ARGS.collection and url.path.rstrip("/") == "/opds/v1/collections/big/books":
            if not self.require_auth(basic_challenge=True):
                return
            page = max(1, int((query.get("page") or ["1"])[0]))
            return self.send_big_collection(page)
        match = re.fullmatch(r"/opds/v1/(authors|collections|series|statuses)/?", url.path)
        if match:
            # Folder lists, as Storyteller's: navigation entries only, paged
            # like the book feed.
            if not self.require_auth(basic_challenge=True):
                return
            page = int((query.get("page") or ["1"])[0])
            return self.send_folder_list(match.group(1), page)
        if url.path.rstrip("/") in ("/opds/v1", "/opds/v1/books"):
            if not self.require_auth(basic_challenge=True):
                return
            page = max(1, int((query.get("page") or ["1"])[0]))
            if ARGS.fail_page and page == ARGS.fail_page and url.path.rstrip("/").endswith("/books"):
                ARGS.fail_page = 0  # once: a retry gets the page
                log(f"failing OPDS page {page} once")
                return self.send_empty(500)
            return self.send_opds(url.path.rstrip("/").endswith("/books"), page)

        self.send_empty(404)

    def send_folder_list(self, kind, page):
        now = iso_now()
        if kind == "authors":
            names = sorted({b["author"] for b in BOOKS.values()})
        elif kind == "statuses":
            names = ["To read", "Reading", "Read"]  # Storyteller's well-known statuses
        else:
            names = [f"{kind.title()} {n}" for n in range(1, 4)]
        next_link = ""
        if ARGS.page_size:
            start = (page - 1) * ARGS.page_size
            if start + ARGS.page_size < len(names):
                next_link = (f'  <link rel="next" href="/opds/v1/{kind}?page={page + 1}" '
                             'type="application/atom+xml;profile=opds-catalog;kind=navigation"/>\n')
            names = names[start:start + ARGS.page_size]
        entries = "\n".join(f"""  <entry>
    <title>{escape(name)}</title>
    <id>urn:storyteller:{kind}:{n}</id>
    <updated>{now}</updated>
    <link rel="subsection" href="/opds/v1/books" type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>
  </entry>""" for n, name in enumerate(names))
        if kind == "collections" and ARGS.collection and page == 1:
            # Storyteller's count includes books in formats the feed leaves out.
            total = ARGS.collection + ARGS.audio_only + ARGS.readaloud_only
            entries = f"""  <entry>
    <title>Big collection</title>
    <id>/opds/v1/collections/big/books</id>
    <link rel="subsection" href="/opds/v1/collections/big/books" thr:count="{total}" type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>
  </entry>
""" + entries
        body = f"""<?xml version="1.0" encoding="UTF-8"?>
<feed xmlns="http://www.w3.org/2005/Atom" xmlns:opds="http://opds-spec.org/2010/catalog" xmlns:thr="http://purl.org/syndication/thread/1.0">
  <id>urn:storyteller:{kind}</id>
  <title>{kind.title()}</title>
  <updated>{now}</updated>
{next_link}{entries}
</feed>"""
        data = body.encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/atom+xml;profile=opds-catalog;kind=navigation")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def send_big_collection(self, page):
        now = iso_now()
        books = [(f"Collected {i:04d}", "ebook") for i in range(ARGS.collection)]
        books += [(f"Listened {i:04d}", "audiobook") for i in range(ARGS.audio_only)]
        books += [(f"Narrated {i:04d}", "readaloud") for i in range(ARGS.readaloud_only)]
        books.sort()
        next_link = ""
        if ARGS.page_size:
            start = (page - 1) * ARGS.page_size
            if start + ARGS.page_size < len(books):
                next_link = (f'  <link rel="next" href="/opds/v1/collections/big/books?page={page + 1}" '
                             'type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>\n')
            # Storyteller's paged feeds also say where the page sits in the list.
            if page > 1:
                next_link += (f'  <link rel="previous" href="/opds/v1/collections/big/books?page={page - 1}" '
                              'type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>\n')
            next_link += (f'  <opensearch:totalResults xmlns:opensearch="http://a9.com/-/spec/opensearch/1.1/">{len(books)}</opensearch:totalResults>\n'
                          f'  <opensearch:itemsPerPage xmlns:opensearch="http://a9.com/-/spec/opensearch/1.1/">{ARGS.page_size}</opensearch:itemsPerPage>\n')
            books = books[start:start + ARGS.page_size]
        first = next(iter(BOOKS.values()))
        summary = escape("A long description of the book, as Storyteller sends it. " * 14)
        if ARGS.html_summaries:
            # Storyteller stores some synopses as HTML: tags and entities inside a plain-text summary.
            summary = escape("<p>Tom &amp; Jerry's <b>big</b> adventure.</p><p>Second&nbsp;paragraph<br/>after a break.</p>")
        parts = []
        for index, (title, kind) in enumerate(books):
            uid = book_uuid("big:" + title)
            # --mixed-summaries: every other book has a one-line summary.
            book_summary = escape("A short summary.") if ARGS.mixed_summaries and index % 2 else summary
            BOOKS.setdefault(uid, {"uuid": uid, "title": title, "author": "Mock", "path": first["path"],
                                   "stem": title + " - Mock"})
            formats = {"ebook": ["ebook", "readaloud"], "readaloud": ["readaloud"]}.get(kind, ["audiobook"])
            for fmt in formats:
                suffix = "" if fmt == "ebook" else f" ({fmt})"
                mime = "application/audiobook+zip" if fmt == "audiobook" else "application/epub+zip"
                parts.append(f"""  <entry>
    <id>urn:uuid:{uid}</id>
    <title>{escape(title)}{suffix}</title>
    <updated>{now}</updated>
    <summary type="text">{book_summary}</summary>
    <author><name>Mock Author</name></author>
    <link href="/api/v3/books/{uid}/progress?format={fmt}" rel="http://www.cantook.com/api/progression" type="application/json"/>
    <link href="/api/v2/books/{uid}/files?format={fmt}" rel="http://opds-spec.org/acquisition" type="{mime}"/>
    <link href="/api/v2/books/{uid}/cover?h=225&amp;w=147&amp;format=jpeg&amp;v=1765700000000" rel="http://opds-spec.org/image/thumbnail" type="image/jpeg"/>
  </entry>""")
        body = f"""<?xml version="1.0" encoding="UTF-8"?>
<feed xmlns="http://www.w3.org/2005/Atom" xmlns:opds="http://opds-spec.org/2010/catalog">
  <id>urn:storyteller:collections:big</id>
  <title>Big collection</title>
  <updated>{now}</updated>
  <link rel="self" href="/opds/v1/collections/big/books" type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>
{next_link}{chr(10).join(parts)}
</feed>"""
        data = body.encode()
        log(f"big collection page {page}: {len(books)} books, {len(data)} bytes")
        self.send_response(200)
        self.send_header("Content-Type", "application/atom+xml;profile=opds-catalog;kind=acquisition")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def send_opds(self, acquisition, page=1):
        now = iso_now()
        if not acquisition:
            body = f"""<?xml version="1.0" encoding="UTF-8"?>
<feed xmlns="http://www.w3.org/2005/Atom" xmlns:opds="http://opds-spec.org/2010/catalog">
  <id>urn:storyteller:root</id>
  <title>Storyteller</title>
  <updated>{now}</updated>
  <link rel="self" href="/opds/v1" type="application/atom+xml;profile=opds-catalog;kind=navigation"/>
  <entry>
    <title>All books</title>
    <id>urn:storyteller:all</id>
    <updated>{now}</updated>
    <link rel="subsection" href="/opds/v1/books" type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>
  </entry>
</feed>"""
            kind = "navigation"
        else:
            entries = []
            books = sorted(BOOKS.values(), key=lambda b: (b["title"].lower(), b["stem"]))
            next_link = ""
            if ARGS.page_size:
                start = (page - 1) * ARGS.page_size
                if start + ARGS.page_size < len(books):
                    next_link = (f'  <link rel="next" href="/opds/v1/books?page={page + 1}" '
                                 'type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>\n')
                # Storyteller's paged feeds also say where the page sits in the list.
                if page > 1:
                    next_link += (f'  <link rel="previous" href="/opds/v1/books?page={page - 1}" '
                                  'type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>\n')
                next_link += (f'  <opensearch:totalResults xmlns:opensearch="http://a9.com/-/spec/opensearch/1.1/">{len(books)}</opensearch:totalResults>\n'
                              f'  <opensearch:itemsPerPage xmlns:opensearch="http://a9.com/-/spec/opensearch/1.1/">{ARGS.page_size}</opensearch:itemsPerPage>\n')
                books = books[start:start + ARGS.page_size]
            if ARGS.search_link:
                # Real Storyteller feeds carry a search link, which puts a search
                # icon in the reader's header.
                next_link += ('  <link rel="search" href="/opds/v1/search?query={searchTerms}" '
                              'type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>\n')
            for book in books:
                entries.append(f"""  <entry>
    <title>{escape(book["title"])}</title>
    <id>urn:uuid:{book["uuid"]}</id>
    <updated>{now}</updated>
    <author><name>{escape(book["author"])}</name></author>
    <link rel="http://opds-spec.org/acquisition" href="/api/v2/books/{book["uuid"]}/files?format=ebook" type="application/epub+zip"/>
  </entry>""")
            body = f"""<?xml version="1.0" encoding="UTF-8"?>
<feed xmlns="http://www.w3.org/2005/Atom" xmlns:opds="http://opds-spec.org/2010/catalog">
  <id>urn:storyteller:books</id>
  <title>All books</title>
  <updated>{now}</updated>
  <link rel="self" href="/opds/v1/books" type="application/atom+xml;profile=opds-catalog;kind=acquisition"/>
{next_link}{chr(10).join(entries)}
</feed>"""
            kind = "acquisition"
        data = body.encode()
        self.send_response(200)
        self.send_header("Content-Type", f"application/atom+xml;profile=opds-catalog;kind={kind}")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def main():
    global ARGS
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--books", required=True, help="folder of .epub files named 'Title - Author.epub'")
    parser.add_argument("--port", type=int, default=8001)
    parser.add_argument("--user", default="reader")
    parser.add_argument("--password", default="secret")
    parser.add_argument("--seed", action="append", default=[],
                        help="'<file stem>=<progression>=<crengine xpath>': a position saved by another device")
    parser.add_argument("--lose-link-replies", type=int, default=0,
                        help="drop the reply to this many approved Link with code polls (the code is still used up)")
    parser.add_argument("--pending-polls", type=int, default=0,
                        help="answer each link code's first N polls with authorization_pending")
    parser.add_argument("--page-size", type=int, default=0, help="books per OPDS page (0: one page)")
    parser.add_argument("--fail-page", type=int, default=0,
                        help="answer 500 the first time this page of the book feed is requested")
    parser.add_argument("--slow-download", type=float, default=0,
                        help="seconds each book download takes (sent in 20 chunks)")
    parser.add_argument("--download-status", type=int, default=0,
                        help="answer every book download with this HTTP status (404, 500, ...)")
    parser.add_argument("--download-status-match", default="",
                        help="only books whose title contains this get --download-status")
    parser.add_argument("--big-book", type=float, default=0,
                        help="add 'Big Book - Fixture Author', a valid EPUB padded to this many MB")
    parser.add_argument("--virtual", type=int, default=0,
                        help="extra books 'Virtual NNNNN - Mock' that all serve the first file")
    parser.add_argument("--html-summaries", action="store_true",
                        help="--collection books carry HTML in their summaries (tags and entities)")
    parser.add_argument("--mixed-summaries", action="store_true",
                        help="every other --collection book has a one-line summary instead of a long one")
    parser.add_argument("--collection", type=int, default=0,
                        help="serve a 'Big collection' of this many books (Storyteller's feed shape)")
    parser.add_argument("--search-link", action="store_true",
                        help="the All books feed carries an OPDS search link, like a real Storyteller server")
    parser.add_argument("--webp-covers", action="store_true",
                        help="serve every cover as WebP, which builds without a WebP decoder cannot show")
    parser.add_argument("--covers", action="store_true",
                        help="serve a 147x225 JPEG cover per book (Storyteller's format=jpeg thumbnails)")
    parser.add_argument("--audio-only", type=int, default=0,
                        help="audiobook-only books in the big collection (counted, not readable)")
    parser.add_argument("--readaloud-only", type=int, default=0,
                        help="read-aloud-only books in the big collection (never downloaded)")
    ARGS = parser.parse_args()
    load_books(ARGS.books)
    if BOOKS and ARGS.big_book > 0:
        add_big_book(ARGS.books, next(iter(BOOKS.values()))["path"], int(ARGS.big_book * 1024 * 1024))
    if BOOKS and ARGS.virtual:
        first = next(iter(BOOKS.values()))
        for i in range(ARGS.virtual):
            stem = f"Virtual {i:05d} - Mock"
            uid = book_uuid(stem)
            BOOKS[uid] = {"uuid": uid, "title": f"Virtual {i:05d}", "author": "Mock", "path": first["path"],
                          "stem": stem}
    if not BOOKS:
        sys.exit(f"No .epub files in {ARGS.books}")
    for seed in ARGS.seed:
        stem, progression, xpath = seed.split("=", 2)
        uid = book_uuid(stem)
        if uid not in BOOKS:
            sys.exit(f"--seed: no book file named {stem}.epub")
        PROGRESS[(uid, "ebook")] = {
            "modified": iso_now(),
            "device": {"id": "http://storyteller.local:8001", "name": "Pixel 9 (Storyteller)"},
            "progression": float(progression),
            "references": [f"#crengine({xpath})"],
        }
    for book in list(BOOKS.values())[:50]:
        log(f"book {book['uuid']}  {book['title']} - {book['author']}")
    server = ThreadingHTTPServer(("127.0.0.1", ARGS.port), Handler)
    log(f"listening on http://127.0.0.1:{ARGS.port} (user {ARGS.user!r})")
    server.serve_forever()


if __name__ == "__main__":
    main()
