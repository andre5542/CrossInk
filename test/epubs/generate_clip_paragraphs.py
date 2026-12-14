#!/usr/bin/env python3
"""Generate the deterministic clipping-paragraph fixture EPUB.

Paragraphs here have no first-line indent and are set apart by spacing, the
style many books use. Some start at the top of a page (after a forced page
break), one sits after a small inline picture and one after a picture that
fills its own page. Every paragraph opens with a unique word (Alpha, Bravo,
...) so a test can tell where the selection cursor landed.
"""

import struct
import zlib
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZIP_STORED, ZipFile, ZipInfo


OUTPUT = Path(__file__).with_name("clip-paragraphs.epub")
FIXED_TIME = (2026, 1, 1, 0, 0, 0)

FILLER = (
    "the quiet river ran past the old mill and the children watched the boats drift slowly by "
    "while the miller counted sacks of grain and hummed a tune nobody else remembered"
)


def words(lead: str, count: int) -> str:
    filler = FILLER.split()
    body = [filler[i % len(filler)] for i in range(count - 1)]
    return lead + " " + " ".join(body) + "."


def png(width: int, height: int) -> bytes:
    """A grey, black-bordered PNG, written without any imaging library."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)  # filter: none
        for x in range(width):
            border = x < 4 or y < 4 or x >= width - 4 or y >= height - 4
            rows.append(0 if border else 160)

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)  # 8-bit greyscale
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(
        b"IEND", b"")


def chapter() -> str:
    p = '<p class="spaced">{}</p>'
    body = "\n".join([
        "<h1>Paragraph hold</h1>",
        p.format(words("Alpha", 30)),
        p.format(words("Bravo", 170)),
        p.format(words("Charlie", 40)),
        '<div class="picture"><img src="small.png" alt=""/></div>',
        p.format(words("Delta", 40)),
        '<p class="spaced newpage">' + words("Echo", 60) + "</p>",
        p.format(words("Foxtrot", 30)),
        '<div class="newpage fullpage"><img src="full.png" alt=""/></div>',
        '<p class="spaced newpage">' + words("Golf", 40) + "</p>",
        p.format(words("Hotel", 40)),
        p.format(words("India", 200)),
        p.format(words("Juliet", 30)),
    ])
    return f"""<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE html>
<html xmlns="http://www.w3.org/1999/xhtml" lang="en">
<head>
  <meta charset="UTF-8"/>
  <title>Paragraph hold</title>
  <link rel="stylesheet" type="text/css" href="style.css"/>
</head>
<body>
{body}
</body>
</html>
"""


FILES = {
    "META-INF/container.xml": """<?xml version="1.0" encoding="UTF-8"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
  <rootfiles>
    <rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/>
  </rootfiles>
</container>
""",
    "OEBPS/content.opf": """<?xml version="1.0" encoding="UTF-8"?>
<package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="book-id">
  <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
    <dc:identifier id="book-id">crossink-clip-paragraphs</dc:identifier>
    <dc:title>Clip Paragraphs</dc:title>
    <dc:language>en</dc:language>
    <meta property="dcterms:modified">2026-01-01T00:00:00Z</meta>
  </metadata>
  <manifest>
    <item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>
    <item id="css" href="style.css" media-type="text/css"/>
    <item id="chapter" href="chapter.xhtml" media-type="application/xhtml+xml"/>
    <item id="small" href="small.png" media-type="image/png"/>
    <item id="full" href="full.png" media-type="image/png"/>
  </manifest>
  <spine>
    <itemref idref="chapter"/>
  </spine>
</package>
""",
    "OEBPS/nav.xhtml": """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE html>
<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops" lang="en">
<head><meta charset="UTF-8"/><title>Contents</title></head>
<body>
  <nav epub:type="toc"><ol><li><a href="chapter.xhtml">Paragraph hold</a></li></ol></nav>
</body>
</html>
""",
    "OEBPS/style.css": """p.spaced { text-indent: 0; margin: 0 0 1em 0; }
.newpage { page-break-before: always; }
div.picture { text-align: center; margin: 0.5em 0; }
div.fullpage img { width: 100%; }
""",
    "OEBPS/chapter.xhtml": chapter(),
}


def write_entry(archive: ZipFile, name: str, data: bytes, compress: int) -> None:
    info = ZipInfo(name, FIXED_TIME)
    info.compress_type = compress
    archive.writestr(info, data)


def main() -> None:
    with ZipFile(OUTPUT, "w") as archive:
        write_entry(archive, "mimetype", b"application/epub+zip", ZIP_STORED)
        for name, text in FILES.items():
            write_entry(archive, name, text.encode("utf-8"), ZIP_DEFLATED)
        write_entry(archive, "OEBPS/small.png", png(160, 90), ZIP_DEFLATED)
        write_entry(archive, "OEBPS/full.png", png(300, 450), ZIP_DEFLATED)
    print(f"wrote {OUTPUT}")


if __name__ == "__main__":
    main()
