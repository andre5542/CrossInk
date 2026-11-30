"""Books with JPEG covers (distinct shapes) for the covers feature."""
import io, os, sys, zipfile, uuid
from PIL import Image, ImageDraw, ImageFont
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_test_books import para

def cover(title, n):
    img = Image.new("RGB", (600, 900), (240, 236, 228))
    d = ImageDraw.Draw(img)
    shapes = [lambda: d.ellipse((120, 160, 480, 520), fill=(20, 20, 20)),
              lambda: d.rectangle((100, 140, 500, 540), fill=(60, 60, 60)),
              lambda: d.polygon([(300, 120), (520, 560), (80, 560)], fill=(10, 10, 10)),
              lambda: [d.rectangle((60 + i * 100, 150, 110 + i * 100, 560), fill=(30, 30, 30)) for i in range(5)]]
    shapes[n % 4]()
    try:
        font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 64)
    except OSError:
        font = ImageFont.load_default()
    d.text((300, 700), title, fill=(0, 0, 0), font=font, anchor="mm")
    buf = io.BytesIO(); img.save(buf, "JPEG", quality=85); return buf.getvalue()

def build(path, title, author, n):
    uid = str(uuid.uuid5(uuid.NAMESPACE_URL, title))
    with zipfile.ZipFile(path, "w") as z:
        z.writestr(zipfile.ZipInfo("mimetype"), "application/epub+zip", compress_type=zipfile.ZIP_STORED)
        z.writestr("META-INF/container.xml", """<?xml version="1.0"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
<rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>""")
        z.writestr("OEBPS/cover.jpg", cover(title, n))
        body = "\n".join(f"<p>{para(n * 10 + p, 40)}</p>" for p in range(20))
        z.writestr("OEBPS/ch1.xhtml", f"""<?xml version="1.0" encoding="utf-8"?>
<html xmlns="http://www.w3.org/1999/xhtml"><head><title>One</title></head><body><h1>One</h1>{body}</body></html>""")
        z.writestr("OEBPS/nav.xhtml", """<?xml version="1.0" encoding="utf-8"?>
<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops"><head><title>Contents</title></head>
<body><nav epub:type="toc"><ol><li><a href="ch1.xhtml">One</a></li></ol></nav></body></html>""")
        z.writestr("OEBPS/content.opf", f"""<?xml version="1.0" encoding="utf-8"?>
<package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="uid">
<metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
<dc:identifier id="uid">urn:uuid:{uid}</dc:identifier><dc:title>{title}</dc:title><dc:creator>{author}</dc:creator>
<dc:language>en</dc:language><meta name="cover" content="cover"/><meta property="dcterms:modified">2026-01-01T00:00:00Z</meta></metadata>
<manifest><item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>
<item id="cover" href="cover.jpg" media-type="image/jpeg" properties="cover-image"/>
<item id="ch1" href="ch1.xhtml" media-type="application/xhtml+xml"/></manifest>
<spine><itemref idref="ch1"/></spine></package>""")

out = sys.argv[1]
for n, (t, a) in enumerate([("Moon Garden", "Lena Park"), ("Iron Bay", "Tom Reyes"), ("Peak", "Ana Silva"),
                            ("Rails", "Omar Haddad"), ("Night Owls", "Ivy Chen"), ("Stone Arch", "Paul Weiss"),
                            ("Arrowhead", "June Ito"), ("Fences", "Kai Moreau")]):
    folder = os.path.join(out, f"{t} - {a}"); os.makedirs(folder, exist_ok=True)
    build(os.path.join(folder, f"{t} - {a}.epub"), t, a, n)
print("ok")
