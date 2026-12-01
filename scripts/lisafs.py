#!/usr/bin/env python3
"""List and extract files from an Apple Lisa ProFile disk image.

Usage:
  lisafs.py ls <image>
  lisafs.py extract <image> <name-or-fileid> <out-path>
  lisafs.py cdd <system.cdd-file>

The image is a headerless dump of 532-byte blocks: a 20-byte tag followed by
512 data bytes. Only B-tree volumes (fsversion >= 16) are supported.
"""
import struct
import sys
from typing import NamedTuple

TAG_SIZE = 20
DATA_SIZE = 512
BLOCK_SIZE = TAG_SIZE + DATA_SIZE

TAG_MDDF = 0x0001
TAG_SLIST = 0x0003
NO_LINK = 0xFFFFFF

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


def interleave(block: int) -> int:
    return (block & ~15) + INTERLEAVE[block & 15]


def deinterleave(block: int) -> int:
    return (block & ~15) + DEINTERLEAVE[block & 15]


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
        self.image = image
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
        return parse_tag(self.image[off:off + TAG_SIZE])

    def block_data(self, block: int) -> bytes:
        self._check_block(block)
        off = block * BLOCK_SIZE + TAG_SIZE
        return self.image[off:off + DATA_SIZE]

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

    def _catalog(self) -> dict:
        """Walk the catalog B-tree; return {sfile: (name, size, physical_size)}."""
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
                found[sfile] = (name, size, phys_size)

        walk(self.root_page, 1)
        return found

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


def main(argv: list) -> int:
    commands = {"ls": (cmd_ls, 1), "extract": (cmd_extract, 3), "cdd": (cmd_cdd, 1)}
    if len(argv) < 2 or argv[1] not in commands or len(argv) - 2 != commands[argv[1]][1]:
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
