#!/usr/bin/env python3
"""Generates every file in testdata/samples from scratch.

All content is synthetic, so the samples can be distributed freely with the
project. The generated files are committed: re-running this script with other
library versions may produce different (equally valid) files, which would also
require new vectors (see tools/make_vectors.py). Needs Pillow.
"""
import base64, gzip, io, math, random, struct, zipfile, zlib
from pathlib import Path
from PIL import Image, ImageDraw

OUT = Path(__file__).parent / "samples"
OUT.mkdir(exist_ok=True)
R = random.Random(20260101)

def save(name, data):
    (OUT / name).write_bytes(data)
    print(f"{name:20} {len(data):8}")
    return data

WORDS = """the of and a to in is you that it he was for on are as with his they be at one have this from
or had by hot but some what there we can out other were all your when up use word how said an each she which do
their time if will way about many then them would write like so these her long make thing see him two has look
more day could go come did my sound no most number who over know water than call first people may down side been
now find any new work part take get place made live where after back little only round man year came show every
good me give our under name very through just form much great think say help low line before turn cause same mean
differ move right boy old too does tell sentence set three want air well also play small end put home read hand
port large spell add even land here must big high such follow act why ask men change went light kind off need
house picture try us again animal point mother world near build self earth father""".split()
TR = "bir ve bu da için çok ne gibi daha ama sonra kadar her şey zaman gün iyi yeni büyük küçük güzel ağaç göğüs ışık çocuk şehir öğretmen yağmur düğün kış yaz".split()

def prose(n, words=WORDS):
    out, weights = [], [1 / (i + 3) for i in range(len(words))]
    size = 0
    while size < n:
        s = " ".join(R.choices(words, weights, k=R.randint(5, 16)))
        s = s[0].upper() + s[1:] + R.choice([". ", ". ", "? ", ".\n", ",\n"])
        out.append(s)
        size += len(s.encode())
    return "".join(out).encode()[:n]

def photo(w, h):
    """Smooth shapes, gradients and a little noise: behaves like a photograph."""
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            v = 120 + 60 * math.sin(x / 17) * math.cos(y / 23) + 40 * math.sin((x + 2 * y) / 41)
            d = ((x - w * 0.6) ** 2 + (y - h * 0.4) ** 2) ** 0.5
            b = 90 if d < h * 0.25 else 0
            n = R.gauss(0, 3)
            px[x, y] = tuple(max(0, min(255, int(c + n))) for c in (v + b, v * 0.8 + 30, 200 - v * 0.6 + b / 2))
    return im

def img(im, fmt, **k):
    b = io.BytesIO()
    im.save(b, fmt, **k)
    return b.getvalue()

save("empty.bin", b"")
save("one.bin", b"S")
save("tiny.txt", b"hello hello hello, hello!\n")
text = save("english.txt", prose(60000))
save("turkish.txt", prose(30000, TR))
save("random.bin", R.randbytes(40000))
save("zeros.bin", bytes(70000))

rows = ["id,date,city,amount,status"]
for i in range(1400):
    rows.append(f"{10000 + i},2026-{i % 12 + 1:02}-{i % 28 + 1:02},{R.choice(['Ankara', 'Berlin', 'Tokyo', 'Lima', 'Oslo'])},{R.uniform(1, 999):.2f},{R.choice(['open', 'paid', 'late'])}")
save("table.csv", "\n".join(rows).encode())
save("records.bin", b"".join(struct.pack("<IhhfB3s", i * 3, int(900 * math.sin(i / 9)), R.randint(-5, 5), i * 0.25, i % 7, b"\0\1\0") for i in range(3000)))

t = [int(9000 * math.sin(i * 0.031) + 5000 * math.sin(i * 0.107 + 1) + R.gauss(0, 60)) for i in range(24000)]
mono = struct.pack(f"<{len(t)}h", *t)
def wav(data, ch, bits, rate=44100):
    al = ch * bits // 8
    return b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, ch, rate, rate * al, al, bits) + b"data" + struct.pack("<I", len(data)) + data
save("mono16.wav", wav(mono, 1, 16))
save("stereo16.wav", wav(b"".join(struct.pack("<hh", a, int(a * 0.7 + R.gauss(0, 40))) for a in t[:16000]), 2, 16))
save("stereo24.wav", wav(b"".join(struct.pack("<i", a * 200 + R.randint(-300, 300))[:3] + struct.pack("<i", a * 150 + R.randint(-300, 300))[:3] for a in t[:12000]), 2, 24))
scan = bytearray()
for y in range(150):
    for x in range(200):
        scan += struct.pack("<H", int(2000 + 900 * math.sin(x / 15) * math.cos(y / 11) + R.gauss(0, 6)))
save("image16.raw", bytes(scan))

P = photo(160, 120)
save("photo.bmp", img(P, "BMP"))
png = save("photo.png", img(P, "PNG"))
save("photo_rgba.png", img(P.convert("RGBA"), "PNG", compress_level=9))
save("photo.ppm", img(P.crop((0, 0, 100, 80)), "PPM"))
save("photo.tif", img(P.crop((0, 0, 100, 80)), "TIFF"))
big = photo(320, 240)
jpg = save("photo.jpg", img(big, "JPEG", quality=88))
save("photo_prog.jpg", img(big, "JPEG", quality=75, progressive=True))
save("photo_gray.jpg", img(big.convert("L"), "JPEG", quality=92, restart_marker_blocks=7))
save("photo_444.jpg", img(P, "JPEG", quality=95, subsampling=0, optimize=True))

chart = Image.new("P", (240, 160), 0)
chart.putpalette([255, 255, 255, 30, 60, 160, 200, 40, 40, 40, 160, 70, 0, 0, 0] + [0] * 753)
d = ImageDraw.Draw(chart)
for i in range(12):
    d.rectangle((12 + i * 18, 150 - R.randint(20, 130), 24 + i * 18, 150), fill=i % 3 + 1)
d.line((5, 150, 235, 150), fill=4)
gif = save("chart.gif", img(chart, "GIF"))
save("chart.png", img(chart, "PNG", optimize=True))

xml = "<?xml version='1.0'?>\n<sheet>" + "".join(f'<row r="{i}"><c r="A{i}" t="n"><v>{R.randint(1, 9999)}</v></c><c r="B{i}" t="s"><v>{i % 40}</v></c></row>' for i in range(700)) + "</sheet>"
z = io.BytesIO()
with zipfile.ZipFile(z, "w") as f:
    for name, data, method, level in (("xl/sheet1.xml", xml.encode(), zipfile.ZIP_DEFLATED, 6), ("docs/readme.txt", text[:9000], zipfile.ZIP_DEFLATED, 1),
                                      ("media/photo.jpg", jpg, zipfile.ZIP_STORED, None), ("media/again.png", png, zipfile.ZIP_DEFLATED, 9)):
        i = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0))
        i.compress_type = method
        f.writestr(i, data, compresslevel=level)
save("office.zip", z.getvalue())
save("text.txt.gz", gzip.compress(text[:30000], 6, mtime=0))

def pdf():
    objs, out = [], io.BytesIO()
    page = "BT /F1 11 Tf 50 780 Td 14 TL\n" + "".join(f"({l[:80]}) Tj T*\n" for l in text[:7000].decode().replace("(", "").replace(")", "").split("\n")) + "ET\n"
    page += "".join(f"{R.randint(50, 500)} {R.randint(50, 700)} m {R.randint(50, 500)} {R.randint(50, 700)} l S\n" for _ in range(300))
    raw = P.tobytes()
    def stream(d, head):
        c = zlib.compress(d, 6)
        return b"<< " + head + b" /Filter /FlateDecode /Length " + str(len(c)).encode() + b" >>\nstream\n" + c + b"\nendstream"
    objs = [b"<< /Type /Catalog /Pages 2 0 R >>", b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents 4 0 R /Resources << /XObject << /I 5 0 R >> /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> >> >>",
            stream(page.encode(), b""), stream(raw, b"/Type /XObject /Subtype /Image /Width 160 /Height 120 /ColorSpace /DeviceRGB /BitsPerComponent 8")]
    out.write(b"%PDF-1.5\n")
    pos = []
    for i, o in enumerate(objs):
        pos.append(out.tell())
        out.write(f"{i + 1} 0 obj\n".encode() + o + b"\nendobj\n")
    x = out.tell()
    out.write(f"xref\n0 {len(objs) + 1}\n0000000000 65535 f \n".encode() + b"".join(f"{p:010} 00000 n \n".encode() for p in pos))
    out.write(f"trailer << /Size {len(objs) + 1} /Root 1 0 R >>\nstartxref\n{x}\n%%EOF\n".encode())
    return out.getvalue()
save("document.pdf", pdf())

b64 = base64.b64encode(jpg[:15000]).decode()
mail = "From: a@example.com\r\nTo: b@example.com\r\nSubject: photo\r\nMIME-Version: 1.0\r\nContent-Transfer-Encoding: base64\r\n\r\n" + "\r\n".join(b64[i:i + 76] for i in range(0, len(b64), 76)) + "\r\n--end--\r\n"
save("mail.eml", mail.encode())
save("page.html", (f"<html><body><p>{text[:3000].decode()}</p><img src=\"data:image/gif;base64,{base64.b64encode(gif).decode()}\"></body></html>").encode())

def pe():
    """A minimal PE image whose code section is full of calls to a few functions."""
    code = bytearray()
    targets = [R.randrange(0, 40000) for _ in range(40)]
    while len(code) < 40000:
        code += R.choice([b"\x55\x48\x89\xe5", b"\x48\x8b\x45\xf8", b"\x89\xc7", b"\x83\xec\x10", b"\xc3\x90\x90", b"\x48\x8d\x3d" + struct.pack("<i", R.randint(100, 9000))])
        code += b"\xe8" + struct.pack("<i", R.choice(targets) - (len(code) + 5))
    code = bytes(code[:40000 // 512 * 512])
    dos = b"MZ" + bytes(58) + struct.pack("<I", 64)
    head = b"PE\0\0" + struct.pack("<HHIIIHH", 0x8664, 1, 0, 0, 0, 240, 0x22) + bytes(240)
    sec = b".text\0\0\0" + struct.pack("<IIIIIIHHI", len(code), 4096, len(code), 512, 0, 0, 0, 0, 0x60000020)
    return (dos + head + sec).ljust(512, b"\0") + code + text[:5000]
save("program.exe", pe())

# long repeats, far apart, with other data in between; several segments of every kind
noise = R.randbytes(9000)
save("mixed.bin", noise + text[:20000] + noise + mono[:40000] + jpg + R.randbytes(35000) + noise + text[5000:15000] + png + bytes(5000))

# regression tests: inputs that once broke something
def damaged_zlib(wbits):
    """A zlib stream with a small window and a wrong checksum: only the bare deflate data can be used."""
    c = zlib.compressobj(6, zlib.DEFLATED, wbits)
    d = c.compress(text) + c.flush()
    return b"stream" + d[:-1] + bytes([d[-1] ^ 1]) + b"end"
save("odd_zlib.bin", damaged_zlib(9) + damaged_zlib(12))

def extreme_jpeg():
    """Valid, but nothing like a photograph: huge coefficients that defeat the prediction."""
    lengths = [0, 0, 0, 16] + [0] * 12                      # sixteen 4-bit DC codes (one is unused: all ones)
    dc = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14]
    lengths[3] = 15
    ac = [0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0xF0, 0x11, 0x1A, 0x21]
    bits = []
    put = lambda v, n: bits.extend((v >> (n - 1 - i)) & 1 for i in range(n))
    def amp(v):
        n = abs(v).bit_length()
        return n, (v if v >= 0 else v + (1 << n) - 1)
    pred = 0
    for b in range(64):
        want = R.choice([-1023, 1023, 0, 511])
        n, v = amp(want - pred)
        pred = want
        put(dc.index(n), 4); put(v, n)
        for _ in range(63):
            n, v = amp(R.choice([-1023, 1023]))
            put(ac.index(n), 4); put(v, n)
    while len(bits) % 8:
        bits.append(1)
    data = bytes(int("".join(map(str, bits[i:i + 8])), 2) for i in range(0, len(bits), 8)).replace(b"\xff", b"\xff\0")
    seg = lambda m, d: b"\xff" + bytes([m]) + struct.pack(">H", len(d) + 2) + d
    return (b"\xff\xd8" + seg(0xDB, b"\0" + bytes([1] + [255] * 63)) + seg(0xC0, struct.pack(">BHHBBBB", 8, 64, 64, 1, 1, 0x11, 0)) +
            seg(0xC4, b"\x00" + bytes(lengths) + bytes(dc)) + seg(0xC4, b"\x10" + bytes(lengths) + bytes(ac)) +
            seg(0xDA, bytes([1, 1, 0, 0, 63, 0])) + data + b"\xff\xd9")
save("extreme.jpg", extreme_jpeg())

# small files whose content needs several megabytes: the memory figure in the header must be right
def memory_gz():
    w, h = 1300, 900
    ramp = bytes(y // 5 & 255 for y in range(h) for _ in range(w))
    png = io.BytesIO()
    Image.frombytes("L", (w, h), ramp).save(png, "PNG")
    return gzip.compress(prose(20000) + bytes(1300000) + png.getvalue(), 9, mtime=0)
save("memory.gz", memory_gz())
def memory_jpeg():
    im = io.BytesIO()
    Image.linear_gradient("L").resize((1400, 1200)).save(im, "JPEG", quality=60)
    return im.getvalue()
save("memory.jpg", memory_jpeg())

def machine_code(blocks, wide):
    """Pseudo x86 code with every kind of address the machine code layer knows, and a few it must leave alone."""
    code, size = bytearray(), blocks * 4096
    calls = [R.randrange(0, 1 << 20) for _ in range(60)]
    data = [R.randrange(1 << 20, 1 << 21) for _ in range(90)]
    rel = lambda target, skip: struct.pack("<i", target - (len(code) + skip))
    while len(code) < size:
        k = R.randrange(12)
        if k < 4: code += b"\xe8" + rel(R.choice(calls), 5)
        elif k == 4: code += b"\xe9" + rel(R.choice(calls), 5)
        elif k == 5: code += bytes([0x0F, R.randrange(0x80, 0x90)]) + rel(len(code) + R.randrange(-900, 900), 6)
        elif k == 6: code += R.choice([b"\xe8\0\0\0\0", b"\xe8\xfc\xff\xff\xff", b"\xe8" + R.randbytes(4)])  # left to the linker; not a call
        elif wide and k < 9: code += R.choice([b"\x48\x8b", b"\x48\x8d", b"\x4c\x89", b"\x48\x83", b"\xff"]) + bytes([5 + 8 * R.randrange(8)]) + rel(R.choice(data), 7)
        elif wide and k == 9: code += bytes([0x0F, R.choice([0x10, 0x28, 0xB6, 0xAF, 0x05])]) + bytes([5 + 8 * R.randrange(8)]) + rel(R.choice(data), 7)
        else: code += R.choice([b"\x55\x48\x89\xe5", b"\x48\x8b\x45\xf8", b"\x48\x89\xc7", b"\xc3\x90"] if wide else [b"\x55\x89\xe5", b"\x8b\x45\xf8", b"\x83\xec\x10", b"\xc3\x90"])
    return bytes(code[:size])
# code in 32 and 64 bits, data in between, and an end in the middle of a block
save("machine.bin", text[:4096] + machine_code(5, False) + text[4096:16384] + machine_code(6, True) + machine_code(1, True)[:2500])

def arm64():
    """An ELF program for ARM64. Its code section goes on beyond the end of the data, as in a frame that cuts a program."""
    code = bytearray()
    targets = [R.randrange(0, 12000) for _ in range(40)]
    while len(code) < 48000:
        code += struct.pack("<I", R.choice([0xD503201F, 0xA9BF7BFD, 0x910003FD, 0xF9400000 | R.randrange(1 << 10), 0xAA0003E8 | R.randrange(32) << 16]))
        code += struct.pack("<I", R.choice([0xD2800000, 0xF9400000, 0xD65F03C0]))  # after ...E8: like a short x86 call
        code += struct.pack("<I", 0x94000000 | (R.choice(targets) - len(code) // 4) & 0x3FFFFFF)
    head = b"\x7fELF\2\1\1" + bytes(9) + struct.pack("<HHIQQQIHHHHHH", 2, 183, 1, 0x400200, 64, 0, 0, 64, 56, 1, 0, 0, 0)
    return (head + struct.pack("<IIQQQQQQ", 1, 5, 512, 0x400200, 0x400200, 90000, 90000, 65536)).ljust(512, b"\0") + bytes(code)
save("arm64.elf", arm64())

def tables():
    """Tables of growing 16-bit numbers in pairs. They look like sound, but parts of them repeat."""
    def ranges(count):
        out, v = [], R.randrange(3000)
        for _ in range(count):
            a = v + R.randrange(1, 60)
            v = a + R.choice([0, 0, 1, 2, 5, 9, 25, 80])
            out += [a & 0x7FFF, v & 0x7FFF]
        return struct.pack(f"<{len(out)}H", *out)
    parts = [ranges(R.randrange(150, 500)) for _ in range(40)]
    return b"".join(R.choice(parts) for _ in range(150))
save("tables.bin", tables())

def copies_gz():
    """1.4 MB made of a few pieces in random order, each a little different: copies of a few hundred bytes."""
    pieces = [bytearray(R.randrange(256) if R.random() < 0.3 else R.randrange(8) for _ in range(R.randrange(300, 1500))) for _ in range(9)]
    out = bytearray()
    while len(out) < 1400000:
        p = bytearray(R.choice(pieces))
        p[R.randrange(len(p))] ^= 1 + R.randrange(255)
        out += p
    return gzip.compress(bytes(out), 9, mtime=0)
save("copies.gz", copies_gz())

def instructions(size, wide):
    """x86 code from all over the opcode map, with enough calls to be recognised."""
    code = bytearray()
    targets = [R.randrange(0, 1 << 20) for _ in range(50)]
    def modrm(reg):
        mod, rm = R.randrange(4), R.randrange(8)
        out = bytes([mod << 6 | reg << 3 | rm])
        if mod != 3 and rm == 4:
            out += bytes([R.randrange(256)])
            if mod == 0 and out[1] & 7 == 5: return out + R.randbytes(4)
        if mod == 0 and rm == 5: return out + struct.pack("<i", R.choice(targets) - len(code))
        return out + R.randbytes([0, 1, 4, 0][mod])
    while len(code) < size:
        k = R.randrange(16)
        if k < 4: code += b"\xe8" + struct.pack("<i", R.choice(targets) - (len(code) + 5))
        elif k == 4: code += R.choice([b"\x66", b"\xf2", b"\xf3", b"\xf0", b"\x64"])
        elif k == 5 and wide: code += bytes([R.randrange(0x40, 0x50), R.randrange(0xB8, 0xC0)]) + R.randbytes(8)
        elif k < 8: code += bytes([0x0F, R.randrange(256)]) + modrm(R.randrange(8))
        elif k == 8: code += bytes([0x0F, R.choice([0x38, 0x3A]), R.randrange(256)]) + modrm(R.randrange(8)) + R.randbytes(1)
        elif k == 9: code += R.choice([b"\xc5" + R.randbytes(2), b"\xc4" + R.randbytes(3)]) + modrm(R.randrange(8))
        elif k == 10: code += bytes([R.choice([0xF6, 0xF7, 0x80, 0x81, 0x83, 0xC6, 0xC7, 0x69, 0x6B])]) + modrm(R.randrange(8)) + R.randbytes(R.choice([1, 4]))
        else: code += (bytes([0x48 | R.randrange(8)]) if wide else b"") + bytes([R.choice([0x89, 0x8B, 0x8D, 0x01, 0x3B, 0x85])]) + modrm(R.randrange(8))
    return bytes(code[:size])
save("opcodes.bin", instructions(49152, False) + text[:16384] + instructions(49152, True))

def arm64_code(size, page):
    """ARM64 code as compilers and linkers leave it, and as they do not. page: offset of its start in a page."""
    code = bytearray()
    calls, data = [R.randrange(0, 1 << 18) for _ in range(60)], [R.randrange(0, 1 << 20) for _ in range(60)]
    put = lambda *w: code.extend(struct.pack(f"<{len(w)}I", *(x & 0xFFFFFFFF for x in w)))
    adrp = lambda r, pages: 0x90000000 | (pages & 3) << 29 | (pages >> 2 & 0x7FFFF) << 5 | r
    def use(r, offset):
        s = R.choice([x for x in range(5) if offset % (1 << x) == 0])
        kind = {0: 0x91000000, 1: 0x79400000, 2: 0xB9400000, 3: 0xF9400000, 4: 0x3DC00000}[s]
        return kind | (offset >> s) << 10 | r << 5 | R.randrange(32)
    while len(code) < size:
        pc, k, r = len(code), R.randrange(20), R.randrange(31)
        if k < 4: put(0x94000000 | (R.choice(calls) - pc // 4) & 0x3FFFFFF)
        elif k == 4: put(0x14000000 | R.choice([R.randrange(-300, 300), R.choice(calls) - pc // 4, 0]) & 0x3FFFFFF)
        elif k < 10:
            target = R.choice(data) & ~7
            word = adrp(r, (target >> 12) - ((pc + page) >> 12))
            between = [0xAA0003E0 | R.randrange(1 << 5) << 16 | 19] * R.choice([0, 0, 0, 1, 2, 9])
            if k == 9: between += [adrp(r, R.randrange(1, 9))]  # the register is overwritten
            put(word, *between, use(r, target & 4095))
        elif k == 10: put(0x94000000, adrp(r, 0), use(r, 0))  # left to the linker
        elif k == 11: put(adrp(r, R.choice([-(1 << 20), (1 << 20) - 1, 5])), 0xF9400000 | 4095 << 10 | r << 5)  # far away; an offset beyond the page
        else: put(R.choice([0xD503201F, 0xA9BF7BFD, 0x910003FD, 0xD65F03C0, 0xF9400000 | R.randrange(1 << 10), 0x54000000 | R.randrange(1 << 8), 0xB4000000 | R.randrange(1 << 9)]))
    return bytes(code[:size])
# instructions that start at every position modulo 4, pages that start anywhere, data in between, an odd end
save("arm64.bin", arm64_code(61440, 0) + text[:8192] + text[:1] + arm64_code(40960, 2976) + text[8193:16384] + arm64_code(12291, 1024) + noise[:3])

def floats():
    """Small floating point numbers, whose first byte is a usual ARM64 opcode, with as many signs of code as are just not enough."""
    words = [struct.unpack("<I", struct.pack("<f", R.uniform(0.0325, 0.12)))[0] if R.random() < 0.997 else 0x90000000 | R.randrange(1 << 24) for _ in range(10240)]
    for block in range(10):
        for k in R.sample(range(1023), 3): words[block * 1024 + k] = 0xD65F03C0
    return struct.pack("<10240I", *words)
save("floats.bin", floats())

# not part of the vectors: expands enormously, twice. The encoder must stay within the decoder's limits.
extra = OUT.parent / "extra"
extra.mkdir(exist_ok=True)
half = bytes(50 << 20)
bomb = gzip.compress(half + gzip.compress(half, 9, mtime=0), 9, mtime=0)
(extra / "nested.gz").write_bytes(bomb)
