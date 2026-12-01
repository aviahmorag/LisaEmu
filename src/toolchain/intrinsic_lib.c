/* intrinsic_lib.c — Minimal INTRINSIC.LIB and program OBJ generators for LisaEmu
 *
 * Generates a valid Lisa OBJ-format INTRINSIC.LIB file that
 * Setup_IUInfo can parse. Contains zero intrinsic units initially —
 * the Shell doesn't need any loaded units to BEGIN executing
 * (its `uses` imports resolve at link time, not at load time for
 * regular units). This lets the IU directory data segment be
 * created successfully so that Open_IUDirectory returns a valid
 * refnum during Make_Process.
 *
 * Lisa OBJ block format (from source-OBJIO.TEXT):
 *   4 bytes: [(headerByte + 1) << 24] | blockSize
 *   blockSize includes the 4-byte header itself.
 *   After the header: InvarSize bytes of invariant data,
 *   then (blockSize - 4 - InvarSize) bytes of variant data.
 *
 * Block types (headerByte values, signed):
 *   $80 = ModuleName (-128)
 *   $81 = EndBlock   (-127)
 *   $85 = CodeBlock  (-123)
 *   $99 = VersionCtrl(-103)
 *   $9A = SegmentTable(-102)
 *   $9B = UnitTable  (-101)
 *   $9C = SegLocation(-100)
 *   $9D = UnitLocation(-99)
 *   $9E = StringBlock (-98)
 *   $B2 = OSData     (-78)
 */

#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* Write a 16-bit big-endian value */
static void put16(uint8_t *buf, int16_t v) {
    buf[0] = (uint8_t)((uint16_t)v >> 8);
    buf[1] = (uint8_t)((uint16_t)v);
}

/* Write a 32-bit big-endian value */
static void put32(uint8_t *buf, int32_t v) {
    buf[0] = (uint8_t)((uint32_t)v >> 24);
    buf[1] = (uint8_t)((uint32_t)v >> 16);
    buf[2] = (uint8_t)((uint32_t)v >> 8);
    buf[3] = (uint8_t)((uint32_t)v);
}

/* Build the 4-byte OBJ block header.
 * headerByte is the SIGNED byte (e.g. -103 for VersionCtrl).
 * blockSize is the TOTAL size of the block including this 4-byte header. */
static void put_block_header(uint8_t *buf, int8_t headerByte, int32_t blockSize) {
    /* The on-disk format packs (headerByte + 1) into the top byte and
     * blockSize into the lower 3 bytes:
     *   word = ((headerByte + 1) << 24) | (blockSize & 0x00FFFFFF)
     * GetObjInvar reverses: HeaderByte = BlockSize DIV $1000000 - 1
     *                       iBlockSize = BlockSize MOD $1000000 */
    uint32_t word = (uint32_t)(uint8_t)(headerByte + 1) << 24;
    word |= (uint32_t)(blockSize & 0x00FFFFFF);
    put32(buf, (int32_t)word);
}

/* Generate a minimal INTRINSIC.LIB.
 * Returns a malloc'd buffer; caller frees. *out_size set to byte count. */
uint8_t *build_intrinsic_lib(uint32_t *out_size) {
    /* We'll build into a temporary buffer. Max size is small. */
    uint8_t *buf = calloc(1, 4096);
    if (!buf) return NULL;
    uint32_t pos = 0;

    /* === Block 1: VersionCtrl (headerByte = $99 = -103) ===
     * iVersionCtrl = record
     *   sysNum, minSys, maxSys, Reserv1, Reserv2, Reserv3: longint;
     * end;
     * OR (via case):
     *   FileType: ObjFileType (byte);  -- IUDirectory = 1
     *   ILibNum: VersNum (byte);       -- 0
     *   Config: VersVal (4 bytes);
     *   ModLevel: ModVal (2 bytes);
     *   IntfTime, ImplTime: longint (4+4);
     *   MinConfig, MaxConfig: VersVal (4+4);
     * Total invariant size = 6 * 4 = 24 bytes.
     * No variants for VersionCtrl. */
    {
        int32_t invar_size = 24; /* 6 longints */
        int32_t block_size = 4 + invar_size;
        put_block_header(buf + pos, -103, block_size);
        pos += 4;

        /* iVersionCtrl fields:
         * FileType = IUDirectory = 1 (first byte of sysNum longint) */
        buf[pos] = 1;  /* FileType = IUDirectory */
        buf[pos + 1] = 0;  /* ILibNum = 0 */
        /* Config (VersVal): System=3, Release=1, Version=0, InterFLevel=0 */
        buf[pos + 2] = 3;  /* System */
        buf[pos + 3] = 1;  /* Release */
        buf[pos + 4] = 0;  /* Version */
        buf[pos + 5] = 0;  /* InterFLevel */
        /* ModLevel (ModVal): ImplLevel=0, FixLevel=0 */
        buf[pos + 6] = 0;
        buf[pos + 7] = 0;
        /* IntfTime: 0 */
        put32(buf + pos + 8, 0);
        /* ImplTime: 0 */
        put32(buf + pos + 12, 0);
        /* MinConfig: all zeros */
        put32(buf + pos + 16, 0);
        /* MaxConfig: all zeros */
        put32(buf + pos + 20, 0);
        pos += invar_size;
    }

    /* === Block 2: UnitLocation (headerByte = -99 = $9D) ===
     * iUnitLocation = record nUnits: integer; end;
     * InvarSize = SizeOf(iUnitLocation) = 2 bytes
     * Each variant is iUnitLVariant (14 bytes):
     *   UnitName: ObjName (8); UnitNumber: int2;
     *   FileNumber: int1; UnitType: int1; DataSize: int4
     *
     * For a minimal lib with 0 units: nUnits=0, no variants. */
    {
        int32_t invar_size = 2; /* nUnits: integer */
        int32_t block_size = 4 + invar_size; /* no variants */
        put_block_header(buf + pos, -99, block_size);
        pos += 4;
        put16(buf + pos, 0); /* nUnits = 0 */
        pos += invar_size;
    }

    /* === Block 3: SegLocation (headerByte = -100 = $9C) ===
     * iSegLocation = record nSegments: integer; end;
     * InvarSize = 2. Each variant is iSegLocVariant (28 bytes).
     * 0 segments. */
    {
        int32_t invar_size = 2;
        int32_t block_size = 4 + invar_size;
        put_block_header(buf + pos, -100, block_size);
        pos += 4;
        put16(buf + pos, 0); /* nSegments = 0 */
        pos += invar_size;
    }

    /* === Block 4: StringBlock (headerByte = -98 = $9E) ===
     * iStringBlock = record nStrings: integer; end;
     * InvarSize = 2. Variant type = UnknownVariant (size=1 byte each).
     * NrVariants = (blockSize - 4 - InvarSize) / 1.
     * Build_StringTable computes:
     *   sTable_size = NrVariants - nStrings * sizeof(iStringVariant)
     * With nStrings=0: sTable_size = NrVariants.
     * We want SBT_size = nStrings*SBT_eSize + sTable_size >= 1
     * so GetSpace doesn't get called with 0. Put 2 bytes of
     * "string table" padding (NrVariants=2, sTable_size=2). */
    {
        int32_t invar_size = 2;
        int32_t padding = 2;
        int32_t block_size = 4 + invar_size + padding;
        put_block_header(buf + pos, -98, block_size);
        pos += 4;
        put16(buf + pos, 0); /* nStrings = 0 */
        pos += invar_size;
        buf[pos++] = 0; /* padding byte 1 */
        buf[pos++] = 0; /* padding byte 2 */
    }

    /* === Block 5: CodeBlock (headerByte = -123 = $85) ===
     * iCodeBlock = record Addr: SegAddr (4 bytes); end;
     * InvarSize = 4. Variant data = the actual code bytes.
     *
     * This is the IU JSR handler. For our minimal stub, we emit
     * a single RTS ($4E75) — 2 bytes of code. This handler is
     * installed at the A-emulator trap vector ($28) by Setup_IUInfo.
     * With 0 units, it should never be called, but having valid
     * code prevents crashes if it is. */
    {
        int32_t invar_size = 4; /* Addr: SegAddr */
        int32_t code_size = 2; /* RTS */
        int32_t block_size = 4 + invar_size + code_size;
        put_block_header(buf + pos, -123, block_size);
        pos += 4;
        put32(buf + pos, 0); /* Addr = 0 (offset within segment) */
        pos += 4;
        /* RTS opcode */
        buf[pos++] = 0x4E;
        buf[pos++] = 0x75;
    }

    /* === Block 6: EndBlock (headerByte = -127 = $81) ===
     * iEndBlock = record CSize: LongInt; end;
     * InvarSize = 4. */
    {
        int32_t invar_size = 4;
        int32_t block_size = 4 + invar_size;
        put_block_header(buf + pos, -127, block_size);
        pos += 4;
        put32(buf + pos, 0); /* CSize = 0 */
        pos += 4;
    }

    *out_size = pos;
    fprintf(stderr, "INTRINSIC.LIB generated: %u bytes (0 units, 0 segments)\n", pos);
    return buf;
}

/* Generate a minimal program OBJ file (e.g. SYSTEM.SHELL).
 *
 * The file must satisfy Get_ProgInfo (reads UnitTable + Executable blocks),
 * Build_JumpTable (reads JT variant data after Executable invariant),
 * and Load_Program (reads SegmentTable block + code segments via segDesc).
 *
 * Block sequence:
 *   1. UnitTable — nUnits=0, maxunit=0, one dummy 12-byte variant
 *   2. Executable — 40-byte invariant + JT variant data
 *   3. SegmentTable — nSegments=0 (shared segs), one dummy 20-byte variant
 *   4. CodeBlock — single private code segment containing a halt loop
 *
 * Returns a malloc'd buffer; caller frees. *out_size set to byte count. */
uint8_t *build_program_obj(uint32_t *out_size) {
    uint8_t *buf = calloc(1, 4096);
    if (!buf) return NULL;
    uint32_t pos = 0;

    /* === Block 1: UnitTable (headerByte = -101 = $9B) ===
     * iUnitTable = record nUnits, maxunit: integer; end;
     * InvarSize = 4. Variant = iUnitVariant (12 bytes each).
     * Get_ProgInfo's Do_UnitTable uses repeat...until which executes
     * at least once, so we need one dummy 12-byte variant even with
     * nUnits=0. */
    {
        int32_t invar_size = 4;
        int32_t variant_size = 12; /* one dummy iUnitVariant */
        int32_t block_size = 4 + invar_size + variant_size;
        put_block_header(buf + pos, -101, block_size);
        pos += 4;
        put16(buf + pos, 0); /* nUnits = 0 */
        put16(buf + pos + 2, 0); /* maxunit = 0 */
        pos += invar_size;
        /* dummy variant: ObjName(8) + UnitNumber(2) + UnitType(2) */
        memset(buf + pos, 0, 12);
        pos += 12;
    }

    /* The code segment: a simple infinite loop (BRA.S *-2).
     * We'll place it in the CodeBlock later. First compute its
     * file offset so segDesc.SegmentAddr can point to it. */
    uint8_t code[] = { 0x60, 0xFE }; /* BRA.S $-2 (infinite loop) */
    uint32_t code_size = sizeof(code);

    /* === Block 2: Executable (headerByte = -104 = $98) ===
     * iExecutable: 10 longints = 40 bytes invariant.
     * Variant = the jump table data (read by Build_JumpTable).
     *
     * JumpTable layout:
     *   numSegs: int2 = 1
     *   segDesc[1]: jtSegEntry (12 bytes)
     *     SegmentAddr: FileAddr (4) — byte offset to code in file
     *     SizePacked: int2 = 0 (not packed)
     *     SizeUnpacked: int2 = code_size
     *     MemLoc: MemAddr (4) = 0
     *   numProcs: int2 = 0
     *
     * Total JT size = 2 + 12 + 2 = 16 bytes.
     *
     * After Executable block: SegmentTable + CodeBlock.
     * We need to compute the SegmentAddr (offset to code bytes in file). */

    int32_t jt_size = 16;
    int32_t exec_invar_size = 40;
    int32_t exec_block_size = 4 + exec_invar_size + jt_size;

    /* Compute file layout to determine code byte offset:
     * Block 1 (UnitTable): 4 + 4 + 12 = 20 bytes
     * Block 2 (Executable): 4 + 40 + 16 = 60 bytes
     * Block 3 (SegmentTable): 4 + 2 + 20 = 26 bytes (see below)
     * Block 4 (CodeBlock): 4-byte header + 4-byte Addr + code bytes
     * Code bytes start at: 20 + 60 + 26 + 8 = 114 */
    uint32_t seg_table_block_size = 4 + 2 + 20; /* header + invar + 1 dummy variant */
    uint32_t code_file_offset = 20 + (uint32_t)exec_block_size +
                                seg_table_block_size + 4 + 4; /* past CodeBlock hdr + Addr */

    put_block_header(buf + pos, -104, exec_block_size);
    pos += 4;

    /* iExecutable invariant (40 bytes): */
    put32(buf + pos +  0, 0);           /* JTLaddr — logical addr (0) */
    put32(buf + pos +  4, jt_size);     /* JTSize — total JT bytes */
    put32(buf + pos +  8, 0);           /* DataSize — regular unit globals */
    put32(buf + pos + 12, 32);          /* MainSize — main program globals (min) */
    put32(buf + pos + 16, 0);           /* JTSegDelta */
    put32(buf + pos + 20, 0);           /* StkSegDelta */
    put32(buf + pos + 24, 4096);        /* DynStack — initial dynamic stack */
    put32(buf + pos + 28, 16384);       /* MaxStack — max total stack */
    put32(buf + pos + 32, 512);         /* MinHeap — initial heap */
    put32(buf + pos + 36, 4096);        /* MaxHeap — max heap */
    pos += exec_invar_size;

    /* JT variant data (16 bytes): */
    put16(buf + pos, 1);                /* numSegs = 1 (one private code seg) */
    pos += 2;
    /* segDesc[1]: jtSegEntry (12 bytes) */
    put32(buf + pos, (int32_t)code_file_offset); /* SegmentAddr */
    put16(buf + pos + 4, 0);            /* SizePacked = 0 (not packed) */
    put16(buf + pos + 6, (int16_t)code_size); /* SizeUnpacked = code bytes */
    put32(buf + pos + 8, 0);            /* MemLoc = 0 */
    pos += 12;
    put16(buf + pos, 0);                /* numProcs = 0 */
    pos += 2;

    /* === Block 3: SegmentTable (headerByte = -102 = $9A) ===
     * iSegmentTable = record nSegments: integer; end;
     * InvarSize = 2. Variant = iSegVariant (20 bytes each).
     * Build_SegList's repeat...until executes once with nSegments=0,
     * so we need one dummy 20-byte variant. */
    {
        int32_t invar_size = 2;
        int32_t variant_size = 20;
        int32_t block_size = 4 + invar_size + variant_size;
        put_block_header(buf + pos, -102, block_size);
        pos += 4;
        put16(buf + pos, 0); /* nSegments = 0 (no shared segments) */
        pos += invar_size;
        /* dummy variant: ObjName(8) + SegNumber(2) + Version1(4) + Version2(4) */
        memset(buf + pos, 0, 20);
        pos += 20;
    }

    /* === Block 4: CodeBlock (headerByte = -123 = $85) ===
     * Contains the actual machine code for private segment 1.
     * iCodeBlock = record Addr: SegAddr (4 bytes); end;
     * Variant = ObjectCode bytes. */
    {
        int32_t invar_size = 4;
        int32_t block_size = 4 + invar_size + (int32_t)code_size;
        put_block_header(buf + pos, -123, block_size);
        pos += 4;
        put32(buf + pos, 0); /* Addr = 0 (offset within segment) */
        pos += 4;
        /* Verify our offset calculation */
        if (pos != code_file_offset) {
            fprintf(stderr, "BUG: code_file_offset=%u but pos=%u\n",
                    code_file_offset, pos);
        }
        memcpy(buf + pos, code, code_size);
        pos += code_size;
    }

    *out_size = pos;
    fprintf(stderr, "SYSTEM.SHELL OBJ generated: %u bytes "
            "(1 private seg, %u bytes code at offset %u)\n",
            pos, code_size, code_file_offset);
    return buf;
}

/* ========================================================================
 * Intrinsic library files
 * ======================================================================== */

#include <ctype.h>
#include "intrinsic_lib.h"

static void lib_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void lib_put32(uint8_t *p, uint32_t v) { lib_put16(p, v >> 16); lib_put16(p + 2, v); }

/* Block header: type byte, 24-bit size that includes the header. */
static void lib_block(uint8_t *p, uint8_t type, uint32_t size) {
    lib_put32(p, size);
    p[0] = type;
}

static void lib_name8(uint8_t *p, const char *name) {
    size_t n = strnlen(name, 8);
    memset(p, ' ', 8);
    memcpy(p, name, n);
}

enum {
    LIB_VERSION_SIZE = 4 + 24, LIB_SEGLOC_ENTRY = 28, LIB_UNITIDX_ENTRY = 12,
    LIB_UNITTAB_ENTRY = 12, LIB_SEGTAB_ENTRY = 18, LIB_UNITBLOCK_HDR = 4 + 26,
    LIB_MODNAME_SIZE = 4 + 20, LIB_ENTRY_SIZE = 4 + 20, LIB_CODE_HDR = 8,
    LIB_END_SIZE = 8, LIB_EOF_SIZE = 4
};

static int lib_order_by_number(const void *a, const void *b) {
    return *(const int *)a - *(const int *)b;
}

uint8_t *intrinsic_library_build(const linker_t *lk, int file_number,
                                 const lib_unit_t *units, int num_units, uint32_t *out_size) {
    if (!lk->intrinsic_lib || lk->num_out_segs == 0) {
        fprintf(stderr, "ERROR: intrinsic_library_build: not an intrinsic library link\n");
        return NULL;
    }
    int nsegs = lk->num_out_segs;
    int max_unit = 0;
    for (int u = 0; u < num_units; u++) {
        if (units[u].number < 1 || units[u].number > 128 || (units[u].type != 1 && units[u].type != 2) ||
            (units[u].interface_len & 1)) {
            fprintf(stderr, "ERROR: intrinsic_library_build: bad unit '%s' (number %d, type %d)\n",
                    units[u].name, units[u].number, units[u].type);
            return NULL;
        }
        if (units[u].number > max_unit) max_unit = units[u].number;
    }

    /* Tables list segments and units by ascending number, as Apple's do. */
    int seg_by_number[LINK_MAX_SEGMENTS][2];
    for (int s = 0; s < nsegs; s++) { seg_by_number[s][0] = lk->out_seg_number[s]; seg_by_number[s][1] = s; }
    qsort(seg_by_number, (size_t)nsegs, sizeof(seg_by_number[0]), lib_order_by_number);
    int (*unit_by_number)[2] = calloc((size_t)num_units + 1, sizeof(*unit_by_number));
    if (!unit_by_number) return NULL;
    for (int u = 0; u < num_units; u++) { unit_by_number[u][0] = units[u].number; unit_by_number[u][1] = u; }
    qsort(unit_by_number, (size_t)num_units, sizeof(unit_by_number[0]), lib_order_by_number);

    uint32_t segloc_size = 4 + 2 + (uint32_t)nsegs * LIB_SEGLOC_ENTRY;
    uint32_t unitidx_size = 4 + 2 + (uint32_t)num_units * LIB_UNITIDX_ENTRY;
    uint32_t unittab_size = 4 + 4 + (uint32_t)num_units * LIB_UNITTAB_ENTRY;
    uint32_t segtab_size = 4 + 2 + (uint32_t)nsegs * LIB_SEGTAB_ENTRY;

    /* File offsets of the unit blocks and of each segment's CodeBlock. */
    uint32_t pos = LIB_VERSION_SIZE + segloc_size + unitidx_size + unittab_size + segtab_size;
    uint32_t *unit_at = calloc((size_t)num_units + 1, sizeof(uint32_t));
    uint32_t code_at[LINK_MAX_SEGMENTS];
    if (!unit_at) { free(unit_by_number); return NULL; }
    for (int u = 0; u < num_units; u++) {
        unit_at[u] = pos;
        pos += LIB_UNITBLOCK_HDR + units[u].interface_len;
    }
    for (int s = 0; s < nsegs; s++) {
        int entries = 0;
        for (int i = 0; i < lk->num_lib_entries; i++) entries += lk->lib_entries[i].seg == s;
        pos += LIB_MODNAME_SIZE + (uint32_t)entries * LIB_ENTRY_SIZE;
        code_at[s] = pos;
        pos += LIB_CODE_HDR + lk->out_segs[s].size + LIB_END_SIZE;
    }
    uint32_t used = pos + LIB_EOF_SIZE;
    uint32_t total = (used + 511) & ~511u;
    uint8_t *obj = calloc(1, total);
    if (!obj) { free(unit_by_number); free(unit_at); return NULL; }
    uint8_t *p = obj;

    /* VersionCtrl as in Apple's library files (system 4.0, level 4.1). */
    static const uint8_t version[24] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0x00, 0x00,
        0x00, 0x04, 0x7F, 0xFF, 0x00, 0x04, 0x00, 0x01, 0, 0, 0, 0
    };
    lib_block(p, 0x99, LIB_VERSION_SIZE);
    memcpy(p + 4, version, sizeof(version));
    p += LIB_VERSION_SIZE;

    lib_block(p, 0x9C, segloc_size);                      /* SegLocation */
    lib_put16(p + 4, (uint32_t)nsegs);
    for (int k = 0; k < nsegs; k++) {
        int s = seg_by_number[k][1];
        uint8_t *e = p + 6 + k * LIB_SEGLOC_ENTRY;
        lib_name8(e, lk->out_segs[s].name);
        lib_put16(e + 8, (uint32_t)lk->out_seg_number[s]);
        lib_put16(e + 16, 1);                             /* SysNumber */
        lib_put16(e + 18, (uint32_t)file_number);
        lib_put32(e + 20, code_at[s]);
        lib_put16(e + 24, 0);                             /* not packed */
        lib_put16(e + 26, LIB_CODE_HDR + lk->out_segs[s].size);
    }
    p += segloc_size;

    lib_block(p, 0x93, unitidx_size);                     /* where each UnitBlock is */
    for (int u = 0; u < num_units; u++) {
        uint8_t *e = p + 6 + u * LIB_UNITIDX_ENTRY;
        lib_name8(e, units[u].name);
        lib_put32(e + 8, unit_at[u]);
    }
    p += unitidx_size;

    lib_block(p, 0x9B, unittab_size);                     /* UnitTable */
    lib_put16(p + 4, (uint32_t)num_units);
    lib_put16(p + 6, (uint32_t)max_unit);
    for (int k = 0; k < num_units; k++) {
        const lib_unit_t *un = &units[unit_by_number[k][1]];
        uint8_t *e = p + 8 + k * LIB_UNITTAB_ENTRY;
        lib_name8(e, un->name);
        lib_put16(e + 8, (uint32_t)un->number);
        lib_put16(e + 10, (uint32_t)un->type);
    }
    p += unittab_size;

    lib_block(p, 0x9A, segtab_size);                      /* SegmentTable */
    lib_put16(p + 4, (uint32_t)nsegs);
    for (int k = 0; k < nsegs; k++) {
        int s = seg_by_number[k][1];
        uint8_t *e = p + 6 + k * LIB_SEGTAB_ENTRY;
        lib_name8(e, lk->out_segs[s].name);
        lib_put16(e + 8, (uint32_t)lk->out_seg_number[s]);
    }
    p += segtab_size;

    for (int u = 0; u < num_units; u++) {                 /* UnitBlocks */
        lib_block(p, 0x92, LIB_UNITBLOCK_HDR + units[u].interface_len);
        lib_name8(p + 4, units[u].name);
        lib_put32(p + 24, units[u].data_size);
        lib_put16(p + 28, (uint32_t)units[u].type);
        if (units[u].interface_len) memcpy(p + LIB_UNITBLOCK_HDR, units[u].interface_text, units[u].interface_len);
        p += LIB_UNITBLOCK_HDR + units[u].interface_len;
    }

    for (int s = 0; s < nsegs; s++) {
        uint32_t base = (uint32_t)lk->out_seg_number[s] * 0x20000u;
        lib_block(p, 0x80, LIB_MODNAME_SIZE);             /* ModuleName */
        memcpy(p + 4, "IntrinSg", 8);
        lib_name8(p + 12, lk->out_segs[s].name);
        p += LIB_MODNAME_SIZE;
        for (int i = 0; i < lk->num_lib_entries; i++) {   /* EntryPoints */
            const link_lib_entry_t *e = &lk->lib_entries[i];
            if (e->seg != s) continue;
            lib_block(p, 0x82, LIB_ENTRY_SIZE);
            lib_name8(p + 4, e->link_name);
            lib_name8(p + 12, e->user_name);
            lib_put32(p + 20, linker_shared_seg_address(lk->out_seg_number[s], e->slot));
            p += LIB_ENTRY_SIZE;
        }
        lib_block(p, 0x85, LIB_CODE_HDR + lk->out_segs[s].size);   /* CodeBlock */
        lib_put32(p + 4, base);
        memcpy(p + LIB_CODE_HDR, lk->out_segs[s].code, lk->out_segs[s].size);
        p += LIB_CODE_HDR + lk->out_segs[s].size;
        lib_block(p, 0x81, LIB_END_SIZE);                 /* EndBlock */
        lib_put32(p + 4, lk->out_segs[s].size);
        p += LIB_END_SIZE;
    }
    lib_put16(p + 2, LIB_EOF_SIZE);                       /* EOFMark */

    free(unit_by_number);
    free(unit_at);
    *out_size = total;
    return obj;
}

/* Append one trimmed source line (if not empty) and a CR. */
static void lib_emit_line(uint8_t *out, uint32_t *n, const char *line, size_t len) {
    while (len > 0 && (line[0] == ' ' || line[0] == '\t')) { line++; len--; }
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) len--;
    if (len == 0) return;
    memcpy(out + *n, line, len);
    *n += (uint32_t)len;
    out[(*n)++] = '\r';
}

uint8_t *pascal_interface_text(const char *source, uint32_t *out_len) {
    size_t src_len = strlen(source);
    /* Comments out, compiler directives ({$..} and (*$..*)) kept. */
    char *clean = malloc(src_len + 1);
    uint8_t *out = malloc(src_len + 4);
    if (!clean || !out) { free(clean); free(out); return NULL; }
    size_t c = 0;
    for (size_t i = 0; i < src_len; ) {
        if (source[i] == '\'') {
            clean[c++] = source[i++];
            while (i < src_len && source[i] != '\'' && source[i] != '\n') clean[c++] = source[i++];
            if (i < src_len && source[i] == '\'') clean[c++] = source[i++];
            continue;
        }
        bool brace = source[i] == '{';
        bool paren = source[i] == '(' && i + 1 < src_len && source[i + 1] == '*';
        if (!brace && !paren) { clean[c++] = source[i++]; continue; }
        size_t body = i + (brace ? 1 : 2);
        bool directive = body < src_len && source[body] == '$';
        size_t end = body;
        while (end < src_len && !(brace ? source[end] == '}' : (source[end] == '*' && end + 1 < src_len && source[end + 1] == ')')))
            end++;
        size_t stop = end < src_len ? end + (brace ? 1 : 2) : src_len;
        if (directive) {
            memcpy(clean + c, source + i, stop - i);
            c += stop - i;
        } else {
            /* A comment that spans lines must not join them. */
            for (size_t k = i; k < stop; k++)
                if (source[k] == '\n') clean[c++] = '\n';
        }
        i = stop;
    }
    clean[c] = '\0';

    /* Lines after the UNIT header, through IMPLEMENTATION. */
    const char *p = clean;
    bool in_text = false, done = false;
    uint32_t n = 0;
    while (*p && !done) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        const char *q = p;
        while (q < p + len && (*q == ' ' || *q == '\t')) q++;
        if (!in_text) {
            if ((size_t)(p + len - q) >= 4 && strncasecmp(q, "UNIT", 4) == 0 && !isalnum((unsigned char)q[4])) {
                const char *semi = memchr(q, ';', (size_t)(p + len - q));
                if (semi) {
                    in_text = true;
                    lib_emit_line(out, &n, semi + 1, (size_t)(p + len - (semi + 1)));
                }
            }
        } else {
            lib_emit_line(out, &n, p, len);
            if ((size_t)(p + len - q) >= 14 && strncasecmp(q, "IMPLEMENTATION", 14) == 0 &&
                !isalnum((unsigned char)q[14]))
                done = true;
        }
        p += len + (eol ? 1 : 0);
    }
    free(clean);
    if (!done) { free(out); return NULL; }
    out[n++] = 0;
    out[n++] = 0;
    if (n & 1) out[n++] = 0;
    *out_len = n;
    return out;
}
