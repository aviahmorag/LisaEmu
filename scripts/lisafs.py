#!/usr/bin/env python3
"""List, extract, and replace files in an Apple Lisa ProFile disk image.

Usage:
  lisafs.py ls <image>
  lisafs.py extract <image> <name-or-fileid> <out-path>
  lisafs.py replace <image> <name-or-fileid> <new-contents> <out-image> [min-pages]
  lisafs.py delete <image> <name-or-fileid> <out-image>
  lisafs.py cdd <system.cdd-file>
  lisafs.py usage <image> <block-trace>
  lisafs.py bootwrite <image> <system.bt_* object file> <out-image>

`bootwrite` installs a boot loader into the boot blocks the way the OS's
write-boot-tracks call does (PWBT in SOURCE-FSINIT1.TEXT); like `replace` it
writes a modified copy.

`usage` reads a LISA_DISKTRACE file (one block number per line) and prints,
per file, how many of its data pages a boot read.

`replace` never touches <image>: it writes a modified copy to <out-image>.
[min-pages] forces an allocation of at least that many pages.

The image is a headerless dump of 532-byte blocks: a 20-byte tag followed by
512 data bytes. Only B-tree volumes (fsversion >= 16) are supported.
"""
import os
import struct
import sys
from typing import NamedTuple

TAG_SIZE = 20
DATA_SIZE = 512
BLOCK_SIZE = TAG_SIZE + DATA_SIZE

TAG_MDDF = 0x0001
TAG_SLIST = 0x0003
NO_LINK = 0xFFFFFF

# pagelabel.dataused: the ProFile driver sets bit 15 when the tag carries a
# checksum byte (SOURCE-PROFILEASM.TEXT, S7 / C_SUM); the low bits count the
# data bytes in use.
TAG_HAS_CHECKSUM = 0x8000
TAG_CHECKSUM_OFFSET = 11
SMALLMAP_HEADER = 8
MAPENTRY_SIZE = 6

BTREE_FSVERSION = 16
NODE_PAGES = 4
NODE_SIZE = NODE_PAGES * DATA_SIZE
NODE_DESC_SIZE = 12
FILE_ENTRY = 3
SENTRY_SIZE = 14
MAX_ENAME = 32
MDDF_SCAN_BLOCKS = 100

# source-LDPROF.TEXT `intertabl`: the low 4 bits of a ProFile block number are
# remapped in software, so a raw platter dump is not in logical order.
INTERLEAVE = [0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11]
DEINTERLEAVE = [INTERLEAVE.index(i) for i in range(16)]

# Boot blocks (PWBT, SOURCE-FSINIT1.TEXT; equates in source-LDEQU.TEXT).
TAG_BOOT_BLOCK = 0xAAAA
TAG_BOOT_CODE = 0xBBBB
BOOT_ID_OFFSET = 4          # .word boot_id after the 4-byte jmp
BOOT_INFO_OFFSET = 8        # globalsize, codesize, pc_offset, fs_block0 (words)
BOOT_ID = 0xAAAA
OBJ_VERSION_CTRL = 0x99
OBJ_EXECUTABLE = 0x98
OBJ_CODE_BLOCK = 0x85
CODE_BLOCK_HEADER = 8

CDD_VERSION = 5
DEVTYPES = ["diskdev", "pascalbd", "seqdev", "bitbkt", "non_io", "spar1", "spar2", "spar3"]


class LisaFSError(Exception):
    pass


class Tag(NamedTuple):
    version: int
    volume: int
    fileid: int      # signed: a file's hint page carries -sfile
    dataused: int
    abspage: int
    checksum: int
    relpage: int
    fwdlink: int
    bkwdlink: int


class FileEntry(NamedTuple):
    fileid: int
    name: str
    size: int        # logical size in bytes
    blocks: int      # allocated data pages
    extents: tuple   # ((first_page, page_count), ...)


class CddEntry(NamedTuple):
    driver_id: int
    name: str
    active: int
    version: int
    bootable: bool
    preload: bool
    permanent: bool
    devicetype: str
    blockstructured: bool
    removable: bool
    ejectable: bool
    fs_start_block: int
    start_block: int
    attachments: tuple
    connectors: tuple


def parse_tag(raw: bytes) -> Tag:
    if len(raw) != TAG_SIZE:
        raise LisaFSError(f"tag must be {TAG_SIZE} bytes, got {len(raw)}")
    version, volume, fileid, dataused = struct.unpack(">HHhH", raw[:8])
    return Tag(
        version=version,
        volume=volume,
        fileid=fileid,
        dataused=dataused,
        abspage=int.from_bytes(raw[8:11], "big"),
        checksum=raw[11],
        relpage=int.from_bytes(raw[12:14], "big"),
        fwdlink=int.from_bytes(raw[14:17], "big"),
        bkwdlink=int.from_bytes(raw[17:20], "big"),
    )


def build_tag(version: int, volume: int, fileid: int, dataused: int, abspage: int,
              relpage: int, fwdlink: int, bkwdlink: int) -> bytes:
    """Pack a tag with a zero checksum byte; seal_block() fills it in."""
    return (struct.pack(">HHhH", version, volume, fileid, dataused)
            + abspage.to_bytes(3, "big") + b"\0" + struct.pack(">H", relpage)
            + fwdlink.to_bytes(3, "big") + bkwdlink.to_bytes(3, "big"))


def seal_block(block: bytes) -> bytes:
    """Set the tag checksum so the XOR of all 532 bytes is zero (C_SUM)."""
    if len(block) != BLOCK_SIZE:
        raise LisaFSError(f"block must be {BLOCK_SIZE} bytes, got {len(block)}")
    if not block[6] & (TAG_HAS_CHECKSUM >> 8):
        return bytes(block)
    out = bytearray(block)
    out[TAG_CHECKSUM_OFFSET] = 0
    checksum = 0
    for byte in out:
        checksum ^= byte
    out[TAG_CHECKSUM_OFFSET] = checksum
    return bytes(out)


def interleave(block: int) -> int:
    return (block & ~15) + INTERLEAVE[block & 15]


def deinterleave(block: int) -> int:
    return (block & ~15) + DEINTERLEAVE[block & 15]


class BootProgram(NamedTuple):
    code: bytes
    data_size: int   # bytes of global variables
    entry: int       # code offset of the main program


def parse_boot_object(obj: bytes) -> BootProgram:
    """Pull the one code segment out of an executable object file, as PWBT does."""
    def block(at: int):
        if at + 4 > len(obj):
            raise LisaFSError("object file: truncated block header")
        size = int.from_bytes(obj[at + 1:at + 4], "big")
        if size < 4 or at + size > len(obj):
            raise LisaFSError(f"object file: bad block size {size} at offset {at}")
        return obj[at], obj[at:at + size]

    at = 0
    kind, body = block(at)
    if kind == OBJ_VERSION_CTRL:
        at += len(body)
        kind, body = block(at)
    if kind != OBJ_EXECUTABLE:
        raise LisaFSError("object file is not executable (no Executable block)")
    if len(body) < 68:
        raise LisaFSError("object file: Executable block too short")
    data_size = struct.unpack(">i", body[12:16])[0]
    segments = struct.unpack(">h", body[44:46])[0]
    if segments != 1:
        raise LisaFSError(f"boot code must be one segment, the object file has {segments}")
    _addr, _packed, size_unpacked, mem_loc = struct.unpack(">iHHi", body[46:58])
    descriptors, jmp, abs_addr = struct.unpack(">hHi", body[58:66])
    if descriptors < 1 or jmp != 0x4EF9:
        raise LisaFSError("object file: no jump-table entry for the main program")
    while kind != OBJ_CODE_BLOCK:
        at += len(body)
        kind, body = block(at)
    if len(body) != size_unpacked:
        raise LisaFSError(
            f"object file: code block is {len(body)} bytes, the segment table says {size_unpacked}")
    code = body[CODE_BLOCK_HEADER:]
    entry = abs_addr - mem_loc - CODE_BLOCK_HEADER
    if not 0 <= entry < len(code):
        raise LisaFSError(f"object file: main entry {entry} is outside the {len(code)} bytes of code")
    if not 0 <= data_size <= 0x7FFF or len(code) > 0x7FFF:
        raise LisaFSError("object file: data or code size does not fit the boot block's 16-bit fields")
    return BootProgram(bytes(code), data_size, entry)


def _pstring(raw: bytes, max_len: int, what: str) -> str:
    length = raw[0]
    if length > max_len:
        raise LisaFSError(f"{what}: string length {length} exceeds {max_len}")
    return raw[1:1 + length].decode("mac_roman")


class Volume:
    def __init__(self, image: bytes):
        if len(image) == 0 or len(image) % BLOCK_SIZE != 0:
            raise LisaFSError(
                f"image size {len(image)} is not a positive multiple of {BLOCK_SIZE} bytes"
            )
        self.image = bytearray(image)
        self.num_blocks = len(image) // BLOCK_SIZE
        self.mddf_block = self._find_mddf()
        mddf = self.block_data(self.mddf_block)

        # Offsets per the MDDFdb layout documented in src/lisa.c (ldr_fs_init).
        self.fsversion = struct.unpack(">h", mddf[0:2])[0]
        if self.fsversion < BTREE_FSVERSION:
            raise LisaFSError(
                f"fsversion {self.fsversion} uses the flat catalog; only B-tree volumes "
                f"(fsversion >= {BTREE_FSVERSION}) are supported"
            )
        self.volname = _pstring(mddf[12:46], MAX_ENAME, "MDDF volname")
        datasize = struct.unpack(">h", mddf[126:128])[0]
        if datasize != DATA_SIZE:
            raise LisaFSError(f"MDDF datasize is {datasize}, expected {DATA_SIZE}")
        self.slist_addr, self.slist_packing, self.slist_blocks = struct.unpack(">ihh", mddf[148:156])
        self.first_file, self.empty_file, self.maxfiles = struct.unpack(">hhh", mddf[156:162])
        self.leader_offset = struct.unpack(">h", mddf[164:166])[0]
        self.map_offset = struct.unpack(">h", mddf[172:174])[0]
        self.smallmap_offset = struct.unpack(">h", mddf[276:278])[0]
        self.bitmap_addr, self.bitmap_bits, self.bitmap_bytes, self.bitmap_pages = struct.unpack(
            ">iihh", mddf[136:148])
        self.root_page = struct.unpack(">i", mddf[302:306])[0]
        self.tree_depth = struct.unpack(">h", mddf[306:308])[0]

        if self.slist_packing <= 0 or self.slist_packing * SENTRY_SIZE > DATA_SIZE:
            raise LisaFSError(f"bad slist_packing {self.slist_packing}")
        if self.maxfiles > self.slist_blocks * self.slist_packing:
            raise LisaFSError("maxfiles exceeds the s-list capacity")

        self.interleaved = self._detect_layout()

    def block_tag(self, block: int) -> Tag:
        self._check_block(block)
        off = block * BLOCK_SIZE
        return parse_tag(bytes(self.image[off:off + TAG_SIZE]))

    def block_data(self, block: int) -> bytes:
        self._check_block(block)
        off = block * BLOCK_SIZE + TAG_SIZE
        return bytes(self.image[off:off + DATA_SIZE])

    def _check_block(self, block: int):
        if not 0 <= block < self.num_blocks:
            raise LisaFSError(f"block {block} is outside the image (0..{self.num_blocks - 1})")

    def _find_mddf(self) -> int:
        for block in range(min(MDDF_SCAN_BLOCKS, self.num_blocks)):
            tag = self.block_tag(block)
            if tag.fileid == TAG_MDDF and tag.abspage == 0:
                return block
        raise LisaFSError(f"no MDDF tag (file ID 1, page 0) in the first {MDDF_SCAN_BLOCKS} blocks")

    def _page_block(self, page: int, interleaved: bool) -> int:
        if interleaved:
            return interleave(deinterleave(self.mddf_block) + page)
        return self.mddf_block + page

    def _detect_layout(self) -> bool:
        """Return True if the image is in ProFile-interleaved (physical) order."""
        def slist_tags_match(interleaved: bool) -> bool:
            for i in range(self.slist_blocks):
                page = self.slist_addr + i
                block = self._page_block(page, interleaved)
                if not 0 <= block < self.num_blocks:
                    return False
                tag = self.block_tag(block)
                if tag.fileid != TAG_SLIST or tag.abspage != page:
                    return False
            return True

        matches = [layout for layout in (False, True) if slist_tags_match(layout)]
        if len(matches) != 1:
            raise LisaFSError(
                "cannot determine block order: s-list tags match "
                f"{'both' if matches else 'neither'} the linear and the interleaved layout"
            )
        return matches[0]

    def page_block(self, page: int) -> int:
        if page < 0:
            raise LisaFSError(f"negative filesystem page {page}")
        return self._page_block(page, self.interleaved)

    def page_tag(self, page: int) -> Tag:
        return self.block_tag(self.page_block(page))

    def page_data(self, page: int) -> bytes:
        return self.block_data(self.page_block(page))

    def _sentry(self, sfile: int):
        page = self.slist_addr + sfile // self.slist_packing
        off = (sfile % self.slist_packing) * SENTRY_SIZE
        return struct.unpack(">iiih", self.page_data(page)[off:off + SENTRY_SIZE])

    def _read_hints(self, sfile: int, hintaddr: int, size: int) -> FileEntry:
        tag = self.page_tag(hintaddr)
        if tag.fileid != -sfile:
            raise LisaFSError(
                f"file {sfile}: hint page {hintaddr} is tagged {tag.fileid}, expected {-sfile}"
            )
        name = _pstring(self.page_data(hintaddr + self.leader_offset), MAX_ENAME, f"file {sfile} name")
        if not name:
            raise LisaFSError(f"file {sfile}: empty name in hint page {hintaddr}")

        fmap = self.page_data(hintaddr + self.map_offset)[self.smallmap_offset:]
        blocks, _max_entries, ecount = struct.unpack(">ihh", fmap[:8])
        if ecount < 0 or 8 + 6 * ecount > len(fmap):
            raise LisaFSError(
                f"file {sfile} ({name}): filemap has {ecount} extents, which continues past the "
                "hint page; chained filemaps are not supported"
            )
        extents = tuple(struct.unpack(">ih", fmap[8 + 6 * i:14 + 6 * i]) for i in range(ecount))
        if any(count <= 0 or addr <= 0 for addr, count in extents):
            raise LisaFSError(f"file {sfile} ({name}): invalid filemap extent in {extents}")
        if sum(count for _, count in extents) != blocks:
            raise LisaFSError(f"file {sfile} ({name}): filemap extents do not add up to {blocks} pages")
        if not 0 <= size <= blocks * DATA_SIZE:
            raise LisaFSError(f"file {sfile} ({name}): size {size} does not fit in {blocks} pages")
        return FileEntry(sfile, name, size, blocks, extents)

    def _catalog_records(self) -> dict:
        """Walk the catalog B-tree; return {sfile: (name, size, physical_size, node_page, offset)}.

        `offset` is the file record's byte offset inside the 4-page node at `node_page`.
        """
        found = {}

        def walk(page: int, level: int):
            node = b"".join(self.page_data(page + i) for i in range(NODE_PAGES))
            nkeys, _prior, _next, kind, _cksum = struct.unpack(">hiibb", node[NODE_SIZE - NODE_DESC_SIZE:])
            is_leaf = level == self.tree_depth
            if kind != (0 if is_leaf else 1):
                raise LisaFSError(f"catalog node at page {page}: kind {kind} unexpected at level {level}")
            # The offset table grows downward from just below the node descriptor;
            # entry [nkeys] marks the end of the last record.
            table_top = NODE_SIZE - NODE_DESC_SIZE
            if nkeys < 0 or 2 * (nkeys + 1) > table_top:
                raise LisaFSError(f"catalog node at page {page}: bad key count {nkeys}")
            offsets = [
                struct.unpack(">h", node[table_top - 2 * (i + 1):table_top - 2 * i])[0]
                for i in range(nkeys + 1)
            ]
            if any(not 0 <= off <= table_top for off in offsets) or offsets != sorted(offsets):
                raise LisaFSError(f"catalog node at page {page}: bad record offsets")
            for i in range(nkeys):
                rec = node[offsets[i]:offsets[i + 1]]
                if not is_leaf:
                    walk(struct.unpack(">i", rec[:4])[0], level + 1)
                    continue
                # ObjRec (source-fsdir.text): key = len byte, parent ID word, name.
                if len(rec) < 38:
                    raise LisaFSError(f"catalog node at page {page}: record {i} too short")
                if rec[36] != FILE_ENTRY:
                    continue
                if len(rec) < 56:
                    raise LisaFSError(f"catalog node at page {page}: file record {i} too short")
                sfile, _dtc, _dtm, size, phys_size = struct.unpack(">hiiii", rec[38:56])
                name = rec[3:3 + MAX_ENAME].rstrip(b"\0").decode("mac_roman")
                if sfile in found:
                    raise LisaFSError(f"catalog lists file {sfile} twice")
                found[sfile] = (name, size, phys_size, page, offsets[i])

        walk(self.root_page, 1)
        return found

    def _catalog(self) -> dict:
        """Return {sfile: (name, size, physical_size)} from the catalog B-tree."""
        return {sfile: rec[:3] for sfile, rec in self._catalog_records().items()}

    def files(self) -> list:
        """Enumerate files from the s-list + hint pages, cross-checked against the catalog."""
        entries = []
        for sfile in range(self.first_file, self.maxfiles):
            hintaddr, _fileaddr, size, _version = self._sentry(sfile)
            if hintaddr in (0, -1):
                continue
            entries.append(self._read_hints(sfile, hintaddr, size))

        catalog = self._catalog()
        if set(catalog) != {e.fileid for e in entries}:
            only_cat = sorted(set(catalog) - {e.fileid for e in entries})
            only_slist = sorted({e.fileid for e in entries} - set(catalog))
            raise LisaFSError(
                f"catalog and s-list disagree: only in catalog {only_cat}, only in s-list {only_slist}"
            )
        for e in entries:
            name, size, phys_size = catalog[e.fileid]
            if name.upper() != e.name.upper() or size != e.size or phys_size != e.blocks * DATA_SIZE:
                raise LisaFSError(
                    f"file {e.fileid}: catalog says ({name!r}, {size}, {phys_size}) but hint page/"
                    f"s-list say ({e.name!r}, {e.size}, {e.blocks * DATA_SIZE})"
                )
        return entries

    def find(self, name_or_id: str) -> FileEntry:
        entries = self.files()
        by_name = [e for e in entries if e.name.upper() == name_or_id.upper()]
        if len(by_name) == 1:
            return by_name[0]
        if len(by_name) > 1:
            ids = ", ".join(str(e.fileid) for e in by_name)
            raise LisaFSError(f"name {name_or_id!r} is ambiguous (file IDs {ids}); use the file ID")
        if name_or_id.isdigit():
            by_id = [e for e in entries if e.fileid == int(name_or_id)]
            if by_id:
                return by_id[0]
        raise LisaFSError(f"no file named or numbered {name_or_id!r}")

    def read_file(self, entry: FileEntry) -> bytes:
        used_pages = -(-entry.size // DATA_SIZE)
        pages = [addr + i for addr, count in entry.extents for i in range(count)]
        out = bytearray()
        # Pages past EOF were never written, so their tags are stale; only
        # pages holding data can be checked against the tag.
        for rel, page in enumerate(pages[:used_pages]):
            tag = self.page_tag(page)
            if tag.fileid != entry.fileid or tag.relpage != rel or tag.abspage != page:
                raise LisaFSError(
                    f"file {entry.fileid} ({entry.name}): page {rel} at fs page {page} is tagged "
                    f"file {tag.fileid} relpage {tag.relpage} abspage {tag.abspage}"
                )
            out += self.page_data(page)
        return bytes(out[:entry.size])

    def usage(self, blocks) -> dict:
        """Map read block numbers to {owner: pages read}; owner is a file ID,
        'boot' (before the MDDF) or 'fs' (MDDF, bitmap, s-list, catalog, hints)."""
        owner = {}
        for entry in self.files():
            for addr, count in entry.extents:
                for page in range(addr, addr + count):
                    owner[self.page_block(page)] = entry.fileid
        # Boot blocks precede the MDDF in logical order, which the interleave scatters.
        logical = deinterleave if self.interleaved else (lambda b: b)
        first_fs = logical(self.mddf_block)
        counts = {}
        for block in blocks:
            self._check_block(block)
            key = owner.get(block, "boot" if logical(block) < first_fs else "fs")
            counts[key] = counts.get(key, 0) + 1
        return counts

    def _logical_block(self, logical: int) -> int:
        return interleave(logical) if self.interleaved else logical

    def boot_layout(self):
        """(first block after the mount table, block of the MDDF), volume-relative as PWBT
        counts them; read from the boot block already on the disk."""
        block0 = self._logical_block(0)
        tag, data = self.block_tag(block0), self.block_data(block0)
        if tag.fileid & 0xFFFF != TAG_BOOT_BLOCK or \
                int.from_bytes(data[BOOT_ID_OFFSET:BOOT_ID_OFFSET + 2], "big") != BOOT_ID:
            raise LisaFSError("block 0 is not a boot block (no $AAAA tag and boot ID)")
        fs_block0 = int.from_bytes(data[BOOT_INFO_OFFSET + 6:BOOT_INFO_OFFSET + 8], "big")
        mddf_logical = deinterleave(self.mddf_block) if self.interleaved else self.mddf_block
        first_block = mddf_logical - fs_block0
        if fs_block0 < 2 or first_block < 0:
            raise LisaFSError(f"boot block says the MDDF is at volume block {fs_block0}, "
                              f"which does not fit an MDDF at disk block {mddf_logical}")
        return first_block, fs_block0

    def write_boot_blocks(self, program: BootProgram) -> int:
        """Install `program` in the boot blocks; returns how many blocks carry code."""
        first_block, fs_block0 = self.boot_layout()
        blocks = fs_block0 - 1
        if len(program.code) > blocks * DATA_SIZE:
            raise LisaFSError(
                f"boot code is {len(program.code)} bytes; the {blocks} boot blocks hold "
                f"{blocks * DATA_SIZE}")
        volume = self.block_tag(self._logical_block(0)).volume
        code = bytearray(program.code.ljust(blocks * DATA_SIZE, b"\0"))
        if int.from_bytes(code[BOOT_ID_OFFSET:BOOT_ID_OFFSET + 2], "big") != BOOT_ID:
            raise LisaFSError("the code does not start with a boot block header (boot ID $AAAA)")
        code[BOOT_INFO_OFFSET:BOOT_INFO_OFFSET + 8] = struct.pack(
            ">HHHH", program.data_size, len(program.code), program.entry, fs_block0)
        for n in range(blocks):
            # Block 0 of the device, then the blocks after the mount table.
            block = self._logical_block(0 if n == 0 else first_block + n)
            self._check_block(block)
            fileid = TAG_BOOT_BLOCK if n == 0 else TAG_BOOT_CODE
            tag = build_tag(0, volume, fileid - 0x10000, TAG_HAS_CHECKSUM | DATA_SIZE,
                            NO_LINK, n, NO_LINK, NO_LINK)
            off = block * BLOCK_SIZE
            self.image[off:off + BLOCK_SIZE] = seal_block(tag + bytes(code[n * DATA_SIZE:(n + 1) * DATA_SIZE]))
        return -(-len(program.code) // DATA_SIZE)

    # ---- writing -------------------------------------------------------

    def _write_block(self, page: int, tag: bytes, data: bytes):
        if len(tag) != TAG_SIZE or len(data) != DATA_SIZE:
            raise LisaFSError(f"page {page}: tag/data must be {TAG_SIZE}/{DATA_SIZE} bytes")
        off = self.page_block(page) * BLOCK_SIZE
        if off + BLOCK_SIZE > len(self.image):
            raise LisaFSError(f"page {page} is outside the image")
        self.image[off:off + BLOCK_SIZE] = seal_block(tag + data)

    def _patch_page(self, page: int, offset: int, patch: bytes):
        """Overwrite bytes inside one page's data, keeping its tag (checksum refreshed)."""
        if offset < 0 or offset + len(patch) > DATA_SIZE:
            raise LisaFSError(f"page {page}: patch at {offset}+{len(patch)} leaves the page")
        data = bytearray(self.page_data(page))
        data[offset:offset + len(patch)] = patch
        off = self.page_block(page) * BLOCK_SIZE
        self._write_block(page, bytes(self.image[off:off + TAG_SIZE]), bytes(data))

    def _patch_span(self, first_page: int, offset: int, patch: bytes):
        """Like _patch_page, for bytes that may straddle consecutive pages."""
        while patch:
            page, in_page = first_page + offset // DATA_SIZE, offset % DATA_SIZE
            chunk = patch[:DATA_SIZE - in_page]
            self._patch_page(page, in_page, chunk)
            offset += len(chunk)
            patch = patch[len(chunk):]

    def _read_bitmap(self) -> bytearray:
        if self.bitmap_pages * DATA_SIZE < self.bitmap_bytes or self.bitmap_bytes * 8 < self.bitmap_bits:
            raise LisaFSError("MDDF bitmap geometry is inconsistent")
        raw = b"".join(self.page_data(self.bitmap_addr + i) for i in range(self.bitmap_pages))
        return bytearray(raw[:self.bitmap_bytes])

    def _write_bitmap(self, bitmap: bytes):
        current = self._read_bitmap()
        for i in range(self.bitmap_pages):
            lo, hi = i * DATA_SIZE, min((i + 1) * DATA_SIZE, self.bitmap_bytes)
            if bitmap[lo:hi] != current[lo:hi]:
                self._patch_page(self.bitmap_addr + i, 0, bytes(bitmap[lo:hi]))

    def page_in_use(self, page: int) -> bool:
        if not 0 <= page < self.bitmap_bits:
            raise LisaFSError(f"page {page} is outside the allocation bitmap (0..{self.bitmap_bits - 1})")
        # Bit set = allocated, least significant bit first.
        return bool(self._read_bitmap()[page >> 3] >> (page & 7) & 1)

    def replace_file(self, entry: FileEntry, contents: bytes, min_pages: int = 0) -> FileEntry:
        """Give `entry` new contents in a freshly allocated contiguous extent.

        The old data pages are released. Updates the bitmap, MDDF free count,
        hint-page filemap, s-list entry, catalog record, and data page tags.
        """
        sfile = entry.fileid
        hintaddr, _fileaddr, _size, version = self._sentry(sfile)
        catalog = self._catalog_records()
        if sfile not in catalog:
            raise LisaFSError(f"file {sfile} ({entry.name}) has no catalog record")
        _name, _csize, _cphys, node_page, rec_offset = catalog[sfile]

        fmap_offset = self.smallmap_offset
        fmap = self.page_data(hintaddr + self.map_offset)[fmap_offset:]
        _blocks, max_entries, _ecount = struct.unpack(">ihh", fmap[:SMALLMAP_HEADER])
        if max_entries < 1:
            raise LisaFSError(f"file {sfile} ({entry.name}): filemap has no room for an extent")

        pages = max(-(-len(contents) // DATA_SIZE), min_pages)
        bitmap = self._read_bitmap()

        def used(page: int) -> bool:
            return bool(bitmap[page >> 3] >> (page & 7) & 1)

        old_pages = [addr + i for addr, count in entry.extents for i in range(count)]
        for page in old_pages:
            if not 0 <= page < self.bitmap_bits or not used(page):
                raise LisaFSError(
                    f"file {sfile} ({entry.name}): page {page} is not marked allocated in the bitmap")
        if old_pages:
            tag = self.page_tag(old_pages[0])
            data_version, data_volume = tag.version, tag.volume
        else:
            data_version, data_volume = version, 0

        for page in old_pages:
            bitmap[page >> 3] &= ~(1 << (page & 7))
        first = self._find_free_run(bitmap, pages) if pages else 0
        for page in range(first, first + pages):
            bitmap[page >> 3] |= 1 << (page & 7)

        # Released pages get the label the OS leaves on a freed page, so a
        # stale tag never claims the page for this file.
        for page in old_pages:
            if not first <= page < first + pages:
                self._write_block(
                    page, build_tag(0, 0x0100, 0, TAG_HAS_CHECKSUM, page, 0, NO_LINK, NO_LINK),
                    self.page_data(page))

        padded = contents.ljust(pages * DATA_SIZE, b"\0")
        for rel in range(pages):
            page = first + rel
            in_use = min(DATA_SIZE, max(0, len(contents) - rel * DATA_SIZE))
            tag = build_tag(
                data_version, data_volume, sfile, TAG_HAS_CHECKSUM | in_use, page, rel,
                page + 1 if rel + 1 < pages else NO_LINK,
                page - 1 if rel > 0 else NO_LINK)
            self._write_block(page, tag, padded[rel * DATA_SIZE:(rel + 1) * DATA_SIZE])

        self._write_bitmap(bitmap)

        new_map = struct.pack(">ihh", pages, max_entries, 1 if pages else 0)
        if pages:
            new_map += struct.pack(">ih", first, pages)
        self._patch_page(hintaddr + self.map_offset, fmap_offset, new_map)

        slist_page = self.slist_addr + sfile // self.slist_packing
        slist_off = (sfile % self.slist_packing) * SENTRY_SIZE
        self._patch_page(slist_page, slist_off + 4, struct.pack(">ii", first, len(contents)))

        # ObjRec.size / physSize sit 48 bytes into the record.
        self._patch_span(node_page, rec_offset + 48, struct.pack(">ii", len(contents), pages * DATA_SIZE))

        mddf = self.page_data(0)
        freecount = struct.unpack(">i", mddf[186:190])[0] + len(old_pages) - pages
        if freecount < 0:
            raise LisaFSError("MDDF free count would go negative")
        self._patch_page(0, 186, struct.pack(">i", freecount))

        new_entry = self.find(str(sfile))
        if new_entry.fileid != sfile or self.read_file(new_entry) != contents:
            raise LisaFSError(f"file {sfile} ({entry.name}): read-back after replace does not match")
        return new_entry

    def delete_file(self, entry: FileEntry):
        """Remove `entry` the way the OS's kill does: release its data and hint
        pages, empty its s-list slot, drop its catalog record, fix MDDF counts."""
        sfile = entry.fileid
        hintaddr, _fileaddr, _size, version = self._sentry(sfile)
        catalog = self._catalog_records()
        if sfile not in catalog:
            raise LisaFSError(f"file {sfile} ({entry.name}) has no catalog record")
        node_page, rec_offset = catalog[sfile][3:5]
        if version + 1 >= 0x7FFF:
            raise LisaFSError(f"file {sfile} ({entry.name}): s-list slot version would wrap")

        node = bytearray(b"".join(self.page_data(node_page + i) for i in range(NODE_PAGES)))
        table_top = NODE_SIZE - NODE_DESC_SIZE
        nkeys = struct.unpack(">h", node[table_top:table_top + 2])[0]
        if nkeys < 2:
            raise LisaFSError(
                f"file {sfile} ({entry.name}) is the only record in its catalog node; "
                "merging catalog nodes is not supported")
        offsets = [struct.unpack(">h", node[table_top - 2 * (i + 1):table_top - 2 * i])[0]
                   for i in range(nkeys + 1)]
        index = offsets.index(rec_offset)
        length = offsets[index + 1] - rec_offset
        end = offsets[nkeys]
        node[rec_offset:end] = node[rec_offset + length:end] + bytes(length)
        new_offsets = offsets[:index + 1] + [off - length for off in offsets[index + 2:]]
        node[table_top - 2 * (nkeys + 1):table_top] = (
            b"\0\0" + b"".join(struct.pack(">h", off) for off in reversed(new_offsets)))
        node[table_top:table_top + 2] = struct.pack(">h", nkeys - 1)
        self._patch_span(node_page, 0, bytes(node))

        released = [addr + i for addr, count in entry.extents for i in range(count)] + [hintaddr]
        bitmap = self._read_bitmap()
        for page in released:
            if not 0 <= page < self.bitmap_bits or not bitmap[page >> 3] >> (page & 7) & 1:
                raise LisaFSError(
                    f"file {sfile} ({entry.name}): page {page} is not marked allocated in the bitmap")
            bitmap[page >> 3] &= ~(1 << (page & 7))
            self._write_block(
                page, build_tag(0, 0x0100, 0, TAG_HAS_CHECKSUM, page, 0, NO_LINK, NO_LINK),
                self.page_data(page))
        self._write_bitmap(bitmap)

        slist_page = self.slist_addr + sfile // self.slist_packing
        slist_off = (sfile % self.slist_packing) * SENTRY_SIZE
        self._patch_page(slist_page, slist_off, struct.pack(">iiih", 0, 0, 0, version + 1))

        mddf = self.page_data(0)
        empty_file = struct.unpack(">h", mddf[158:160])[0]
        filecount = struct.unpack(">h", mddf[176:178])[0]
        freecount = struct.unpack(">i", mddf[186:190])[0]
        if filecount < 1:
            raise LisaFSError("MDDF file count would go negative")
        self._patch_page(0, 158, struct.pack(">h", min(empty_file, sfile)))
        self._patch_page(0, 176, struct.pack(">h", filecount - 1))
        self._patch_page(0, 186, struct.pack(">i", freecount + len(released)))

        if any(e.fileid == sfile for e in self.files()):
            raise LisaFSError(f"file {sfile} ({entry.name}) is still listed after delete")

    def _find_free_run(self, bitmap: bytes, pages: int) -> int:
        run_start, run_len = 0, 0
        for page in range(self.bitmap_bits):
            if bitmap[page >> 3] >> (page & 7) & 1:
                run_len = 0
                continue
            if run_len == 0:
                run_start = page
            run_len += 1
            if run_len == pages:
                return run_start
        raise LisaFSError(f"no contiguous run of {pages} free pages on the volume")


def parse_cdd(raw: bytes) -> list:
    """Decode SYSTEM.CDD (records `cddHeader`/`cddEntry`/`Ch_info` in SOURCE-CD.TEXT)."""
    pos = 0

    def take(count: int) -> bytes:
        nonlocal pos
        if pos + count > len(raw):
            raise LisaFSError(f"SYSTEM.CDD truncated at byte {pos} (need {count} more bytes)")
        chunk = raw[pos:pos + count]
        pos += count
        return chunk

    def boolean(byte: int, what: str) -> bool:
        if byte not in (0, 1):
            raise LisaFSError(f"SYSTEM.CDD: {what} is {byte}, expected a boolean 0/1")
        return bool(byte)

    version, count = struct.unpack(">hh", take(4))
    if version != CDD_VERSION:
        raise LisaFSError(f"SYSTEM.CDD version {version}, expected {CDD_VERSION}")
    if count < 0:
        raise LisaFSError(f"SYSTEM.CDD entry count {count} is negative")

    entries = []
    for index in range(count):
        # cddEntry = drvr_name e_name (34) + active (2) + Ch_info (32) = 68 bytes.
        rec = take(68)
        name = _pstring(rec[0:34], MAX_ENAME, f"CDD entry {index} name")
        active, ch_version, driver_id = struct.unpack(">hhi", rec[34:42])
        devtype = rec[45]
        if devtype >= len(DEVTYPES):
            raise LisaFSError(f"CDD entry {index} ({name}): unknown devicetype {devtype}")
        fs_start, start, num_attach, num_conn = struct.unpack(">iihh", rec[56:68])
        if num_attach < 0 or num_conn < 0:
            raise LisaFSError(f"CDD entry {index} ({name}): negative connector counts")
        # TypeConnect = string[32], 34 bytes with the alignment pad.
        strings = [
            _pstring(take(34), MAX_ENAME, f"CDD entry {index} connector")
            for _ in range(num_attach + num_conn)
        ]
        entries.append(CddEntry(
            driver_id=driver_id,
            name=name,
            active=active,
            version=ch_version,
            bootable=boolean(rec[42], f"entry {index} bootable"),
            preload=boolean(rec[43], f"entry {index} preload"),
            permanent=boolean(rec[44], f"entry {index} permanent"),
            devicetype=DEVTYPES[devtype],
            # SOURCE-CD.TEXT: `blockstructured := (devt = diskdev)`.
            blockstructured=DEVTYPES[devtype] == "diskdev",
            removable=boolean(rec[54], f"entry {index} removable"),
            ejectable=boolean(rec[55], f"entry {index} ejectable"),
            fs_start_block=fs_start,
            start_block=start,
            attachments=tuple(strings[:num_attach]),
            connectors=tuple(strings[num_attach:]),
        ))
    return entries


def _load_volume(path: str) -> Volume:
    with open(path, "rb") as f:
        return Volume(f.read())


def cmd_ls(image_path: str) -> None:
    for e in _load_volume(image_path).files():
        print(f"{e.fileid:5d} {e.size:9d} {e.blocks:6d} {e.name}")


def cmd_extract(image_path: str, name_or_id: str, out_path: str) -> None:
    volume = _load_volume(image_path)
    entry = volume.find(name_or_id)
    data = volume.read_file(entry)
    with open(out_path, "wb") as f:
        f.write(data)
    print(
        f"extracted file {entry.fileid} ({entry.name}): {len(data)} bytes -> {out_path}",
        file=sys.stderr,
    )


def cmd_replace(image_path: str, name_or_id: str, contents_path: str, out_path: str,
                min_pages: str = "0") -> None:
    if os.path.exists(out_path) and os.path.samefile(image_path, out_path):
        raise LisaFSError("refusing to overwrite the source image; give a different output path")
    if not min_pages.isdigit():
        raise LisaFSError(f"min-pages must be a non-negative integer, got {min_pages!r}")
    volume = _load_volume(image_path)
    with open(contents_path, "rb") as f:
        contents = f.read()
    old = volume.find(name_or_id)
    new = volume.replace_file(old, contents, int(min_pages))
    with open(out_path, "wb") as f:
        f.write(volume.image)
    print(
        f"replaced file {new.fileid} ({new.name}): {old.size} bytes in {old.blocks} pages -> "
        f"{new.size} bytes in {new.blocks} pages at {new.extents}; wrote {out_path}",
        file=sys.stderr,
    )


def cmd_delete(image_path: str, name_or_id: str, out_path: str) -> None:
    if os.path.exists(out_path) and os.path.samefile(image_path, out_path):
        raise LisaFSError("refusing to overwrite the source image; give a different output path")
    volume = _load_volume(image_path)
    entry = volume.find(name_or_id)
    volume.delete_file(entry)
    with open(out_path, "wb") as f:
        f.write(volume.image)
    print(f"deleted file {entry.fileid} ({entry.name}): released {entry.blocks + 1} pages; "
          f"wrote {out_path}", file=sys.stderr)


def cmd_cdd(cdd_path: str) -> None:
    with open(cdd_path, "rb") as f:
        entries = parse_cdd(f.read())
    print("driver_id  blockstructured  devicetype  bootable  preload  permanent  name  [attachments] -> [connectors]")
    for e in entries:
        print(
            f"{e.driver_id:9d}  {'block' if e.blockstructured else 'sequential':15s}  "
            f"{e.devicetype:10s}  {str(e.bootable):8s}  {str(e.preload):7s}  {str(e.permanent):9s}  "
            f"{e.name}  {list(e.attachments)} -> {list(e.connectors)}"
        )


def cmd_bootwrite(image_path: str, object_path: str, out_path: str) -> None:
    if os.path.exists(out_path) and os.path.samefile(image_path, out_path):
        raise LisaFSError("refusing to overwrite the source image; give a different output path")
    volume = _load_volume(image_path)
    with open(object_path, "rb") as f:
        program = parse_boot_object(f.read())
    used = volume.write_boot_blocks(program)
    with open(out_path, "wb") as f:
        f.write(volume.image)
    print(
        f"boot blocks: {len(program.code)} bytes of code in {used} blocks, {program.data_size} bytes "
        f"of globals, entry at ${program.entry:X}; wrote {out_path}",
        file=sys.stderr,
    )


def cmd_usage(image_path: str, trace_path: str) -> None:
    volume = _load_volume(image_path)
    with open(trace_path) as f:
        lines = [line.strip() for line in f if line.strip()]
    if any(not line.isdigit() for line in lines):
        raise LisaFSError(f"{trace_path}: expected one decimal block number per line")
    counts = volume.usage(sorted({int(line) for line in lines}))
    for key in ("boot", "fs"):
        print(f"{key:>5} {counts.get(key, 0):6d} blocks read")
    for e in volume.files():
        if e.fileid in counts:
            print(f"{e.fileid:5d} {counts[e.fileid]:6d} of {e.blocks:5d} pages  {e.size:9d}  {e.name}")


def main(argv: list) -> int:
    commands = {"ls": (cmd_ls, (1,)), "extract": (cmd_extract, (3,)),
                "replace": (cmd_replace, (4, 5)), "delete": (cmd_delete, (3,)), "cdd": (cmd_cdd, (1,)),
                "usage": (cmd_usage, (2,)), "bootwrite": (cmd_bootwrite, (3,))}
    if len(argv) < 2 or argv[1] not in commands or len(argv) - 2 not in commands[argv[1]][1]:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        commands[argv[1]][0](*argv[2:])
    except (LisaFSError, OSError) as err:
        print(f"lisafs: error: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
