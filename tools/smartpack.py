"""Packs the Tamagotchi Smart's 16 MB ROM for the chip's "smartrom" partition, where it would not fit as it is.

Every 4 KB page is compressed on its own, so that the board's page cache can unpack just the page it needs
(firmware/smart/src/app/romcache.cpp reads this layout):

    0                   header: "SPK1", page count, table offset, save area offset (little-endian 32-bit)
    PAGE                table: for each page its offset and length. Length 0: erased; PAGE: stored as it is; else raw deflate
    PAGE + table        the page data
    save area offset    left erased: a sector of map entries (which page each slot holds), then the slots themselves
"""
import struct
import zlib

PAGE = 4096
PAGE_COUNT = 4096
HEADER = struct.Struct("<4sIII")
ENTRY = struct.Struct("<II")


def deflate(page):
    c = zlib.compressobj(9, zlib.DEFLATED, -15)
    return c.compress(page) + c.flush()


def build_pack(rom):
    """The pack as bytes, up to the start of the save area (which must stay erased)."""
    if len(rom) > PAGE * PAGE_COUNT:
        raise ValueError("a Smart ROM is at most 16 MB, this is %d bytes" % len(rom))
    table_offset = PAGE
    offset = table_offset + PAGE_COUNT * ENTRY.size
    entries, blobs = [], []
    erased = b"\xff" * PAGE
    for i in range(PAGE_COUNT):
        page = rom[i * PAGE:(i + 1) * PAGE].ljust(PAGE, b"\xff")
        if page == erased:
            entries.append(ENTRY.pack(0, 0))
            continue
        blob = deflate(page)
        if len(blob) >= PAGE:
            blob = page
        entries.append(ENTRY.pack(offset, len(blob)))
        blobs.append(blob)
        offset += len(blob)
    save_offset = (offset + PAGE - 1) & ~(PAGE - 1)
    head = HEADER.pack(b"SPK1", PAGE_COUNT, table_offset, save_offset).ljust(PAGE, b"\xff")
    return (head + b"".join(entries) + b"".join(blobs)).ljust(save_offset, b"\xff")


def unpack_page(pack, i):
    """One page back out of a pack: what the board does, for checking a pack on the PC."""
    _, _, table_offset, _ = HEADER.unpack_from(pack, 0)
    offset, length = ENTRY.unpack_from(pack, table_offset + i * ENTRY.size)
    if length == 0:
        return b"\xff" * PAGE
    blob = pack[offset:offset + length]
    return blob if length == PAGE else zlib.decompress(blob, -15)
