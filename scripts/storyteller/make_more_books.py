"""Extra Storyteller test books: pagination, Unicode/&, no author, read-aloud."""
import io, os, sys, uuid, wave, zipfile
from xml.sax.saxutils import escape

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_test_books import para  # noqa: E402


def silence_wav(seconds=6):
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000)
        w.writeframes(b"\0\0" * 8000 * seconds)
    return buf.getvalue()


def build(path, title, author, chapters=3, paras=12, readaloud=False):
    uid = str(uuid.uuid5(uuid.NAMESPACE_URL, title))
    t, a = escape(title), escape(author)
    with zipfile.ZipFile(path, "w") as z:
        z.writestr(zipfile.ZipInfo("mimetype"), "application/epub+zip", compress_type=zipfile.ZIP_STORED)
        z.writestr("META-INF/container.xml", """<?xml version="1.0"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
<rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>""")
        items, spine, nav, meta = [], [], [], []
        if readaloud:
            z.writestr("OEBPS/audio.wav", silence_wav(chapters * paras))
            items.append('<item id="audio" href="audio.wav" media-type="audio/wav"/>')
        clock = 0.0
        for c in range(1, chapters + 1):
            body = "\n".join(f'<p><span id="c{c}s{p}">{para(c * 100 + p, 40)}</span></p>' for p in range(paras))
            z.writestr(f"OEBPS/ch{c}.xhtml", f"""<?xml version="1.0" encoding="utf-8"?>
<html xmlns="http://www.w3.org/1999/xhtml"><head><title>Chapter {c}</title></head>
<body><h1>Chapter {c}</h1>
{body}
</body></html>""")
            overlay = ""
            if readaloud:
                pars = []
                for p in range(paras):
                    pars.append(f'<par id="p{c}_{p}"><text src="ch{c}.xhtml#c{c}s{p}"/>'
                                f'<audio src="audio.wav" clipBegin="{clock:.1f}s" clipEnd="{clock + 1:.1f}s"/></par>')
                    clock += 1
                z.writestr(f"OEBPS/ch{c}.smil", f"""<?xml version="1.0" encoding="utf-8"?>
<smil xmlns="http://www.w3.org/ns/SMIL" xmlns:epub="http://www.idpf.org/2007/ops" version="3.0">
<body><seq id="s{c}" epub:textref="ch{c}.xhtml">{''.join(pars)}</seq></body></smil>""")
                items.append(f'<item id="mo{c}" href="ch{c}.smil" media-type="application/smil+xml"/>')
                meta.append(f'<meta property="media:duration" refines="#mo{c}">0:00:{paras:02d}.000</meta>')
                overlay = f' media-overlay="mo{c}"'
            items.append(f'<item id="ch{c}" href="ch{c}.xhtml" media-type="application/xhtml+xml"{overlay}/>')
            spine.append(f'<itemref idref="ch{c}"/>')
            nav.append(f'<li><a href="ch{c}.xhtml">Chapter {c}</a></li>')
        if readaloud:
            meta.append(f'<meta property="media:duration">0:00:{int(clock):02d}.000</meta>')
            meta.append('<meta property="media:active-class">-epub-media-overlay-active</meta>')
        z.writestr("OEBPS/nav.xhtml", f"""<?xml version="1.0" encoding="utf-8"?>
<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops"><head><title>Contents</title></head>
<body><nav epub:type="toc"><ol>{''.join(nav)}</ol></nav></body></html>""")
        creator = f"<dc:creator>{a}</dc:creator>" if author else ""
        z.writestr("OEBPS/content.opf", f"""<?xml version="1.0" encoding="utf-8"?>
<package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="uid">
<metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
<dc:identifier id="uid">urn:uuid:{uid}</dc:identifier><dc:title>{t}</dc:title>{creator}
<dc:language>en</dc:language><meta property="dcterms:modified">2026-01-01T00:00:00Z</meta>{''.join(meta)}</metadata>
<manifest><item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>{''.join(items)}</manifest>
<spine>{''.join(spine)}</spine></package>""")


if __name__ == "__main__":
    out = sys.argv[1]
    def put(title, author, **kw):
        folder = os.path.join(out, f"{title} - {author or 'Unknown'}".replace("/", "-").replace(":", ""))
        os.makedirs(folder, exist_ok=True)
        build(os.path.join(folder, os.path.basename(folder) + ".epub"), title, author, **kw)
    for i in range(1, 56):
        put(f"Shelf Book {i:02d}", "Test Author")
    put("Café & Crème: L'été", "Zoë Ångström")
    put("Anonymous Notes", "")
    put("Lantern Song", "Iris Bell", readaloud=True)
