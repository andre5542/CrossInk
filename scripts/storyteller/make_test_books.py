"""Build small EPUB3 test books with several text chapters."""
import sys, zipfile, uuid

WORDS = ("the quiet river ran past old stone walls while lanterns swayed over the harbor and "
         "sailors argued about weather maps tides and the long road north").split()

def para(seed, n):
    return " ".join(WORDS[(seed * 7 + i * 3) % len(WORDS)] for i in range(n)).capitalize() + "."

def build(path, title, author, chapters=6, paras=28):
    uid = str(uuid.uuid5(uuid.NAMESPACE_URL, title))
    with zipfile.ZipFile(path, "w") as z:
        z.writestr(zipfile.ZipInfo("mimetype"), "application/epub+zip", compress_type=zipfile.ZIP_STORED)
        z.writestr("META-INF/container.xml", """<?xml version="1.0"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
<rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>""")
        items, spine, nav = [], [], []
        for c in range(1, chapters + 1):
            body = "\n".join(f"<p>{para(c * 100 + p, 40)}</p>" for p in range(paras))
            z.writestr(f"OEBPS/ch{c}.xhtml", f"""<?xml version="1.0" encoding="utf-8"?>
<html xmlns="http://www.w3.org/1999/xhtml"><head><title>Chapter {c}</title></head>
<body><h1>Chapter {c}</h1>
{body}
</body></html>""")
            items.append(f'<item id="ch{c}" href="ch{c}.xhtml" media-type="application/xhtml+xml"/>')
            spine.append(f'<itemref idref="ch{c}"/>')
            nav.append(f'<li><a href="ch{c}.xhtml">Chapter {c}</a></li>')
        z.writestr("OEBPS/nav.xhtml", f"""<?xml version="1.0" encoding="utf-8"?>
<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops"><head><title>Contents</title></head>
<body><nav epub:type="toc"><ol>{''.join(nav)}</ol></nav></body></html>""")
        z.writestr("OEBPS/content.opf", f"""<?xml version="1.0" encoding="utf-8"?>
<package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="uid">
<metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
<dc:identifier id="uid">urn:uuid:{uid}</dc:identifier><dc:title>{title}</dc:title><dc:creator>{author}</dc:creator>
<dc:language>en</dc:language><meta property="dcterms:modified">2026-01-01T00:00:00Z</meta></metadata>
<manifest><item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>{''.join(items)}</manifest>
<spine>{''.join(spine)}</spine></package>""")

if __name__ == "__main__":
    out = sys.argv[1]
    for title, author in [("Harbor Lights", "Ada Marsh"), ("The Northern Road", "Ben Okafor"), ("Quiet Rivers", "Clara Voss")]:
        build(f"{out}/{title} - {author}.epub", title, author)
