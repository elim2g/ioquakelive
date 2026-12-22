"""
Minimal image I/O for rendercompare.

Images are (width, height, rgb) with rgb a bytes object of width*height*3,
rows top to bottom. TGA (uncompressed and RLE, as written by the
`screenshot` command) and PNG are read and written with the standard
library only. JPEG (`screenshotJPEG`) needs Pillow, which is imported only
when a JPEG is actually read. Alpha is dropped, not composited.
"""
import struct
import zlib


class ImageError(Exception):
    pass


MAX_SIDE = 16384


def _check_size(width, height):
    if not (0 < width <= MAX_SIDE and 0 < height <= MAX_SIDE):
        raise ImageError("unsupported image size %dx%d" % (width, height))


# --- TGA ---

def read_tga(data):
    if len(data) < 18:
        raise ImageError("truncated TGA header")
    (id_len, cmap_type, img_type, _cm_first, cm_len, cm_size,
     _x, _y, width, height, bpp, desc) = struct.unpack("<BBBHHBHHHHBB", data[:18])
    if img_type not in (2, 3, 10, 11):
        raise ImageError("unsupported TGA type %d (colour-mapped?)" % img_type)
    if (img_type in (2, 10) and bpp not in (24, 32)) or (img_type in (3, 11) and bpp != 8):
        raise ImageError("unsupported TGA depth %d for type %d" % (bpp, img_type))
    if desc & 0xc0:
        raise ImageError("interleaved TGA not supported")
    _check_size(width, height)
    px = bpp // 8
    # A true-colour image may still carry an (unused) colour map: skip it.
    pos = 18 + id_len + (cm_len * ((cm_size + 7) // 8) if cmap_type else 0)
    count = width * height
    if img_type in (2, 3):
        raw = data[pos:pos + count * px]
        if len(raw) != count * px:
            raise ImageError("truncated TGA pixel data")
    else:
        out = bytearray()
        need = count * px
        while len(out) < need:
            if pos >= len(data):
                raise ImageError("truncated TGA RLE data")
            head = data[pos]
            pos += 1
            n = (head & 0x7f) + 1
            if head & 0x80:
                out += data[pos:pos + px] * n
                pos += px
            else:
                out += data[pos:pos + n * px]
                pos += n * px
        raw = bytes(out[:need])

    if px == 1:
        rgb = bytes(b for b in raw for _ in range(3))
    else:
        rgb = bytearray(count * 3)
        rgb[0::3] = raw[2::px]
        rgb[1::3] = raw[1::px]
        rgb[2::3] = raw[0::px]
        rgb = bytes(rgb)

    if not desc & 0x20:  # origin bottom-left: flip to top-down
        stride = width * 3
        rgb = b"".join(rgb[y * stride:(y + 1) * stride] for y in range(height - 1, -1, -1))
    if desc & 0x10:  # origin right: mirror
        rgb = _mirror(width, height, rgb)
    return width, height, rgb


def _mirror(width, height, rgb):
    stride = width * 3
    rows = []
    for y in range(height):
        row = rgb[y * stride:(y + 1) * stride]
        rows.append(b"".join(row[x * 3:x * 3 + 3] for x in range(width - 1, -1, -1)))
    return b"".join(rows)


# --- PNG ---

def _chunk(tag, payload):
    return (struct.pack(">I", len(payload)) + tag + payload
            + struct.pack(">I", zlib.crc32(tag + payload) & 0xffffffff))


def write_png(path, width, height, rgb):
    stride = width * 3
    raw = b"".join(b"\x00" + rgb[y * stride:(y + 1) * stride] for y in range(height))
    png = (b"\x89PNG\r\n\x1a\n"
           + _chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
           + _chunk(b"IDAT", zlib.compress(raw, 6))
           + _chunk(b"IEND", b""))
    with open(path, "wb") as f:
        f.write(png)


def _paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def read_png(data):
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ImageError("not a PNG")
    pos = 8
    idat = []
    width = height = depth = ctype = interlace = None
    ended = False
    while pos < len(data):
        if len(data) < pos + 8:
            raise ImageError("truncated PNG")
        length, tag = struct.unpack(">I4s", data[pos:pos + 8])
        payload = data[pos + 8:pos + 8 + length]
        if len(data) < pos + 12 + length:
            raise ImageError("truncated PNG")
        pos += 12 + length
        if tag == b"IHDR":
            width, height, depth, ctype, _c, _f, interlace = struct.unpack(">IIBBBBB", payload)
        elif tag == b"IDAT":
            idat.append(payload)
        elif tag == b"IEND":
            ended = True
            break
    if not ended or width is None:
        raise ImageError("truncated PNG")
    if depth != 8 or interlace or ctype not in (0, 2, 4, 6):
        raise ImageError("unsupported PNG (need 8-bit, non-interlaced, gray/RGB/RGBA)")
    _check_size(width, height)
    px = {0: 1, 2: 3, 4: 2, 6: 4}[ctype]
    stride = width * px
    inflate = zlib.decompressobj()
    raw = inflate.decompress(b"".join(idat), height * (stride + 1) + 1)
    if len(raw) != height * (stride + 1) or not inflate.eof:
        raise ImageError("PNG pixel data has the wrong length")
    prev = bytearray(stride)
    rows = []
    for y in range(height):
        base = y * (stride + 1)
        ftype = raw[base]
        line = bytearray(raw[base + 1:base + 1 + stride])
        if ftype == 1:
            for i in range(px, stride):
                line[i] = (line[i] + line[i - px]) & 0xff
        elif ftype == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xff
        elif ftype == 3:
            for i in range(stride):
                left = line[i - px] if i >= px else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 0xff
        elif ftype == 4:
            for i in range(stride):
                left = line[i - px] if i >= px else 0
                upleft = prev[i - px] if i >= px else 0
                line[i] = (line[i] + _paeth(left, prev[i], upleft)) & 0xff
        elif ftype != 0:
            raise ImageError("bad PNG filter %d" % ftype)
        rows.append(bytes(line))
        prev = line
    raw = b"".join(rows)
    if px == 3:
        return width, height, raw
    rgb = bytearray(width * height * 3)
    if px in (1, 2):
        g = raw[0::px]
        rgb[0::3] = g
        rgb[1::3] = g
        rgb[2::3] = g
    else:
        rgb[0::3] = raw[0::4]
        rgb[1::3] = raw[1::4]
        rgb[2::3] = raw[2::4]
    return width, height, bytes(rgb)


# --- JPEG (Pillow) ---

def read_jpeg(path):
    try:
        from PIL import Image
    except ImportError:
        raise ImageError("reading JPEG needs Pillow (pip install Pillow)")
    with Image.open(path) as im:
        _check_size(im.width, im.height)
        im = im.convert("RGB")
        return im.width, im.height, im.tobytes()


def read_image(path):
    """(width, height, rgb) of an image file. Raises ImageError for anything it cannot read."""
    try:
        with open(path, "rb") as f:
            data = f.read()
        if data[:8] == b"\x89PNG\r\n\x1a\n":
            return read_png(data)
        if data[:3] == b"\xff\xd8\xff":
            return read_jpeg(path)
        if path.lower().endswith(".tga"):
            return read_tga(data)
    except ImageError:
        raise
    except Exception as e:  # malformed files fail in zlib, struct, Pillow, ...
        raise ImageError("%s: %s" % (type(e).__name__, e))
    raise ImageError("unrecognised image format")


IMAGE_EXTS = (".tga", ".png", ".jpg", ".jpeg")
