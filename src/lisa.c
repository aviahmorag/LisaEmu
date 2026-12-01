/*
 * LisaEm - Apple Lisa Emulator
 * Main machine integration
 */

#include "lisa.h"
#include "boot_progress.h"
#include "floppy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 68000 24-bit address masking */
static inline uint32_t mask_24(uint32_t addr) { return addr & 0x00FFFFFF; }

/* Read helpers for CPU memory (used by HLE) */
static inline uint32_t cpu_read32(m68k_t *cpu, uint32_t addr) {
    return cpu->read32(mask_24(addr));
}
static inline uint16_t cpu_read16(m68k_t *cpu, uint32_t addr) {
    return cpu->read16(mask_24(addr));
}

/* Forward declarations for internal callbacks */
static uint8_t  mem_read8_cb(uint32_t addr);
static uint16_t mem_read16_cb(uint32_t addr);
static uint32_t mem_read32_cb(uint32_t addr);
static void     mem_write8_cb(uint32_t addr, uint8_t val);
static void     mem_write16_cb(uint32_t addr, uint16_t val);
static void     mem_write32_cb(uint32_t addr, uint32_t val);
static uint8_t  io_read_cb(uint32_t addr);
static void     io_write_cb(uint32_t addr, uint8_t val);

/* Global pointer for CPU memory callbacks (68000 uses function pointers) */
static lisa_t *g_lisa = NULL;

/* ========================================================================
 * Loader Filesystem — C reimplementation of the Lisa OS loader's LDLFS unit.
 * Provides file open/read/fill/move operations for the OS boot process.
 * Reads directly from the ProFile disk image in memory.
 * ======================================================================== */

#define LDR_MAP_MAX 1024

typedef struct {
    int32_t address;    /* Absolute page on disk */
    int16_t cpages;     /* Number of contiguous pages */
} ldr_mapentry_t;

typedef struct {
    bool initialized;
    int32_t fs_block0;      /* Disk block where MDDF is physically located */
    int32_t geo_firstblock; /* geo.firstblock from MDDF — used for page→block mapping */
    int16_t data_size;
    int32_t slist_addr;
    int16_t slist_packing;
    int16_t slist_block_count;
    int16_t map_offset;
    int16_t smallmap_offset;
    int16_t catentries;
    int16_t fs_version;
    /* P119: bitmap metadata (for BitMap_IO HLE). */
    int32_t bitmap_addr;    /* page offset of bitmap within fs */
    int32_t bitmap_bytes;   /* total bytes of allocation bitmap */
    int32_t root_page;
    int16_t tree_depth;
    int32_t rootsnum;
    int16_t first_file;
    int16_t empty_file;
    int16_t maxfiles;
    int16_t leader_offset;
    int16_t leader_pages;
    int16_t flabel_offset;
    int16_t hintsize;

    bool file_open;
    ldr_mapentry_t filemap[LDR_MAP_MAX];
    int32_t last_page;
    int32_t curr_page;
    int16_t next_byte;
    uint8_t buf[512];
} ldr_fs_t;

static ldr_fs_t ldr_fs = { .initialized = false };

static bool ldr_read_disk_block(lisa_t *lisa, uint32_t block, uint8_t *dst) {
    if (!lisa->profile.mounted || !lisa->profile.data) return false;
    size_t offset = (size_t)block * PROFILE_BLOCK_SIZE + PROFILE_TAG_SIZE;
    if (offset + 512 > lisa->profile.data_size) return false;
    memcpy(dst, lisa->profile.data + offset, 512);
    return true;
}

static bool ldr_read_disk_tag(lisa_t *lisa, uint32_t block, uint8_t *dst) {
    if (!lisa->profile.mounted || !lisa->profile.data) return false;
    size_t offset = (size_t)block * PROFILE_BLOCK_SIZE;
    if (offset + PROFILE_TAG_SIZE > lisa->profile.data_size) return false;
    memcpy(dst, lisa->profile.data + offset, PROFILE_TAG_SIZE);
    return true;
}

static int16_t ldr_get16(const uint8_t *p) {
    return (int16_t)((p[0] << 8) | p[1]);
}
static int32_t ldr_get32(const uint8_t *p) {
    return (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                     ((uint32_t)p[2] << 8) | p[3]);
}

static bool ldr_fs_init(lisa_t *lisa) {
    if (ldr_fs.initialized) return true;
    memset(&ldr_fs, 0, sizeof(ldr_fs));

    /* Scan for MDDF: look for fsversion = 14, 15, or 17 (valid Lisa OS versions).
     * The MDDF can be at various locations depending on disk format:
     * - Block 24 for our cross-compiled images (24-block boot track)
     * - Block 46 for real Lisa OS disk images (larger boot track)
     * - Block 30 for some Twiggy-converted images
     * We also verify the volname is a valid Pascal string. */
    uint8_t mddf_buf[512];
    bool found = false;
    uint32_t max_scan = 100;
    if (lisa->profile.data_size / PROFILE_BLOCK_SIZE < max_scan)
        max_scan = (uint32_t)(lisa->profile.data_size / PROFILE_BLOCK_SIZE);

    for (uint32_t blk = 0; blk < max_scan; blk++) {
        if (!ldr_read_disk_block(lisa, blk, mddf_buf)) continue;
        int16_t fsver = ldr_get16(mddf_buf);
        if (fsver != 14 && fsver != 15 && fsver != 17) continue;

        /* Verify: volname at offset 12 must be a valid Pascal string[32] */
        uint8_t namelen = mddf_buf[12];
        if (namelen == 0 || namelen > 32) continue;
        bool valid_name = true;
        for (int i = 0; i < namelen; i++) {
            uint8_t c = mddf_buf[13 + i];
            if (c < 0x20 || c > 0x7E) { valid_name = false; break; }
        }
        if (!valid_name) continue;

        /* Verify: datasize should be 512.
         * At offset 126 in correct layout (real images with 34-byte strings).
         * At offset 124 in our cross-compiled images (33-byte strings, 2 off). */
        int16_t ds126 = ldr_get16(mddf_buf + 126);
        int16_t ds124 = ldr_get16(mddf_buf + 124);
        if (ds126 != 512 && ds124 != 512) continue;

        ldr_fs.fs_block0 = (int32_t)blk;
        found = true;
        char vname[33] = {0};
        memcpy(vname, mddf_buf + 13, namelen);
        fprintf(stderr, "LDR_FS: MDDF at block %u, fsversion=%d, volume=\"%s\"\n",
                blk, fsver, vname);
        break;
    }
    if (!found) { fprintf(stderr, "LDR_FS: no MDDF found\n"); return false; }

    /* Parse MDDF fields per SOURCE-VMSTUFF.TEXT MDDFdb layout.
     *
     * IMPORTANT: Lisa Pascal string[32] = 34 bytes in records (33 + 1 pad
     * for word alignment). Lisa Pascal boolean = 1 byte in records, with
     * consecutive booleans packed and padded at end to word boundary.
     *
     * Field offsets (verified against real "AOS 3.0" disk image):
     *   0: fsversion (2)        10: volnum (2)
     *   2: volid.a (4)          12: volname (34 = 1 len + 32 chars + 1 pad)
     *   6: volid.b (4)          46: password (34)
     *  80: init_machine_id (4)  84: master_machine_id (4)
     *  88: DT_created (4)       92: DT_copy_created (4)
     *  96: DT_copied (4)       100: DT_scavenged (4)
     * 104: copy_thread (4)
     * 108: geo.firstblock (4)  112: geo.lastblock (4)  116: geo.lastfspage (4)
     * 120: blockcount (4)      124: blocksize (2)      126: datasize (2)
     * 128: cluster_size (2)    130: MDDFaddr (4)       134: MDDFsize (2)
     * 136: bitmap_addr (4)     140: bitmap_size (4)
     * 144: bitmap_bytes (2)    146: bitmap_pages (2)
     * 148: slist_addr (4)      152: slist_packing (2)  154: slist_block_count (2)
     * 156: first_file (2)      158: empty_file (2)     160: maxfiles (2)
     * 162: hintsize (2)        164: leader_offset (2)  166: leader_pages (2)
     * 168: flabel_offset (2)   170: unusedi1 (2)
     * 172: map_offset (2)      174: map_size (2)
     * 176: filecount (2)       178: freestart (4)
     * 182: unusedl1 (4)        186: freecount (4)
     * 190: rootsnum (2)        192: rootmaxentries (2)
     * 194: mountinfo (2)       196: overmount_stamp (8)
     * 204: pmem_id (4)         208: pmem (66)
     * 274: vol_scavenged (1)   275: tbt_copied (1)   [+pad to 276]
     * 276: smallmap_offset (2) 278: hentry_offset (2)
     * 280: backup_volid (8)    288: flabel_size (2)
     * 290: fs_overhead (2)     292: result_scavenge (2)
     * 294: boot_code (2)       296: boot_environ (2)
     * 298: oem_id (4)          302: root_page (4)
     * 306: tree_depth (2)      308: node_id (2)
     * 310: vol_seq_no (2)      312: vol_mounted (2)
     */
    /* Detect layout variant: real images have datasize=512 at offset 126,
     * our cross-compiled images have it at offset 124 (2-byte shift from
     * using 33-byte strings instead of 34-byte word-aligned strings). */
    int adj = 0;
    if (ldr_get16(mddf_buf + 126) == 512) {
        adj = 0;  /* Correct layout (real Lisa OS images) */
        fprintf(stderr, "LDR_FS: using correct MDDF layout (34-byte strings)\n");
    } else if (ldr_get16(mddf_buf + 124) == 512) {
        adj = -2; /* Our cross-compiled layout (33-byte strings, 2 bytes early) */
        fprintf(stderr, "LDR_FS: using cross-compiled MDDF layout (33-byte strings, adj=-2)\n");
    }

    ldr_fs.fs_version = ldr_get16(mddf_buf + 0);
    ldr_fs.geo_firstblock = ldr_get32(mddf_buf + 108 + adj);
    ldr_fs.data_size = ldr_get16(mddf_buf + 126 + adj);
    if (ldr_fs.data_size <= 0 || ldr_fs.data_size > 512) ldr_fs.data_size = 512;
    ldr_fs.slist_addr = ldr_get32(mddf_buf + 148 + adj);
    ldr_fs.slist_packing = ldr_get16(mddf_buf + 152 + adj);
    ldr_fs.slist_block_count = ldr_get16(mddf_buf + 154 + adj);
    ldr_fs.first_file = ldr_get16(mddf_buf + 156 + adj);
    ldr_fs.empty_file = ldr_get16(mddf_buf + 158 + adj);
    ldr_fs.maxfiles = ldr_get16(mddf_buf + 160 + adj);
    ldr_fs.hintsize = ldr_get16(mddf_buf + 162 + adj);
    ldr_fs.leader_offset = ldr_get16(mddf_buf + 164 + adj);
    ldr_fs.leader_pages = ldr_get16(mddf_buf + 166 + adj);
    ldr_fs.flabel_offset = ldr_get16(mddf_buf + 168 + adj);
    ldr_fs.map_offset = ldr_get16(mddf_buf + 172 + adj);
    ldr_fs.catentries = ldr_get16(mddf_buf + 192 + adj);
    ldr_fs.rootsnum = ldr_get16(mddf_buf + 190 + adj);
    /* Fields after booleans at 274-275 shift by 2 vs naive 2-byte-bool layout.
     * For correct layout: smallmap_offset at 276, root_page at 302, tree_depth at 306.
     * For cross-compiled (adj=-2): smallmap_offset at 274, root_page at 300, etc. */
    ldr_fs.smallmap_offset = ldr_get16(mddf_buf + 276 + adj);
    ldr_fs.root_page = ldr_get32(mddf_buf + 302 + adj);
    ldr_fs.tree_depth = ldr_get16(mddf_buf + 306 + adj);
    /* P119: bitmap metadata — MDDF layout:
     *   136: bitmap_addr (4)     140: bitmap_size (4)
     *   144: bitmap_bytes (2)    146: bitmap_pages (2) */
    ldr_fs.bitmap_addr  = ldr_get32(mddf_buf + 136 + adj);
    ldr_fs.bitmap_bytes = (int32_t)(uint16_t)ldr_get16(mddf_buf + 144 + adj);

    fprintf(stderr, "LDR_FS: geo.firstblock=%d datasize=%d slist=%d packing=%d slist_blks=%d\n"
            "LDR_FS: map_off=%d smallmap_off=%d catentries=%d rootsnum=%d\n"
            "LDR_FS: root_page=%d depth=%d first_file=%d empty_file=%d maxfiles=%d\n"
            "LDR_FS: leader_off=%d leader_pages=%d hintsize=%d flabel_off=%d\n",
            (int)ldr_fs.geo_firstblock, ldr_fs.data_size,
            (int)ldr_fs.slist_addr, ldr_fs.slist_packing, ldr_fs.slist_block_count,
            ldr_fs.map_offset, ldr_fs.smallmap_offset, ldr_fs.catentries, ldr_fs.rootsnum,
            (int)ldr_fs.root_page, ldr_fs.tree_depth,
            ldr_fs.first_file, ldr_fs.empty_file, ldr_fs.maxfiles,
            ldr_fs.leader_offset, ldr_fs.leader_pages, ldr_fs.hintsize,
            ldr_fs.flabel_offset);

    ldr_fs.initialized = true;
    ldr_fs.file_open = false;
    ldr_fs.curr_page = -1;
    ldr_fs.next_byte = ldr_fs.data_size;
    return true;
}

static bool ldr_read_page(lisa_t *lisa, int32_t page, uint8_t *dst) {
    /* For real Lisa OS images, geo.firstblock provides the page→block mapping.
     * For our cross-compiled images, fs_block0 (the MDDF's disk block) serves
     * the same role since we place the MDDF at page 0 = block BOOT_TRACK_BLOCKS.
     * Real images may have the MDDF at a different disk block than geo.firstblock
     * (e.g., MDDF at block 46 but geo.firstblock=30 for Twiggy-converted images). */
    int32_t block0 = ldr_fs.geo_firstblock;
    /* Fallback: if geo_firstblock is 0 or unreasonable, use MDDF block position */
    if (block0 <= 0 || block0 > ldr_fs.fs_block0)
        block0 = ldr_fs.fs_block0;
    return ldr_read_disk_block(lisa, block0 + page, dst);
}

static bool ldr_find_sentry(lisa_t *lisa, int16_t sfile_num,
                             int32_t *hint_addr, int32_t *file_size) {
    /* s_entry format (14 bytes per entry):
     *   hintaddr:  longint (4)  — fs page of hint/leader page
     *   fileaddr:  longint (4)  — first allocated data page
     *   filesize:  longint (4)  — file size in bytes
     *   version:   integer (2)  — version number
     *
     * slist_packing entries per 512-byte block.
     * Entry N is at slist page N/packing, byte offset (N%packing)*14 */
    if (ldr_fs.slist_packing <= 0) return false;
    int32_t spage = (sfile_num / ldr_fs.slist_packing) + ldr_fs.slist_addr;
    int soffset = (sfile_num % ldr_fs.slist_packing) * 14;
    uint8_t sbuf[512];
    if (!ldr_read_page(lisa, spage, sbuf)) return false;
    if (soffset + 14 > 512) return false;
    *hint_addr = ldr_get32(sbuf + soffset);       /* hintaddr at +0 */
    *file_size = ldr_get32(sbuf + soffset + 8);   /* filesize at +8 */
    return true;
}

static bool ldr_build_filemap(lisa_t *lisa, int32_t hint_addr, int32_t file_size) {
    for (int i = 0; i < LDR_MAP_MAX; i++) {
        ldr_fs.filemap[i].address = 0;
        ldr_fs.filemap[i].cpages = 0;
    }
    int bufsize = ldr_fs.data_size > 0 ? ldr_fs.data_size : 512;
    ldr_fs.last_page = file_size > 0 ? (file_size - 1) / bufsize : 0;
    ldr_fs.curr_page = -1;
    ldr_fs.next_byte = bufsize;

    int32_t map_page = hint_addr + ldr_fs.map_offset;
    int fmap_offset = ldr_fs.smallmap_offset;
    int ld_index = 0;
    int32_t abs_page = 0;

    for (int safety = 0; safety < 100; safety++) {
        if (map_page <= 0) break;
        uint8_t map_buf[512], tag_buf[24];
        if (!ldr_read_page(lisa, map_page, map_buf)) break;
        /* Read tag for fwdlink — use same block0 as ldr_read_page */
        int32_t block0 = ldr_fs.geo_firstblock;
        if (block0 <= 0 || block0 > ldr_fs.fs_block0)
            block0 = ldr_fs.fs_block0;
        ldr_read_disk_tag(lisa, block0 + map_page, tag_buf);

        int16_t max_entries = ldr_get16(map_buf + fmap_offset + 4);
        uint8_t *entries = map_buf + fmap_offset + 8;

        for (int i = 0; i <= max_entries && ld_index < LDR_MAP_MAX; i++) {
            int eo = i * 6;
            if (fmap_offset + 8 + eo + 6 > 512) break;
            int32_t addr = ldr_get32(entries + eo);
            int16_t cpg = ldr_get16(entries + eo + 4);
            if (cpg <= 0) break;
            ldr_fs.filemap[ld_index].address = addr;
            ldr_fs.filemap[ld_index].cpages = cpg;
            abs_page += cpg;
            ld_index++;
            if (abs_page > ldr_fs.last_page) goto fm_done;
        }
        /* fwdlink is int4 at offset 16 in pagelabel/tag */
        int32_t fwdlink = ldr_get32(tag_buf + 16);
        if (fwdlink <= 0) break;
        map_page = fwdlink;
        fmap_offset = 0;
    }
fm_done:
    fprintf(stderr, "LDR_FS: filemap %d entries, last_page=%d\n",
            ld_index, (int)ldr_fs.last_page);
    return ld_index > 0;
}

static bool ldr_find_position(int32_t page, int32_t *blk, int32_t *len) {
    int32_t ap = 0;
    for (int i = 0; i < LDR_MAP_MAX; i++) {
        if (ldr_fs.filemap[i].cpages <= 0) break;
        int32_t end = ap + ldr_fs.filemap[i].cpages;
        if (page < end) {
            *blk = ldr_fs.filemap[i].address + (page - ap);
            *len = end - page;
            return true;
        }
        ap = end;
    }
    return false;
}

static bool ldr_fillbuf(lisa_t *lisa, int32_t byte_addr) {
    int bufsize = ldr_fs.data_size > 0 ? ldr_fs.data_size : 512;
    int32_t page = byte_addr / bufsize;
    if (page < 0 || page > ldr_fs.last_page) return false;
    ldr_fs.next_byte = byte_addr - page * bufsize;
    if (page != ldr_fs.curr_page) {
        int32_t block, length;
        if (!ldr_find_position(page, &block, &length)) return false;
        if (!ldr_read_page(lisa, block, ldr_fs.buf)) return false;
        ldr_fs.curr_page = page;
    }
    return true;
}

static uint8_t ldr_getbyte(lisa_t *lisa) {
    int bufsize = ldr_fs.data_size > 0 ? ldr_fs.data_size : 512;
    if (ldr_fs.next_byte >= bufsize)
        ldr_fillbuf(lisa, (ldr_fs.curr_page + 1) * bufsize);
    uint8_t val = ldr_fs.buf[ldr_fs.next_byte];
    ldr_fs.next_byte++;
    return val;
}

static int16_t ldr_getword(lisa_t *lisa) {
    uint8_t hi = ldr_getbyte(lisa);
    uint8_t lo = ldr_getbyte(lisa);
    return (int16_t)((hi << 8) | lo);
}

static int32_t ldr_getlong(lisa_t *lisa) {
    int16_t hi = ldr_getword(lisa);
    int16_t lo = ldr_getword(lisa);
    return ((int32_t)(uint16_t)hi << 16) | (uint16_t)lo;
}

static void ldr_movemultiple(lisa_t *lisa, int32_t count, uint32_t dest) {
    int bufsize = ldr_fs.data_size > 0 ? ldr_fs.data_size : 512;
    while (count > 0) {
        int avail = bufsize - ldr_fs.next_byte;
        if (avail > count) avail = count;
        if (avail > 0) {
            /* P112: write through MMU (via lisa_mem_write8) so high
             * logical bootspace addresses (now $20xxxx range thanks to
             * the HLE GET_BOOTSPACE) land in the expected physical RAM.
             * Before P112, dests > LISA_RAM_SIZE silently dropped; we
             * tried swapping in MMU writes without the GET_BOOTSPACE
             * HLE (P110) and crashed because the compiled memory
             * manager was handing back pages that aliased kernel
             * globals. With P112's bootspace HLE those addresses now
             * land in MMU seg 16 ($200000..$207FFF physical), safely
             * below the kernel+user areas. */
            for (int i = 0; i < avail; i++)
                lisa_mem_write8(&lisa->mem, dest + i,
                                ldr_fs.buf[ldr_fs.next_byte + i]);
            dest += avail;
            count -= avail;
            ldr_fs.next_byte += avail;
        }
        if (count > 0) {
            if (!ldr_fillbuf(lisa, (ldr_fs.curr_page + 1) * bufsize)) break;
        }
    }
}

/* Find a file by scanning the s-list and reading leader page names.
 * This works for both flat-catalog and B-tree volumes without needing
 * to navigate the directory structure. */
static bool ldr_find_in_slist(lisa_t *lisa, const char *upper_name, int nlen,
                               int32_t *out_hint, int32_t *out_size) {
    int16_t start = ldr_fs.first_file;
    int16_t end = ldr_fs.empty_file;
    if (end <= start) end = ldr_fs.maxfiles;

    for (int16_t sf = start; sf < end && sf < 6000; sf++) {
        int32_t hint_addr, file_size;
        if (!ldr_find_sentry(lisa, sf, &hint_addr, &file_size)) continue;
        if (hint_addr <= 0 || file_size <= 0) continue;

        /* Read the leader page to get the filename.
         * The leader page is at hint_addr + leader_offset.
         * The filename is a Pascal string at byte 0 of the leader page. */
        int32_t leader_page = hint_addr + ldr_fs.leader_offset;
        uint8_t leader[512];
        if (!ldr_read_page(lisa, leader_page, leader)) continue;

        int fname_len = leader[0];
        if (fname_len <= 0 || fname_len > 32 || fname_len != nlen) continue;

        bool match = true;
        for (int i = 0; i < nlen; i++) {
            char c = leader[1 + i];
            if (c >= 'a' && c <= 'z') c -= 32;
            if (c != upper_name[i]) { match = false; break; }
        }
        if (match) {
            *out_hint = hint_addr;
            *out_size = file_size;
            fprintf(stderr, "LDR_FS: slist scan found '%s' sfile=%d hint=%d size=%d\n",
                    upper_name, sf, (int)hint_addr, (int)file_size);
            return true;
        }
    }
    return false;
}

static bool ldr_open_file(lisa_t *lisa, const char *name) {
    if (!ldr_fs.initialized && !ldr_fs_init(lisa)) return false;

    char upper[64];
    int nlen = (int)strlen(name);
    if (nlen > 32) nlen = 32;
    for (int i = 0; i < nlen; i++)
        upper[i] = (name[i] >= 'a' && name[i] <= 'z') ? name[i] - 32 : name[i];
    upper[nlen] = '\0';

    int bufsize = ldr_fs.data_size > 0 ? ldr_fs.data_size : 512;

    /* Strategy 1: Try the catalog (works for our cross-compiled images) */
    int32_t cat_hint, cat_size;
    bool found_in_cat = false;
    if (ldr_find_sentry(lisa, ldr_fs.rootsnum, &cat_hint, &cat_size) &&
        cat_hint > 0 && cat_size > 0 &&
        ldr_build_filemap(lisa, cat_hint, cat_size)) {
        ldr_fs.file_open = true;

        int centry_size = 54;
        for (int entry = 0; entry < ldr_fs.catentries; entry++) {
            int32_t bpos = (int32_t)entry * centry_size;
            if (!ldr_fillbuf(lisa, bpos)) break;

            uint8_t eb[64];
            int sp = ldr_fs.curr_page, sb = ldr_fs.next_byte;
            for (int i = 0; i < centry_size && i < 64; i++)
                eb[i] = ldr_getbyte(lisa);
            ldr_fs.curr_page = sp;
            ldr_fs.next_byte = sb;

            int enl = eb[0];
            if (enl <= 0 || enl > 32 || enl != nlen) continue;

            bool match = true;
            for (int i = 0; i < nlen; i++) {
                char c = eb[1+i];
                if (c >= 'a' && c <= 'z') c -= 32;
                if (c != upper[i]) { match = false; break; }
            }
            if (!match) continue;

            int16_t cetype = ldr_get16(eb + 34);
            int16_t sfile = ldr_get16(eb + 36);
            if (cetype != 3) continue; /* not fileentry */

            fprintf(stderr, "LDR_FS: catalog found '%s' sfile=%d\n", upper, sfile);

            int32_t hint_addr, file_size;
            if (!ldr_find_sentry(lisa, sfile, &hint_addr, &file_size)) continue;
            fprintf(stderr, "LDR_FS: hint=%d size=%d\n", (int)hint_addr, (int)file_size);

            if (!ldr_build_filemap(lisa, hint_addr, file_size)) continue;
            ldr_fs.file_open = true;
            ldr_fs.curr_page = -1;
            ldr_fs.next_byte = bufsize;
            found_in_cat = true;
            break;
        }
    }

    if (found_in_cat) return true;

    /* Strategy 2: Scan the s-list directly (works for real Lisa OS images
     * where the B-tree catalog may be hard to navigate) */
    fprintf(stderr, "LDR_FS: catalog search failed, scanning s-list for '%s'...\n", upper);
    int32_t hint_addr, file_size;
    if (ldr_find_in_slist(lisa, upper, nlen, &hint_addr, &file_size)) {
        if (ldr_build_filemap(lisa, hint_addr, file_size)) {
            ldr_fs.file_open = true;
            ldr_fs.curr_page = -1;
            ldr_fs.next_byte = bufsize;
            return true;
        }
    }

    fprintf(stderr, "LDR_FS: '%s' not found\n", upper);
    return false;
}

/* ========================================================================
 * Step 4a: smart ENTER_LOADER HLE
 *
 * The compiled bridge in source-STARASM2.TEXT:enter_loader performs a
 * user<->supervisor mode swap and JSRs [$204]=loader_link. We don't
 * yet run the real compiled LOADER at a non-conflicting RAM address
 * (BT_PROFILE's linked blob overlaps SYSTEM.OS at $0..$74000). Until
 * that relink happens, this HLE intercepts ENTER_LOADER at its
 * proc-entry PC and performs the requested loader operation natively
 * by routing through ldr_fs (which already walks our real Lisa
 * filesystem on disk per phase-2 step 3d).
 *
 * Stack at intercept (after caller's MOVE.L's):
 *    SP+0   retaddr
 *    SP+4   ldr_a5    (loader's A5 — ignored here)
 *    SP+8   params    (pointer to caller's `fake_parms` record)
 *
 * `fake_parms` layout (source-ldlfs.text:30, SOURCE-CD.TEXT:242):
 *    @0   error:     int2
 *    @2   opcode:    int2  (0=open,1=fill,2=byte,3=word,4=long,5=move,6=read)
 *    @4   addr:      int4
 *    @8   header:    int4
 *    @12  blok:      int4
 *    @16  count:     int4
 *    @20  result:    boolean (1 byte, 1 byte pad to align next field)
 *    @22  longvalue: int4
 *    @26  wordvalue: int2
 *    @28  bytevalue: byte (1), 1 pad
 *    @30  path:      e_name = string[32] = 34 bytes
 *    total: 64 bytes (confirming with mem reads is probably wise if
 *    things break; the record isn't declared packed). */
bool lisa_hle_enter_loader(m68k_t *cpu) {
    lisa_t *lisa = g_lisa;
    if (!lisa) return false;
    if (!ldr_fs.initialized && !ldr_fs_init(lisa)) return false;

    uint32_t sp = cpu->a[7];
    uint32_t retaddr    = lisa_mem_read32(&lisa->mem, sp);
    uint32_t ldr_a5     = lisa_mem_read32(&lisa->mem, sp + 4);
    uint32_t params_ptr = lisa_mem_read32(&lisa->mem, sp + 8);
    (void)ldr_a5;

    int16_t opcode = (int16_t)lisa_mem_read16(&lisa->mem, params_ptr + 2);

    /* Default: error=0 (success) */
    lisa_mem_write16(&lisa->mem, params_ptr + 0, 0);

    DBGSTATIC(int, el_log, 0);
    bool log = (el_log++ < 30);

    /* P110: track whether the currently open loader file is SYSTEM.CD_PROFILE,
     * so call_move can post-process the bulk code copy to rebase absolute
     * JSR.L/JMP.L targets from link-base $400 to the actual load destination.
     * Our toolchain emits only absolute-long calls for inter-proc JSR/JMP
     * (see pascal_codegen.c:3158 — opcode $4EB9), and the linked driver's
     * link base is $0 with code starting at offset $400 (first $400 bytes
     * are zero-padding the vector area; stripped in toolchain_bridge.c:~1353
     * before OBJ-wrapping). Apple's driver was linked position-independently
     * by their assembler/linker; ours isn't, so we relocate at load time. */
    static bool cd_profile_open = false;

    switch (opcode) {
        case 0: { /* call_open = LD_OPENINPUT */
            uint8_t nlen = lisa_mem_read8(&lisa->mem, params_ptr + 30);
            if (nlen > 32) nlen = 32;
            char name[33] = {0};
            for (int i = 0; i < nlen; i++)
                name[i] = (char)lisa_mem_read8(&lisa->mem, params_ptr + 31 + i);
            bool ok = ldr_open_file(lisa, name);
            /* CDD-table workaround (P94): our disk has no SYSTEM.CDD file, so
             * FIND_CDDS can't populate cdd_stuff; LOADEM then builds an empty
             * filename via CONCAT('SYSTEM.CD_', '') and fails. We know the
             * only driver we've placed on disk is SYSTEM.CD_PROFILE; when the
             * OS asks for an empty name or a name starting with 'SYSTEM.CD_'
             * with no suffix, transparently redirect to SYSTEM.CD_PROFILE.
             * This is a layered HLE — real fix is a SYSTEM.CDD builder in the
             * toolchain. See CLAUDE.md Phase 2 step 11+. */
            if (!ok && (nlen == 0 ||
                        (nlen == 10 && strncasecmp(name, "SYSTEM.CD_", 10) == 0))) {
                const char *fallback = "SYSTEM.CD_PROFILE";
                ok = ldr_open_file(lisa, fallback);
                if (log)
                    fprintf(stderr, "HLE ENTER_LOADER call_open('%s') — redirecting to '%s' -> %s\n",
                            name, fallback, ok ? "OK" : "STILL_NOT_FOUND");
                /* Write the fallback name back into cheater.path so that
                 * downstream code sees it when inspecting the record. */
                if (ok) {
                    uint8_t fbl = (uint8_t)strlen(fallback);
                    lisa_mem_write8(&lisa->mem, params_ptr + 30, fbl);
                    for (uint8_t i = 0; i < fbl; i++)
                        lisa_mem_write8(&lisa->mem, params_ptr + 31 + i,
                                        (uint8_t)fallback[i]);
                    strncpy(name, fallback, sizeof(name) - 1);
                }
            }
            lisa_mem_write8(&lisa->mem, params_ptr + 20, ok ? 1 : 0);
            /* P110: remember if this open resolved to SYSTEM.CD_PROFILE (the
             * only file whose bytes need relocation at load time). */
            cd_profile_open = ok && (strcasecmp(name, "SYSTEM.CD_PROFILE") == 0);
            if (log)
                fprintf(stderr, "HLE ENTER_LOADER call_open('%s') -> %s\n",
                        name, ok ? "OK" : "NOT_FOUND");
            break;
        }
        case 1: { /* call_fill = LD_FILLBUF */
            uint32_t byteadr = lisa_mem_read32(&lisa->mem, params_ptr + 4);
            bool ok = ldr_fillbuf(lisa, (int32_t)byteadr);
            if (!ok) lisa_mem_write16(&lisa->mem, params_ptr + 0, -1);
            if (log)
                fprintf(stderr, "HLE ENTER_LOADER call_fill(%u) -> %s\n",
                        byteadr, ok ? "OK" : "ERR");
            break;
        }
        case 2: { /* call_byte = LD_GETBYTE */
            uint8_t b = ldr_getbyte(lisa);
            lisa_mem_write8(&lisa->mem, params_ptr + 28, b);
            if (log)
                fprintf(stderr, "HLE ENTER_LOADER call_byte -> $%02X\n", b);
            break;
        }
        case 3: { /* call_word = LD_GETWORD */
            uint8_t hi = ldr_getbyte(lisa);
            uint8_t lo = ldr_getbyte(lisa);
            uint16_t w = (uint16_t)((hi << 8) | lo);
            lisa_mem_write16(&lisa->mem, params_ptr + 26, w);
            if (log)
                fprintf(stderr, "HLE ENTER_LOADER call_word -> $%04X\n", w);
            break;
        }
        case 4: { /* call_long = LD_GETLONG */
            uint32_t v = 0;
            for (int i = 0; i < 4; i++)
                v = (v << 8) | ldr_getbyte(lisa);
            lisa_mem_write32(&lisa->mem, params_ptr + 22, v);
            if (log)
                fprintf(stderr, "HLE ENTER_LOADER call_long -> $%08X\n", v);
            break;
        }
        case 5: { /* call_move = LD_MOVEMULTIPLE */
            uint32_t count = lisa_mem_read32(&lisa->mem, params_ptr + 16);
            uint32_t dest  = lisa_mem_read32(&lisa->mem, params_ptr + 4);
            /* P111 diag: for driver loads, show the MMU segment state for
             * dest — phys translation, SOR, SLR, changed flag. Tells us
             * whether seg 102 (for $CC____ destinations) is configured
             * and where its physical backing lives. */
            if (cd_profile_open) {
                int seg = (dest >> 17) & 0x7F;
                int ctx = lisa->mem.current_context;
                mmu_segment_t *s = &lisa->mem.segments[ctx][seg];
                uint32_t phys_base = ((uint32_t)s->sor << 9);
                uint32_t phys_dest = phys_base + (dest & 0x1FFFF);
                fprintf(stderr,
                        "P111 MMU: dest=$%06X seg=%d ctx=%d SOR=$%03X SLR=$%03X "
                        "chg=$%X phys_base=$%06X phys_dest=$%06X RAM_SIZE=$%X\n",
                        dest, seg, ctx, s->sor, s->slr, s->changed,
                        phys_base, phys_dest, LISA_RAM_SIZE);
            }
            ldr_movemultiple(lisa, (int32_t)count, dest);
            if (log)
                fprintf(stderr, "HLE ENTER_LOADER call_move(%u bytes -> $%06X)\n",
                        count, dest);
            /* P110: relocate driver code after the bulk copy. Scan for
             * absolute-long JSR ($4EB9) / JMP ($4EF9) / LEA ($41F9..$4FF9) /
             * MOVE.L #addr,... / PEA.L ($4879) / whose target falls inside
             * the original linked.bin range [$400, $400 + count); rebase by
             * fixup = dest - $400. Scan is byte-aligned because driver code
             * is 2-byte aligned, but we step by 2 bytes since all 68k
             * instructions are 2-byte aligned. Our codegen only emits
             * these absolute-long forms for inter-proc refs (see
             * pascal_codegen.c:2184/3158 and asm68k.c emission of JMP.L
             * for symbolic targets), and driver data is typically
             * 16-bit-aligned integers/pointers, so false-positive risk
             * is low. If we see a scan hit on a data word, this HLE is
             * wrong and we need the real fix (codegen PC-relative). */
            /* P112: reloc scan activated. With the GET_BOOTSPACE HLE
             * returning MMU-seg-16 addresses and ldr_movemultiple now
             * writing via MMU, the driver bytes land safely and the
             * scan sees the real code. Rebases ~70 absolute-long
             * JSR/JMP/LEA/PEA targets per CD_PROFILE load from link-
             * base $400 to the actual load destination, making the
             * compiled driver position-correct. */
#if 1
            if (cd_profile_open && count >= 100) {
                uint32_t link_base = 0x400;
                uint32_t link_end  = link_base + count;
                uint32_t fixup     = dest - link_base;
                uint32_t patched   = 0;
                for (uint32_t off = 0; off + 6 <= count; off += 2) {
                    uint16_t op = lisa_mem_read16(&lisa->mem, dest + off);
                    /* P118: restrict to UNAMBIGUOUS code-pointer opcodes.
                     * MOVE.L #imm,Dn ($203C) and MOVE.L #imm,-(SP) ($2F3C)
                     * are used by codegen for BOTH code addresses AND data
                     * literals (e.g. `num_bloks := 9720` emits MOVE.L
                     * #$25F8,D0 — and $25F8 falls inside driver link
                     * range, so the scanner patched it to $209600 and
                     * poisoned ext_diskconfig.num_bloks). Drop those
                     * two patterns. JSR/JMP/PEA/LEA only take CODE
                     * targets, so those remain safe. */
                    bool is_abs_long =
                        op == 0x4EB9 ||                  /* JSR abs.L */
                        op == 0x4EF9 ||                  /* JMP abs.L */
                        op == 0x4879 ||                  /* PEA abs.L */
                        ((op & 0xF1FF) == 0x41F9);       /* LEA abs.L,An */
                    /* P117: enforce is_abs_long. Earlier code declared
                     * the flag but never consulted it — causing 43/160
                     * false-positive patches per driver load, including
                     * bytes inside PROF_INIT's prolog (site $20A75C,
                     * op=$00A0), which corrupted `MOVE.B #$3B,IER(A3)`
                     * and sent the CPU to an ILLEGAL at $20A768 during
                     * the HDINIT dispatch. The original operand-skip
                     * that ran unconditionally also hid non-opcode sites
                     * from re-examination on the next step. */
                    if (!is_abs_long) continue;
                    uint32_t target = lisa_mem_read32(&lisa->mem, dest + off + 2);
                    if (target < link_base || target >= link_end) continue;
                    uint32_t new_target = target + fixup;
                    lisa_mem_write32(&lisa->mem, dest + off + 2, new_target);
                    patched++;
                    /* skip the 4-byte operand we just rewrote so we don't
                     * re-examine operand bytes as potential opcodes. */
                    off += 4;
                }
                fprintf(stderr,
                        "P110: CD_PROFILE relocation — %u sites rebased, "
                        "fixup=$%06X (dest=$%06X, link_base=$%04X, count=%u)\n",
                        patched, fixup, dest, link_base, count);
                /* One-shot: cd_profile_open remains true only for the first
                 * code block load; reset after fixup. */
                cd_profile_open = false;
            }
#endif
            (void)cd_profile_open;  /* silence unused-var while gate is off */
            break;
        }
        case 6: { /* call_read = LD_READSEQ(block, destination, pages).
                    source-ldlfs.text:794 does
                    READ_SEQ(err, driveselect, block0+blok, count,
                             ptr1^=data, ptr2^=pagelabel). block0 is
                    the MDDF disk block = BOOT_TRACK_BLOCKS for us. */
            uint32_t dest  = lisa_mem_read32(&lisa->mem, params_ptr + 4);
            uint32_t hdr   = lisa_mem_read32(&lisa->mem, params_ptr + 8);
            uint32_t blok  = lisa_mem_read32(&lisa->mem, params_ptr + 12);
            uint32_t count = lisa_mem_read32(&lisa->mem, params_ptr + 16);

            if (!lisa->profile.mounted || !lisa->profile.data) {
                lisa_mem_write16(&lisa->mem, params_ptr + 0, -1);
                break;
            }
            uint32_t disk_start = BOOT_TRACK_BLOCKS + blok;
            uint32_t last_tag_off = 0;
            uint32_t bytes_copied = 0;
            for (uint32_t p = 0; p < count; p++) {
                uint32_t block = disk_start + p;
                size_t off = (size_t)block * PROFILE_BLOCK_SIZE;
                if (off + PROFILE_BLOCK_SIZE > lisa->profile.data_size) {
                    lisa_mem_write16(&lisa->mem, params_ptr + 0, -1);
                    break;
                }
                /* Copy 512-byte data portion. */
                for (uint32_t i = 0; i < PROFILE_DATA_SIZE; i++) {
                    lisa_mem_write8(&lisa->mem, dest + bytes_copied + i,
                                    lisa->profile.data[off + PROFILE_TAG_SIZE + i]);
                }
                bytes_copied += PROFILE_DATA_SIZE;
                last_tag_off = (uint32_t)off;
            }
            /* Write last block's 20-byte tag into caller's 24-byte
             * pagelabel buffer, zero-padding the trailing 4 bytes
             * (bkwdlink — absent from the physical 20-byte tag). */
            if (hdr != 0) {
                for (int i = 0; i < PROFILE_TAG_SIZE; i++)
                    lisa_mem_write8(&lisa->mem, hdr + i,
                                    lisa->profile.data[last_tag_off + i]);
                for (int i = PROFILE_TAG_SIZE; i < 24; i++)
                    lisa_mem_write8(&lisa->mem, hdr + i, 0);
            }
            if (log)
                fprintf(stderr,
                        "HLE ENTER_LOADER call_read(blok=%u count=%u -> $%06X, hdr=$%06X)\n",
                        blok, count, dest, hdr);
            break;
        }
        default:
            /* Unknown opcode — signal error. */
            lisa_mem_write16(&lisa->mem, params_ptr + 0, -1);
            if (log)
                fprintf(stderr, "HLE ENTER_LOADER unknown opcode=%d (marking error)\n",
                        opcode);
            break;
    }

    /* Pop retaddr + 8 bytes of args, return as the compiled bridge would. */
    cpu->a[7] += 12;
    cpu->pc = retaddr;
    cpu->cycles += 40;
    return true;
}

/* ========================================================================
 * COPS queue management
 * ======================================================================== */

static void cops_queue_init(cops_queue_t *q) {
    q->head = q->tail = q->count = 0;
}

static void cops_enqueue(cops_queue_t *q, uint8_t byte) {
    if (q->count >= COPS_QUEUE_SIZE) return;
    q->queue[q->tail] = byte;
    q->tail = (q->tail + 1) % COPS_QUEUE_SIZE;
    q->count++;

    /* Trigger VIA2 CA1 interrupt when COPS has data */
    if (g_lisa) {
        via_trigger_ca1(&g_lisa->via2);
    }
}

static uint8_t cops_dequeue(cops_queue_t *q) {
    if (q->count == 0) return 0;
    uint8_t val = q->queue[q->head];
    q->head = (q->head + 1) % COPS_QUEUE_SIZE;
    q->count--;
    return val;
}

/* ========================================================================
 * Memory callback bridge (CPU -> Memory system)
 * ======================================================================== */


uint32_t g_hle_smt_base = 0;

void lisa_hle_prog_mmu(uint32_t domain, uint32_t index,
                       uint32_t count, uint32_t smt_base) {
    if (!g_lisa) return;
    lisa_mem_t *mem = &g_lisa->mem;

    for (uint32_t i = 0; i < count; i++) {
        uint32_t seg = index + i;
        if (seg >= MMU_NUM_SEGMENTS) break;

        uint32_t entry_addr = (smt_base + domain * 512 + seg * 4) & 0xFFFFFF;
        uint16_t origin = (mem->ram[entry_addr] << 8) | mem->ram[entry_addr + 1];
        uint8_t access = mem->ram[entry_addr + 2];
        uint8_t limit = mem->ram[entry_addr + 3];

        /* Real Lisa DO_AN_MMU asm (source-LDASM.TEXT:403-411) applies a
         * hardware adjustment for stack-type segments before writing the
         * SOR/SLR registers:
         *   if access = mmustack ($6) then
         *     if length = 0 then length := $100  (meaning full 128KB)
         *     origin := origin + length - hw_adjust   (hw_adjust = $100)
         *     length := length - 1
         *
         * This places the stack at the TOP of the 128KB logical window so
         * that USP = MMU_Base(stackmmu+1) - small_offset correctly maps to
         * phys = memaddr*512 + (seg_size - small_offset) — i.e. within the
         * allocated stack pages. Without the adjustment, the user-mode
         * stack pointer (which Build_Stack places near the top of the
         * logical window) translates to phys way past the end of the
         * allocated stack, reading uninitialized zeros and crashing on
         * the first RTS.
         *
         * Our previous HLE stored `sor = origin` directly, missing this
         * adjustment — the cause of "Bug C" (SYSTEM_ERROR(10201) in
         * Initiate's RTS). Apply the same transform DO_AN_MMU does. */
        uint16_t length = limit;
        uint16_t sor;
        if (access == 0x6 /* mmustack */) {
            if (length == 0) length = 0x100;   /* 0 encodes full 128KB = 256 pages */
            sor = (uint16_t)(origin + length - 0x100);
            length = (uint16_t)(length - 1);
        } else {
            sor = origin;
        }
        uint16_t slr = ((uint16_t)access << 8) | (uint8_t)length;

        if (domain < 4) {
            int ctx = 1 + (int)domain;
            if (ctx >= MMU_NUM_CONTEXTS) ctx = MMU_NUM_CONTEXTS - 1;
            if (seg == 85 || ((sor & 0xFFF) == 0 && seg > 2 && seg < 126)) {
                extern uint32_t g_last_cpu_pc;
                fprintf(stderr,
                        "HLE-PROG-MMU: PC=$%06X dom=%u seg=%u sor=$%03X slr=$%03X "
                        "smt=$%06X entry=$%06X raw=%02X %02X %02X %02X\n",
                        g_last_cpu_pc, domain, seg, sor & 0xFFF, slr & 0xFFF,
                        smt_base, entry_addr,
                        mem->ram[entry_addr], mem->ram[entry_addr + 1],
                        mem->ram[entry_addr + 2], mem->ram[entry_addr + 3]);
            }
            mem->segments[ctx][seg].sor = sor & 0xFFF;
            mem->segments[ctx][seg].slr = slr & 0xFFF;
            mem->segments[ctx][seg].changed = 3;
            if (ctx == 1)
                mem->segments[0][seg] = mem->segments[1][seg];
            if (seg == 84 || seg == 126 || seg == 127) {
                for (int c = 0; c < MMU_NUM_CONTEXTS; c++)
                    if (c != ctx) mem->segments[c][seg] = mem->segments[ctx][seg];
            }
        }
    }
}

/* The MMU picks its register set from the CPU's S bit on every bus cycle. */
static lisa_mem_t *cpu_mem(void) {
    lisa_mem_set_supervisor(&g_lisa->mem, (g_lisa->cpu.sr & SR_SUPERVISOR) != 0);
    return &g_lisa->mem;
}

static void mem_bus_fault_cb(uint32_t addr, bool write) {
    m68k_bus_error(&g_lisa->cpu, addr, write);
}

static uint8_t mem_read8_cb(uint32_t addr) {
    return lisa_mem_read8(cpu_mem(), addr);
}

static uint16_t mem_read16_cb(uint32_t addr) {
    return lisa_mem_read16(cpu_mem(), addr);
}

static uint32_t mem_read32_cb(uint32_t addr) {
    return lisa_mem_read32(cpu_mem(), addr);
}

static void mem_write8_cb(uint32_t addr, uint8_t val) {
    lisa_mem_write8(cpu_mem(), addr, val);
}

static void mem_write16_cb(uint32_t addr, uint16_t val) {
    lisa_mem_write16(cpu_mem(), addr, val);
}

static void mem_write32_cb(uint32_t addr, uint32_t val) {
    lisa_mem_write32(cpu_mem(), addr, val);
}

/* ========================================================================
 * I/O space handler
 * ======================================================================== */

/* The retrace signal stays active for the vertical blanking interval;
 * roughly a tenth of the frame. */
#define VRETRACE_ACTIVE_CYCLES (LISA_CYCLES_PER_FRAME / 10)

static void vretrace_latch_set(lisa_t *lisa) {
    lisa->mem.vretrace_irq = true;
    lisa->irq_vretrace = 1;
    m68k_set_irq(&lisa->cpu, lisa->irq_via2 ? 2 : 1);
}

/* $E018 (VTIRDIS) resets and disables the retrace interrupt; $E01A
 * (VTIRENB) re-enables it. Any access, read or write, triggers the latch.
 * The latch is level-sensitive: re-enabling while the retrace is still in
 * progress sets it again at once. LisaBug's startup check depends on this
 * (an instantly-clearing bit makes it halt). */
static void vretrace_latch_access(lisa_t *lisa, uint32_t offset) {
    if (offset <= 0xE019) {
        lisa->mem.vretrace_enabled = false;
        lisa->mem.vretrace_irq = false;
        lisa->irq_vretrace = 0;
        int level = 0;
        if (lisa->irq_via1 || lisa->irq_floppy) level = 1;
        if (lisa->irq_via2) level = 2;
        m68k_set_irq(&lisa->cpu, level);
    } else {
        lisa->mem.vretrace_enabled = true;
        if ((uint32_t)lisa->cpu.total_cycles - lisa->vretrace_start_cycle < VRETRACE_ACTIVE_CYCLES)
            vretrace_latch_set(lisa);
    }
}

/* Parameter memory as the boot sees it at power-up; layout documented at
 * the $FCC181 read below. */
static const uint8_t default_pram[FDC_PRAM_SIZE] = {
    0x00, 0x04,  /* [0-1]   version = 4 (cd_pm_version) */
    0x00, 0x01,  /* [2-3]   timestamp */
    0x27,        /* [4]     bootVol=2, normCont=7 */
    0x33,        /* [5]     dimCont=3, beepVol=3 */
    0xE3,        /* [6]     mouseOn=1, extMem=1, scaleMouse=1, pad=0, doubleClick=3 */
    0x33,        /* [7]     fadeDelay=3, beginRepeat=3 */
    0x30,        /* [8]     subRepeat=3, pad=0 */
    0x01,        /* [9]     cdCount=1 (one CDD entry follows) */
    0xAE,        /* [10]    CDD[0].byte0 = slot=cd_paraport=10, chan=emptychan=7, idsize=0 */
    0xF8,        /* [11]    CDD[0].byte1 = dev=emptydev=31, nExt=0, idHi=0 */
    0x22,        /* [12]    CDD[0].byte2 = driverID=34 (ProFile) */
    0xF0,        /* [13]    terminator: pm_slot=15 */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* [14-29] */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* [30-45] */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,     /* [46-59] */
    0x00, 0x00,  /* [60-61] mem_loss */
    /* [62-63] checksum: XOR of all 32 big-endian words must = 0.
     * Words: 0004 0001 2733 E333 3001 AEF8 22F0 0000..0000 ????
     * 0x0004 ^ 0x0001 ^ 0x2733 ^ 0xE333 ^ 0x3001 ^ 0xAEF8 ^ 0x22F0 = 0x780C
     * so checksum word = 0x780C. */
    0x78, 0x0C,
};

/* The 6504's RAM also holds parameter memory, which survives power-off on
 * a real machine; seed it with a valid configuration. */
static void fdc_power_up(lisa_t *lisa) {
    /* Apple's SYSTEM.CDD numbers the ProFile driver 35 (34 is the 2-Port
     * Card); patch the ID and redo the XOR checksum. */
    enum { PM_DRIVER_ID = 12, PM_CHECKSUM = 62, APPLE_PROFILE_ID = 35 };
    uint8_t pm[FDC_PRAM_SIZE];
    memcpy(pm, default_pram, sizeof pm);
    pm[PM_DRIVER_ID] = APPLE_PROFILE_ID;
    uint8_t hi = 0, lo = 0;
    for (int i = 0; i < PM_CHECKSUM; i += 2) { hi ^= pm[i]; lo ^= pm[i + 1]; }
    pm[PM_CHECKSUM] = hi;
    pm[PM_CHECKSUM + 1] = lo;

    fdc_init(&lisa->fdc, FDC_ROM_ID_LISA_2_5);
    memcpy(&lisa->fdc.ram[FDC_PRAM], pm, sizeof pm);
    lisa->irq_floppy = 0;
}

/* FDIR shares interrupt level 1 with VIA1 and the retrace latch. */
static void fdc_sync_irq(lisa_t *lisa) {
    lisa->irq_floppy = fdc_fdir(&lisa->fdc) ? 1 : 0;
    int level = 0;
    if (lisa->irq_vretrace || lisa->irq_via1 || lisa->irq_floppy) level = 1;
    if (lisa->irq_via2) level = 2;
    m68k_set_irq(&lisa->cpu, level);
}

static uint8_t io_read_cb(uint32_t offset) {
    {
        DBGSTATIC(int, io_trace, 0);
        extern uint32_t g_last_cpu_pc;
        uint32_t pc = g_last_cpu_pc & 0xFFFFFF;
        io_trace++;
        /* Log I/O reads from SYSTEM.LLD area or late in boot */
        if (io_trace <= 5 || (pc >= 0x200000 && io_trace <= 50) || (io_trace > 100000 && io_trace <= 100005)) {
            fprintf(stderr, "IO_READ[%d]: offset=$%04X PC=$%06X\n", io_trace, offset, pc);
        }
    }
    lisa_t *lisa = g_lisa;

    /* VIA1 - parallel/ProFile ($FCD800-$FCDCFF with aliases).
     * VIA1 uses RS0-RS3 from CPU A3-A6 — register stride is 8 bytes.
     * Per libhw-DRIVERS: PORTB1=$00, PORTA1=$08, DDRB1=$10, ..., IFR1=$68,
     * IER1=$70. So register = (offset >> 3) & 0xF. */
    if (offset >= 0xD800 && offset < 0xDC00) {
        uint8_t reg = (offset >> 3) & 0xF;
        return via_read(&lisa->via1, reg);
    }

    /* VIA2 - keyboard/COPS ($FCDD00-$FCDEFF with aliases) */
    if (offset >= 0xDC00 && offset < 0xE000) {
        uint8_t reg = (offset >> 1) & 0xF;
        uint8_t val = via_read(&lisa->via2, reg);
        DBGSTATIC(int, v2trace, 0);
        if (v2trace < 30) {
            extern uint32_t g_last_cpu_pc;
            v2trace++;
            fprintf(stderr, "VIA2_RD[%d]: reg=%d val=$%02X ddra=$%02X PC=$%06X\n",
                    v2trace, reg, val, lisa->via2.ddra, g_last_cpu_pc & 0xFFFFFF);
        }
        return val;
    }

    if (lisa->faithful_hw && offset >= 0xE018 && offset <= 0xE01B) {
        vretrace_latch_access(lisa, offset);
        return 0xFF;
    }

    if (lisa->faithful_hw && offset >= FDC_IO_BASE && offset < FDC_IO_BASE + FDC_IO_SIZE)
        return fdc_read(&lisa->fdc, offset - FDC_IO_BASE);

    /* Vertical retrace acknowledge — reading clears the IRQ */
    if (offset >= 0xE018 && offset <= 0xE019) {
        lisa->mem.vretrace_irq = false;
        lisa->irq_vretrace = 0;
        /* Recalculate IRQ level */
        int level = 0;
        if (lisa->irq_via1 || lisa->irq_floppy) level = 1;
        if (lisa->irq_via2) level = 2;  /* VIA2/COPS is IRQ level 2 on Lisa */
        m68k_set_irq(&lisa->cpu, level);
        return lisa->mem.vretrace_irq ? 0x80 : 0x00;
    }

    /* Hardware status register ($FCF800-$FCF8FF)
     * Bit 7: Unused (always 1)
     * Bit 6: Inverse video (1 = normal, 0 = inverse)
     * Bit 5: CSYNC (horizontal sync, toggles with video timing)
     * Bit 4: Video bit (current display pixel)
     * Bit 3: Bus timeout error (0 = no error)
     * Bit 2: Vertical retrace (1 = in retrace)
     * Bit 1: Hard memory error (1 = no error, active low)
     * Bit 0: Soft memory error (1 = no error, active low) */
    if (offset >= 0xF800 && offset < 0xF900) {
        uint8_t status = 0x00;
        status |= 0x80;  /* Bit 7: unused, always 1 */
        status |= 0x40;  /* Bit 6: normal video (not inverse) */
        /* Bit 5: CSYNC — toggle based on frame count for realism */
        if (lisa->total_frames & 1) status |= 0x20;
        /* Bit 4: video bit — always 0 (black pixel) */
        /* Bit 3: no bus timeout */
        /* Bit 2: Vertical retrace.
         * Per Lisa_Source/LISA_OS/OS/source-SERNUM (line 87-94): bit 2 is
         * ACTIVE LOW. BTST #2/BEQ waits with "BEQ vretrace-occurred", so
         * bit=0 means in retrace. Default high (not retrace), clear for
         * the last 10% of the frame. */
        if (lisa->faithful_hw) {
            /* Bit 2 is the latched retrace interrupt, active low; LIBHW's
             * Level1 handler loops on it until its VertReset write lands. */
            if (!lisa->mem.vretrace_irq) status |= 0x04;
        } else {
            uint64_t pos = lisa->cpu.total_cycles % (uint64_t)LISA_CYCLES_PER_FRAME;
            if (pos < (uint64_t)(LISA_CYCLES_PER_FRAME * 9 / 10))
                status |= 0x04;  /* NOT in vretrace (first 90% of frame) */
        }
        status |= 0x02;  /* Bit 1: no hard memory error */
        status |= 0x01;  /* Bit 0: no soft memory error */
        return status;
    }

    /* Contrast */
    if (offset == 0xD01C) {
        return lisa->mem.contrast;
    }

    /* I/O board type register ($FCC031) — determines Lisa model.
     * Return 0 → iob_lisa (Lisa 1 with parallel ProFile).
     * With bootdev=2, FIND_BOOT maps this to cd_paraport.
     * Previous value 0x80 (-128) → iob_pepsi → cd_intdisk which requires
     * different driver loading that our HLE doesn't support yet. */
    if (offset == 0xC031) {
        return 0x00;  /* 0 (positive) → iob_lisa */
    }

    /* Internal disk type register ($FCC015) — 0=twiggy, nonzero=Sony/ProFile.
     * With iob_lisa, this isn't checked for iomodel determination. */
    if (offset == 0xC015) {
        return 0x00;  /* 0 = twiggy (default for Lisa 1) */
    }

    /* COPS parameter memory ($FCC181-$FCC1FF) — read via MOVEP.L in INIT_READ_PM
     * (see source-STARASM2.TEXT init_read_pm). MOVEP reads every other byte
     * starting at $FCC181, advancing A2 by 8 per MOVEP.L (16 iterations = 64 bytes).
     *
     * Phase 1 (PMEM layer): populate with a valid parameter-memory snapshot
     * that says "ProFile on parallel port is the sole configured CD". This lets
     * INIT_CONFIG set pm_good=true, then FIND_PM_IDS in INIT_BOOT_CDS finds a
     * matching driverID for cd_paraport and returns true — replacing the old
     * 10738 suppression with an actual PMEM contents layer.
     *
     * PM layout (source-PMEM.TEXT pMemRec header):
     *   [0-1]  pm_version   (big-endian word)  = cd_pm_version = 4
     *   [2-3]  pm_timestamp
     *   [4]    pm_BootVol(7-4) / pm_NormCont(3-0)
     *   [5]    pm_DimCont(7-4) / pm_BeepVol(3-0)
     *   [6]    bits: mouseOn:1 extendMem:1 scaleMouse:1 pad:1 doubleClick:4
     *   [7]    pm_FadeDelay(7-4) / pm_BeginRepeat(3-0)
     *   [8]    pm_SubRepeat(7-4) / pm_pad2(3-0)
     *   [9]    pm_cdCount
     *   [10-59] pm_DevConfig — packed CDD entries, terminated by pm_slot=15
     *   [60-61] pm_MEM_LOSS
     *   [62-63] pm_Checksum (XOR of all 32 words must equal 0)
     *
     * Packed CDD entry (source-CDCONFIGASM.TEXT pack_pm):
     *   byte 0: [slot:4][chan:3][idsize:1]
     *   byte 1: [dev:5][nExtWords:2][idHiBit:1]
     *   byte 2: driverID low 8 bits (for idsize=0, short form)
     *
     * PM storage uses the INTERNAL form per DRIVERDEFS:79 (cd_paraport=10,
     * 0-based). GetNxtConfig converts pm_slot → pos.slot = pm_slot+1 (external,
     * syscall.text:80, cd_paraport=11), then FIND_PM_IDS calls MAKE_INTERNAL
     * which subtracts 1 back to 10 for comparison against
     * for_pos[i].boot_slot = cd_paraport (also DRIVERDEFS internal = 10).
     *
     * For cd_paraport=10, emptychan=7, emptydev=31, driverID=34, no extension
     * words, short form:
     *   byte 10 = 0xAE  (slot=10=1010, chan=7=111, idsize=0)
     *   byte 11 = 0xF8  (dev=31=11111, nExt=0=00, idHi=0)
     *   byte 12 = 0x22  (driverID=34)
     *   byte 13 = 0xF0  (terminator: pm_slot=15)
     */
    if (offset >= 0xC181 && offset <= 0xC1FF) {
        int byte_idx = (offset - 0xC181) / 2;
        if (byte_idx < 0 || byte_idx >= 64) return 0;
        return default_pram[byte_idx];
    }

    /* Disk controller shared memory */
    if (offset < 0x2000) {
        return 0;
    }

    return 0xFF;
}

static void io_write_cb(uint32_t offset, uint8_t val) {
    lisa_t *lisa = g_lisa;

    /* VIA1 ($FCD800-$FCDCFF with aliases) — stride 8 (see read path). */
    if (offset >= 0xD800 && offset < 0xDC00) {
        uint8_t reg = (offset >> 3) & 0xF;
        via_write(&lisa->via1, reg, val);
        return;
    }

    /* VIA2 ($FCDC00-$FCDEFF with aliases) */
    if (offset >= 0xDC00 && offset < 0xE000) {
        uint8_t reg = (offset >> 1) & 0xF;
        via_write(&lisa->via2, reg, val);
        return;
    }

    if (lisa->faithful_hw && offset >= 0xE018 && offset <= 0xE01B) {
        vretrace_latch_access(lisa, offset);
        return;
    }

    if (lisa->faithful_hw && offset >= FDC_IO_BASE && offset < FDC_IO_BASE + FDC_IO_SIZE) {
        fdc_write(&lisa->fdc, offset - FDC_IO_BASE, val);
        fdc_sync_irq(lisa);
        return;
    }

    /* Vertical retrace acknowledge — writing also clears */
    if (offset >= 0xE018 && offset <= 0xE019) {
        lisa->mem.vretrace_irq = false;
        lisa->irq_vretrace = 0;
        int level = 0;
        if (lisa->irq_via1 || lisa->irq_floppy) level = 1;
        if (lisa->irq_via2) level = 2;  /* VIA2/COPS is IRQ level 2 on Lisa */
        m68k_set_irq(&lisa->cpu, level);
        return;
    }

    /* Contrast latch */
    if (offset == 0xD01C) {
        lisa->mem.contrast = val;
        return;
    }

    /* Video page latch — main FB at $1F8000, alt FB at $1F0000. */
    if (lisa->faithful_hw && offset >= 0xE800 && offset < 0xE900) {
        /* The latch holds the screen's 32 KB page number. */
        uint32_t addr = (uint32_t)val * 0x8000;
        if (addr + 0x8000 > LISA_RAM_SIZE) {
            fprintf(stderr, "VIDEO-LATCH: page $%02X is outside RAM; display unchanged\n", val);
            return;
        }
        if (addr != lisa->mem.video_addr)
            fprintf(stderr, "VIDEO-LATCH: screen at $%06X\n", addr);
        lisa->mem.video_addr = addr;
        lisa->mem.video_alt = (addr != 2 * 1024 * 1024 - 0x8000);
        return;
    }
    if (offset >= 0xE800 && offset < 0xE900) {
        lisa->mem.video_alt = (val & 1) != 0;
        lisa->mem.video_addr = lisa->mem.video_alt
            ? (2 * 1024 * 1024 - 0x10000)
            : (2 * 1024 * 1024 - 0x8000);
        return;
    }

    /* MMU setup mode set/reset */
    if (offset == 0xE010) {
        lisa->mem.setup_mode = true;
        return;
    }
    if (offset == 0xE012) {
        lisa->mem.setup_mode = false;
        return;
    }

    /* Loader trap port ($FCC100) — the ROM loader stub writes the
     * fake_parms pointer here to request disk I/O from the emulator.
     * This is called byte-by-byte by the MOVE.L instruction, so we
     * accumulate 4 bytes into a 32-bit address. The actual operation
     * triggers on the last byte (offset 0xC103). */
    if (offset >= 0xC100 && offset <= 0xC103) {
        DBGSTATIC(uint32_t, loader_parms_addr, 0);
        int byte_pos = offset - 0xC100;
        loader_parms_addr &= ~(0xFFU << (24 - byte_pos * 8));
        loader_parms_addr |= ((uint32_t)val << (24 - byte_pos * 8));

        if (byte_pos == 3) {
            /* All 4 bytes received — process the loader call.
             * fake_parms layout (from SOURCE-CD.TEXT):
             *   offset 0: error (2 bytes, integer)
             *   offset 2: opcode (2 bytes, integer)
             *   offset 4: addr (4 bytes, longint)
             *   offset 8: header (4 bytes, longint)
             *   offset 12: blok (4 bytes, longint)
             *   offset 16: count (4 bytes, longint)
             *   offset 20: result (2 bytes, boolean — Pascal boolean = 2 bytes)
             *   offset 22: longvalue (4 bytes)
             *   offset 26: wordvalue (2 bytes)
             *   offset 28: bytevalue (1 byte + pad)
             *   offset 30: path (ld_filename = pascal string) */
            /* fake_parms comes in as a LOGICAL (MMU-translated) address —
             * the caller lives in user-mode code with the MMU enabled, so
             * it passes a virtual pointer. Route all reads through
             * lisa_mem_read{8,16,32} which handle the translation. */
            uint32_t pa = loader_parms_addr;
            /* Probe the first and last byte we'll touch (offset +30 for the
             * Pascal string length) to catch obviously bogus pointers. We
             * don't need an exact bound check here — the MMU will pass
             * unmapped segments through and the emulator will flag the
             * resulting out-of-range physical address. */
            (void)lisa_mem_read8(&lisa->mem, pa);
            (void)lisa_mem_read8(&lisa->mem, pa + 30);

            uint16_t opcode = lisa_mem_read16(&lisa->mem, pa + 2);
            uint32_t addr   = lisa_mem_read32(&lisa->mem, pa + 4);
            uint32_t blok   = lisa_mem_read32(&lisa->mem, pa + 12);
            uint32_t count  = lisa_mem_read32(&lisa->mem, pa + 16);

            fprintf(stderr, "LOADER TRAP: opcode=%u addr=$%08X blok=%u count=%u\n",
                    opcode, addr, (unsigned)blok, (unsigned)count);

            switch (opcode) {
                case 0: { /* call_open — open a file on boot disk */
                    /* Extract Pascal string from path field at offset 30 */
                    int path_len = lisa_mem_read8(&lisa->mem, pa + 30);
                    if (path_len > 32) path_len = 32;
                    char path_str[64];
                    for (int i = 0; i < path_len; i++)
                        path_str[i] = lisa_mem_read8(&lisa->mem, pa + 31 + i);
                    path_str[path_len] = '\0';

                    bool ok = ldr_open_file(lisa, path_str);
                    /* result at offset 20 (Pascal boolean = 2 bytes) */
                    lisa_mem_write16(&lisa->mem, pa + 20, ok ? 0x0001 : 0x0000);
                    lisa_mem_write16(&lisa->mem, pa + 0, 0);
                    fprintf(stderr, "LOADER: call_open '%s' → %s\n",
                            path_str, ok ? "OK" : "FAIL");
                    break;
                }

                case 1: { /* call_fill — position to byte offset in file */
                    bool ok = ldr_fillbuf(lisa, (int32_t)addr);
                    lisa_mem_write16(&lisa->mem, pa + 0, ok ? 0x0000 : 0x00FF);
                    break;
                }

                case 2: { /* call_byte — read next byte from file */
                    uint8_t b = ldr_getbyte(lisa);
                    lisa_mem_write8(&lisa->mem, pa + 28, b); /* bytevalue */
                    lisa_mem_write16(&lisa->mem, pa + 0, 0);
                    break;
                }

                case 3: { /* call_word — read next word from file */
                    int16_t w = ldr_getword(lisa);
                    lisa_mem_write16(&lisa->mem, pa + 26, (uint16_t)w);
                    lisa_mem_write16(&lisa->mem, pa + 0, 0);
                    break;
                }

                case 4: { /* call_long — read next longint from file */
                    int32_t l = ldr_getlong(lisa);
                    lisa_mem_write32(&lisa->mem, pa + 22, (uint32_t)l);
                    lisa_mem_write16(&lisa->mem, pa + 0, 0);
                    break;
                }

                case 5: { /* call_move — move bytes from file to memory */
                    ldr_movemultiple(lisa, (int32_t)count, addr);
                    lisa_mem_write16(&lisa->mem, pa + 0, 0);
                    fprintf(stderr, "LOADER: call_move %u bytes → $%08X\n",
                            (unsigned)count, addr);
                    break;
                }

                case 6: /* call_read — read blocks from boot disk.
                         * Original loader adds block0 to blok internally. */
                    if (lisa->profile.mounted && lisa->profile.data) {
                        if (!ldr_fs.initialized) ldr_fs_init(lisa);
                        uint32_t block0 = BOOT_TRACK_BLOCKS;
                        if (ldr_fs.initialized) {
                            /* Use geo_firstblock for page→block mapping,
                             * falling back to MDDF block position */
                            block0 = (uint32_t)ldr_fs.geo_firstblock;
                            if (block0 == 0 || block0 > (uint32_t)ldr_fs.fs_block0)
                                block0 = (uint32_t)ldr_fs.fs_block0;
                        }
                        for (uint32_t b = 0; b < count; b++) {
                            uint32_t block_num = block0 + blok + b;
                            size_t src_offset = (size_t)block_num * PROFILE_BLOCK_SIZE + PROFILE_TAG_SIZE;
                            uint32_t dst = addr + b * 512;
                            if (src_offset + 512 <= lisa->profile.data_size &&
                                dst + 512 <= LISA_RAM_SIZE) {
                                memcpy(&lisa->mem.ram[dst],
                                       lisa->profile.data + src_offset, 512);
                            } else if (dst + 512 <= LISA_RAM_SIZE) {
                                memset(&lisa->mem.ram[dst], 0, 512);
                            }
                        }
                        /* Fill header/tag data */
                        uint32_t hdr_addr = lisa_mem_read32(&lisa->mem, pa + 8);
                        if (hdr_addr > 0 && hdr_addr + PROFILE_TAG_SIZE <= LISA_RAM_SIZE) {
                            size_t tag_offset = (size_t)(block0 + blok) * PROFILE_BLOCK_SIZE;
                            if (tag_offset + PROFILE_TAG_SIZE <= lisa->profile.data_size)
                                memcpy(&lisa->mem.ram[hdr_addr],
                                       lisa->profile.data + tag_offset, PROFILE_TAG_SIZE);
                        }
                        lisa_mem_write16(&lisa->mem, pa + 0, 0);
                        fprintf(stderr, "LOADER: call_read %u blocks @%u (abs %u) → $%08X\n",
                                (unsigned)count, (unsigned)blok, (unsigned)(block0+blok), addr);
                    } else {
                        lisa_mem_write16(&lisa->mem, pa + 0, 0xFFFF);
                        fprintf(stderr, "LOADER: call_read FAIL — no disk\n");
                    }
                    break;

                default:
                    fprintf(stderr, "LOADER: unknown opcode %u\n", opcode);
                    lisa_mem_write16(&lisa->mem, pa + 0, 0xFFFF);
                    break;
            }
            loader_parms_addr = 0;
        }
        return;
    }

    /* Disk shared memory */
    if (offset < 0x2000) {
        return;
    }
}


/* ========================================================================
 * VIA callbacks
 * ======================================================================== */

/* ProFile state machine states */
#define PROF_IDLE       0   /* Waiting for command */
#define PROF_CMD        1   /* Receiving 6-byte command */
#define PROF_READING    2   /* Sending data to host */
#define PROF_WRITING    3   /* Receiving data from host */
#define PROF_STATUS     4   /* Sending status bytes */

/* VIA1 port B carries the ProFile control lines:
 *   Bit 0: OCD, input  — low when a drive is cabled up
 *   Bit 1: BSY, input  — low while the drive is busy; also wired to CA1
 *   Bit 2: DEN, output — low enables the port's data drivers
 *   Bit 3: R/W, output — high when the host reads
 *   Bit 4: CMD, output — low asserts
 * Polarities per SOURCE-PROFILEASM.TEXT (PROF_INIT, WAIT_BUSY, S1). */
#define PROF_PB_OCD  0x01
#define PROF_PB_BSY  0x02
#define PROF_PB_DEN  0x04
#define PROF_PB_CMD  0x10
/* Bit 6: DSKDIAG, input — high while the floppy controller is healthy. */
#define VIA1_PB_DSKDIAG 0x40

static void via1_sync_bsy(lisa_t *lisa) {
    via_set_ca1(&lisa->via1, !profile_bsy(&lisa->prof));
}

/* An output pin only drives its line when DDRB makes it an output. */
static bool via1_pb_low(const via6522_t *via, uint8_t bit) {
    return (via->ddrb & bit) && !(via->orb & bit);
}

static void via1_portb_write(uint8_t val, uint8_t ddr, void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    (void)val;
    (void)ddr;
    profile_set_cmd(&lisa->prof, via1_pb_low(&lisa->via1, PROF_PB_CMD),
                    lisa->via1.ora & lisa->via1.ddra);
    via1_sync_bsy(lisa);
}

static uint8_t via1_portb_read(void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    uint8_t val = 0;
    if (!lisa->prof.mounted)
        val |= PROF_PB_OCD;
    if (!profile_bsy(&lisa->prof))
        val |= PROF_PB_BSY;
    if (lisa->faithful_hw && fdc_diag(&lisa->fdc))
        val |= VIA1_PB_DSKDIAG;
    return val;
}

static void via1_porta_write(uint8_t val, uint8_t ddr, void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    (void)ddr;
    /* Only ORA writes pulse the strobe, and the drive only sees it with DEN low. */
    if (!lisa->via1.pa_handshake || !via1_pb_low(&lisa->via1, PROF_PB_DEN))
        return;
    profile_strobe_write(&lisa->prof, val);
    via1_sync_bsy(lisa);
}

static uint8_t via1_porta_read(void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    if (!via1_pb_low(&lisa->via1, PROF_PB_DEN))
        return 0xFF;
    uint8_t val = lisa->via1.pa_handshake ? profile_strobe_read(&lisa->prof)
                                          : profile_bus(&lisa->prof);
    via1_sync_bsy(lisa);
    return val;
}

/* VIA1 IRQ -> CPU IRQ level 1 */
static void via1_irq(bool state, void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    lisa->irq_via1 = state ? 1 : 0;
    /* Recalculate CPU IRQ level */
    int level = 0;
    if (lisa->irq_vretrace) level = 1;
    if (lisa->irq_via1 || lisa->irq_floppy) level = 1;
    if (lisa->irq_via2) level = 2;
    m68k_set_irq(&lisa->cpu, level);
}

/* COPS command states */
#define COPS_IDLE       0
#define COPS_CMD_RECV   1

/* VIA2 port B: COPS interface
 *   Bit 0: COPS data available (for interrupt)
 *   Bit 4: CRDY - COPS ready for command (1=ready, 0=busy)
 */
static void via2_portb_write(uint8_t val, uint8_t ddr, void *ctx) {
    /* COPS reset/control — bit 0 can be used to reset COPS */
    lisa_t *lisa = (lisa_t *)ctx;
    if ((ddr & 0x01) && !(val & 0x01)) {
        /* COPS reset — queue a keyboard ID response */
        cops_enqueue(&lisa->cops_rx, 0x80);  /* Reset indicator */
        cops_enqueue(&lisa->cops_rx, 0x2F);  /* Keyboard ID: US layout */
    }
}

static uint8_t via2_portb_read(void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    /* VIA2 Port B: COPS interface (from Lisa OS source COPSCMD)
     * Bit 0: Data available from COPS
     * Bit 1-3: Volume control (output)
     * Bit 4: (unused input, reads as 0)
     * Bit 5: Parity reset (output)
     * Bit 6: CRDY — COPS ready for command (1=ready, 0=busy processing)
     * Bit 7: Controller reset (output)
     *
     * COPSCMD protocol:
     *   1. Check CRDY=1 (ready for command)
     *   2. Write command to port A
     *   3. Check CRDY=1 (sanity check, should still be 1)
     *   4. Poll 16 times for CRDY=0 (COPS accepted command)
     *   5. When CRDY=0, set DDRA to output, spin, set back to input
     */
    uint8_t val = 0;

    /* Bit 0: data available from COPS */
    if (lisa->cops_rx.count > 0)
        val |= 0x01;

    /* Bit 4: FDIR, the floppy controller's interrupt request. */
    if (lisa->irq_floppy)
        val |= 0x10;

    /* Bit 6: CRDY — COPS ready for command.
     * After a command is written (via porta_write), CRDY goes low
     * for a few port B reads, then returns high. The COPSCMD routine
     * writes the command, does 1 sanity check (expects CRDY=1), then
     * polls up to 16 times for CRDY=0. So we keep CRDY=1 for the
     * first read after a command, then go to 0. */
    if (lisa->cops_crdy_count == 0) {
        val |= 0x40;  /* CRDY=1: ready for command (no command pending) */
    } else {
        /* Command was written. First read: CRDY still 1 (sanity check).
         * Subsequent reads: CRDY=0 (COPS processing). */
        if (lisa->cops_crdy_count == 1)
            val |= 0x40;  /* First read after command: still 1 */
        /* else: CRDY=0 (COPS busy — command accepted) */
        lisa->cops_crdy_count++;
        if (lisa->cops_crdy_count > 4)
            lisa->cops_crdy_count = 0;  /* Reset: CRDY returns to 1 */
    }

    return val;
}

static void via2_porta_write(uint8_t val, uint8_t ddr, void *ctx) {
    (void)ddr;
    lisa_t *lisa = (lisa_t *)ctx;

    /* COPS command protocol (from LisaEm reference):
     * $00 = Turn I/O port ON (reset COPS)
     * $01 = Turn I/O port OFF
     * $02 = Read clock data
     * $10-$1F = Write nibble to clock buffer
     * $20-$2F = Clock mode control (set/power/timer)
     * $30-$4F = Keyboard LED control
     * $50-$6F = NMI key configuration
     * $70-$77 = Mouse OFF
     * $78-$7F = Mouse ON with interval
     * $80-$FF = NOP */
    DBGSTATIC(int, cops_cmd_count, 0);
    cops_cmd_count++;
    if (cops_cmd_count <= 10)
        fprintf(stderr, "COPS CMD[%d]: $%02X\n", cops_cmd_count, val);

    /* Start CRDY handshake: next port B read will see CRDY=1 (sanity),
     * then subsequent reads see CRDY=0 (COPS accepted command). */
    lisa->cops_crdy_count = 1;

    if (val >= 0x80) {
        /* NOP — high bit set commands are ignored */
    } else if (val == 0x00 || val == 0x01) {
        /* Reset/power — queue keyboard ID */
        cops_enqueue(&lisa->cops_rx, 0x80);  /* Reset marker */
        cops_enqueue(&lisa->cops_rx, 0x2F);  /* Keyboard ID: US layout */
    } else if (val == 0x02) {
        /* Read clock — queue clock data (LisaEm format) */
        cops_enqueue(&lisa->cops_rx, 0x80);  /* Reset/clock marker */
        cops_enqueue(&lisa->cops_rx, 0xE6);  /* Year nibble (1986 = 0xE6) */
        cops_enqueue(&lisa->cops_rx, 0x61);  /* Days high (061 = Feb) */
        cops_enqueue(&lisa->cops_rx, 0x10);  /* Days low + hours high */
        cops_enqueue(&lisa->cops_rx, 0x20);  /* Hours low + mins high */
        cops_enqueue(&lisa->cops_rx, 0x00);  /* Mins low + secs high */
        cops_enqueue(&lisa->cops_rx, 0x00);  /* Secs low + tenths */
    } else if (val >= 0x10 && val <= 0x1F) {
        /* Write clock nibble — acknowledge silently */
    } else if (val >= 0x20 && val <= 0x2F) {
        /* Clock mode control — acknowledge silently */
    } else if (val >= 0x70 && val <= 0x7F) {
        /* Mouse control */
        if (val >= 0x78) {
            /* Mouse ON — no response needed. COPS starts sending
             * mouse delta data ($00, Dx, Dy) on movement. */
        }
    } else {
        /* Other commands — acknowledge */
    }

    /* After processing a COPS command, if there's queued data waiting
     * (e.g., keyboard ID from boot), trigger CA1 to notify the OS.
     * The Level 2 interrupt handler will read VIA2 port A to consume
     * the data and clear the CA1 flag. We only do this after the first
     * command, when the interrupt infrastructure is fully initialized. */
    if (lisa->cops_rx.count > 0 && cops_cmd_count >= 1) {
        via_trigger_ca1(&lisa->via2);
    }
}

static uint8_t via2_porta_read(void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;

    /* Read byte from COPS */
    if (lisa->cops_rx.count > 0) {
        uint8_t val = cops_dequeue(&lisa->cops_rx);
        DBGSTATIC(int, read_count, 0);
        if (read_count++ < 10)
            fprintf(stderr, "COPS READ[%d]: $%02X (remain=%d) PC=$%06X\n",
                    read_count, val, lisa->cops_rx.count, lisa->cpu.pc & 0xFFFFFF);

        /* If more COPS data is queued, re-trigger CA1 so the Level 2
         * handler fires again. On real hardware, COPS holds CA1 asserted
         * as long as it has data to send. The VIA ORA read clears CA1,
         * then we re-assert it here if more data is available. */
        if (lisa->cops_rx.count > 0) {
            via_trigger_ca1(&lisa->via2);
        }

        return val;
    }
    return 0xFF;  /* No data */
}

/* VIA2 IRQ → CPU IRQ level 2 (COPS).
 * On the Lisa, VIA1 is level 1 (shared with vretrace) and VIA2/COPS
 * is level 2. The OS installs separate Level 1 and Level 2 handlers.
 * Level 1: vretrace + VIA1 (ProFile, Timer1)
 * Level 2: VIA2 CA1 (COPS keyboard/mouse/clock) */
static void via2_irq(bool state, void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    lisa->irq_via2 = state ? 1 : 0;
    /* Set CPU IRQ to highest active level */
    int level = 0;
    if (lisa->irq_vretrace || lisa->irq_via1 || lisa->irq_floppy) level = 1;
    if (lisa->irq_via2) level = 2;  /* VIA2/COPS is IRQ level 2 on Lisa */
    m68k_set_irq(&lisa->cpu, level);
}

/* ========================================================================
 * Display rendering
 * ======================================================================== */

static void render_framebuffer(lisa_t *lisa) {
    const uint8_t *video = lisa_mem_get_video(&lisa->mem);
    uint8_t contrast = lisa->mem.contrast;

    /* Calculate phosphor colors based on contrast */
    uint32_t fg_color, bg_color;
    if (contrast > 128) {
        /* Lisa has a white phosphor CRT */
        fg_color = 0xFF000000;                /* Black pixels (lit = dark on paper white) */
        bg_color = 0xFFFFFFFF;                /* White background */
    } else {
        fg_color = 0xFF000000;
        bg_color = 0xFF808080;                /* Dimmed background */
    }

    /* Convert 1-bit monochrome bitmap to ARGB */
    int pixel = 0;
    for (int y = 0; y < LISA_SCREEN_HEIGHT; y++) {
        for (int x = 0; x < LISA_SCREEN_WIDTH; x += 8) {
            int byte_idx = y * (LISA_SCREEN_WIDTH / 8) + (x / 8);
            uint8_t byte = video[byte_idx];

            for (int bit = 7; bit >= 0; bit--) {
                /* Lisa: 1 = black pixel, 0 = white pixel */
                lisa->framebuffer[pixel++] = (byte & (1 << bit)) ? fg_color : bg_color;
            }
        }
    }

    lisa->display_dirty = true;
}

/* ProFile disk operations now in profile.c */

/* HLE callback wrapper — adapts void* to typed call.
 * Forward declaration; implementation at bottom of file. */
static bool hle_cpu_check(void *ctx, void *cpu);

/* ========================================================================
 * Public API
 * ======================================================================== */

void lisa_init(lisa_t *lisa) {
    memset(lisa, 0, sizeof(lisa_t));
    g_lisa = lisa;
    g_emu_generation++;

    /* Initialize components */
    m68k_init(&lisa->cpu);
    lisa_mem_init(&lisa->mem);
    lisa_mmu_register(&lisa->mem);
    via_init(&lisa->via1);
    via_init(&lisa->via2);
    cops_queue_init(&lisa->cops_rx);

    /* Wire CPU to memory */
    lisa->mem.bus_fault = mem_bus_fault_cb;
    lisa->cpu.read8 = mem_read8_cb;
    lisa->cpu.read16 = mem_read16_cb;
    lisa->cpu.read32 = mem_read32_cb;
    lisa->cpu.write8 = mem_write8_cb;
    lisa->cpu.write16 = mem_write16_cb;
    lisa->cpu.write32 = mem_write32_cb;

    /* Wire HLE intercept callback */
    lisa->cpu.hle_check = hle_cpu_check;
    lisa->cpu.hle_ctx = lisa;

    /* Wire memory I/O callbacks */
    lisa->mem.io_read = io_read_cb;
    lisa->mem.io_write = io_write_cb;

    /* Wire VIA1 (ProFile) */
    via_reset(&lisa->via1);
    lisa->via1.port_b_write = via1_portb_write;
    lisa->via1.port_b_read = via1_portb_read;
    lisa->via1.port_a_write = via1_porta_write;
    lisa->via1.port_a_read = via1_porta_read;
    lisa->via1.callback_ctx = lisa;
    lisa->via1.irq_callback = via1_irq;
    lisa->via1.irq_ctx = lisa;

    /* Wire VIA2 (Keyboard/COPS) */
    via_reset(&lisa->via2);
    lisa->via2.port_b_write = via2_portb_write;
    lisa->via2.port_b_read = via2_portb_read;
    lisa->via2.port_a_write = via2_porta_write;
    lisa->via2.port_a_read = via2_porta_read;
    lisa->via2.callback_ctx = lisa;
    lisa->via2.irq_callback = via2_irq;
    lisa->via2.irq_ctx = lisa;
}

void lisa_destroy(lisa_t *lisa) {
    if (lisa->profile.data) {
        free(lisa->profile.data);
        lisa->profile.data = NULL;
    }
    if (lisa->floppy.data) {
        free(lisa->floppy.data);
        lisa->floppy.data = NULL;
    }
    g_lisa = NULL;
}

void lisa_set_faithful_hw(lisa_t *lisa, bool on) {
    lisa->faithful_hw = on;
    lisa->mem.faithful_hw = on;
    extern bool g_faithful_hw;
    g_faithful_hw = on;
    if (on) fdc_power_up(lisa);
}

void lisa_reset(lisa_t *lisa) {
    g_lisa = lisa;
    lisa->mem.setup_mode = true;  /* ROM visible at address 0 */
    via_reset(&lisa->via1);
    via_reset(&lisa->via2);
    /* Real hardware powers up with the retrace interrupt disabled. */
    if (lisa->faithful_hw) lisa->mem.vretrace_enabled = false;
    if (lisa->faithful_hw) fdc_power_up(lisa);

    /* Cold reset: clear video RAM (both framebuffer pages) and the
     * rendered framebuffer so the display goes blank instead of
     * showing the previous run's last frame. Main FB at $1F8000,
     * alt (debug) FB at $1F0000 — clear the top 64KB which covers
     * both. Full RAM is deliberately NOT cleared here because the
     * OS image reload below rewrites everything it cares about. */
    memset(&lisa->mem.ram[0x1F0000], 0, 0x10000);
    memset(lisa->framebuffer, 0,
           sizeof(uint32_t) * LISA_SCREEN_WIDTH * LISA_SCREEN_HEIGHT);

    /* Reset loader filesystem state for fresh boot */
    memset(&ldr_fs, 0, sizeof(ldr_fs));
    ldr_fs.initialized = false;

    /* Pre-load OS from ProFile disk image into RAM.
     * Uses the loader filesystem to find system.os by scanning the MDDF,
     * s-list, and leader pages. Works with both our cross-compiled images
     * (24-block boot track, MDDF at block 24) and real Lisa OS images
     * (variable boot track, MDDF typically at block 46).
     *
     * Boot track → RAM at $20000
     * system.os file data → RAM at $0 (where the linker placed it) */
    uint32_t os_loaded_bytes = 0;
    if (lisa->profile.mounted && lisa->profile.data) {
        /* Initialize the loader filesystem to find MDDF and parse it */
        if (!ldr_fs_init(lisa)) {
            fprintf(stderr, "Pre-loader: cannot init filesystem\n");
        }

        /* Determine boot track size from MDDF location or geo.firstblock */
        int boot_track_end = BOOT_TRACK_BLOCKS;
        if (ldr_fs.initialized) {
            /* The boot track extends up to the MDDF block */
            boot_track_end = (int)ldr_fs.fs_block0;
            if (boot_track_end < BOOT_TRACK_BLOCKS)
                boot_track_end = BOOT_TRACK_BLOCKS;
        }

        /* Load boot track at $20000 */
        uint32_t dest = 0x20000;
        int boot_blocks = 0;
        for (int blk = 0; blk < boot_track_end && dest + PROFILE_DATA_SIZE < LISA_RAM_SIZE; blk++) {
            size_t src_offset = (size_t)blk * PROFILE_BLOCK_SIZE;
            if (src_offset + PROFILE_BLOCK_SIZE <= lisa->profile.data_size) {
                memcpy(&lisa->mem.ram[dest], lisa->profile.data + src_offset + PROFILE_TAG_SIZE, PROFILE_DATA_SIZE);
                dest += PROFILE_DATA_SIZE;
                boot_blocks++;
            }
        }
        printf("Pre-loaded %d boot blocks at RAM $20000\n", boot_blocks);

        /* For real Lisa OS disk images (MDDF not at block 24), the boot track
         * contains the complete Pascal-based loader that will read SYSTEM.LLD
         * and SYSTEM.OS using LDRCALL operations (intercepted by our HLE).
         * We do NOT pre-load system.os — the boot track loader handles it.
         *
         * For our cross-compiled images (MDDF at block 24), the boot track is
         * minimal and we use the simplified catalog to pre-load system.os. */
        bool is_real_image = (ldr_fs.initialized && ldr_fs.fs_block0 != BOOT_TRACK_BLOCKS);
        if (is_real_image) {
            printf("Real Lisa OS image detected (MDDF at block %d) — "
                   "boot track loader will load OS via HLE\n",
                   (int)ldr_fs.fs_block0);
            /* Set os_loaded_bytes to a reasonable estimate for memory layout.
             * The actual loading will be done by the boot track loader. */
            os_loaded_bytes = 185344;  /* Approximate system.os size */
        } else if (ldr_fs.initialized && ldr_open_file(lisa, "SYSTEM.OS")) {
            /* Cross-compiled image: load system.os directly via filemap */
            uint32_t ram_dest = 0;
            uint32_t loaded_pages = 0;
            for (int mi = 0; mi < LDR_MAP_MAX; mi++) {
                if (ldr_fs.filemap[mi].cpages <= 0) break;
                int32_t addr = ldr_fs.filemap[mi].address;
                int16_t cpg = ldr_fs.filemap[mi].cpages;
                for (int p = 0; p < cpg && ram_dest + PROFILE_DATA_SIZE <= LISA_RAM_SIZE; p++) {
                    uint8_t page_buf[512];
                    if (ldr_read_page(lisa, addr + p, page_buf)) {
                        memcpy(&lisa->mem.ram[ram_dest], page_buf, PROFILE_DATA_SIZE);
                        ram_dest += PROFILE_DATA_SIZE;
                        loaded_pages++;
                    }
                }
            }
            os_loaded_bytes = loaded_pages * PROFILE_DATA_SIZE;
            printf("Pre-loaded system.os: %u pages (%u bytes) at RAM $0\n",
                   loaded_pages, os_loaded_bytes);
        } else {
            /* Fallback: try our simplified catalog format (cross-compiled images) */
            uint32_t cat_block = BOOT_TRACK_BLOCKS + 1;
            size_t cat_offset = (size_t)cat_block * PROFILE_BLOCK_SIZE + PROFILE_TAG_SIZE;
            if (cat_offset + PROFILE_DATA_SIZE <= lisa->profile.data_size) {
                uint8_t *catalog = lisa->profile.data + cat_offset;
                uint32_t file_size = ((uint32_t)catalog[34] << 24) | ((uint32_t)catalog[35] << 16) |
                                     ((uint32_t)catalog[36] << 8)  | (uint32_t)catalog[37];
                uint32_t start_block = ((uint32_t)catalog[38] << 8) | (uint32_t)catalog[39];
                uint32_t num_blocks = ((uint32_t)catalog[40] << 8) | (uint32_t)catalog[41];

                if (file_size > 0 && start_block > 0) {
                    uint32_t ram_dest = 0;
                    uint32_t loaded = 0;
                    for (uint32_t b = 0; b < num_blocks && ram_dest + PROFILE_DATA_SIZE < LISA_RAM_SIZE; b++) {
                        size_t blk_offset = (size_t)(start_block + b) * PROFILE_BLOCK_SIZE + PROFILE_TAG_SIZE;
                        if (blk_offset + PROFILE_DATA_SIZE <= lisa->profile.data_size) {
                            memcpy(&lisa->mem.ram[ram_dest], lisa->profile.data + blk_offset, PROFILE_DATA_SIZE);
                            ram_dest += PROFILE_DATA_SIZE;
                            loaded++;
                        }
                    }
                    os_loaded_bytes = loaded * PROFILE_DATA_SIZE;
                    printf("Pre-loaded system.os (fallback): %u blocks (%u bytes) at RAM $0\n",
                           loaded, os_loaded_bytes);
                }
            }
        }

        if (!is_real_image) {
            /* Vector table ($0-$3FF) is pre-installed by the linker in system.os.
             * Only set Vector 0 (SSP) and Vector 1 (PC) for boot. */
            /* Vector 0: Initial SSP */
            lisa->mem.ram[0] = 0x00; lisa->mem.ram[1] = 0x07;
            lisa->mem.ram[2] = 0x90; lisa->mem.ram[3] = 0x00;
            /* Vector 1: Initial PC (points to first code at $400) */
            lisa->mem.ram[4] = 0x00; lisa->mem.ram[5] = 0x00;
            lisa->mem.ram[6] = 0x04; lisa->mem.ram[7] = 0x00;
        }
        /* For real images, the boot track loader will set up vectors */

        /* Log vector table state */
        printf("Vector table: TRAP1[$84]=$%02X%02X%02X%02X TRAP7[$9C]=$%02X%02X%02X%02X\n",
               lisa->mem.ram[0x84], lisa->mem.ram[0x85], lisa->mem.ram[0x86], lisa->mem.ram[0x87],
               lisa->mem.ram[0x9C], lisa->mem.ram[0x9D], lisa->mem.ram[0x9E], lisa->mem.ram[0x9F]);

        /* Set up loader parameter block in low memory.
         * The real Lisa boot loader fills these before calling the OS.
         * From source/ldequ.text: */
        #define WRITE32(addr, val) do { \
            lisa->mem.ram[(addr)]   = ((val) >> 24) & 0xFF; \
            lisa->mem.ram[(addr)+1] = ((val) >> 16) & 0xFF; \
            lisa->mem.ram[(addr)+2] = ((val) >> 8)  & 0xFF; \
            lisa->mem.ram[(addr)+3] = (val) & 0xFF; \
        } while(0)
        #define WRITE16(addr, val) do { \
            lisa->mem.ram[(addr)]   = ((val) >> 8) & 0xFF; \
            lisa->mem.ram[(addr)+1] = (val) & 0xFF; \
        } while(0)

        /* For real images, the boot track loader handles TRAP setup, parameter
         * blocks, and memory layout. We only install safety vectors.
         * For cross-compiled images, we set up everything. */

        /* Boot device identifier — needed by both real and cross-compiled */
        lisa->mem.ram[0x1B3] = 2;      /* adr_bootdev: 2 = parallel port (ProFile on iob_lisa) */

        /* Install minimal TRAP handlers for traps used before INIT_TRAPV.
         * TRAP #5 = TRAPTOHW (hardware interface) — used by %initstdio
         * TRAP #8 = mapiospace — used for I/O space mapping
         * Both need to be functional before the OS installs real handlers. */
        WRITE32(0x94, 0x00FE0330);  /* TRAP #5 → ROM TRAPTOHW handler */
        WRITE32(0xA0, 0x00FE0300);  /* TRAP #8 → ROM RTE handler */

        /* P120 step-2: emulated Level1 IRQ sentinel.
         * LIBHW's DriverInit (symbol $070A4A in SYSTEM.OS/linked.map) is a
         * TRAP #5 trampoline with D7=0 — the real body is in LIBHW which
         * never gets loaded (no SYSTEM.LLD loader). So INT1V normally stays
         * at the linker's $3F8 RTE stub and Level1 IRQs are no-ops.
         *
         * Install $3F4 at INT1V (overwriting the $3F8 linker default), with
         * RTE ($4E73) at $3F4 so the CPU can cleanly unwind. Our
         * lisa_hle_intercept catches PC=$3F4 before the RTE executes, reads
         * VIA1 IFR, clears the interrupt source (MOVE.B D0,IFR pattern from
         * Level1's real asm), and falls through to the RTE. Scaffolding HLE;
         * retires in Phase-9 when LIBHW actually links in. */
        WRITE32(0x64, 0x000003F4);
        lisa->mem.ram[0x3F4] = 0x4E;  /* RTE = $4E73 */
        lisa->mem.ram[0x3F5] = 0x73;

        /* Override Line-A/Line-F vectors with safe ROM skip handlers.
         * The OS's LINE1111_TRAP handler calls system_error which isn't
         * initialized yet. INIT_TRAPV will install real handlers when ready. */
        WRITE32(0x28, 0x00FE0320);  /* Line-A → ROM skip handler */
        WRITE32(0x2C, 0x00FE0310);  /* Line-F → ROM skip handler */

        /* Fill ALL zero TRAP vectors ($80-$BC) with the ROM RTE handler. */
        for (uint32_t vec = 0x80; vec <= 0xBC; vec += 4) {
            uint32_t val = (lisa->mem.ram[vec] << 24) |
                           (lisa->mem.ram[vec+1] << 16) |
                           (lisa->mem.ram[vec+2] << 8) |
                            lisa->mem.ram[vec+3];
            if (val == 0) {
                WRITE32(vec, 0x00FE0300);
            }
        }

        if (!is_real_image) {
            /* Verify chan_select at $1F0 — must be 0 for screen console.
             * The linker output may have data at this offset from code/relocs. */
            uint32_t cs = (lisa->mem.ram[0x1F0] << 24) | (lisa->mem.ram[0x1F1] << 16) |
                          (lisa->mem.ram[0x1F2] << 8) | lisa->mem.ram[0x1F3];
            if (cs != 0) {
                fprintf(stderr, "WARNING: chan_select at $1F0 = $%08X (expected 0), clearing\n", cs);
                WRITE32(0x1F0, 0);  /* Force screen console */
            }
        }
        WRITE32(0x2A4, 0);             /* adr_lowcore: physical byte 0 = 0 */

        /* Screen pointers (from LDEQU) */
        {
            uint32_t scr = LISA_RAM_SIZE - 0x8000;  /* $1F8000 */
            uint32_t alt = scr - 0x8000;            /* $1F0000 */
            WRITE32(0x110, scr);    /* prom_screen: main screen base */
            WRITE32(0x160, scr);    /* realscreenptr: mapped screen */
            WRITE32(0x170, alt);    /* altscreenptr: alternate screen */
            WRITE32(0x174, scr);    /* mainscreenptr: main screen */
        }

        /* Memory info */
        /* Report 2MB to the loader even though we have 2.25MB physical RAM.
         * The extra 256KB is for the mmucodemmu segment (SOR near $FE4) which
         * wraps past 2MB. The loader must not allocate above 2MB because the
         * SOR register is only 12 bits (max page $FFF = physical $1FFE00). */
        uint32_t reported_ram = 2 * 1024 * 1024;  /* 2MB */
        WRITE32(0x294, reported_ram);  /* prom_memsize: last byte + 1 */
        WRITE32(0x2A4, 0x00000000);   /* prom_byte0: physical byte 0 */
        WRITE32(0x2A8, reported_ram);  /* prom_realsize: amount of memory */

        /* For real images, set fs_block0 at $210 and loader link.
         * The boot track loader handles everything else. */
        if (is_real_image) {
            int16_t fs_b0 = (int16_t)ldr_fs.geo_firstblock;
            if (fs_b0 <= 0) fs_b0 = (int16_t)ldr_fs.fs_block0;
            WRITE16(0x210, fs_b0);      /* ld_fs_block0 */
            WRITE16(0x22E, 1);          /* dev_type: profile */
            WRITE32(0x21C, 0x00020000); /* ldbaseptr: loader base */
            /* The boot track loader will build its own parameter block,
             * set up MMU, allocate memory, and load SYSTEM.LLD + SYSTEM.OS */
        }

        if (!is_real_image) {
        /* Loader parameter block — OS reads this via PASCALINIT/GETLDMAP.
         * Layout from source-parms.text: version, then base/length pairs
         * for each memory region, then miscellaneous loader state.
         * GETLDMAP copies these into INITSYS local variables. */
        uint32_t os_end = os_loaded_bytes + 0x400; /* End of OS code */
        if (os_end & 0xFFF) os_end = (os_end + 0xFFF) & ~0xFFF; /* Page-align */

        /* Memory layout for 1MB Lisa:
         * $000000-$0003FF: Vector table
         * $000400-os_end:  OS code (system.os)
         * os_end-$054000:  System jump table + sysglobal
         * $054000-$064000: Sysglobal heap (64KB)
         * $064000-$068000: Supervisor stack (16KB)
         * $068000-$070000: Syslocal (32KB)
         * $070000-$078000: User stack for outer process
         * $078000-$07A000: Screen data area
         * $07A000-$0FF800: Screen buffer + free memory
         * $0FF800-$100000: Top of RAM */
        /* SMT (System Mapping Table): 512 entries × 4 bytes = 2048 bytes.
         * Must be ABOVE os_end to avoid overlapping with OS code. */
        uint32_t smt_base    = os_end;
        uint32_t l_smt       = 0x800;     /* 2KB for 512 entries */
        extern uint32_t g_hle_smt_base;
        g_hle_smt_base = smt_base;
        uint32_t b_sysjt     = smt_base + l_smt;
        uint32_t l_sysjt     = 0x1000;    /* 4KB jump table */
        uint32_t b_sysglobal = b_sysjt + l_sysjt;
        /* 28KB sysglobal. Apple's layout is 24KB ($6000), but our Pascal
         * codegen produces globals totaling ~24906 bytes — 330 bytes over
         * Apple's hardcoded PASCALDEFS offsets. With l_sysglobal=$6000,
         * A5 ends up at $CC5FFC and A5-relative offsets beyond $5FFC
         * cross into logical segment 101 (the supervisor-stack segment),
         * so Pascal globals share physical memory with the stack —
         * `sg_free_pool_addr` at A5-24906 = logical $CBFEB2 gets
         * overwritten by supervisor stack pushes.
         *
         * Bumping to $7000 pushes A5 to $CC6FFC so all compiled globals
         * fit within segment 102, with a healthy margin. */
        /* P128l: layout reorder + sdb extension to prevent MMRB orphaning
         * on MOVE_SEG of the sysglobal sdb.
         *
         * Previous layout:
         *   [b_sysglobal]           Pascal globals  ($7000)
         *   [b_superstack]          supervisor stk  ($4000)
         *   [b_sgheap]              heap (MMRB..)   ($7E00)
         * The sysglobal sdb was created with memsize = l_sys_global =
         * $7000, covering only the globals. MMRB lived in sgheap at phys
         * offset $B00A from b_sysglobal, PAST the sdb's range. When
         * CLEAR_SPACE → MOVE_SEG picked the sysglobal sdb and shifted it,
         * MOVER copied only the first $7000 bytes; MMRB data was left
         * behind at the old physical location. After REMAP_SEGMENT reset
         * seg 102 SOR, logical $CCB00A translated to phys that was never
         * written, reading as $0000 → hd_qioreq_list.fwd_link became 0 →
         * CLR_INMOTION_SEG walked a bogus queue → CALLDRIVER JSR'd to
         * garbage → SYSTEM_ERROR(10201).
         *
         * New layout (globals + heap contiguous, then supstack):
         *   [b_sysglobal]           Pascal globals  ($7000)
         *   [b_sgheap]              heap (MMRB..)   ($7E00)
         *   [b_superstack]          supervisor stk  ($4000)
         * l_sys_global passed to kernel = $7000 + $7E00 = $EE00. The
         * sysglobal sdb now covers globals + heap, so MOVE_SEG copies
         * the whole thing including MMRB. Superstack, in its own
         * physical block past the sdb, is unaffected by MOVE_SEG (and
         * would be unsafe to move while in use anyway). The supstack's
         * logical address ($CC0000 + $EE00 = $CCEE00) still maps via
         * seg 102 to phys b_sysglobal + $EE00 = b_superstack (as long as
         * sysglobal hasn't been moved). If sysglobal IS moved, supstack
         * is left with a broken logical→phys mapping — but supstack is
         * ONLY touched in supervisor mode during exceptions, and MemMgr
         * (a user-mode process) doesn't run in supervisor mode, so the
         * supstack's logical mapping isn't used during MOVE_SEG. After
         * MOVE_SEG, if an IRQ fires in supervisor mode, SSP uses phys
         * b_superstack directly (CPU's privileged-mode SSP register is
         * set to a phys/abs address, not a logical one). Safe.
         *
         * (Long-term proper fix: implement SLR limit enforcement in our
         * MMU so that writes past sdb range fault, matching Apple's
         * demand-paging design. For now, extending the sdb covers the
         * specific bug at hand.)
         */
        uint32_t l_sysglobal_globals = 0x7000;  /* Pascal globals proper */
        uint32_t b_sgheap    = b_sysglobal + l_sysglobal_globals;
        uint32_t l_sgheap    = 0x7E00;    /* ~31.5KB sysglobal heap.
                                          * Must be (a) page-aligned ($200 = 512 bytes)
                                          * for MMU SOR consistency, and (b) ≤ 32767 because
                                          * INIT_FREEPOOL takes fp_size as int2. */
        /* l_sysglobal (what we pass to kernel) covers globals + heap,
         * so MAKE_REGION's sdb and SMT[102] limit both span the full
         * range MemMgr's MOVE_SEG must preserve. */
        uint32_t l_sysglobal = l_sysglobal_globals + l_sgheap;  /* $EE00 */
        uint32_t b_superstack = b_sgheap + l_sgheap;
        uint32_t l_superstack = 0x4000;   /* 16KB supervisor stack */
        /* Screen at top of 2MB RAM, like real Lisa.
         * P127-NEXT: this MUST be 2MB not LISA_RAM_SIZE. Our emulator
         * has 2.25MB RAM (LISA_RAM_SIZE) to dodge the mmucodemmu
         * phys-wrap, but the REAL Lisa hardware screen is at $1F8000
         * (top of 2MB). If we place it at LISA_RAM_SIZE - l_screen =
         * $238000, then b_dbscreen = $230000 and himem = $230000.
         * AVAIL_INIT then builds a free pool spanning lomem..$230000,
         * producing memaddrs up to block 4480. INSERTSDB's freechain
         * walk hits Apple's hardcoded tail_sdb.memaddr=4096 sentinel
         * but the chain contains memaddrs > 4096, so the walk loops
         * forever inside Move_MemMgr's MOVE_IT → GetFree. Clamping
         * the screen to 2MB (canonical Lisa hardware address) keeps
         * all memaddrs ≤ 4095 and stays compatible with real-Lisa
         * screen polling at $1F8000. */
        #define LISA_HW_RAM_SIZE  (2 * 1024 * 1024)  /* real Lisa hardware */
        uint32_t l_screen    = 0x8000;    /* 32KB screen buffer */
        uint32_t l_dbscreen  = 0x8000;
        uint32_t b_screen    = LISA_HW_RAM_SIZE - l_screen;  /* $1F8000 */
        uint32_t b_dbscreen  = b_screen - l_dbscreen;        /* $1F0000 */
        #undef LISA_HW_RAM_SIZE
        /* P127: b_syslocal must live OUTSIDE seg-102's 128KB phys window.
         * seg-102 (sysglobal/seg $CC0000) has SOR = b_sysglobal>>9 and our
         * MMU passes through all 128KB of logical offset, so seg-102
         * logical $CC0000..$CDFFFF maps to phys b_sysglobal..b_sysglobal+$20000.
         * Formerly b_syslocal = b_sgheap + l_sgheap = b_sysglobal + $12E00,
         * placing syslocal's phys INSIDE seg-102's window. P124's
         * MakeSGSpace HLE granted a 4KB chunk at logical $CD2E00 (sgheap
         * grow-headroom), DISKIO zero-filled that chunk through seg-102,
         * and the writes landed at phys b_sysglobal+$12E00 = syslocal
         * base, wiping c_syslocal_ptr^.lbt_addr → CHK_LDSN_FREE read
         * bogus lbt[-1] → errnum=304 → SYSTEM_ERROR(10101).
         * Real Lisa avoids this via SLR page-count enforcement (accesses
         * past the sgheap extent fault). Our MMU doesn't enforce SLR
         * limits, so the simplest real fix is to place b_syslocal past
         * seg-102's full 128KB phys window. This leaves $D200 bytes of
         * legitimate growth headroom for sgheap inside seg-102 (pointed
         * at real phys RAM but not aliased to any other segment). */
        uint32_t b_syslocal  = b_sysglobal + 0x20000;
        uint32_t l_syslocal  = 0x4000;    /* 16KB syslocal */
        uint32_t b_opustack  = b_syslocal + l_syslocal;
        uint32_t l_opustack  = 0x4000;    /* 16KB user stack */
        uint32_t b_scrdata   = b_opustack + l_opustack;
        uint32_t l_scrdata   = 0x2000;    /* 8KB screen data */
        uint32_t b_vmbuffer  = b_scrdata + l_scrdata;
        uint32_t l_vmbuffer  = 0x4000;    /* 16KB VM buffer */
        uint32_t b_drivers   = b_vmbuffer + l_vmbuffer;
        uint32_t l_drivers   = 0x2000;    /* 8KB driver data */
        uint32_t lomem       = b_drivers + l_drivers;
        /* himem = highest free byte + 1.  Must be below the screen
         * buffers (which sit at top of physical RAM).  For a 2MB Lisa,
         * the debug screen is at $1F0000 and main screen at $1F8000.
         * Free memory extends from lomem up to the debug screen base. */
        uint32_t himem       = b_dbscreen;

        /* Build parameter block — Lisa Pascal lays out variables DOWNWARD.
         * GETLDMAP copies word-by-word, decrementing both pointers.
         * adrparamptr points to `version` (highest address in block).
         * Subsequent fields are at DECREASING addresses below version.
         *
         * We place version at $A00 and write fields downward from there. */
        /* Place param block ABOVE OS code — the binary at $0 would overwrite
         * anything below os_end. Use os_end + $100 for the top of the block. */
        uint32_t version_addr = os_end + 0x100;
        if (version_addr & 1) version_addr++;  /* word-align */
        WRITE16(version_addr, 22);  /* version = 22 */

        /* Write fields downward: p starts at version_addr, decreases.
         * Each W32D does p -= 4 first, then writes. The GETLDMAP copy loop
         * reads 2-byte words starting at ldmapbase (=version_addr) and going down.
         * 4-byte fields occupy two consecutive words in the param block. */
        uint32_t p = version_addr;
        #define W32D(val) do { p -= 4; WRITE32(p, (val)); } while(0)
        #define W16D(val) do { p -= 2; WRITE16(p, (val)); } while(0)

        W32D(b_sysjt);       /* b_sysjt */
        W32D(l_sysjt);       /* l_sysjt */
        W32D(b_sysglobal);   /* b_sys_global */
        W32D(l_sysglobal);   /* l_sys_global */
        W32D(b_superstack);  /* b_superstack */
        W32D(l_superstack);  /* l_superstack */
        W32D(b_sysglobal + l_sysglobal); /* b_intrin_ptrs */
        W32D(0x1000);        /* l_intrin_ptrs */
        W32D(b_sgheap);      /* b_sgheap */
        W32D(l_sgheap);      /* l_sgheap */
        W32D(b_screen);      /* b_screen */
        W32D(l_screen);      /* l_screen */
        W32D(b_dbscreen);    /* b_db_screen */
        W32D(l_dbscreen);    /* l_db_screen */
        W32D(b_syslocal);    /* b_opsyslocal */
        W32D(l_syslocal);    /* l_opsyslocal */
        W32D(b_opustack);    /* b_opustack */
        W32D(l_opustack);    /* l_opustack */
        W32D(b_scrdata);     /* b_scrdata */
        W32D(l_scrdata);     /* l_scrdata */
        W32D(b_vmbuffer);    /* b_vmbuffer */
        W32D(l_vmbuffer);    /* l_vmbuffer */
        W32D(b_drivers);     /* b_drivers */
        W32D(l_drivers);     /* l_drivers */
        W32D(himem);         /* himem */
        W32D(lomem);         /* lomem */
        /* P127-NEXT: l_physicalmem must be ≤ 2MB. Apple's tail_sdb
         * sentinel hardcodes memaddr=4096 in MM4 init, which is
         * 2MB/512 (the max block address for a real Lisa 2/10). Our
         * emulator has 2.25MB RAM (LISA_RAM_SIZE) to dodge the
         * mmucodemmu SOR=$FE4 → phys $1FC800 wrap issue (see
         * f4e2f8c). But if we report 2.25MB to the OS, MAKE_REGION
         * creates a physical-memory sdb spanning blocks 0..4607 and
         * MM can allocate segs with memaddr > 4096. INSERTSDB's
         * freechain walk never finds memaddr > c_sdb.memaddr because
         * the tail sentinel is capped at 4096 — boot spins in
         * Build_Syslocal's MM_Setup side-effect. Cap the OS's view
         * at exactly 2MB. The extra 256KB stays reserved for the
         * mmucodemmu scaffold and nothing else. */
        W32D(2 * 1024 * 1024); /* l_physicalmem — clamped to 2MB */
        {
            /* fs_block0: the disk block of the MDDF (filesystem page 0).
             * For real images this may differ from BOOT_TRACK_BLOCKS (e.g. 46 vs 24).
             * The loader passes this to the OS via the parameter block at $210. */
            int16_t fs_b0 = BOOT_TRACK_BLOCKS;
            if (ldr_fs.initialized) {
                /* Use geo.firstblock from MDDF — this is what the OS expects for
                 * page→block translation in its filesystem operations. */
                fs_b0 = (int16_t)ldr_fs.geo_firstblock;
                if (fs_b0 <= 0) fs_b0 = (int16_t)ldr_fs.fs_block0;
            }
            W16D(fs_b0);  /* fs_block0 */
        }
        W16D(0);             /* debugmode = false */
        W32D(smt_base);      /* smt_base — above OS code, not in vector table */
        W16D(1);             /* os_segs = 1 */
        W32D(0);             /* ld_sernum */
        /* b_oscode[1..32] */
        for (int seg = 1; seg <= 48; seg++)
            W32D((seg == 1) ? 0x400 : 0);
        /* l_oscode[1..32] */
        for (int seg = 1; seg <= 48; seg++)
            W32D((seg == 1) ? (os_end - 0x400) : 0);
        /* swappedin[1..32] */
        for (int seg = 1; seg <= 48; seg++)
            W16D((seg == 1) ? 1 : 0);
        W32D(0);             /* b_debugseg */
        W32D(0);             /* l_debugseg */
        W32D(0);             /* unpktaddr */
        W16D(0);             /* have_lisabug = false */
        W16D(0);             /* two_screens = false */
        W32D(b_sysglobal + 32); /* ldr_A5 */
        W32D(lomem);         /* toplomem — highest legal value of the lo-memory ptr */
        W32D(lomem);         /* bothimem — lowest legal value of the hi-memory ptr.
                              * Guards against overwriting the loader during allocation.
                              * Set to lomem since we have no resident loader to protect. */
        W16D(0xFFFF);        /* parmend sentinel */

        #undef W32D
        #undef W16D

        /* Low-memory system pointers (PASCALDEFS.TEXT EQU definitions) */
        WRITE32(0x200, b_sysglobal);   /* SGLOBAL/B_SYSGLOBAL: ptr to sysglobal base */
        WRITE32(0x204, 0x00FE0600);    /* loader_link: ptr to loader stub in ROM */
        WRITE32(0x208, 0);             /* C_DOMAIN_PTR: ptr to current domain cell */

        /* Low-memory pointers for PASCALINIT */
        WRITE32(0x218, version_addr);  /* adrparamptr → version */
        WRITE32(0x21C, 0x00020000); /* ldbaseptr: loader base */
        /* DRIVRJT ($210) — Driver Jump Table pointer.
         * The linker writes the DRIVERASM module base to $210.
         * CALLDRIVER dispatches through this jump table. */
        b_sysjt = smt_base + l_smt;
        WRITE16(0x22E, 1);         /* dev_type: profile */

        /* esysgloboff (offset 28 from param_block) points to end of sysglobal.
         * PASCALINIT uses this to set up A5 relocation. */

        printf("Loader params: param_block=$%X-%X, os_end=$%X, sysglobal=$%X-%X\n",
               p, version_addr, os_end, b_sysglobal, b_sysglobal + l_sysglobal);

        /* Pre-program OS-critical MMU segments in context 1.
         * The OS uses logical addresses computed as seg_num * $20000.
         * These segments need to map to the physical data areas.
         * From MMPRIM.TEXT: kernelmmu=17, realmemmmu=85, sysglobmmu=102 */
        {
            /* Helper: program an MMU segment directly in our data structures */
            #define SET_MMU_SEG(ctx, seg, slr_val, sor_val) do { \
                lisa->mem.segments[ctx][seg].slr = (slr_val); \
                lisa->mem.segments[ctx][seg].sor = (sor_val); \
                lisa->mem.segments[ctx][seg].changed = 3; \
            } while(0)

            /* P128p — proper hardware SLR encoding (matches do_an_mmu in
             * source-LDASM:411-414):
             *   non-stack (RW_MEM=$7, RO_MEM=$5): hw_lim = twos_comp(memsize)
             *   stack    (RW_STK=$6, RO_STK=$4): hw_lim = memsize - 1
             * Decode (used by lisa_mmu.c::mmu_translate):
             *   non-stack pages: 256 - hw_lim, with hw_lim=0 ⇒ 256 pages
             *   stack pages:     hw_lim + 1
             * `bytes` is the segment size in bytes; result is the full 16-bit
             * slr value with access nibble in the high byte and limit byte
             * in the low byte. Bytes = full 128KB ⇒ limit byte 0 (matches
             * Apple's "memsize=0 means 256 pages" convention). */
            #define SLR_MEM(access, bytes) \
                ((uint16_t)(((access) << 8) | \
                            ((((bytes) >> 9) >= 256) ? 0 : \
                             ((256u - ((bytes) >> 9)) & 0xFF))))
            #define SLR_STK(access, bytes) \
                ((uint16_t)(((access) << 8) | \
                            ((((bytes) >> 9) > 0) ? \
                             ((((bytes) >> 9) - 1) & 0xFF) : 0)))

            /* P127-NEXT: also write the SMT (in RAM at smt_base) so the
             * OS's Pascal code (REMAP_SEGMENT etc.) sees consistent
             * entries. Otherwise SMT[seg].origin stays at uninitialized
             * 0, and REMAP_SEGMENT's scan falsely matches segs with
             * old_memaddr=0 and reprograms random live segments (e.g.
             * seg-101 supervisor stack while we're running on it).
             *
             * SMT entry format (per LDASM do_an_mmu):
             *   +0: origin (word, in 512-byte blocks = mempgsize)
             *   +2: access (byte: $5=RO, $6=stack, $7=RW, $C=absent)
             *   +3: limit (byte, in 512-byte blocks)
             *
             * We write for each pre-programmed SMT entry in domain 0
             * (SMT index = 0*128 + seg = seg). */
            #define SET_SMT_ENTRY(seg, origin_blk, access_byte, limit_blk) do { \
                uint32_t _a = (smt_base + (seg) * 4) & 0xFFFFFF; \
                lisa_mem_write8(&lisa->mem, _a + 0, ((origin_blk) >> 8) & 0xFF); \
                lisa_mem_write8(&lisa->mem, _a + 1, (origin_blk) & 0xFF); \
                lisa_mem_write8(&lisa->mem, _a + 2, (access_byte) & 0xFF); \
                lisa_mem_write8(&lisa->mem, _a + 3, (limit_blk) & 0xFF); \
            } while(0)

            int ctx = 1;  /* Normal context */

            /* sysglobmmu (102): maps $CC0000 → physical sysglobal.
             * SLR covers full 128KB: our layout places superstack physically
             * adjacent to sysglobal within seg-102's window, and INITSYS/
             * HINITIT access it via this segment. Without demand-paging, the
             * whole window must be valid. SMT keeps l_sysglobal for OS
             * bookkeeping (MOVE_SEG, REMAP_SEGMENT use the SMT limit). */
            SET_MMU_SEG(ctx, 102, SLR_MEM(0x07, 0x20000), (uint16_t)(b_sysglobal >> 9));
            SET_SMT_ENTRY(102, b_sysglobal / 512, 0x07, l_sysglobal / 512);

            /* syslocmmu (103): maps $CE0000 → physical syslocal.
             * P127: phys base is b_sysglobal + $20000 (past seg-102's
             * 128KB phys window) — see the comment in the outer
             * b_syslocal decl above. Must match the outer value.
             * SLR covers full 128KB: HLEs allocate data-seg buffers within
             * this segment's logical window and we don't demand-page. */
            uint32_t b_syslocal = b_sysglobal + 0x20000;
            uint32_t l_syslocal = 0x4000;
            SET_MMU_SEG(ctx, 103, SLR_MEM(0x07, 0x20000), (uint16_t)(b_syslocal >> 9));
            SET_SMT_ENTRY(103, b_syslocal / 512, 0x07, l_syslocal / 512);

            /* Stack segments: Lisa MMU DO_AN_MMU computes SOR differently
             * for stack type ($600): SOR = origin + length - hw_adjust,
             * where hw_adjust = $100 pages (128KB = one full segment).
             * This places the stack's physical TOP at the TOP of the MMU
             * segment, so downward growth works correctly.
             * Formula: SOR = (base >> 9) + (length >> 9) - 0x100 */
            #define STACK_SOR(base, len) \
                (uint16_t)(((base) >> 9) + ((len) >> 9) - 0x100)

            /* superstkmmu (101): maps $CA0000 → physical supervisor stack.
             * SLR covers full 128KB: without demand-paging, REG_TO_MAPPED
             * and kernel code access the full segment extent. SMT keeps
             * the real l_superstack for OS bookkeeping. */
            SET_MMU_SEG(ctx, 101, SLR_STK(0x06, 0x20000), STACK_SOR(b_superstack, l_superstack));
            SET_SMT_ENTRY(101, b_superstack / 512, 0x06, l_superstack / 512);

            /* stackmmu (123): maps $F60000 → physical user stack + jump table.
             * SLR covers full 128KB: OS init code accesses the full segment
             * (zero-fill, jump table setup) and we don't implement demand-paging. */
            uint32_t b_stack = b_syslocal + l_syslocal;
            uint32_t b_opustack = b_stack;
            SET_MMU_SEG(ctx, 123, SLR_STK(0x06, 0x20000), STACK_SOR(b_opustack, l_opustack));
            SET_SMT_ENTRY(123, b_opustack / 512, 0x06, l_opustack / 512);

            /* Also map segment 104 for legacy compatibility */
            SET_MMU_SEG(ctx, 104, SLR_STK(0x06, 0x20000), STACK_SOR(b_stack, l_opustack));
            SET_SMT_ENTRY(104, b_stack / 512, 0x06, l_opustack / 512);

            #undef STACK_SOR

            /* screenmmu (105): maps $D20000 → physical screen */
            SET_MMU_SEG(ctx, 105, SLR_MEM(0x07, l_screen), (uint16_t)(b_screen >> 9));
            SET_SMT_ENTRY(105, b_screen / 512, 0x07, l_screen / 512);

            /* realmemmmu (85-100): identity map first 2MB as real memory */
            for (int s = 85; s <= 100; s++) {
                SET_MMU_SEG(ctx, s, 0x0700, (uint16_t)((s - 85) * 256));
            }

            /* kernelmmu (17-48): map OS code segments to physical code */
            /* OS code is at physical $400-$6A000. Each segment is 128KB.
             * Map segment 17 → physical $0, segment 18 → $20000, etc. */
            for (int s = 17; s <= 20; s++) {
                SET_MMU_SEG(ctx, s, 0x0500, (uint16_t)((s - 17) * 256)); /* read-only */
            }

            /* Also map segments in context 0 (start mode) for safety */
            for (int s = 0; s < 128; s++) {
                if (lisa->mem.segments[1][s].changed) {
                    lisa->mem.segments[0][s] = lisa->mem.segments[1][s];
                }
            }

            fprintf(stderr, "MMU: pre-programmed sysglobmmu(102)=$%03X, realmemmmu(85-100), kernelmmu(17-20)\n",
                    lisa->mem.segments[1][102].sor);
            /* Note: MMU translation is not active yet (setup mode).
             * After the boot ROM exits setup mode, segment 102 will
             * map $CC0000 → $E2000 for POOL_INIT and GETSPACE. */

            #undef SET_MMU_SEG
            #undef SLR_MEM
            #undef SLR_STK
        }
        /* Verify RAM at $4EC matches linker output */
        printf("RAM at $4E8-$4FF: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X\n",
               lisa->mem.ram[0x4E8], lisa->mem.ram[0x4E9], lisa->mem.ram[0x4EA], lisa->mem.ram[0x4EB],
               lisa->mem.ram[0x4EC], lisa->mem.ram[0x4ED], lisa->mem.ram[0x4EE], lisa->mem.ram[0x4EF],
               lisa->mem.ram[0x4F0], lisa->mem.ram[0x4F1], lisa->mem.ram[0x4F2], lisa->mem.ram[0x4F3]);

        /* Param block diagnostics */
        {
            uint32_t off28 = version_addr - 28;
            uint32_t val28 = (lisa->mem.ram[off28]<<24)|(lisa->mem.ram[off28+1]<<16)|
                             (lisa->mem.ram[off28+2]<<8)|lisa->mem.ram[off28+3];
            fprintf(stderr, "Param block: version=$%X, b_intrin_ptrs @$%X=$%08X\n",
                    version_addr, off28, val28);
        }

        } /* end if (!is_real_image) */

        #undef WRITE32
        #undef WRITE16
    }

    /* Debug: verify ROM is loaded before reset */
    printf("Reset: setup_mode=%d, rom[0..7]=%02X %02X %02X %02X %02X %02X %02X %02X\n",
           lisa->mem.setup_mode,
           lisa->mem.rom[0], lisa->mem.rom[1], lisa->mem.rom[2], lisa->mem.rom[3],
           lisa->mem.rom[4], lisa->mem.rom[5], lisa->mem.rom[6], lisa->mem.rom[7]);

    /* Patch ROM BEFORE reset: set initial SSP and A6 to user stack area.
     * INITSYS's frame must be within the user stack MMU segment so that
     * REG_TO_MAPPED's physical→mapped address translation works. */
    {
        #define RAM32(a) ((uint32_t)lisa->mem.ram[(a)]<<24 | (uint32_t)lisa->mem.ram[(a)+1]<<16 | \
                          (uint32_t)lisa->mem.ram[(a)+2]<<8 | (uint32_t)lisa->mem.ram[(a)+3])
        uint32_t va = RAM32(0x218);  /* version_addr from parameter block */
        if (va > 0 && va < LISA_RAM_SIZE) {
            uint32_t b_op = RAM32(va - 68);  /* b_opustack (17th field) */
            uint32_t l_op = RAM32(va - 72);  /* l_opustack (18th field) */
            uint32_t e_us = b_op + l_op;     /* top of user stack */
            if (e_us > 0x1000 && e_us < LISA_RAM_SIZE) {
                /* Patch ROM initial SSP (vector 0) */
                lisa->mem.rom[0] = (e_us >> 24) & 0xFF;
                lisa->mem.rom[1] = (e_us >> 16) & 0xFF;
                lisa->mem.rom[2] = (e_us >> 8) & 0xFF;
                lisa->mem.rom[3] = e_us & 0xFF;
                /* Patch ALL MOVEA.L #$00079000,Ax in ROM (A7 at $FE0400, A6 later).
                 * Pattern: xx7C 00079000 where xx = 2E (A7) or 2C (A6). */
                for (int ri = 0; ri < 0x3F00; ri += 2) {
                    if ((lisa->mem.rom[ri] == 0x2E || lisa->mem.rom[ri] == 0x2C) &&
                        lisa->mem.rom[ri+1] == 0x7C &&
                        lisa->mem.rom[ri+2] == 0x00 && lisa->mem.rom[ri+3] == 0x07 &&
                        lisa->mem.rom[ri+4] == 0x90 && lisa->mem.rom[ri+5] == 0x00) {
                        lisa->mem.rom[ri+2] = (e_us >> 24) & 0xFF;
                        lisa->mem.rom[ri+3] = (e_us >> 16) & 0xFF;
                        lisa->mem.rom[ri+4] = (e_us >> 8) & 0xFF;
                        lisa->mem.rom[ri+5] = e_us & 0xFF;
                    }
                }
                fprintf(stderr, "Boot stack patched: SSP=A6=$%06X (b_opustack=$%X+$%X)\n",
                        e_us, b_op, l_op);
            }
        }
        #undef RAM32
    }

    /* Copy MMU context 1 to context 0 (setup/start mode context).
     * The boot ROM programs segments via CXASEL which targets context 1.
     * But during setup mode, the CPU uses context 0 for all address
     * translation (except I/O and ROM). Without this copy, code that
     * toggles setup mode ON (like DO_AN_MMU in the boot loader) would
     * lose access to MMU-mapped segments since context 0 is empty. */
    for (int s = 0; s < MMU_NUM_SEGMENTS; s++) {
        if (lisa->mem.segments[1][s].changed) {
            lisa->mem.segments[0][s] = lisa->mem.segments[1][s];
        }
    }

    m68k_reset(&lisa->cpu);

    /* Set A5 to initial global data pointer (loader normally does this).
     * PASCALINIT in starasm1 expects A5 to point to the end of the
     * user-stack global area, which it copies into sysglobal. */
    lisa->cpu.a[5] = 0x14000;  /* Point into sysglobal area */

    printf("After reset: PC=$%08X SSP=$%08X A5=$%08X\n",
           lisa->cpu.pc, lisa->cpu.ssp, lisa->cpu.a[5]);

    /* Queue initial COPS data (keyboard ID) so the OS boot spin loop
     * at $520842 can proceed. The spin loop polls VIA2 port B bit 0
     * for data availability, then reads port A to get the data.
     *
     * We write directly to the queue WITHOUT triggering VIA2 CA1.
     * If we used cops_enqueue, it would set CA1 in IFR, causing an
     * immediate interrupt after INTSON. The interrupt handler can't
     * handle COPS data yet (driver not initialized), leading to an
     * infinite loop. By writing the queue directly, the data is
     * available via port B polling but no interrupt fires. */
    cops_queue_init(&lisa->cops_rx);
    lisa->cops_rx.queue[0] = 0x80;  /* Reset/status indicator */
    lisa->cops_rx.queue[1] = 0x2F;  /* Keyboard ID: US layout */
    lisa->cops_rx.count = 2;
    lisa->cops_rx.tail = 2;

    lisa->running = true;
    lisa->power_on = true;
    lisa->frame_cycles = 0;
    lisa->total_frames = 0;
}

bool lisa_load_rom(lisa_t *lisa, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Failed to open ROM: %s\n", path);
        return false;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size <= 0 || size > LISA_ROM_SIZE * 2) {
        fprintf(stderr, "Invalid ROM size: %ld bytes\n", size);
        fclose(f);
        return false;
    }

    uint8_t *buf = malloc(size);
    if (!buf) { fclose(f); return false; }

    fread(buf, 1, size, f);
    fclose(f);

    lisa_mem_load_rom(&lisa->mem, buf, size);
    free(buf);

    printf("Loaded ROM: %s (%ld bytes)\n", path, size);
    return true;
}

bool lisa_mount_profile(lisa_t *lisa, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Failed to open ProFile image: %s\n", path);
        return false;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    lisa->profile.data = malloc(size);
    if (!lisa->profile.data) { fclose(f); return false; }

    fread(lisa->profile.data, 1, size, f);
    fclose(f);

    lisa->profile.data_size = size;
    lisa->profile.mounted = true;
    lisa->profile.state = 0;
    lisa->profile.buf_index = 0;
    lisa->profile.busy = false;

    /* Also mount on the new protocol-accurate ProFile */
    profile_init(&lisa->prof);
    profile_mount(&lisa->prof, lisa->profile.data, size);

    printf("Mounted ProFile: %s (%ld bytes, %ld blocks)\n",
           path, size, size / PROFILE_BLOCK_SIZE);
    return true;
}

bool lisa_mount_floppy(lisa_t *lisa, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Failed to open floppy image: %s\n", path);
        return false;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    lisa->floppy.data = malloc(size);
    if (!lisa->floppy.data) { fclose(f); return false; }

    fread(lisa->floppy.data, 1, size, f);
    fclose(f);

    lisa->floppy.data_size = size;
    lisa->floppy.mounted = true;
    lisa->floppy.write_protect = false;

    printf("Mounted floppy: %s (%ld bytes)\n", path, size);
    return true;
}

int lisa_run_frame(lisa_t *lisa) {
    if (!lisa->running || !lisa->power_on)
        return 0;

    g_lisa = lisa;
    int cycles_this_frame = 0;
    int via_tick_accum = 0;

    /* Clear any stale vretrace IRQ from previous frame BEFORE executing */
    if (!lisa->faithful_hw) {
        lisa->mem.vretrace_irq = false;
        lisa->irq_vretrace = 0;
    }

    /* Simple sparse PC histogram (page-level) for diag frames.
     * Uses a small closed hash table — good enough for rough location. */
    #define PC_HIST_SLOTS 64
    static uint32_t pc_hist_page[PC_HIST_SLOTS];
    static uint32_t pc_hist_cnt[PC_HIST_SLOTS];
    static int pc_hist_gen = 0;
    if (pc_hist_gen != g_emu_generation) { memset(pc_hist_page, 0, sizeof(pc_hist_page)); memset(pc_hist_cnt, 0, sizeof(pc_hist_cnt)); pc_hist_gen = g_emu_generation; }

    while (cycles_this_frame < LISA_CYCLES_PER_FRAME) {
        int batch = 64;
        int executed = m68k_execute(&lisa->cpu, batch);
        cycles_this_frame += executed;
        via_tick_accum += executed;

        {
            uint32_t page = (lisa->cpu.pc & 0xFFFFFF) >> 8;  /* 256-byte pages */
            uint32_t h = (page * 2654435761u) & (PC_HIST_SLOTS - 1);
            for (int probe = 0; probe < PC_HIST_SLOTS; probe++) {
                uint32_t slot = (h + probe) & (PC_HIST_SLOTS - 1);
                if (pc_hist_cnt[slot] == 0) {
                    pc_hist_page[slot] = page;
                    pc_hist_cnt[slot] = 1;
                    break;
                }
                if (pc_hist_page[slot] == page) {
                    pc_hist_cnt[slot]++;
                    break;
                }
            }
        }

        /* VIA 6522 is clocked at Φ2 = CPU/10 (≈500 kHz on a 5 MHz Lisa).
         * Accumulate CPU cycles, then pass VIA cycles (/10) to via_tick,
         * keeping the remainder so we don't lose fractional ticks. */
        if (via_tick_accum >= 10) {
            int via_cycles = via_tick_accum / 10;
            via_tick(&lisa->via1, via_cycles);
            via_tick(&lisa->via2, via_cycles);
            via_tick_accum -= via_cycles * 10;
        }

        profile_tick(&lisa->prof, executed);
        via1_sync_bsy(lisa);

        /* P120: Phase-5 IRQ-driven I/O completion.
         * When the ProFile state machine finishes a READ data-out or WRITE
         * data-in phase, it sets completion_pending. Real ProFile asserts
         * /IRQ → VIA1 CA1 at that point; emu mirrors it by driving CA1.
         * Propagates: update_irq → via1_irq callback → irq_via1 → CPU IRQ
         * level 1 → INT1V ($64) → our $3F4 sentinel (step-2). */
        /* Faithful mode gets CA1 from real BSY edges only (via1_sync_bsy). */
        if (profile_check_irq(&lisa->prof) && !lisa->faithful_hw) {
            DBGSTATIC(int, ca1_log, 0);
            uint8_t ifr_pre = lisa->via1.ifr;
            via_trigger_ca1(&lisa->via1);
            if (ca1_log < 20) {
                fprintf(stderr, "P120 ProFile completion → VIA1 CA1 #%d "
                        "(IER=$%02X IFR=$%02X→$%02X irq_via1=%d "
                        "pending_irq=%d) PC=$%06X\n",
                        ++ca1_log, lisa->via1.ier, ifr_pre, lisa->via1.ifr,
                        lisa->irq_via1, lisa->cpu.pending_irq,
                        lisa->cpu.pc);
            }
        }
    }

    /* Debug: log CPU/VIA/vector state once after significant execution */
    DBGSTATIC(int, frame_count, 0);
    frame_count++;

    /* P120 step-2 end-to-end plumbing synthetic test (one-shot, gated off).
     * Flip to `#if 1` to verify the IRQ chain end-to-end: synth fires CA1,
     * CPU takes level-1 IRQ, PC jumps to INT1V ($3F4 sentinel), Level1 HLE
     * clears IFR, RTE returns. Previously observed: IRQ #1 is the synth
     * CA1 with IFR=$02→$00; IRQ #2+ are vretrace level-1 IRQs (IFR=$00,
     * no VIA1 source) also taken through $3F4 because vretrace uses the
     * same level. Both paths confirm the plumbing.
     *
     * Gated off in normal builds because lowering CPU IPL would unmask
     * vretrace IRQs that the real boot currently keeps deferred (INTSON
     * body never runs natively post-SYS_PROC_INIT). Re-enable only for
     * diagnostic verification. */
#if 0
    DBGSTATIC(int, p120_synth_gen, -1);
    if (frame_count >= 200 && p120_synth_gen != g_emu_generation) {
        p120_synth_gen = g_emu_generation;
        uint16_t old_sr = lisa->cpu.sr;
        lisa->cpu.sr &= ~0x0700;  /* clear IPL mask → accept level-1 IRQ */
        fprintf(stderr, "P120 step-2 SYNTH: firing one-shot CA1 test @frame %d "
                "(pre: IER=$%02X IFR=$%02X irq_via1=%d INT1V=$%02X%02X%02X%02X "
                "PC=$%06X SR=$%04X→$%04X)\n",
                frame_count, lisa->via1.ier, lisa->via1.ifr, lisa->irq_via1,
                lisa->mem.ram[0x64], lisa->mem.ram[0x65],
                lisa->mem.ram[0x66], lisa->mem.ram[0x67],
                lisa->cpu.pc, old_sr, lisa->cpu.sr);
        via_write(&lisa->via1, VIA_IER, 0x80 | VIA_IRQ_CA1);
        lisa->prof.completion_pending = true;
    }
#endif

    /* Don't force-unmask interrupts or generate vretrace during init.
     * The OS must complete INITSYS before interrupt handlers are ready.
     * INTSON(0) at the end of BOOT_IO_INIT enables interrupts naturally. */
    if (frame_count == 5) {
        /* Dump the DO_AN_MMU code at mmucodemmu physical address */
        uint16_t sor84 = lisa->mem.segments[1][84].sor;
        if (sor84 != 0) {
            uint32_t phys84 = ((uint32_t)sor84 << 9) + 0x4000;
            phys84 %= LISA_RAM_SIZE;
            fprintf(stderr, "=== MMUCODEMMU CODE at phys $%06X (SOR=$%03X) ===\n", phys84, sor84);
            for (int row = 0; row < 16; row++) {
                uint32_t a = (phys84 + row * 16) % LISA_RAM_SIZE;
                fprintf(stderr, "  +$%03X:", row * 16);
                for (int i = 0; i < 16; i++)
                    fprintf(stderr, " %02X", lisa->mem.ram[(a + i) % LISA_RAM_SIZE]);
                fprintf(stderr, "\n");
            }
        }
        /* Dump memory around PC=$3015C to decode the wait loop */
        uint32_t pc = lisa->cpu.pc;
        fprintf(stderr, "=== FRAME 5 DIAGNOSTIC DUMP ===\n");
        /* Dump INIT_FREEPOOL generated code */
        fprintf(stderr, "INIT_FREEPOOL @$BD034 (64 bytes):\n");
        for (int row = 0; row < 4; row++) {
            uint32_t a = 0xBD034 + row * 16;
            fprintf(stderr, "  $%06X:", a);
            for (int i = 0; i < 16; i += 2)
                fprintf(stderr, " %02X%02X", lisa->mem.ram[a+i], lisa->mem.ram[a+i+1]);
            fprintf(stderr, "\n");
        }
        fprintf(stderr, "Code $0490-$04F8:");
        for (int i = 0; i < 104; i += 2)
            fprintf(stderr, " %02X%02X", lisa->mem.ram[0x490+i], lisa->mem.ram[0x490+i+1]);
        fprintf(stderr, "\n");
        fprintf(stderr, "PC=$%06X SR=$%04X stopped=%d pending_irq=%d\n",
                pc, lisa->cpu.sr, lisa->cpu.stopped, lisa->cpu.pending_irq);

        /* Dump bytes at $30150-$30170 (physical RAM, since PC is low) */
        fprintf(stderr, "Memory $30150-$30170:");
        for (uint32_t a = 0x30150; a <= 0x30170; a += 2)
            fprintf(stderr, " %02X%02X", lisa->mem.ram[a], lisa->mem.ram[a+1]);
        fprintf(stderr, "\n");

        /* Also dump bytes around current PC */
        fprintf(stderr, "Memory @PC-8..+16 ($%06X):", pc);
        for (uint32_t a = (pc > 8 ? pc - 8 : 0); a < pc + 16; a += 2)
            fprintf(stderr, " %02X%02X", lisa->mem.ram[a], lisa->mem.ram[a+1]);
        fprintf(stderr, "\n");

        /* All CPU registers */
        fprintf(stderr, "D0=$%08X D1=$%08X D2=$%08X D3=$%08X\n",
                lisa->cpu.d[0], lisa->cpu.d[1], lisa->cpu.d[2], lisa->cpu.d[3]);
        fprintf(stderr, "D4=$%08X D5=$%08X D6=$%08X D7=$%08X\n",
                lisa->cpu.d[4], lisa->cpu.d[5], lisa->cpu.d[6], lisa->cpu.d[7]);
        fprintf(stderr, "A0=$%08X A1=$%08X A2=$%08X A3=$%08X\n",
                lisa->cpu.a[0], lisa->cpu.a[1], lisa->cpu.a[2], lisa->cpu.a[3]);
        fprintf(stderr, "A4=$%08X A5=$%08X A6=$%08X A7=$%08X\n",
                lisa->cpu.a[4], lisa->cpu.a[5], lisa->cpu.a[6], lisa->cpu.a[7]);

        /* VIA1 and VIA2 IER/IFR state */
        fprintf(stderr, "VIA1: IER=$%02X IFR=$%02X PORTA=$%02X PORTB=$%02X DDRA=$%02X DDRB=$%02X\n",
                lisa->via1.ier, lisa->via1.ifr,
                lisa->via1.ora, lisa->via1.orb,
                lisa->via1.ddra, lisa->via1.ddrb);
        fprintf(stderr, "VIA2: IER=$%02X IFR=$%02X PORTA=$%02X PORTB=$%02X DDRA=$%02X DDRB=$%02X\n",
                lisa->via2.ier, lisa->via2.ifr,
                lisa->via2.ora, lisa->via2.orb,
                lisa->via2.ddra, lisa->via2.ddrb);
        fprintf(stderr, "=== END FRAME 5 DUMP ===\n");
    }
    /* NOTE: Pre-built Lisa OS 3.1 uses hardcoded initialization, not
     * the parameter-block/GETLDMAP mechanism. No $218 fix needed. */
    if (frame_count == 500 || frame_count == 600 || frame_count == 700 || frame_count == 800) {
        /* Dump code at stuck PC */
        uint32_t pc = lisa->cpu.pc;
        pc = lisa->cpu.pc;
        fprintf(stderr, "  CODE @$%06X: ", pc);
        for (int i = -16; i < 24; i += 2)
            fprintf(stderr, "%04X ", lisa_mem_read16(&lisa->mem, pc + i));
        /* Dump the COPS polling subroutine at $208904 */
        fprintf(stderr, "\n  COPSPOLL @$208904: ");
        for (int i = 0; i < 48; i += 2)
            fprintf(stderr, "%04X ", lisa_mem_read16(&lisa->mem, 0x208904 + i));
        fprintf(stderr, "\n  D0=$%08X D1=$%08X A0=$%08X A6=$%08X SP=$%08X\n",
                lisa->cpu.d[0], lisa->cpu.d[1], lisa->cpu.a[0], lisa->cpu.a[6], lisa->cpu.a[7]);
    }
    /* Trace POOL_INIT: check if its code was reached by frame 10 */
    if (frame_count == 10 && lisa->hle.system_error) {
        /* POOL_INIT address is at the JSR target before ADDA.W #24,SP in STARTUP */
        uint32_t pool_init_addr = 0;
        for (uint32_t a = 0x4F00; a < 0x5100 && a + 10 < LISA_RAM_SIZE; a += 2) {
            uint16_t w = (lisa->mem.ram[a] << 8) | lisa->mem.ram[a+1];
            if (w == 0x4EB9) {
                uint32_t tgt = ((uint32_t)lisa->mem.ram[a+2]<<24) | ((uint32_t)lisa->mem.ram[a+3]<<16) |
                               ((uint32_t)lisa->mem.ram[a+4]<<8) | lisa->mem.ram[a+5];
                uint16_t after = (lisa->mem.ram[a+6] << 8) | lisa->mem.ram[a+7];
                if (tgt >= 0x5000 && tgt < 0x10000 && after == 0xDEFC) {
                    uint16_t clean = (lisa->mem.ram[a+8] << 8) | lisa->mem.ram[a+9];
                    if (clean == 0x0018) { pool_init_addr = tgt; break; }
                }
            }
        }
        if (pool_init_addr) {
            /* Dump POOL_INIT function prologue to see if it was modified/reached */
            fprintf(stderr, "  POOL_INIT @$%06X (first 32 bytes): ", pool_init_addr);
            for (uint32_t i = 0; i < 32; i += 2)
                fprintf(stderr, "%04X ", lisa_mem_read16(&lisa->mem, pool_init_addr + i));
            fprintf(stderr, "\n");
            /* Check INIT_FREEPOOL address from first JSR in POOL_INIT */
            for (uint32_t a = pool_init_addr; a < pool_init_addr + 0x100; a += 2) {
                uint16_t w2 = lisa_mem_read16(&lisa->mem, a);
                if (w2 == 0x4EB9) {
                    uint32_t tgt = lisa_mem_read32(&lisa->mem, a + 2);
                    fprintf(stderr, "  POOL_INIT calls JSR $%06X at $%06X\n", tgt, a);
                    break;
                }
            }
        }
        /* Check STARTUP call chain: dump INITSYS body hex and JSR targets */
        fprintf(stderr, "  INITSYS @$4F34 first 32 bytes (phys RAM): ");
        for (int i = 0; i < 32; i += 2)
            fprintf(stderr, "%02X%02X ", lisa->mem.ram[0x4F34+i], lisa->mem.ram[0x4F34+i+1]);
        fprintf(stderr, "\n  INITSYS @$4F34 first 32 bytes (MMU read): ");
        for (int i = 0; i < 32; i += 2)
            fprintf(stderr, "%04X ", lisa_mem_read16(&lisa->mem, 0x4F34+i));
        /* Debug: verify RAM read at known JSR location $4F46 */
        fprintf(stderr, "\n  RAM[$4F46]=%02X%02X (expect 4EB9), word=%04X\n",
                lisa->mem.ram[0x4F46], lisa->mem.ram[0x4F47],
                (uint16_t)((lisa->mem.ram[0x4F46] << 8) | lisa->mem.ram[0x4F47]));
        fprintf(stderr, "  INITSYS JSR targets ($4F34-$5140):\n    ");
        int jsr_count = 0;
        for (uint32_t a = 0x4F34; a < 0x5140; a += 2) {
            uint16_t w = (uint16_t)((lisa->mem.ram[a] << 8) | lisa->mem.ram[a+1]);
            if (w == 0x4EB9) {
                uint32_t tgt = ((uint32_t)lisa->mem.ram[a+2]<<24) | ((uint32_t)lisa->mem.ram[a+3]<<16) |
                               ((uint32_t)lisa->mem.ram[a+4]<<8) | lisa->mem.ram[a+5];
                fprintf(stderr, "$%06X→$%06X  ", a, tgt);
                if (++jsr_count % 4 == 0) fprintf(stderr, "\n    ");
            }
        }
        fprintf(stderr, "(found %d JSRs)\n", jsr_count);
    }
    if (frame_count == 10 || frame_count == 60 || frame_count == 300 || frame_count == 800 || frame_count == 1500 || frame_count == 3000 || frame_count == 6000) {
        fprintf(stderr, "DIAG frame %d: PC=$%06X SR=$%04X stopped=%d pending_irq=%d setup=%d\n",
                frame_count, lisa->cpu.pc, lisa->cpu.sr, lisa->cpu.stopped,
                lisa->cpu.pending_irq, lisa->mem.setup_mode);
        /* Dump top PC histogram buckets and reset */
        {
            uint32_t top_page[6] = {0};
            uint32_t top_cnt[6] = {0};
            for (int s = 0; s < PC_HIST_SLOTS; s++) {
                if (pc_hist_cnt[s] == 0) continue;
                for (int k = 0; k < 6; k++) {
                    if (pc_hist_cnt[s] > top_cnt[k]) {
                        for (int j = 5; j > k; j--) {
                            top_page[j] = top_page[j-1];
                            top_cnt[j]  = top_cnt[j-1];
                        }
                        top_page[k] = pc_hist_page[s];
                        top_cnt[k]  = pc_hist_cnt[s];
                        break;
                    }
                }
            }
            fprintf(stderr, "  PC hot pages:");
            for (int k = 0; k < 6 && top_cnt[k] > 0; k++)
                fprintf(stderr, " $%06X×%u", top_page[k] << 8, top_cnt[k]);
            fprintf(stderr, "\n");
            for (int s = 0; s < PC_HIST_SLOTS; s++) {
                pc_hist_cnt[s] = 0;
                pc_hist_page[s] = 0;
            }
        }
        /* VEC-HIST: top exception vectors since last DIAG frame, then reset. */
        {
            int top_v[6] = {-1,-1,-1,-1,-1,-1};
            int top_c[6] = {0};
            for (int v = 0; v < 256; v++) {
                int c = m68k_exception_histogram[v];
                if (c == 0) continue;
                for (int k = 0; k < 6; k++) {
                    if (c > top_c[k]) {
                        for (int j = 5; j > k; j--) { top_v[j]=top_v[j-1]; top_c[j]=top_c[j-1]; }
                        top_v[k] = v; top_c[k] = c;
                        break;
                    }
                }
            }
            fprintf(stderr, "  VEC-HIST:");
            for (int k = 0; k < 6 && top_c[k] > 0; k++)
                fprintf(stderr, " v%d×%d", top_v[k], top_c[k]);
            fprintf(stderr, "\n");
            for (int v = 0; v < 256; v++) m68k_exception_histogram[v] = 0;
        }
        /* TRAP #5 selector histogram: which HW interface routine is hot? */
        {
            int top_s[6] = {-1,-1,-1,-1,-1,-1};
            int top_c[6] = {0};
            for (int s = 0; s < 256; s++) {
                int c = m68k_trap5_selector_histogram[s];
                if (c == 0) continue;
                for (int k = 0; k < 6; k++) {
                    if (c > top_c[k]) {
                        for (int j = 5; j > k; j--) { top_s[j]=top_s[j-1]; top_c[j]=top_c[j-1]; }
                        top_s[k] = s; top_c[k] = c;
                        break;
                    }
                }
            }
            fprintf(stderr, "  TRAP5-SEL:");
            for (int k = 0; k < 6 && top_c[k] > 0; k++)
                fprintf(stderr, " d7=%d×%d", top_s[k], top_c[k]);
            fprintf(stderr, "\n");
            for (int s = 0; s < 256; s++) m68k_trap5_selector_histogram[s] = 0;
        }
        /* Sysglobal pool header at logical $CC0000+$A000 — look for forward progress. */
        {
            uint32_t base = 0xCC0000 + 0xA000;
            fprintf(stderr, "  SGHEAP @$%06X:", base);
            for (int i = 0; i < 32; i += 4) {
                uint32_t w = lisa_mem_read32(&lisa->mem, base + i);
                fprintf(stderr, " %08X", w);
            }
            fprintf(stderr, "\n");
        }
        /* Screen-address globals (libhw-DRIVERS equs: $110 alt, $160 main, $170/$174 phys). */
        {
            uint32_t scrn_log = lisa_mem_read32(&lisa->mem, 0x160);
            uint32_t altscrn_log = lisa_mem_read32(&lisa->mem, 0x110);
            uint32_t scrn_phy = lisa_mem_read32(&lisa->mem, 0x174);
            uint32_t altscrn_phy = lisa_mem_read32(&lisa->mem, 0x170);
            fprintf(stderr, "  SCRN log=$%08X alt=$%08X phys=$%08X altphys=$%08X\n",
                    scrn_log, altscrn_log, scrn_phy, altscrn_phy);
        }
        fprintf(stderr, "  VIA1: t1_run=%d t1_cnt=%d t1_latch=%d ier=$%02X ifr=$%02X\n",
                lisa->via1.t1_running, lisa->via1.t1_counter, lisa->via1.t1_latch,
                lisa->via1.ier, lisa->via1.ifr);
        fprintf(stderr, "  VIA2: t1_run=%d t1_cnt=%d t1_latch=%d ier=$%02X ifr=$%02X\n",
                lisa->via2.t1_running, lisa->via2.t1_counter, lisa->via2.t1_latch,
                lisa->via2.ier, lisa->via2.ifr);
        /* Test MMU write at runtime */
        if (frame_count == 10) {
            /* Write $AB to logical $CC0000, check translated physical address.
             * sysglobmmu(102) SOR maps $CC0000 to physical b_sysglobal. */
            uint16_t sor102 = lisa->mem.segments[1][102].sor;
            uint32_t expected_phys = (uint32_t)sor102 << 9;
            lisa_mem_write8(&lisa->mem, 0xCC0000, 0xAB);
            uint8_t got = (expected_phys < LISA_RAM_SIZE) ? lisa->mem.ram[expected_phys] : 0;
            fprintf(stderr, "  MMU WRITE TEST: wrote $AB to $CC0000, phys $%06X = $%02X (%s)\n",
                    expected_phys, got, got == 0xAB ? "PASS" : "FAIL");
            lisa_mem_write8(&lisa->mem, 0xCC0000, 0);  /* clean up */
        }
        if (frame_count == 60) {
            /* Main body is at $400 + body_offset. BRA.W at $400 jumps there. */
            uint16_t bra_disp = (lisa->mem.ram[0x402] << 8) | lisa->mem.ram[0x403];
            uint32_t body = 0x402 + (int16_t)bra_disp;
            fprintf(stderr, "Main body at $%06X:", body);
            for (uint32_t a = body; a < body + 24; a += 2)
                fprintf(stderr, " %02X%02X", lisa->mem.ram[a], lisa->mem.ram[a+1]);
            fprintf(stderr, "\n");

            /* Decode instruction at current PC */
            uint32_t pc = lisa->cpu.pc;
            fprintf(stderr, "=== FRAME 60 INSTRUCTION DECODE at PC=$%06X ===\n", pc);
            fprintf(stderr, "  Bytes at PC-16..+32:");
            for (uint32_t a = (pc > 16 ? pc - 16 : 0); a < pc + 32 && a < LISA_RAM_SIZE; a += 2) {
                if (a == pc) fprintf(stderr, " [");
                fprintf(stderr, "%02X%02X", lisa->mem.ram[a], lisa->mem.ram[a+1]);
                if (a == pc) fprintf(stderr, "]");
                else fprintf(stderr, " ");
            }
            fprintf(stderr, "\n");

            /* Decode the opcode word */
            uint16_t opcode = (lisa->mem.ram[pc] << 8) | lisa->mem.ram[pc+1];
            fprintf(stderr, "  Opcode=$%04X", opcode);
            if (opcode == 0x4E72) {
                uint16_t imm = (lisa->mem.ram[pc+2] << 8) | lisa->mem.ram[pc+3];
                fprintf(stderr, " → STOP #$%04X (waiting for interrupt level > %d)\n",
                        imm, (imm >> 8) & 7);
            } else if ((opcode & 0xFFC0) == 0x0800) {
                /* BTST #n,<ea> - static bit test */
                uint16_t bit = (lisa->mem.ram[pc+2] << 8) | lisa->mem.ram[pc+3];
                fprintf(stderr, " → BTST #%d,...\n", bit & 0x1F);
            } else if ((opcode & 0xF1C0) == 0x0100) {
                /* BTST Dn,<ea> - dynamic bit test */
                int reg = (opcode >> 9) & 7;
                fprintf(stderr, " → BTST D%d,...\n", reg);
            } else if ((opcode & 0xFF00) == 0x4A00) {
                /* TST */
                fprintf(stderr, " → TST\n");
            } else if ((opcode & 0xF000) == 0x6000) {
                /* Bcc */
                int cond = (opcode >> 8) & 0xF;
                const char *cc[] = {"BRA","BSR","BHI","BLS","BCC","BCS","BNE","BEQ",
                                    "BVC","BVS","BPL","BMI","BGE","BLT","BGT","BLE"};
                int8_t disp8 = opcode & 0xFF;
                if (disp8 == 0) {
                    int16_t disp16 = (int16_t)((lisa->mem.ram[pc+2] << 8) | lisa->mem.ram[pc+3]);
                    fprintf(stderr, " → %s.W $%06X (disp=%d)\n", cc[cond], pc + 2 + disp16, disp16);
                } else {
                    fprintf(stderr, " → %s.S $%06X (disp=%d)\n", cc[cond], pc + 2 + disp8, disp8);
                }
            } else if ((opcode & 0xFFF8) == 0x4E50) {
                /* LINK */
                fprintf(stderr, " → LINK A%d\n", opcode & 7);
            } else if (opcode == 0x4E75) {
                fprintf(stderr, " → RTS\n");
            } else if (opcode == 0x4E73) {
                fprintf(stderr, " → RTE\n");
            } else {
                fprintf(stderr, " → (unknown pattern, check 68000 manual)\n");
            }

            /* All registers at frame 60 */
            fprintf(stderr, "  D0=$%08X D1=$%08X D2=$%08X D3=$%08X\n",
                    lisa->cpu.d[0], lisa->cpu.d[1], lisa->cpu.d[2], lisa->cpu.d[3]);
            fprintf(stderr, "  D4=$%08X D5=$%08X D6=$%08X D7=$%08X\n",
                    lisa->cpu.d[4], lisa->cpu.d[5], lisa->cpu.d[6], lisa->cpu.d[7]);
            fprintf(stderr, "  A0=$%08X A1=$%08X A2=$%08X A3=$%08X\n",
                    lisa->cpu.a[0], lisa->cpu.a[1], lisa->cpu.a[2], lisa->cpu.a[3]);
            fprintf(stderr, "  A4=$%08X A5=$%08X A6=$%08X A7=$%08X\n",
                    lisa->cpu.a[4], lisa->cpu.a[5], lisa->cpu.a[6], lisa->cpu.a[7]);
            fprintf(stderr, "  VIA1: IER=$%02X IFR=$%02X ORA=$%02X ORB=$%02X\n",
                    lisa->via1.ier, lisa->via1.ifr, lisa->via1.ora, lisa->via1.orb);
            fprintf(stderr, "  VIA2: IER=$%02X IFR=$%02X ORA=$%02X ORB=$%02X\n",
                    lisa->via2.ier, lisa->via2.ifr, lisa->via2.ora, lisa->via2.orb);
            fprintf(stderr, "=== END FRAME 60 DECODE ===\n");
        }
        if (frame_count == 10) {
            /* Dump pool state after POOL_INIT.
             * sysglobal at $CC0000, expected pool header written by POOL_INIT. */
            int ctx = lisa->mem.current_context;
            fprintf(stderr, "  MMU state: enabled=%d ctx=%d seg102: sor=$%03X seg101: sor=$%03X seg123: sor=$%03X\n",
                    lisa->mem.mmu_enabled, ctx,
                    lisa->mem.segments[ctx][102].sor,
                    lisa->mem.segments[ctx][101].sor,
                    lisa->mem.segments[ctx][123].sor);
            /* Dump first 64 bytes of sysglobal pool (pool header) */
            fprintf(stderr, "  sysglobal pool @$CC0000 (first 64 bytes):\n");
            for (int row = 0; row < 4; row++) {
                uint32_t base = 0xCC0000 + row * 16;
                fprintf(stderr, "    $%06X:", base);
                for (int i = 0; i < 16; i += 2) {
                    fprintf(stderr, " %04X",
                            lisa_mem_read16(&lisa->mem, base + i));
                }
                fprintf(stderr, "\n");
            }
            /* Also check physical RAM directly */
            uint16_t sor102 = lisa->mem.segments[ctx][102].sor;
            uint32_t phys_sg = (uint32_t)sor102 << 9;
            fprintf(stderr, "  physical sysglobal @$%06X (first 32 bytes):\n    ", phys_sg);
            for (int i = 0; i < 32; i++) {
                fprintf(stderr, "%02X ", lisa->mem.ram[phys_sg + i]);
                if (i == 15) fprintf(stderr, "\n    ");
            }
            fprintf(stderr, "\n");
            /* Check pool header area at sgheap (offset $A000 into sysglobal) */
            fprintf(stderr, "  physical sgheap @$%06X (first 32 bytes):\n    ", phys_sg + 0xA000);
            for (int i = 0; i < 32; i++) {
                fprintf(stderr, "%02X ", lisa->mem.ram[phys_sg + 0xA000 + i]);
                if (i == 15) fprintf(stderr, "\n    ");
            }
            fprintf(stderr, "\n");
            /* Check A5 region (globals, negative offsets from A5) */
            fprintf(stderr, "  A5-relative globals (A5=$CC5FFC, physical @$%06X):\n", phys_sg + 0x5FFC);
            fprintf(stderr, "    A5-8: %08X  A5-4: %08X  A5+0: %08X\n",
                    lisa_mem_read32(&lisa->mem, 0xCC5FFC - 8),
                    lisa_mem_read32(&lisa->mem, 0xCC5FFC - 4),
                    lisa_mem_read32(&lisa->mem, 0xCC5FFC));
            /* Dump specific key globals using PASCALDEFS offsets (A5-relative) */
            uint32_t a5v = 0xCC6FFC; /* expected A5 from boot setup */
            fprintf(stderr, "  KEY GLOBALS (A5=$%06X, PASCALDEFS offsets):\n", a5v);
            fprintf(stderr, "    SGLOBAL @$200:                 $%08X\n",
                    lisa_mem_read32(&lisa->mem, 0x200));
            fprintf(stderr, "    sg_free_pool_addr (A5-24575):  $%08X\n",
                    lisa_mem_read32(&lisa->mem, a5v - 24575));
            fprintf(stderr, "    size_sglobal      (A5-24577):  $%04X\n",
                    lisa_mem_read16(&lisa->mem, a5v - 24577));
            fprintf(stderr, "    c_pcb_ptr         (A5-24617):  $%08X\n",
                    lisa_mem_read32(&lisa->mem, a5v - 24617));
            fprintf(stderr, "    b_syslocal_ptr    (A5-24785):  $%08X\n",
                    lisa_mem_read32(&lisa->mem, a5v - 24785));
            fprintf(stderr, "    mmrb_addr         (A5-25691):  $%08X\n",
                    lisa_mem_read32(&lisa->mem, a5v - 25691));
            fprintf(stderr, "    invoke_sched      (A5-24786):  $%02X\n",
                    lisa_mem_read8(&lisa->mem, a5v - 24786));
        }
        /* Check both framebuffers (main $1F8000, alt $1F0000). */
        {
            uint32_t main_addr = 2 * 1024 * 1024 - 0x8000;
            uint32_t alt_addr  = 2 * 1024 * 1024 - 0x10000;
            int nz_main = 0, nz_alt = 0;
            for (int i = 0; i < LISA_SCREEN_BYTES; i++) {
                if (main_addr + i < LISA_RAM_SIZE && lisa->mem.ram[main_addr + i] != 0x00) nz_main++;
                if (alt_addr  + i < LISA_RAM_SIZE && lisa->mem.ram[alt_addr  + i] != 0x00) nz_alt++;
            }
            fprintf(stderr, "  Screen main=%d/%d alt=%d/%d (active=%s)\n",
                    nz_main, LISA_SCREEN_BYTES, nz_alt, LISA_SCREEN_BYTES,
                    lisa->mem.video_alt ? "alt" : "main");
            /* At frame 800, render a simple ASCII thumbnail of whichever FB
             * has content so we can *see* what the OS is drawing. */
            if (frame_count == 800 || frame_count == 1500 || frame_count == 3000) {
                uint32_t dump_addr = nz_alt > nz_main ? alt_addr : main_addr;
                const char *which  = nz_alt > nz_main ? "ALT" : "MAIN";
                char path[128];
                snprintf(path, sizeof(path),
                         "./.claude-tmp/screen-frame%04d-%s.pbm",
                         frame_count, which);
                FILE *f = fopen(path, "wb");
                if (f) {
                    /* PBM P4 binary: width height, then packed bits.
                     * Lisa FB is 720×364 already bit-packed with MSB-first
                     * per-row and byte stride 90. A Lisa "1" bit means
                     * "black pixel"; PBM "1" also means "black" — match. */
                    fprintf(f, "P4\n%d %d\n", LISA_SCREEN_WIDTH, LISA_SCREEN_HEIGHT);
                    fwrite(&lisa->mem.ram[dump_addr],
                           1, LISA_SCREEN_BYTES, f);
                    fclose(f);
                    fprintf(stderr, "  SCREEN saved %s (%d non-zero bytes)\n",
                            path, which[0] == 'A' ? nz_alt : nz_main);
                }
            }
        }
        /* Check key exception vectors in RAM */
        uint32_t trap1_vec = ((uint32_t)lisa->mem.ram[0x84] << 24) |
                             ((uint32_t)lisa->mem.ram[0x85] << 16) |
                             ((uint32_t)lisa->mem.ram[0x86] << 8) |
                             lisa->mem.ram[0x87];
        uint32_t int1_vec = ((uint32_t)lisa->mem.ram[0x64] << 24) |
                            ((uint32_t)lisa->mem.ram[0x65] << 16) |
                            ((uint32_t)lisa->mem.ram[0x66] << 8) |
                            lisa->mem.ram[0x67];
        uint32_t int2_vec = ((uint32_t)lisa->mem.ram[0x68] << 24) |
                            ((uint32_t)lisa->mem.ram[0x69] << 16) |
                            ((uint32_t)lisa->mem.ram[0x6A] << 8) |
                            lisa->mem.ram[0x6B];
        fprintf(stderr, "  Vectors (RAM): TRAP1=$%08X INT1=$%08X INT2=$%08X\n",
                trap1_vec, int1_vec, int2_vec);
        /* Also read via CPU path to compare */
        uint32_t trap1_cpu = lisa_mem_read32(&lisa->mem, 0x84);
        fprintf(stderr, "  Vectors (CPU): TRAP1=$%08X  SGLOBAL@$200=$%08X\n",
                trap1_cpu,
                lisa_mem_read32(&lisa->mem, 0x200));
    }

    /* FORCE_UNMASK removed: with proper interrupt levels (VIA1=level 1,
     * VIA2=level 2, vretrace=level 1), interrupts should be delivered
     * naturally. Force-lowering IPL inside an existing handler caused
     * nested interrupt cascades. */

    /* Vertical retrace: pulse the IRQ for one instruction only.
     * Only enable after the OS has initialized interrupt handlers
     * (frame_count > 200 gives INITSYS time to complete). */
    if (lisa->faithful_hw) {
        /* Retrace latches and holds level 1 until software resets it. */
        lisa->vretrace_start_cycle = (uint32_t)lisa->cpu.total_cycles;
        if (lisa->mem.vretrace_enabled) vretrace_latch_set(lisa);
    } else if (lisa->mem.vretrace_enabled && frame_count > 200) {
        lisa->mem.vretrace_irq = true;
        lisa->irq_vretrace = 1;
        int level = 1;  /* vretrace is IRQ level 1 on Lisa */
        if (lisa->irq_via2) level = 2;  /* VIA2/COPS is IRQ level 2 on Lisa */
        m68k_set_irq(&lisa->cpu, level);

        /* Execute one instruction — enough for the CPU to take the IRQ */
        m68k_execute(&lisa->cpu, 50);

        /* Immediately clear */
        lisa->mem.vretrace_irq = false;
        lisa->irq_vretrace = 0;
        level = 0;
        if (lisa->irq_via1 || lisa->irq_floppy) level = 1;
        if (lisa->irq_via2) level = 2;  /* VIA2/COPS is IRQ level 2 on Lisa */
        m68k_set_irq(&lisa->cpu, level);
    }

    /* Update display */
    render_framebuffer(lisa);

    lisa->total_frames++;
    return cycles_this_frame;
}

/* ========================================================================
 * Input handling
 * ======================================================================== */

/*
 * Lisa keyboard keycodes are sent via COPS as:
 *   Key down: keycode with bit 7 SET   ($80 | keycode)
 *   Key up:   keycode with bit 7 CLEAR (keycode & $7F)
 *
 * See Lisa_Source/LISA_OS/LIBS/LIBHW/libhw-DRIVERS.TEXT (COPS0 handler):
 *     AND.W  #$7F,D0      ; keycode
 *     AND.W  #$80,D1      ; $00=up, $80=down
 */
void lisa_key_down(lisa_t *lisa, int keycode) {
    if (keycode < 0 || keycode > 127) return;
    lisa->keys_down[keycode] = true;
    cops_enqueue(&lisa->cops_rx, (uint8_t)(keycode | 0x80));
    via_trigger_ca1(&lisa->via2);
}

void lisa_key_up(lisa_t *lisa, int keycode) {
    if (keycode < 0 || keycode > 127) return;
    lisa->keys_down[keycode] = false;
    cops_enqueue(&lisa->cops_rx, (uint8_t)(keycode & 0x7F));
    via_trigger_ca1(&lisa->via2);
}

/*
 * Mouse movement: COPS sends a 3-byte packet —
 *   byte 0: $00  (header: "mouse data follows", per libhw-DRIVERS COPS0/@4)
 *   byte 1: Dx   (signed 8-bit delta)
 *   byte 2: Dy   (signed 8-bit delta)
 *
 * WITHOUT the $00 header, the COPS0 handler takes the "keycode" branch
 * on the first byte (bit 7 = up/down, bits 0..6 = keycode), pumping
 * phantom keystrokes into Lisa OS on every mouse motion.
 */
void lisa_mouse_move(lisa_t *lisa, int dx, int dy) {
    if (dx == 0 && dy == 0) return;

    /* Clamp deltas to signed byte range */
    if (dx > 127) dx = 127;
    if (dx < -128) dx = -128;
    if (dy > 127) dy = 127;
    if (dy < -128) dy = -128;

    lisa->mouse_x += dx;
    lisa->mouse_y += dy;

    /* Clamp to screen bounds */
    if (lisa->mouse_x < 0) lisa->mouse_x = 0;
    if (lisa->mouse_x >= LISA_SCREEN_WIDTH) lisa->mouse_x = LISA_SCREEN_WIDTH - 1;
    if (lisa->mouse_y < 0) lisa->mouse_y = 0;
    if (lisa->mouse_y >= LISA_SCREEN_HEIGHT) lisa->mouse_y = LISA_SCREEN_HEIGHT - 1;

    /* 3-byte packet: header $00, then Dx, Dy */
    cops_enqueue(&lisa->cops_rx, 0x00);
    cops_enqueue(&lisa->cops_rx, (uint8_t)(int8_t)dx);
    cops_enqueue(&lisa->cops_rx, (uint8_t)(int8_t)dy);
    via_trigger_ca1(&lisa->via2);
}

void lisa_mouse_button(lisa_t *lisa, bool pressed) {
    if (lisa->mouse_button == pressed) return;
    lisa->mouse_button = pressed;
    /* COPS reports the mouse button as physical key $06 (LIBHW keycode table). */
    enum { COPS_KEY_MOUSE_BUTTON = 0x06 };
    cops_enqueue(&lisa->cops_rx, (uint8_t)(COPS_KEY_MOUSE_BUTTON | (pressed ? 0x80 : 0x00)));
    via_trigger_ca1(&lisa->via2);
}

const uint32_t *lisa_get_framebuffer(lisa_t *lisa) {
    return lisa->framebuffer;
}

int lisa_get_screen_width(void) {
    return LISA_SCREEN_WIDTH;
}

int lisa_get_screen_height(void) {
    return LISA_SCREEN_HEIGHT;
}

/* ========================================================================
 * HLE (High-Level Emulation) — Disk I/O Bypass
 *
 * Intercepts OS disk I/O functions at the CPU level and performs reads/writes
 * directly from/to the disk image, bypassing the ProFile driver/VIA path.
 *
 * Inspired by LisaEm's hle.c (Ray Arachelian, GPLv2) which patches byte-level
 * transfer loops. Our approach intercepts at CALLDRIVER instead, since our
 * cross-compiled binary has different addresses than LisaEm's LOS 3.1 offsets.
 *
 * CALLDRIVER stack (from SOURCE-MOVER.TEXT):
 *   SP+0:  return address
 *   SP+4:  parameters ptr (param_ptr)
 *   SP+8:  config_ptr (ptrdevrec)
 *   SP+12: errnum ptr (var integer)
 * ======================================================================== */

#define HLE_DINTERRUPT  0
#define HLE_DINIT       1
#define HLE_DDOWN       2
#define HLE_DSKUNCLAMP  3
#define HLE_DSKFORMAT   4
#define HLE_SEQIO       5
#define HLE_DSKIO       6
#define HLE_DCONTROL    7
#define HLE_REQRESTART  8
#define HLE_DDISCON     9
#define HLE_DATTACH     12
#define HLE_HDINIT      13
#define HLE_HDSKIO      14
#define HLE_DUNATTACH   16
#define HLE_DALARMS     17
#define HLE_HDDOWN      18

/* Request block field offsets (from driverdefs reqblk record) */
#define REQ_OPERATN     12
#define REQ_BUFF_ADDR   16
#define REQ_LENGTH      20
#define REQ_DISK_ADDR   22

void lisa_hle_set_addresses(lisa_t *lisa, uint32_t calldriver, uint32_t call_hdisk,
                            uint32_t hdiskio, uint32_t prodriver,
                            uint32_t system_error, uint32_t badcall,
                            uint32_t parallel, uint32_t use_hdisk) {
    lisa->hle.calldriver = calldriver;
    lisa->hle.call_hdisk = call_hdisk;
    lisa->hle.hdiskio = hdiskio;
    lisa->hle.prodriver = prodriver;
    lisa->hle.system_error = system_error;
    lisa->hle.badcall = badcall;
    lisa->hle.parallel = parallel;
    lisa->hle.use_hdisk = use_hdisk;
    lisa->hle.active = (calldriver != 0 || system_error != 0);
    lisa->hle.boot_config_done = false;
    lisa->hle.reads = 0;
    lisa->hle.writes = 0;
    lisa->hle.disk_routine = 0;  /* P120 step-3: captured at DiskDriver HLE */
    if (lisa->hle.active) {
        fprintf(stderr, "HLE: Disk I/O intercepts ACTIVE\n");
        fprintf(stderr, "  CALLDRIVER=$%06X  CALL_HDISK=$%06X\n", calldriver, call_hdisk);
        fprintf(stderr, "  HDISKIO=$%06X  PRODRIVER=$%06X\n", hdiskio, prodriver);
        fprintf(stderr, "  SYSTEM_ERROR=$%06X  BADCALL=$%06X\n", system_error, badcall);
        fprintf(stderr, "  PARALLEL=$%06X  USE_HDISK=$%06X\n", parallel, use_hdisk);
    }
}

static int hle_read_block(lisa_t *lisa, uint32_t block_num,
                          uint8_t *data_out, uint8_t *tag_out) {
    if (!lisa->profile.mounted || !lisa->profile.data) return -1;
    size_t offset = (size_t)block_num * PROFILE_BLOCK_SIZE;
    if (offset + PROFILE_BLOCK_SIZE > lisa->profile.data_size) return -2;
    if (tag_out)  memcpy(tag_out, lisa->profile.data + offset, PROFILE_TAG_SIZE);
    if (data_out) memcpy(data_out, lisa->profile.data + offset + PROFILE_TAG_SIZE, PROFILE_DATA_SIZE);
    return 0;
}

static int hle_write_block(lisa_t *lisa, uint32_t block_num,
                           const uint8_t *data_in, const uint8_t *tag_in) {
    if (!lisa->profile.mounted || !lisa->profile.data) return -1;
    size_t offset = (size_t)block_num * PROFILE_BLOCK_SIZE;
    if (offset + PROFILE_BLOCK_SIZE > lisa->profile.data_size) return -2;
    if (tag_in)  memcpy(lisa->profile.data + offset, tag_in, PROFILE_TAG_SIZE);
    if (data_in) memcpy(lisa->profile.data + offset + PROFILE_TAG_SIZE, data_in, PROFILE_DATA_SIZE);
    return 0;
}

/* P115: tiny accessors so m68k.c can check/clear the passthrough flag
 * without pulling in the full lisa_t definition. */
bool lisa_hle_p115_fixup_pending(void) {
    return g_lisa && g_lisa->hle.p115_sp_fixup_pending;
}

void lisa_hle_p115_clear(void) {
    if (g_lisa) g_lisa->hle.p115_sp_fixup_pending = false;
}

static bool hle_handle_calldriver(lisa_t *lisa, m68k_t *cpu) {
    uint32_t ret_addr   = cpu_read32(cpu, cpu->a[7]);
    uint32_t params_ptr = cpu_read32(cpu, cpu->a[7] + 4);
    uint32_t config_ptr = cpu_read32(cpu, cpu->a[7] + 8);
    uint32_t errnum_ptr = cpu_read32(cpu, cpu->a[7] + 12);

    int16_t fnctn_code = (int16_t)cpu_read16(cpu, params_ptr + 4);

    /* For nil config_ptr: only intercept disk-related functions.
     * Non-disk calls (SCC, keyboard) should use original error path. */
    if (config_ptr == 0) {
        if (fnctn_code != HLE_DINIT && fnctn_code != HLE_HDINIT &&
            fnctn_code != HLE_DSKIO && fnctn_code != HLE_HDSKIO &&
            fnctn_code != HLE_DSKUNCLAMP && fnctn_code != HLE_DDOWN &&
            fnctn_code != HLE_HDDOWN && fnctn_code != HLE_DINTERRUPT &&
            fnctn_code != HLE_DALARMS && fnctn_code != HLE_DCONTROL)
            return false;
    }

    /* P112: dinit pass-through — GATED OFF pending driver-return ABI work.
     * Cascade works: dinit enters the compiled driver at $207408, runs
     * PRODRIVER(parameters: param_ptr): integer, delegates to
     * CALL_HDISK (-> re-CALLDRIVER for HDISK=fnctn 13 -> HLE'd) AND THEN
     * returns to garbage ($CBFE00 stack byte, ILLEGAL $00CB). The stack
     * unwind between the driver's RTS and CALLDRIVER's caller is wrong —
     * likely a Pascal function-result (D0 longint vs 2-byte) mismatch,
     * or CALLDRIVER's asm dispatcher expects a different frame shape than
     * what our HLE leaves. Investigate next session. Re-enable this
     * branch to repro the ILLEGAL trace quickly.
     *
     * P113 observations (with passthrough on + all P112 infra active):
     *   1. DRV-ENTER: $207408 (driver entry) — correct.
     *   2. DRV runs for ~300 bytes, exits via DRIVRJT trampoline at
     *      $207536 → $CCB6B0 (kernel jumptable region, MMU seg 102).
     *   3. DRV re-entered at $2079E8 (different trampoline target),
     *      exits again via trampoline at $207540 → $CCB6B6.
     *   4. CALL_HDISK re-enters CALLDRIVER for HDINIT (fnctn=13) — HLE
     *      returns success.
     *   5. Kernel then runs 200+ linear bytes of TRACE ($6806..$68F2).
     *   6. RTS lands in stack at $CBFE00 with ILLEGAL $00CB.
     * So the driver DOES execute. The crash is somewhere in the kernel
     * TRACE return path (likely bad stack frame from the DRIVRJT
     * trampoline convention). Next session: dump $CCB6B0..$CCB6C0 to
     * see what kernel laid down there as the first dispatch stub, and
     * trace the TRACE call chain (who called it, what's on the stack
     * at its RTS).
     *
     * P114 root cause identified (source-mover.text:660-684): kernel's
     * asm CALLDRIVER expects the driver to be CALLEE-clean for its
     * 4-byte `parameters` arg — driver's RTS must pop retaddr AND the
     * 4-byte parameters push before returning. Kernel's post-JSR
     * unwind is:
     *   MOVE.W (SP)+,D0   ;POP FUNCTION RESULT (2B)
     *   MOVE.L (SP)+,A1   ;RETURN ADDRESS (4B)
     *   ADDQ #8,SP        ;skip config_ptr + parameters args
     *   MOVE.L (SP)+,A0   ;ERRNUM ADDRESS
     *   MOVE.W D0,(A0) ; JMP (A1)
     * This only matches if the driver popped its 4-byte parameters
     * push. Our Pascal codegen emits standard `UNLK A6; RTS` (caller-
     * clean), so post-RTS SP is 4 bytes too low — all subsequent
     * pops read wrong slots, A1 gets garbage, JMP (A1) jumps to
     * stack byte and ILLEGAL. To fix this we need either:
     *   (a) Pascal codegen emits `MOVE.L (SP)+,A0 ; ADDQ #4,SP ; JMP (A0)`
     *       for functions called from asm context (new codegen pass).
     *   (b) HLE that recognizes CALLDRIVER entry, simulates kernel's
     *       full stack dance natively, dispatches to driver, and
     *       fixes up on return (bigger HLE, retires with full real-
     *       driver integration).
     * Tracked as P115. */
#if 1
    if (config_ptr != 0) {
        uint32_t entry_pt = cpu_read32(cpu, config_ptr);
        bool entry_is_real_ram =
            entry_pt >= 0x040000 && entry_pt < 0x00D00000 &&
            (lisa->hle.badcall == 0 || entry_pt != lisa->hle.badcall) &&
            entry_pt != 0x000003F0;
        /* P117: HDINIT passthrough. With the driver-reloc scanner
         * gated properly on is_abs_long (see call_move case in
         * lisa_hle_intercept_enter_loader), PROFILE.TEXT's compiled
         * hdinit body now runs through to completion. The P116 crash
         * at PC=$20A768 was traced to 43 false-positive patches per
         * driver load — one of which clobbered MOVE.B #$3B,IER(A3)
         * inside PROF_INIT's asm prolog. Fix lives in the scanner;
         * this flag just opts fn=13 into the same SP-fix-up path
         * that already works for fn=1. Milestones unchanged at
         * 23/27 SYS_PROC_INIT — hdinit succeeds but ext_diskconfig
         * stays partially populated (needs real hardware or a
         * follow-up HLE for the VIA reads). */
        bool pass_fn = fnctn_code == HLE_DINIT || fnctn_code == HLE_HDINIT;
        if (entry_is_real_ram && pass_fn) {
            DBGSTATIC(int, p115_pass, 0);
            if (p115_pass < 20) {
                p115_pass++;
                fprintf(stderr,
                        "P115: CALLDRIVER(fn=%d) -> real driver entry=$%06X "
                        "config=$%06X\n", fnctn_code, entry_pt, config_ptr);
            }
            /* Arm the SP fix-up. See P114/P115 in comments above. */
            lisa->hle.p115_sp_fixup_pending = true;
            lisa->hle.p115_post_jsr_pc = 0;
            return false;
        }
    }
#endif
    /* Legacy badcall-based guard (effectively dead on current boot). */
    if (config_ptr != 0 && lisa->hle.badcall != 0) {
        uint32_t entry_pt = cpu_read32(cpu, config_ptr);
        if (entry_pt != 0 && entry_pt != lisa->hle.badcall &&
            entry_pt != 0x000003F0)
            return false;
    }

    DBGSTATIC(int, hle_trace, 0);
    if (hle_trace < 50) {
        hle_trace++;
        uint32_t entry_pt_dbg = config_ptr ? cpu_read32(cpu, config_ptr) : 0;
        uint32_t kres_addr_dbg = config_ptr ? cpu_read32(cpu, config_ptr + 32) : 0;
        fprintf(stderr,
                "HLE CALLDRIVER: fnctn=%d config=$%06X params=$%06X entry_pt=$%06X kres_addr=$%06X\n",
                fnctn_code, config_ptr, params_ptr, entry_pt_dbg, kres_addr_dbg);
    }

    int16_t error = 0;

    switch (fnctn_code) {
    case HLE_DINIT:
        fprintf(stderr, "HLE: dinit → success\n");
        break;
    case HLE_HDINIT:
        fprintf(stderr, "HLE: hdinit → success\n");
        break;
    case HLE_DSKIO: {
        uint32_t req_ptr = cpu_read32(cpu, params_ptr + 6);
        if (req_ptr == 0) { error = 605; break; }
        int16_t operatn   = (int16_t)cpu_read16(cpu, req_ptr + REQ_OPERATN);
        uint32_t buf_addr = cpu_read32(cpu, req_ptr + REQ_BUFF_ADDR);
        int16_t length    = (int16_t)cpu_read16(cpu, req_ptr + REQ_LENGTH);
        uint32_t block_no = cpu_read32(cpu, req_ptr + REQ_DISK_ADDR);
        if (hle_trace < 200)
            fprintf(stderr, "HLE dskio: op=%d block=%u buf=$%06X len=%d\n",
                    operatn, block_no, buf_addr, length);
        if (operatn == 0) {
            uint8_t data[PROFILE_DATA_SIZE];
            int rc = hle_read_block(lisa, block_no, data, NULL);
            if (rc == 0) {
                for (int i = 0; i < PROFILE_DATA_SIZE && i < length; i++)
                    cpu->write8(mask_24(buf_addr + i), data[i]);
                lisa->hle.reads++;
            } else { error = 654; }
        } else if (operatn == 1) {
            uint8_t data[PROFILE_DATA_SIZE];
            for (int i = 0; i < PROFILE_DATA_SIZE && i < length; i++)
                data[i] = cpu->read8(mask_24(buf_addr + i));
            int rc = hle_write_block(lisa, block_no, data, NULL);
            if (rc == 0) { lisa->hle.writes++; }
            else { error = 654; }
        } else { error = 605; }
        break;
    }
    case HLE_HDSKIO:
        fprintf(stderr, "HLE: hdskio → success\n");
        break;
    case HLE_DCONTROL: {
        /* real_mount calls drivercall(dcontrol, dcode=20) to check
         * spare-table health. The real ProFile driver replies with
         * ar10[0]=SPARES_INTACT(4), ar10[2]=available spares (>2),
         * ar10[3]=SPARE_TABLES_OK(0). Our HLE driver stack has no
         * real spare tables, so report healthy constants to let
         * real_mount advance past the health check. Other dcodes
         * fall through as no-ops (ar10 left untouched, ecode=0). */
        uint32_t cparm_ptr = cpu_read32(cpu, params_ptr + 6);
        if (cparm_ptr != 0) {
            int16_t dcode = (int16_t)cpu_read16(cpu, cparm_ptr + 2);
            if (dcode == 20) {
                cpu->write32(mask_24(cparm_ptr + 4),  4);   /* ar10[0] = SPARES_INTACT */
                cpu->write32(mask_24(cparm_ptr + 12), 10);  /* ar10[2] = spares available */
                cpu->write32(mask_24(cparm_ptr + 16), 0);   /* ar10[3] = SPARE_TABLES_OK */
                if (hle_trace < 50)
                    fprintf(stderr, "HLE dcontrol(dcode=20): reporting healthy spares @cparm=$%06X\n",
                            cparm_ptr);
            }
        }
        break;
    }
    case HLE_DDOWN: case HLE_HDDOWN: case HLE_DSKUNCLAMP:
    case HLE_DINTERRUPT: case HLE_DALARMS:
    case HLE_DATTACH: case HLE_DUNATTACH: case HLE_REQRESTART:
    case HLE_DDISCON:
        /* Sub-driver attach/detach, request-restart, disconnect — no-op
         * for our HLE'd driver stack. Real driver semantics are "remember
         * the caller config_ptr"; since we don't build a real connection
         * graph, just return success. Without this, UP()'s final DATTACH
         * for the boot chain (iter 3's sub_driver attach) fell through
         * to the real driver code at the loaded OBJ data, which is raw
         * codeblock bytes — CPU jumped into driver memory and wandered
         * around $Cxxxxx regions instead of returning to BOOT_IO_INIT's
         * post-INIT_BOOT_CDS flow (CONFIG_DOWN, LD_DISABLE, MAKE_BUILTIN,
         * etc.). */
        break;
    default:
        if (hle_trace < 200)
            fprintf(stderr, "HLE: unhandled fnctn=%d, passing through\n", fnctn_code);
        return false;
    }

    /* Simulate CALLDRIVER return sequence */
    cpu->a[7] += 4;   /* skip return address */
    cpu->a[7] += 8;   /* skip params_ptr + config_ptr */
    errnum_ptr = cpu_read32(cpu, cpu->a[7]);
    cpu->a[7] += 4;
    cpu->write16(mask_24(errnum_ptr), (uint16_t)error);
    cpu->pc = ret_addr;
    cpu->cycles += 40;
    return true;
}

/* P124 scaffold: HLE MakeSGSpace. Apple's compiled MakeSGSpace expects
 * to yield to the memory-manager process, which calls Get_MM_Space to
 * extend the sysglobal freepool. We've stubbed SYS_PROC_INIT (P35), so
 * the memory manager never exists, so MakeSGSpace spins forever in
 * `while grow_sysglobal do Enter_Scheduler`. This HLE directly runs
 * the pool-expansion work the memmgr would have done: chops a fresh
 * chunk out of the sysglobal segment's headroom, links it at the head
 * of the freelist, bumps freecount. Retires in the same commit that
 * brings SYS_PROC_INIT online.
 *
 * Pascal sig: procedure MakeSGSpace(var no_space : boolean)
 * Stack: SP+0=retaddr(4), SP+4=@no_space(4). Caller-clean. */
static bool hle_handle_makesgspace(lisa_t *lisa, m68k_t *cpu) {
    (void)lisa;
    uint32_t sp = cpu->a[7] & 0xFFFFFF;
    uint32_t ret_addr     = cpu_read32(cpu, sp + 0);
    uint32_t no_space_ptr = cpu_read32(cpu, sp + 4);

    uint32_t a5 = cpu->a[5] & 0xFFFFFF;
    uint32_t sg_free_pool_addr = cpu_read32(cpu, (a5 - 24575) & 0xFFFFFF);
    uint32_t grow_sysglobal_addr = (a5 - 216) & 0xFFFFFF;

    /* Pool header: pool_size(int2)@+0, firstfree(int4)@+2, freecount(int2)@+6. */
    uint16_t pool_size = cpu_read16(cpu, sg_free_pool_addr);
    uint32_t firstfree = cpu_read32(cpu, sg_free_pool_addr + 2);
    uint16_t freecount = cpu_read16(cpu, sg_free_pool_addr + 6);

    /* Pick a chunk from the segment headroom above the initial pool.
     * Persist across calls so successive invocations grab distinct slots.
     * Safe range: past superstack (offset $12E00 from seg-102 base) up
     * to syslocal gap (offset $20000). Skip the superstack area
     * [$EE00, $12E00) which is physically occupied by l_superstack. */
    static uint32_t next_chunk = 0;
    static uint32_t chunk_seg_end = 0;
    if (next_chunk == 0) {
        uint32_t seg_base = sg_free_pool_addr & ~0x1FFFFu;
        next_chunk = (seg_base + 0x12E00u + 15) & ~0xFu;
        chunk_seg_end = seg_base + 0x20000u;
    }

    const uint32_t CHUNK_BYTES = 4096;
    int16_t no_space = 0;
    if (next_chunk + CHUNK_BYTES > chunk_seg_end) {
        /* Segment headroom exhausted — report no_space=true. */
        no_space = 1;
    } else {
        uint32_t chunk_addr = next_chunk;
        next_chunk += CHUNK_BYTES;

        /* NEWSPACE equivalent: write a free-entry header (size:int2 in
         * words, positive = free) at chunk_addr, with next pointing at
         * the previous firstfree (or stopper=0). Then splice into list. */
        int16_t chunk_words = (int16_t)(CHUNK_BYTES / 2);
        cpu->write16(chunk_addr & 0xFFFFFF, (uint16_t)chunk_words);
        cpu->write32((chunk_addr + 2) & 0xFFFFFF, firstfree);

        uint32_t new_firstfree = chunk_addr - sg_free_pool_addr;
        cpu->write32((sg_free_pool_addr + 2) & 0xFFFFFF, new_firstfree);
        cpu->write16((sg_free_pool_addr + 6) & 0xFFFFFF,
                     (uint16_t)(freecount + chunk_words));
    }

    /* Clear grow_sysglobal so GETSPACE's EXP_POOLSPACE won't re-trigger. */
    cpu->write16(grow_sysglobal_addr, 0);
    cpu->write16(no_space_ptr & 0xFFFFFF, (uint16_t)no_space);

    DBGSTATIC(int, msg_trace, 0);
    if (msg_trace++ < 20) {
        fprintf(stderr,
                "HLE MakeSGSpace#%d: pool@$%06X size=%u firstfree=$%X freecount=%u "
                "→ granted chunk@$%06X (no_space=%d)\n",
                msg_trace, sg_free_pool_addr, pool_size, firstfree, freecount,
                no_space ? 0 : (next_chunk - CHUNK_BYTES), no_space);
    }

    cpu->a[7] = (sp + 4) & 0xFFFFFF;
    cpu->pc = ret_addr;
    cpu->cycles += 60;
    return true;
}

/* P111 scaffold: HLE EXP_SYSGLOBAL. EXP_SYSGLOBAL is a nested proc
 * inside MEMMGR that physically grows the sysglobal segment when the
 * internal freepool is exhausted. It calls ALT_DS_SIZE → CLEAR_SPACE
 * to consolidate free pages adjacent to sysglobal. On a real Lisa,
 * the pool geometry (contiguous low-memory allocation) ensures
 * CLEAR_SPACE converges. On our emulator, syslocal lives at
 * b_sysglobal+$20000 (P127 fix for seg-102 aliasing), creating a
 * gap that makes CLEAR_SPACE's toright loop pick sysglobal as
 * moving_sdb — producing an infinite no-op loop (P128n/o diagnosis).
 *
 * Since our MakeSGSpace HLE already carves pool chunks from the
 * pre-mapped seg-102 headroom (without needing physical MemMgr
 * expansion), EXP_SYSGLOBAL's physical expansion is redundant.
 * This HLE simply clears grow_sysglobal + inc_sysglobal and returns,
 * letting MakeSGSpace handle the pool growth the next time a caller
 * requests sysglobal space.
 *
 * Retires when we match Apple's real memory layout (syslocal
 * immediately after sysglobal via sequential BGETSPACE(lo)). */
static bool hle_handle_exp_sysglobal(lisa_t *lisa, m68k_t *cpu) {
    (void)lisa;
    uint32_t a5 = cpu->a[5] & 0xFFFFFF;
    uint32_t grow_sysglobal_addr = (a5 - 216) & 0xFFFFFF;
    uint32_t sg_free_pool_addr_loc = (a5 - 24575) & 0xFFFFFF;
    uint32_t sg_free_pool_addr = cpu_read32(cpu, sg_free_pool_addr_loc) & 0xFFFFFF;

    /* Directly expand the pool by granting a fresh 4KB chunk from
     * seg-102 headroom past the superstack area. This is what the real
     * EXP_SYSGLOBAL→ALT_DS_SIZE would achieve (growing the segment),
     * but without the CLEAR_SPACE call that loops on our layout. */
    static uint32_t exp_next_chunk = 0;
    static uint32_t exp_chunk_end = 0;
    static int exp_gen = -1;
    extern int g_emu_generation;
    if (exp_gen != g_emu_generation) {
        uint32_t seg_base = sg_free_pool_addr & ~0x1FFFFu;
        exp_next_chunk = (seg_base + 0x12E00u + 15) & ~0xFu;
        exp_chunk_end = seg_base + 0x20000u;
        exp_gen = g_emu_generation;
    }

    const uint32_t CHUNK_BYTES = 4096;
    bool expanded = false;
    if (exp_next_chunk + CHUNK_BYTES <= exp_chunk_end) {
        uint32_t chunk_addr = exp_next_chunk;
        exp_next_chunk += CHUNK_BYTES;

        uint16_t freecount = cpu_read16(cpu, sg_free_pool_addr + 6);
        uint32_t firstfree = cpu_read32(cpu, sg_free_pool_addr + 2);
        int16_t chunk_words = (int16_t)(CHUNK_BYTES / 2);
        cpu->write16(chunk_addr & 0xFFFFFF, (uint16_t)chunk_words);
        cpu->write32((chunk_addr + 2) & 0xFFFFFF, firstfree);
        uint32_t new_firstfree = chunk_addr - sg_free_pool_addr;
        cpu->write32((sg_free_pool_addr + 2) & 0xFFFFFF, new_firstfree);
        cpu->write16((sg_free_pool_addr + 6) & 0xFFFFFF,
                     (uint16_t)(freecount + chunk_words));
        expanded = true;
    }

    cpu->write16(grow_sysglobal_addr, 0);

    DBGSTATIC(int, exp_sg_count, 0);
    if (exp_sg_count++ < 10) {
        fprintf(stderr,
                "HLE EXP_SYSGLOBAL#%d: %s pool (chunk@$%06X). "
                "A5=$%06X pool=$%06X\n",
                exp_sg_count,
                expanded ? "expanded" : "exhausted",
                expanded ? (exp_next_chunk - CHUNK_BYTES) : 0,
                a5, sg_free_pool_addr);
    }

    uint32_t sp = cpu->a[7] & 0xFFFFFF;
    uint32_t ret_addr = cpu_read32(cpu, sp);
    cpu->a[7] = (sp + 4) & 0xFFFFFF;
    cpu->pc = ret_addr;
    cpu->cycles += 40;
    return true;
}

/* P104 scaffold: HLE MDDF_IO. Sits at a higher abstraction than
 * UltraIO — bypasses the whole psio → LisaIO → UltraIO chain which
 * depends on a properly initialized ext_diskconfig + MDDFdata
 * (neither populated without a real compiled ProFile driver).
 *
 * Signature:
 *   procedure MDDF_IO( var ecode  : integer;    [SP+4]  4 bytes (ptr)
 *                          device : integer;    [SP+8]  2 bytes
 *                          addr   : absptr;     [SP+10] 4 bytes
 *                          op     : ioop );     [SP+14] 2 bytes
 *
 * Apple's body calls psio(ecode, device, 1, MDDFaddr, addr, sizeof(MDDFdb), op)
 * — "S-file 1" is the MDDF sfile, MDDFaddr is block-within-sfile=0.
 * On our disk image MDDF lives at a fixed block (ldr_fs.mddf_block).
 * Just read the block there directly.
 *
 * Pascal caller-clean: RTS, caller cleans args. */
__attribute__((unused))
static bool hle_handle_mddf_io(lisa_t *lisa, m68k_t *cpu) {
    uint32_t sp = cpu->a[7] & 0xFFFFFF;
    uint32_t ret_addr  = cpu_read32(cpu, sp + 0);
    uint32_t ecode_ptr = cpu_read32(cpu, sp + 4);
    int16_t  device    = (int16_t)cpu_read16(cpu, sp + 8);
    uint32_t addr      = cpu_read32(cpu, sp + 10);
    int16_t  op        = (int16_t)cpu_read16(cpu, sp + 14);
    bool read_op = (op == 0);

    DBGSTATIC(int, mdi_trace, 0);
    if (mdi_trace < 6) {
        mdi_trace++;
        fprintf(stderr, "HLE MDDF_IO: %s dev=%d addr=$%06X @ecode=$%06X\n",
                read_op ? "READ" : "WRITE", device, addr, ecode_ptr);
    }

    int16_t error = 0;
    /* MDDFdb is (roughly) 1 block of kernel-defined size. On PEPSI
     * (fsversion 15) it fits in a single 512-byte disk page. */
    uint32_t mddf_block = (uint32_t)ldr_fs.fs_block0;
    if (mddf_block == 0 || !lisa->profile.mounted) {
        error = 654;
    } else {
        uint8_t block_data[PROFILE_DATA_SIZE];
        if (read_op) {
            if (hle_read_block(lisa, mddf_block, block_data, NULL) != 0) {
                error = 654;
            } else {
                for (uint32_t b = 0; b < PROFILE_DATA_SIZE; b++)
                    cpu->write8(mask_24(addr + b), block_data[b]);
            }
        } else {
            for (uint32_t b = 0; b < PROFILE_DATA_SIZE; b++)
                block_data[b] = cpu->read8(mask_24(addr + b));
            if (hle_write_block(lisa, mddf_block, block_data, NULL) != 0)
                error = 654;
        }
    }

    if (ecode_ptr)
        cpu->write16(mask_24(ecode_ptr), (uint16_t)error);

    /* Pop retAddr, return. Caller cleans args. */
    cpu->a[7] += 4;
    cpu->pc = ret_addr;
    cpu->cycles += 80;
    return true;
}

/* P119: BitMap_IO HLE — reads/writes the allocation bitmap directly
 * from the profile image, bypassing psio → lisaio → UltraIO → DiskIO
 * (which would spin on status_req without IRQ-driven completion).
 * Pascal signature:
 *   procedure BitMap_IO(var ecode:error; device:integer;
 *                       op:ioop; addr:absptr);
 * Args on stack (caller-clean):
 *   SP+0  retaddr (4)
 *   SP+4  @ecode  (4)
 *   SP+8  device  (2)
 *   SP+10 op      (2)
 *   SP+12 addr    (4)
 */
__attribute__((unused))
static bool hle_handle_bitmap_io(lisa_t *lisa, m68k_t *cpu) {
    uint32_t sp = cpu->a[7] & 0xFFFFFF;
    uint32_t ret_addr  = cpu_read32(cpu, sp + 0);
    uint32_t ecode_ptr = cpu_read32(cpu, sp + 4);
    int16_t  device    = (int16_t)cpu_read16(cpu, sp + 8);
    int16_t  op        = (int16_t)cpu_read16(cpu, sp + 10);
    uint32_t addr      = cpu_read32(cpu, sp + 12);
    bool read_op = (op == 0);

    DBGSTATIC(int, bmi_trace, 0);
    if (bmi_trace < 6) {
        bmi_trace++;
        fprintf(stderr, "HLE BitMap_IO: %s dev=%d addr=$%06X bytes=%d\n",
                read_op ? "READ" : "WRITE", device, addr,
                (int)ldr_fs.bitmap_bytes);
    }

    int16_t error = 0;
    if (!lisa->profile.mounted || ldr_fs.bitmap_bytes <= 0 || ldr_fs.fs_block0 == 0) {
        error = 654;
    } else {
        uint32_t bytes_total = (uint32_t)ldr_fs.bitmap_bytes;
        uint32_t bitmap_block0 = (uint32_t)(ldr_fs.fs_block0 + ldr_fs.bitmap_addr);
        uint32_t bytes_done = 0;
        uint32_t block = bitmap_block0;
        while (bytes_done < bytes_total && error == 0) {
            uint8_t block_data[PROFILE_DATA_SIZE];
            uint32_t chunk = bytes_total - bytes_done;
            if (chunk > PROFILE_DATA_SIZE) chunk = PROFILE_DATA_SIZE;
            if (read_op) {
                if (hle_read_block(lisa, block, block_data, NULL) != 0) {
                    error = 654;
                    break;
                }
                for (uint32_t b = 0; b < chunk; b++)
                    cpu->write8(mask_24(addr + bytes_done + b), block_data[b]);
            } else {
                memset(block_data, 0, sizeof(block_data));
                for (uint32_t b = 0; b < chunk; b++)
                    block_data[b] = cpu->read8(mask_24(addr + bytes_done + b));
                if (hle_write_block(lisa, block, block_data, NULL) != 0) {
                    error = 654;
                    break;
                }
            }
            bytes_done += chunk;
            block++;
        }
    }

    if (ecode_ptr)
        cpu->write16(mask_24(ecode_ptr), (uint16_t)error);

    /* Pop retAddr, return. Caller cleans the 12 bytes of args. */
    cpu->a[7] += 4;
    cpu->pc = ret_addr;
    cpu->cycles += 80;
    return true;
}

/* P128f: HLE slist_io. Reads the requested s_entry directly from
 * the slist on our profile image. Sits parallel to MDDF_IO and
 * BitMap_IO HLEs — bypasses vm → UltraIO → DISKIO chain that would
 * otherwise need a real IRQ-driven I/O completion to actually
 * deliver the bytes (Phase 5 work).
 *
 * Without this HLE: vm() returns ecode > 0 and DOES NOT WRITE the
 * sentry buffer. open_sfile then sees `ecode > 0 OR sentry.hintaddr
 * <= 0` → ecode := E1_SENTRY_BAD = 871 → propagates up to FS_INIT →
 * SYSTEM_ERROR(stup_fsinit) = 10707 → 10707 HLE unwinds out of
 * FS_INIT WITHOUT running FS_SETUP → kernel pseudo-PCB has
 * working_dev=-1 → cascading bogus-sem block during Make_SProcess.
 *
 * With this HLE: open_sfile gets a valid sentry → fs_mount
 * completes normally → FS_SETUP runs → working_dev:=bootdev → kernel
 * can create system processes through the proper FS path.
 *
 * Pascal signature (callee-clean? actually caller-clean, see asm at
 * $0095B0 = `ADDA.W #14,A7` after JSR):
 *   procedure slist_io( var ecode  : error;     [SP+4]   4
 *                            device : integer;   [SP+8]   2
 *                            s_file : integer;   [SP+10]  2
 *                            op     : ioop;      [SP+12]  2
 *                        var addr  : s_entry );  [SP+14]  4
 *
 * Retires when Phase 5 IRQ-driven I/O completion is fully wired so
 * the real vm() can deliver bytes to the sentry buffer end-to-end.
 */
__attribute__((unused))
static bool hle_handle_slist_io(lisa_t *lisa, m68k_t *cpu) {
    uint32_t sp = cpu->a[7] & 0xFFFFFF;
    uint32_t ret_addr  = cpu_read32(cpu, sp + 0);
    uint32_t ecode_ptr = cpu_read32(cpu, sp + 4);
    int16_t  device    = (int16_t)cpu_read16(cpu, sp + 8);
    int16_t  sfile     = (int16_t)cpu_read16(cpu, sp + 10);
    int16_t  op        = (int16_t)cpu_read16(cpu, sp + 12);
    uint32_t addr      = cpu_read32(cpu, sp + 14);
    bool read_op = (op == 0);

    DBGSTATIC(int, sli_trace, 0);
    if (sli_trace < 8) {
        sli_trace++;
        fprintf(stderr,
          "HLE slist_io: %s dev=%d sfile=%d @ecode=$%06X @addr=$%06X\n",
          read_op ? "READ" : "WRITE", device, sfile,
          ecode_ptr, addr);
    }

    int16_t error = 0;

    if (!lisa->profile.mounted || ldr_fs.slist_packing <= 0 ||
        ldr_fs.slist_addr <= 0 || sfile < 0) {
        error = 511; /* same code real vm returned */
    } else {
        /* Compute slist disk block + offset of this sentry within data */
        int32_t spage_fs   = (sfile / ldr_fs.slist_packing) + ldr_fs.slist_addr;
        int     soffset    = (sfile % ldr_fs.slist_packing) * 14;
        int32_t block0     = ldr_fs.geo_firstblock;
        if (block0 <= 0 || block0 > ldr_fs.fs_block0)
            block0 = ldr_fs.fs_block0;
        uint32_t disk_block = (uint32_t)(block0 + spage_fs);

        if (soffset + 14 > 512) {
            error = 511;
        } else if (read_op) {
            uint8_t block_data[PROFILE_DATA_SIZE];
            if (hle_read_block(lisa, disk_block, block_data, NULL) != 0) {
                error = 511;
            } else {
                for (int b = 0; b < 14; b++)
                    cpu->write8(mask_24(addr + b), block_data[soffset + b]);
            }
        } else {
            /* WRITE: read-modify-write the slist block. The OS rarely
             * writes slist during boot, but support it for correctness. */
            uint8_t block_data[PROFILE_DATA_SIZE];
            if (hle_read_block(lisa, disk_block, block_data, NULL) != 0) {
                error = 511;
            } else {
                for (int b = 0; b < 14; b++)
                    block_data[soffset + b] = cpu->read8(mask_24(addr + b));
                if (hle_write_block(lisa, disk_block, block_data, NULL) != 0)
                    error = 511;
            }
        }
    }

    if (ecode_ptr)
        cpu->write16(mask_24(ecode_ptr), (uint16_t)error);

    /* Pop retAddr, return. Caller cleans the 14 bytes of args. */
    cpu->a[7] += 4;
    cpu->pc = ret_addr;
    cpu->cycles += 80;
    return true;
}

/* P108: shared helper — translate an absolute fs-page to a physical disk
 * block on our ProFile image using ldr_fs.geo_firstblock (MDDF's
 * geography.firstblock; falls back to fs_block0, the disk block where
 * the MDDF itself lives). On our cross-compiled images these are equal
 * (BOOT_TRACK_BLOCKS = 64). On real Lisa images they may differ
 * (e.g. Twiggy-converted images: MDDF at block 46, firstblock=30). */
static uint32_t p108_page_to_block(int32_t page) {
    int32_t block0 = ldr_fs.geo_firstblock;
    if (block0 <= 0 || block0 > ldr_fs.fs_block0) block0 = ldr_fs.fs_block0;
    return (uint32_t)(block0 + page);
}

/* P108: HLE psio. Bypasses the psio → lisaio → UltraIO chain, which
 * fails at UltraIO with E_IO_MODE_BAD(803) because ext_diskconfig isn't
 * populated without a compiled SYSTEM.CD_PROFILE driver.
 *
 * Callers on the mount path: BitMap_IO (at sfile=2, page=bitmap_addr).
 * MDDF_IO also calls psio but is intercepted earlier at its own HLE.
 *
 * Signature (Pascal caller-clean):
 *   procedure psio( var ecode   : integer;  [SP+4]   4 bytes (ptr)
 *                       device  : integer;  [SP+8]   2
 *                       sfile   : integer;  [SP+10]  2
 *                       page_no : longint;  [SP+12]  4
 *                       addrBuf : absptr;   [SP+16]  4
 *                       nbytes  : longint;  [SP+20]  4
 *                       op      : ioop );   [SP+24]  2
 *
 * page_no is the absolute fs-page within the volume (not sfile-relative),
 * so physical_block = geo_firstblock + page_no regardless of sfile. */
__attribute__((unused))
static bool hle_handle_psio(lisa_t *lisa, m68k_t *cpu) {
    uint32_t sp = cpu->a[7] & 0xFFFFFF;
    uint32_t ret_addr   = cpu_read32(cpu, sp + 0);
    uint32_t ecode_ptr  = cpu_read32(cpu, sp + 4);
    int16_t  device     = (int16_t)cpu_read16(cpu, sp + 8);
    int16_t  sfile      = (int16_t)cpu_read16(cpu, sp + 10);
    int32_t  page_no    = (int32_t)cpu_read32(cpu, sp + 12);
    uint32_t addr_buf   = cpu_read32(cpu, sp + 16);
    int32_t  nbytes     = (int32_t)cpu_read32(cpu, sp + 20);
    int16_t  op         = (int16_t)cpu_read16(cpu, sp + 24);
    bool read_op = (op == 0);

    DBGSTATIC(int, psio_trace, 0);
    if (psio_trace < 8) {
        psio_trace++;
        fprintf(stderr, "HLE psio: %s dev=%d sfile=%d page=%d addr=$%06X nbytes=%d\n",
                read_op ? "READ" : "WRITE", device, sfile,
                (int)page_no, addr_buf, (int)nbytes);
    }

    int16_t error = 0;
    if (addr_buf < 0x400 && nbytes > 0 && read_op) {
        fprintf(stderr, "HLE psio: BLOCKED read to low memory addr=$%06X nbytes=%d sfile=%d — vector table protection\n",
                addr_buf, (int)nbytes, sfile);
        error = 654;
    } else if (!lisa->profile.mounted || nbytes < 0 || page_no < 0) {
        error = 654;
    } else if (nbytes > 0) {
        if (!ldr_fs.initialized) ldr_fs_init(lisa);
        int32_t data_sz = (ldr_fs.data_size > 0 && ldr_fs.data_size <= 512)
                          ? ldr_fs.data_size : 512;
        int32_t nfull  = nbytes / data_sz;
        int32_t extra  = nbytes % data_sz;
        int32_t bytes_done = 0;
        uint8_t blk_data[PROFILE_DATA_SIZE];
        for (int32_t i = 0; i < nfull && error == 0; i++) {
            uint32_t pblk = p108_page_to_block(page_no + i);
            if (read_op) {
                if (hle_read_block(lisa, pblk, blk_data, NULL) != 0) {
                    error = 654; break;
                }
                for (int32_t b = 0; b < data_sz; b++)
                    cpu->write8(mask_24(addr_buf + bytes_done + b), blk_data[b]);
            } else {
                for (int32_t b = 0; b < data_sz; b++)
                    blk_data[b] = cpu->read8(mask_24(addr_buf + bytes_done + b));
                if (hle_write_block(lisa, pblk, blk_data, NULL) != 0) {
                    error = 654; break;
                }
            }
            bytes_done += data_sz;
        }
        if (error == 0 && extra > 0) {
            uint32_t pblk = p108_page_to_block(page_no + nfull);
            /* Read-modify-write so we preserve trailing bytes on partial writes. */
            if (hle_read_block(lisa, pblk, blk_data, NULL) != 0) {
                error = 654;
            } else if (read_op) {
                for (int32_t b = 0; b < extra; b++)
                    cpu->write8(mask_24(addr_buf + bytes_done + b), blk_data[b]);
            } else {
                for (int32_t b = 0; b < extra; b++)
                    blk_data[b] = cpu->read8(mask_24(addr_buf + bytes_done + b));
                if (hle_write_block(lisa, pblk, blk_data, NULL) != 0) error = 654;
            }
        }
    }

    if (ecode_ptr)
        cpu->write16(mask_24(ecode_ptr), (uint16_t)error);
    cpu->a[7] += 4;     /* Pascal caller-clean: pop retAddr, caller cleans args. */
    cpu->pc = ret_addr;
    cpu->cycles += 80;
    return true;
}

/* P108: HLE vm. Bypasses vm → lisaio → UltraIO. vm is the entry point
 * for sub-block reads — slist_io, FMAP_IO, HENTRY_IO, pglblio all call
 * it. Like psio, it fails at UltraIO for want of ext_diskconfig.
 *
 * vm treats each disk page as [24-byte pagelabel | 512-byte data]. Our
 * on-disk tag stores the first 20 bytes of the pagelabel (fileid,
 * abspage, relpage, fwdlink); the trailing 4 bytes (bkwdlink) are
 * synthesized as zero on read. Reads that span the 24-byte boundary
 * concatenate label + data transparently.
 *
 * Signature (Pascal caller-clean):
 *   procedure VM( var ecode : error;    [SP+4]   4
 *                 device  : integer;    [SP+8]   2
 *                 page    : longint;    [SP+10]  4
 *                 offset  : integer;    [SP+14]  2
 *                 address : absptr;     [SP+16]  4
 *                 length  : integer;    [SP+20]  2
 *                 op      : ioop );     [SP+22]  2
 */
#define P108_PAGELABEL_SIZE 24
__attribute__((unused))
static bool hle_handle_vm(lisa_t *lisa, m68k_t *cpu) {
    uint32_t sp = cpu->a[7] & 0xFFFFFF;
    uint32_t ret_addr  = cpu_read32(cpu, sp + 0);
    uint32_t ecode_ptr = cpu_read32(cpu, sp + 4);
    int16_t  device    = (int16_t)cpu_read16(cpu, sp + 8);
    int32_t  page      = (int32_t)cpu_read32(cpu, sp + 10);
    int16_t  offset    = (int16_t)cpu_read16(cpu, sp + 14);
    uint32_t address   = cpu_read32(cpu, sp + 16);
    int16_t  length    = (int16_t)cpu_read16(cpu, sp + 20);
    int16_t  op        = (int16_t)cpu_read16(cpu, sp + 22);
    bool read_op = (op == 0);

    DBGSTATIC(int, vm_trace, 0);
    if (vm_trace < 40) {
        vm_trace++;
        fprintf(stderr, "HLE vm: %s dev=%d page=%d off=%d addr=$%06X len=%d\n",
                read_op ? "READ" : "WRITE", device, (int)page, offset,
                address, length);
    }

    int16_t error = 0;
    if (!lisa->profile.mounted || length < 0 || offset < 0 || page < 0) {
        error = 654;
    } else if (length > 0) {
        if (!ldr_fs.initialized) ldr_fs_init(lisa);
        uint32_t pblk = p108_page_to_block(page);
        uint8_t blk_data[PROFILE_DATA_SIZE];
        uint8_t tag_buf[PROFILE_TAG_SIZE];
        if (hle_read_block(lisa, pblk, blk_data, tag_buf) != 0) {
            error = 654;
        } else {
            /* Build a 24-byte logical pagelabel from our 20-byte on-disk tag. */
            uint8_t pgl[P108_PAGELABEL_SIZE] = {0};
            memcpy(pgl, tag_buf, PROFILE_TAG_SIZE);

            if (read_op) {
                for (int32_t i = 0; i < length; i++) {
                    int32_t off_i = offset + i;
                    uint8_t val = 0;
                    if (off_i < P108_PAGELABEL_SIZE)
                        val = pgl[off_i];
                    else if (off_i < P108_PAGELABEL_SIZE + PROFILE_DATA_SIZE)
                        val = blk_data[off_i - P108_PAGELABEL_SIZE];
                    cpu->write8(mask_24(address + i), val);
                }
            } else {
                bool touched_data = false, touched_tag = false;
                for (int32_t i = 0; i < length; i++) {
                    int32_t off_i = offset + i;
                    uint8_t val = cpu->read8(mask_24(address + i));
                    if (off_i < P108_PAGELABEL_SIZE) {
                        pgl[off_i] = val;
                        touched_tag = true;
                    } else if (off_i < P108_PAGELABEL_SIZE + PROFILE_DATA_SIZE) {
                        blk_data[off_i - P108_PAGELABEL_SIZE] = val;
                        touched_data = true;
                    }
                }
                /* Propagate changes back to on-disk tag (first 20 of pgl). */
                if (touched_tag) memcpy(tag_buf, pgl, PROFILE_TAG_SIZE);
                if (touched_tag || touched_data) {
                    if (hle_write_block(lisa, pblk,
                                         touched_data ? blk_data : NULL,
                                         touched_tag  ? tag_buf  : NULL) != 0)
                        error = 654;
                }
            }
        }
    }

    if (ecode_ptr)
        cpu->write16(mask_24(ecode_ptr), (uint16_t)error);
    cpu->a[7] += 4;
    cpu->pc = ret_addr;
    cpu->cycles += 80;
    return true;
}

/* Handle SYSTEM_ERROR intercept.
 * SYSTEM_ERROR(integer) is called as: procedure SYSTEM_ERROR(err: integer).
 * Lisa Pascal calling convention: parameter is on stack above return address.
 * Stack: [return_addr(4)] [err(2)]
 * SYSTEM_ERROR never returns normally, but our stub at $3F0 does return. */
static bool hle_handle_system_error(lisa_t *lisa __attribute__((unused)), m68k_t *cpu) {
    uint32_t ret_addr = cpu_read32(cpu, cpu->a[7]);
    int16_t err_code = (int16_t)cpu_read16(cpu, cpu->a[7] + 4);

    /* Log all SYSTEM_ERROR calls with stack context */
    DBGSTATIC(int, se_trace, 0);
    if (se_trace < 10) {
        se_trace++;
        fprintf(stderr, "HLE SYSTEM_ERROR(%d) at ret=$%06X SP=$%08X A6=$%08X\n",
                err_code, ret_addr, cpu->a[7], cpu->a[6]);
        fprintf(stderr, "  Stack: %08X %08X %08X %08X\n",
                cpu_read32(cpu, cpu->a[7]),
                cpu_read32(cpu, cpu->a[7]+4),
                cpu_read32(cpu, cpu->a[7]+8),
                cpu_read32(cpu, cpu->a[7]+12));
        fprintf(stderr, "  PC=$%06X D0=$%08X D1=$%08X D2=$%08X\n",
                cpu->pc, cpu->d[0], cpu->d[1], cpu->d[2]);
        fprintf(stderr, "  A0=$%08X A5=$%08X A6=$%08X\n",
                cpu->a[0], cpu->a[5], cpu->a[6]);
    }

    /* Error 10738 = stup_find_boot: can't find boot CD in pram.
     * This is normal for us — we bypass pram entirely.
     * Suppress the error and return to let INIT_BOOT_CDS continue.
     * The EXIT(init_boot_cds) after SYSTEM_ERROR will return from the procedure. */
    if ((err_code >= 10738 && err_code <= 10741)) {
        /* 10738..10741 suppression retained as a safety net. Post-P97..P100
         * + CALLDRIVER(DATTACH) no-op, the real INIT_BOOT_CDS flow no longer
         * triggers these on the ProFile-on-paraport boot path (UP() runs
         * the recursive driver chain cleanly, error=0). Kept here because
         * other boot paths (no PRAM, alt device configs) can still trigger
         * 10738 at FIND_PM_IDS or 10739 at LOADCD.
         *
         * 10758 (cdtoomany) is NO LONGER suppressed — P99 fixed the
         * string-literal aggregate copy that left BITBKT devname empty,
         * so FIND_EMPTYSLOT finds real empty slots and MAKE_BUILTIN
         * succeeds. */
        if (err_code == 10740 || err_code == 10741) {
            uint32_t init_boot = 0;
            extern uint32_t boot_progress_lookup(const char *name);
            init_boot = boot_progress_lookup("INIT_BOOT_CDS");
            uint32_t a6 = cpu->a[6];
            uint32_t err_local = cpu_read32(cpu, a6 - 12);
            fprintf(stderr, "  INIT_BOOT_CDS(@$%06X) A6=$%08X A6-12(err)=$%08X\n",
                    init_boot, a6, err_local);
        }
        fprintf(stderr, "HLE: Suppressing SYSTEM_ERROR(%d) — boot device handled by HLE\n",
                err_code);
        /* Simulate: pop return address + pop parameter, return */
        cpu->a[7] += 4;  /* return address */
        cpu->a[7] += 2;  /* err parameter (int2) */
        cpu->pc = ret_addr;
        cpu->cycles += 20;
        return true;
    }
    /* P76: Error 10707 = stup_fsinit. With P75's for-loop fix unlocked
     * FS_INIT naturally; its body runs FS_MASTER_INIT (fails, no real
     * disk) → SYSTEM_ERROR(10707) → suppress → return to repeat-loop
     * → loop check `until error=0` fails → infinite loop. Fix by
     * exiting the enclosing procedure directly: pop the full stack up
     * through FS_INIT's frame and RTS back to its caller. */
    if (err_code == 10707) {
        fprintf(stderr, "HLE: Suppressing SYSTEM_ERROR(%d) — unwind to FS_INIT caller\n",
                err_code);
        /* Walk back up to find the frame where FS_INIT was called.
         * We pop retPC + err arg + repeatedly unwind A6 link chain
         * until we find a return address outside FS_INIT. FS_INIT is
         * at $0026F4..~$0027D0 per linker map; its caller return is
         * in BOOT_IO_INIT. */
        /* P89f refresh: FS_INIT and adjacent FADECONERT move with every
         * codegen change. Look them up dynamically instead of hardcoding,
         * so the unwind finds the correct caller frame (BOOT_IO_INIT) in
         * every build. The old hardcoded range ($002C8C..$002D4C) was
         * stale post-P89 and matched no current code — unwind terminated
         * too early, landing INITSYS at a half-executed state. */
        extern uint32_t boot_progress_lookup(const char *name);
        uint32_t fs_init_pc  = boot_progress_lookup("FS_INIT");
        uint32_t fs_init_end = boot_progress_lookup("FADECONERT");
        if (!fs_init_pc || !fs_init_end || fs_init_end <= fs_init_pc) {
            /* Fallback if lookup fails: use a generous range around FS_INIT. */
            if (fs_init_pc == 0) fs_init_pc = 0x002C8C;
            fs_init_end = fs_init_pc + 0x200;
        }
        cpu->a[7] += 4 + 2;  /* pop SYSTEM_ERROR retPC + err */
        /* Unwind A6 chain until saved retPC is outside FS_INIT. */
        for (int i = 0; i < 8; i++) {
            uint32_t a6 = cpu->a[6] & 0xFFFFFF;
            if (a6 < 0x400 || a6 >= 0xFE0000) break;
            uint32_t saved_a6 = lisa_mem_read32(&lisa->mem, a6);
            uint32_t saved_ret = lisa_mem_read32(&lisa->mem, a6 + 4);
            if (saved_ret < fs_init_pc || saved_ret >= fs_init_end) {
                /* Outside FS_INIT — this is the caller frame. Unwind. */
                cpu->a[7] = (cpu->a[7] & 0xFF000000) | ((a6 + 8) & 0xFFFFFF);
                cpu->a[6] = saved_a6;
                cpu->pc = saved_ret;
                cpu->cycles += 40;
                return true;
            }
            cpu->a[6] = saved_a6;
        }
        /* Fallback: plain SYSTEM_ERROR suppress */
        cpu->pc = ret_addr;
        cpu->cycles += 20;
        return true;
    }

    /* P80e (P86g attempt): 10101 (Make_SProcess error) during
     * SYS_PROC_INIT — pre-P86 we unwound the whole thing. With the
     * A5-pin linker fix and smt_base HLE fix in place, Make_SProcess
     * might actually succeed now. Try letting it run naturally first;
     * if boot regresses, re-enable the unwind. Log the call site so
     * we can see what's still failing. */
    {
        extern int g_vec_guard_active;
        if (g_vec_guard_active && err_code == 10101) {
            static int supp_10101 = 0;
            if (supp_10101++ < 3) {
                fprintf(stderr, "HLE: SYSTEM_ERROR(10101) FIRED (P86g: no longer suppressed) ret=$%06X SP=$%06X\n",
                        cpu_read32(cpu, cpu->a[7] & 0xFFFFFF), cpu->a[7] & 0xFFFFFF);
            }
            /* Fall through — let the natural SYSTEM_ERROR handler run */
        }
    }

    /* The 10201/10204 SYS_PROC_INIT unwind HLE was retired in P128d.
     * The two root causes have been fixed structurally:
     *   - Bug B (10204): Queue_Process byte-arg push + queue-head layout
     *     (P128c, commit b69c22f). Block_Process now correctly unlinks
     *     the kernel pseudo-PCB from Ready before self-blocking.
     *   - Bug C (10201): lisa_hle_prog_mmu missing the stack-segment
     *     origin adjustment that real DO_AN_MMU asm performs
     *     (source-LDASM.TEXT:403-411). Seg 123 (stackmmu) now maps
     *     to phys such that Build_Stack's writes and Initiate's RTS
     *     read see the same bytes.
     * With both fixed, the natural SYSTEM_ERROR path below handles
     * anything that still reaches 10201/10204 — it will HALT so we
     * can debug, not silently unwind past real bugs.
     */

    /* SYSTEM_ERROR should halt — it never returns on a real Lisa.
     * Stop the CPU to prevent infinite recursion. lisa->halted is sticky
     * (survives cpu->stopped getting cleared by an interrupt), so the
     * bridge/app layer can detect the halt and stop its frame timer. */
    static bool reported_once = false;
    if (!reported_once) {
        reported_once = true;
        fprintf(stderr, "SYSTEM_ERROR(%d): HALTING CPU\n", err_code);
        boot_progress_report(stderr);
    }
    cpu->stopped = true;
    lisa->halted = true;
    return true;
}

/* prof_entry intercept — read a ProFile block directly from disk image.
 * Interface: D1=sector(interleaved), A1=tag dest(20b), A2=data dest(512b) */
static bool hle_prof_entry(lisa_t *lisa, m68k_t *cpu) {
    uint32_t sector = cpu->d[1];
    uint32_t tag_dest = cpu->a[1] & 0xFFFFFF;
    uint32_t data_dest = cpu->a[2] & 0xFFFFFF;

    /* The LDPROF interleave routine converts logical→physical sector numbers
     * before calling prof_entry. The disk image stores blocks in physical
     * order. So the sector number we receive IS the physical block number —
     * no deinterleaving needed. */

    DBGSTATIC(int, prof_reads, 0);
    if (prof_reads < 5)
        fprintf(stderr, "PROF_ENTRY[%d]: sector %u → tag@$%06X data@$%06X\n",
                prof_reads, sector, tag_dest, data_dest);
    prof_reads++;

    /* Read from mounted ProFile image */
    if (!lisa->prof.mounted || !lisa->prof.data) {
        cpu->sr |= 1;  /* Set carry = error */
        cpu->pc += 2;   /* Skip NOP, hit RTS */
        return true;
    }

    uint32_t total_blocks = (uint32_t)(lisa->prof.data_size / 532);

    /* Special block $FFFFFF: spare table / drive identity */
    uint8_t spare_block[532];
    uint8_t *block;
    if (sector >= 0xFFFFF0) {
        memset(spare_block, 0, sizeof(spare_block));
        /* Tag: all zeros */
        /* Data at offset 20: device info */
        spare_block[20] = 0x00;  /* Device type: ProFile */
        spare_block[21] = 0x00;
        spare_block[22] = 0x00;
        spare_block[23] = 0x00;
        /* Number of blocks (3 bytes, big-endian) */
        spare_block[24] = (total_blocks >> 16) & 0xFF;
        spare_block[25] = (total_blocks >> 8) & 0xFF;
        spare_block[26] = total_blocks & 0xFF;
        /* Bytes per block: 532 */
        spare_block[27] = 0x02;
        spare_block[28] = 0x14;
        /* Spares: 0 */
        spare_block[29] = 0x00;
        spare_block[30] = 0x00;
        spare_block[31] = 0x00;
        spare_block[32] = 0x00;
        block = spare_block;
    } else if (sector >= total_blocks) {
        cpu->sr |= 1;  /* Error: beyond disk */
        cpu->pc += 2;
        return true;
    } else {
        if (profile_read_hook) profile_read_hook(sector);
        block = lisa->prof.data + (size_t)sector * 532;
    }

    /* Write 20 tag bytes to A1 */
    for (int i = 0; i < 20; i++)
        cpu->write8((tag_dest + i) & 0xFFFFFF, block[i]);

    /* Write 512 data bytes to A2 */
    for (int i = 0; i < 512; i++)
        cpu->write8((data_dest + i) & 0xFFFFFF, block[20 + i]);

    cpu->sr &= ~1;  /* Clear carry = success */
    cpu->pc += 2;    /* Skip NOP, hit RTS */
    return true;
}

bool lisa_hle_intercept(lisa_t *lisa, m68k_t *cpu) {
    uint32_t pc = cpu->pc & 0x00FFFFFF;

    /* ALWAYS intercept prof_entry at $FE0090 (ROM PROM routine) */
    if (pc == 0xFE0090)
        return hle_prof_entry(lisa, cpu);

    /* Everything below is keyed to our own build's addresses. */
    if (lisa->faithful_hw) return false;

    /* P120 step-2 + step-3: emulated Level1 IRQ handler.
     * INT1V ($64) points here; RTE stub ($4E73) is at $3F4 and the
     * linker's RTE stub is at $3F8 (used as a post-driver return trampoline).
     * Replaces what real LIBHW Level1 does on the hot path: read VIA1 IFR,
     * clear the interrupt source, then dispatch DiskRoutine.
     *
     * Step-3 additions:
     *   - After clearing IFR, if lisa->hle.disk_routine was captured
     *     (via the DiskDriver HLE at $070A56), synthesize a JSR into it
     *     by pushing $3F8 as the return address and setting PC =
     *     disk_routine. The driver runs, RTSes, lands on $3F8 (= RTE),
     *     which pops the IRQ-pushed SR+PC and returns to interrupted
     *     code. DiskRoutine is almost certainly PARALLEL at $074A32
     *     (the only symbol our boot registers via DiskDriver).
     *   - If disk_routine == 0, fall through to the $3F4 RTE as before
     *     (step-2 baseline behavior). */
    if (pc == 0x3F4) {
        uint8_t ifr_val = lisa->via1.ifr & 0x7F;
        DBGSTATIC(int, level1_hit, 0);
        if (level1_hit < 20) {
            fprintf(stderr, "P120 Level1 IRQ #%d @ $3F4: IFR=$%02X IER=$%02X "
                    "SP=$%08X stack=$%08X|$%04X (CA1=%d disk_routine=$%06X)\n",
                    ++level1_hit, ifr_val, lisa->via1.ier, cpu->a[7],
                    cpu_read32(cpu, cpu->a[7] + 2),
                    (uint16_t)((cpu_read32(cpu, cpu->a[7]) >> 16) & 0xFFFF),
                    !!(ifr_val & VIA_IRQ_CA1), lisa->hle.disk_routine);
        }
        if (ifr_val != 0) {
            via_write(&lisa->via1, VIA_IFR, ifr_val);
        }
        /* P121 track 1: only dispatch disk_routine on real CA1 (ProFile
         * completion). Without this gate, every Level1 IRQ — including
         * vretrace and any other source that vectors through $64 —
         * synthesizes a JSR into PARALLEL, scrambling the stack and
         * cascading into bogus IRQs against zeroed memory. CA1 is the
         * only Level1 source that signals disk completion (per
         * profile_check_irq → via_trigger_ca1). */
        if (lisa->hle.disk_routine != 0 && (ifr_val & VIA_IRQ_CA1) != 0) {
            /* Synth JSR disk_routine: push $3F8 (existing RTE stub) as
             * return address, set PC. When the driver RTSes it lands on
             * $3F8 → RTE pops the IRQ frame → resume interrupted code. */
            cpu->a[7] = (cpu->a[7] - 4) & 0xFFFFFF;
            uint32_t sp = cpu->a[7];
            cpu->write8(sp,     0x00);
            cpu->write8(sp + 1, 0x00);
            cpu->write8(sp + 2, 0x03);
            cpu->write8(sp + 3, 0xF8);
            cpu->pc = lisa->hle.disk_routine;
            return true;   /* skip the $3F4 RTE; we handled dispatch */
        }
        /* Fall through: the RTE ($4E73) at $3F4 executes normally. */
        return false;
    }

    /* P120 step-3: LIBHW DiskDriver trampoline HLE.
     * Real DiskDriver body lives in LIBHW which doesn't load, so the
     * TRAP #5 at $070A60 (selector $68) hits our ROM RTE stub and the
     * routine address never reaches DiskRoutine. Capture it directly
     * from the C-stack convention at entry. Address is dynamic via
     * boot_progress_lookup so it rides out codegen shifts.
     *
     * Trampoline layout (22 bytes at DiskDriver entry):
     *   20 6F 00 04    MOVEA.L 4(SP),A0   ; arg1 = routine
     *   2F 07          MOVE.L D7,-(SP)
     *   3E 3C 00 68    MOVE.W #$0068,D7
     *   4E 45          TRAP #5            ; — dies in ROM stub
     *   2E 1F          MOVE.L (SP)+,D7
     *   20 5F          MOVEA.L (SP)+,A0
     *   DE FC 00 04    ADDA.W #$4,SP
     *   4E D0          JMP (A0)
     *
     * On entry SP+0 = retaddr, SP+4 = routine. Capture routine and
     * simulate the return: pop retaddr + 4-byte arg (8 bytes), PC=retaddr. */
    {
        extern uint32_t boot_progress_lookup(const char *name);
        static uint32_t pc_DiskDriver = 0;
        static int dd_probed_gen = -1;
        if (dd_probed_gen != (int)g_emu_generation) {
            pc_DiskDriver = boot_progress_lookup("DiskDriver");
            dd_probed_gen = (int)g_emu_generation;
        }
        if (pc_DiskDriver && pc == pc_DiskDriver) {
            uint32_t sp = cpu->a[7] & 0xFFFFFF;
            uint32_t retaddr = cpu_read32(cpu, sp);
            uint32_t routine = cpu_read32(cpu, sp + 4);
            if (lisa->hle.disk_routine != routine) {
                fprintf(stderr, "P120 DiskDriver HLE @ $%06X: captured "
                        "disk_routine=$%06X (prev=$%06X) retaddr=$%06X\n",
                        pc_DiskDriver, routine, lisa->hle.disk_routine,
                        retaddr);
            }
            lisa->hle.disk_routine = routine;
            /* Enable VIA1 CA1 interrupt — real DiskDriver init does this
             * so ProFile completion fires Level1. Without it, IER=0 means
             * CA1 in IFR never propagates to CPU IRQ level 1. */
            via_write(&lisa->via1, VIA_IER, 0x80 | VIA_IRQ_CA1);
            cpu->a[7] = (cpu->a[7] + 8) & 0xFFFFFF;  /* pop retaddr + arg */
            cpu->pc = retaddr;
            return true;
        }
    }


    /* HLE: Level 2 interrupt handler (COPS) at $2082D2.
     * The binary's Level 2 handler enters a long initialization phase
     * that never completes (copies data through $FAxxxx-$FBxxxx for
     * thousands of frames). Instead, we handle COPS data directly:
     * read VIA2 port A to consume queued data, process it, clear CA1,
     * and RTE back to the interrupted code.
     *
     * On the real Lisa, the Level 2 handler (from libhw-DRIVERS.TEXT):
     *   1. Save D0, raise IPL to 5
     *   2. Check VIA2 IFR bit 1 (CA1 = COPS data ready)
     *   3. Read VIA2 port A → gets COPS byte
     *   4. Dispatch through state machine (keycodes, mouse, clock)
     *   5. ENABLE, RTE */
    if (pc == 0x2082D2) {
        /* Check if VIA2 CA1 is pending */
        if (lisa->via2.ifr & VIA_IRQ_CA1) {
            /* Read all available COPS data (like the real handler would) */
            while (lisa->cops_rx.count > 0) {
                uint8_t byte = via_read(&lisa->via2, VIA_ORA);
                DBGSTATIC(int, hle_cops, 0);
                if (hle_cops++ < 20)
                    fprintf(stderr, "HLE COPS: read $%02X (remain=%d)\n",
                            byte, lisa->cops_rx.count);
            }
        }

        /* RTE: pop SR and PC from stack (the interrupt acceptance pushed them) */
        cpu->sr = (uint16_t)((cpu->read8(cpu->a[7]) << 8) | cpu->read8(cpu->a[7] + 1));
        cpu->a[7] += 2;
        cpu->pc = (cpu->read8(cpu->a[7]) << 24) | (cpu->read8(cpu->a[7]+1) << 16) |
                  (cpu->read8(cpu->a[7]+2) << 8) | cpu->read8(cpu->a[7]+3);
        cpu->a[7] += 4;
        cpu->cycles = 20;
        return true;
    }

    /* The pre-built Lisa OS 3.1 uses hardcoded initialization at $52051C.
     * It sets up VIA1/VIA2 and enters the COPS loop but leaves interrupts
     * masked at IPL 7. We lower the IPL when the scheduler starts, matching
     * what INTSON(0) would do at the end of BOOT_IO_INIT.
     *
     * We also enable VIA1 CA1 interrupt (ProFile BSY transition) and set
     * the ProFile driver polling pointer at $494. The hardcoded OS init
     * skips the CALLDRIVER(dinit) that would normally do this. */
    {
        DBGSTATIC(bool, intson_done, false);
        if (!intson_done && pc >= 0x520840 && pc <= 0x520844) {
            uint16_t sr = cpu->sr;
            if ((sr & 0x0700) >= 0x0400) {  /* IPL >= 4 */
                cpu->sr = (sr & ~0x0700) | 0x0000;  /* Set IPL to 0 */
                intson_done = true;
                fprintf(stderr, "HLE: INTSON — lowered IPL from %d to 0 at PC=$%06X\n",
                        (sr >> 8) & 7, pc);

                /* The function at $520824 already pushed SR ($2708) onto
                 * the stack at $52083A and raised IPL to 7 via ORI. We
                 * caught it at $520840 after the ORI. Lowering the live
                 * SR is not enough — when the function exits at $52089E
                 * via MOVE (A7)+, SR, it will restore IPL to 7 from the
                 * stacked copy. Patch the stacked SR to have IPL=0 so the
                 * pop restores to 0 instead. */
                uint32_t stacked_sr_addr = cpu->a[7];
                uint16_t stacked_sr = ((uint16_t)cpu->read8(stacked_sr_addr) << 8) |
                                       cpu->read8(stacked_sr_addr + 1);
                uint16_t new_stacked_sr = stacked_sr & ~0x0700;
                cpu->write8(stacked_sr_addr,     (new_stacked_sr >> 8) & 0xFF);
                cpu->write8(stacked_sr_addr + 1,  new_stacked_sr       & 0xFF);
                fprintf(stderr, "HLE: Patched stacked SR at A7=$%06X from $%04X to $%04X\n",
                        stacked_sr_addr, stacked_sr, new_stacked_sr);

                /* Set up VIA1 for ProFile operation.
                 * On the real Lisa, CALLDRIVER(dinit) does this. */
                via_write(&lisa->via1, VIA_DDRB, 0x1C);  /* Bits 2-4 output: DEN, RRW, CMD */
                via_write(&lisa->via1, VIA_DDRA, 0xFF);   /* Port A all outputs (data bus) */

                /* Start VIA1 Timer1 free-run for the 20ms OS tick.
                 * libhw-DRIVERS sets ACR=$48 (T1 continuous), writes T1 latches,
                 * then IER=$C0 to enable T1 interrupt. 5MHz clock × 20ms = 100_000
                 * cycles; with the VIA /2 prescaler that's counter value ~50_000
                 * but the OS caller provides LCounterInit/HCounterInit. We pick
                 * 20000 (~8ms) just to keep the flag pulsing — the OS cares about
                 * T1 interrupts firing, not exact cadence. */
                via_write(&lisa->via1, VIA_ACR,  0x48);
                via_write(&lisa->via1, VIA_T1LL, 0x20);
                via_write(&lisa->via1, VIA_T1LH, 0x4E);
                via_write(&lisa->via1, VIA_T1CL, 0x20);
                via_write(&lisa->via1, VIA_T1CH, 0x4E);  /* starts T1 */
                via_write(&lisa->via1, VIA_IER,  0xC2);  /* T1 (bit 6) + CA1 (bit 1) */
                fprintf(stderr, "HLE: ProFile init — DDRB=$%02X DDRA=$%02X "
                        "ACR=$%02X IER=$%02X\n",
                        lisa->via1.ddrb, lisa->via1.ddra,
                        lisa->via1.acr, lisa->via1.ier);

                /* Copy ProFile driver entry from $49C to $494 so the
                 * polling dispatcher at $208904 can find it. The dispatcher
                 * checks $498 (COPS) then $494 (ProFile). */
                uint32_t prof_drv = lisa_mem_read32(&lisa->mem, 0x49C);
                if (prof_drv > 0 && prof_drv < 0x300000) {
                    lisa_mem_write32(&lisa->mem, 0x494, prof_drv);
                    fprintf(stderr, "HLE: Set ProFile driver $494=$%06X (from $49C)\n", prof_drv);
                }

            }
        }
    }

    if (!lisa->hle.active) return false;


    /* Intercept CALLDRIVER */
    if (pc == lisa->hle.calldriver) return hle_handle_calldriver(lisa, cpu);
    if (lisa->hle.call_hdisk != 0 && pc == lisa->hle.call_hdisk)
        return hle_handle_calldriver(lisa, cpu);

    /* Intercept SYSTEM_ERROR for boot failure suppression */
    if (lisa->hle.system_error != 0 && pc == lisa->hle.system_error)
        return hle_handle_system_error(lisa, cpu);

    /* P104 scaffold: intercept MDDF_IO directly and read/write the
     * MDDF block from/to our ProFile image. Sits above the
     * psio → LisaIO → UltraIO chain which needs a real ext_diskconfig
     * (not populated without a compiled SYSTEM.CD_PROFILE).
     *
     * P108: also intercept psio and vm. psio covers BitMap_IO (and
     * would cover MDDF_IO if we didn't catch it a level up). vm covers
     * slist_io, FMAP_IO, HENTRY_IO, pglblio — the sub-block reads that
     * follow a successful mount. Together they let real_mount and
     * fs_mount complete without a real compiled SYSTEM.CD_PROFILE. */
    {
        extern uint32_t boot_progress_lookup(const char *name);
        extern int g_emu_generation;
        static uint32_t mddf_io_addr     = 0;
        static uint32_t bitmap_io_addr   = 0;
        static uint32_t psio_addr        = 0;
        static uint32_t vm_addr          = 0;
        static uint32_t makesgspace_addr = 0;
        static uint32_t slist_io_addr    = 0;
        static uint32_t exp_sysglobal_addr = 0;
        static int      fsio_probe_gen = -1;
        if (fsio_probe_gen != g_emu_generation) {
            fsio_probe_gen = g_emu_generation;
            mddf_io_addr     = boot_progress_lookup("MDDF_IO");
            bitmap_io_addr   = boot_progress_lookup("BitMap_IO");
            if (!bitmap_io_addr) bitmap_io_addr = boot_progress_lookup("bitmap_io");
            psio_addr        = boot_progress_lookup("psio");
            vm_addr          = boot_progress_lookup("VM");
            if (!vm_addr) vm_addr = boot_progress_lookup("vm");
            makesgspace_addr = boot_progress_lookup("MakeSGSpace");
            slist_io_addr    = boot_progress_lookup("slist_io");
            exp_sysglobal_addr = boot_progress_lookup("EXP_SYSGLOBAL");
        }
        /* P119 investigation: tried re-enabling MDDF_IO HLE plus a
         * parallel BitMap_IO HLE (+ narrow NOT-fix for blockstructured).
         * Together they carry real_mount through the MDDF read,
         * dcontrol spare check, bitmap read, and MDDF write-protect
         * write. But fs_mount then proceeds to open_sfile (root
         * catalog), which would need slist_io / FMAP_IO / HENTRY_IO
         * HLEs, and further downstream wait_sem / unmount cleanup
         * (same "wait_sem cleanup wall" P108 identified). More
         * importantly, the extra real_mount progress MUTATES state
         * that our 10707 suppression unwind assumes is fresh — so
         * boot drops from baseline's 23/27 (clean unwind to
         * SYS_PROC_INIT) to 22/27 (stuck inside FS_INIT).
         *
         * The structural fix is Phase-5 (IRQ-driven I/O completion),
         * not more HLE layering. HLEs kept gated off for pickup
         * once IRQ completion lands. */
/* P128g: retire MDDF_IO and BitMap_IO HLEs. Both were writing a
 * fixed 512-byte disk block into the caller's buffer, but the
 * caller allocates via `SuperGetspace(sizeof(MDDFdb), ...)` which
 * is 316 bytes for MDDFdb (not 512 — our Pascal compile matches
 * Apple's record layout here). The 512-byte write overflows by
 * 196 bytes into the next sysglobal-pool chunk, clobbering the
 * live freelist entry's `size` field — setting it to zero.
 * After that, GETSPACE's freelist walk finds `size=0, next=0`
 * and returns FALSE for every subsequent sysglobal allocation
 * (the handoff's "GETSPACE(254) from GetFCB fails" symptom).
 *
 * Apple's real MDDF_IO / BitMap_IO call `psio(..., nbytes=...)`
 * with `sizeof(MDDFdb)` / `bitmap_bytes`. Our `hle_handle_psio`
 * (below) already respects nbytes: it reads full data-size pages
 * plus a final partial page via RMW, copying only `extra` bytes
 * out. So letting the COMPILED MDDF_IO / BitMap_IO run and
 * intercepting at psio fixes the overflow at the right layer
 * and retires two bug-prone length-ignorant HLEs in one move. */
#if 0
        if (mddf_io_addr && pc == mddf_io_addr)
            return hle_handle_mddf_io(lisa, cpu);
        if (bitmap_io_addr && pc == bitmap_io_addr)
            return hle_handle_bitmap_io(lisa, cpu);
#else
        (void)mddf_io_addr;
        (void)bitmap_io_addr;
#endif
        if (makesgspace_addr && pc == makesgspace_addr)
            return hle_handle_makesgspace(lisa, cpu);
        if (exp_sysglobal_addr && pc == exp_sysglobal_addr)
            return hle_handle_exp_sysglobal(lisa, cpu);
        if (slist_io_addr && pc == slist_io_addr)
            return hle_handle_slist_io(lisa, cpu);
        /* P108 (unshipped): psio and vm HLEs compile but are gated off.
         * Together they carry real_mount and fs_mount past bitmap_io /
         * slist_io, but the downstream open_sfile → wait_sem / cleanup
         * path then wanders into low-PC exception cycling without
         * reaching SYS_PROC_INIT. Even psio alone perturbs the 10707
         * unwind target (fs_mount now fails deeper, mutating more
         * state before the suppression fires, and the resulting
         * unwind PC lands short of SYS_PROC_INIT). Re-enable in a
         * later session alongside either (a) a richer HLE that covers
         * open_sfile / wait_sem properly, or (b) Phase 3 proper
         * (compiled SYSTEM.CD_PROFILE populates ext_diskconfig so the
         * real psio/vm chain works through UltraIO). */
        /* P128f re-enable: with slist_io HLE in place, vm now correctly
         * handles the rest of the FS sub-block reads (HENTRY_IO,
         * FMAP_IO, pglblio) that follow successful fs_mount. The P108
         * regression "10707 unwind lands short of SYS_PROC_INIT" no
         * longer applies — fs_mount completes naturally now, FS_SETUP
         * runs, and 10707 doesn't fire. */
        #if 1
        if (vm_addr && pc == vm_addr)
            return hle_handle_vm(lisa, cpu);
        #endif
        /* P128g enable: psio HLE replaces MDDF_IO / BitMap_IO HLEs
         * as the single interception point for block-structured disk
         * reads. Respects the `nbytes` arg so partial-page reads
         * (e.g. MDDFdb at 316 bytes / bitmap at N bytes) copy only
         * the requested bytes via read-modify-write of the trailing
         * page. No 512-byte overflow into the caller's next-chunk
         * freelist metadata. */
        #if 1
        if (psio_addr && pc == psio_addr)
            return hle_handle_psio(lisa, cpu);
        #endif
    }

    /* P112: HLE GET_BOOTSPACE to return addresses in physical RAM that
     * DON'T alias the kernel-globals region (MMU seg 102). Our compiled
     * MM4.TEXT:GetFree is allocating LOW pages that overlap kernel
     * A5-globals (P111 finding). Rather than debug the memory manager,
     * short-circuit GET_BOOTSPACE to return addresses in MMU seg 16
     * (nominally `lisabugmmu` — 2MB..2.125MB physical, unconfigured on
     * our boot, so pass-through). Layered scaffolding HLE that retires
     * when the memory manager is fixed.
     *
     * ABI (observed via passive diag): Pascal function,
     *   function GET_BOOTSPACE(size: longint; lastalloc: boolean): longint
     * stack at entry:
     *   SP+0: retaddr (4 bytes)
     *   SP+4: size (4 bytes, longint)
     *   SP+8: lastalloc (2 bytes, boolean)
     * caller cleans args. Return value goes in D0. */
    {
        extern uint32_t boot_progress_lookup(const char *name);
        extern int g_emu_generation;
        static uint32_t gb_addr = 0;
        static int      gb_probe_gen = -1;
        static uint32_t gb_next = 0x200000;  /* phys $200000, seg 16 */
        DBGSTATIC(int, gb_log, 0);
        if (gb_probe_gen != g_emu_generation) {
            gb_probe_gen = g_emu_generation;
            gb_addr = boot_progress_lookup("GET_BOOTSPACE");
            gb_next = 0x200000;  /* reset per emu generation */
        }
        if (gb_addr && pc == gb_addr) {
            uint32_t sp = cpu->a[7];
            uint32_t retaddr = cpu_read32(cpu, sp);
            uint32_t size    = cpu_read32(cpu, sp + 4);
            /* Round up to 512-byte page + add 1KB guard. */
            uint32_t alloc   = (size + 0x1FF) & ~0x1FFu;
            uint32_t result  = gb_next;
            gb_next += alloc + 0x400;
            /* Bounds check — keep within LISA_RAM_SIZE ($240000). */
            if (gb_next > LISA_RAM_SIZE) {
                fprintf(stderr,
                        "P112 HLE GET_BOOTSPACE: OUT OF BOOTSPACE "
                        "(size=%u, next=$%06X). Falling through to compiled body.\n",
                        size, gb_next);
                /* Leave CPU state alone — let the real body execute. */
            } else {
                if (gb_log < 10) {
                    gb_log++;
                    fprintf(stderr,
                            "P112 HLE GET_BOOTSPACE(size=%u) -> $%06X\n",
                            size, result);
                }
                cpu->d[0] = result;
                cpu->a[7] += 4;  /* pop retaddr, caller cleans args */
                cpu->pc = retaddr;
                return true;
            }
        }
    }

    return false;
}

/* HLE callback wrapper for m68k_t.hle_check */
static bool hle_cpu_check(void *ctx, void *cpu) {
    return lisa_hle_intercept((lisa_t *)ctx, (m68k_t *)cpu);
}
