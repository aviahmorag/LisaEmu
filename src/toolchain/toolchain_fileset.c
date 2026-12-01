/*
 * Shared source-enumeration exclusion rules.
 * See toolchain_fileset.h.
 */

#include "toolchain_fileset.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdio.h>
#include <stdint.h>

bool tc_should_skip_dir(const char *name) {
    if (strcasecmp(name, "BUILD") == 0) return true;
    if (strcasecmp(name, "OS exec files") == 0) return true;
    if (strcasestr(name, "Linkmaps") != NULL) return true;
    if (strcasestr(name, "exec files") != NULL) return true;
    if (strcasecmp(name, "DICT") == 0) return true;
    if (strcasecmp(name, "Fonts") == 0) return true;
    if (strcasecmp(name, "FONTS") == 0) return true;
    if (strcasecmp(name, "APPS") == 0) return true;
    if (strcasecmp(name, "Lisa_Toolkit") == 0) return true;
    if (strcasecmp(name, "APIN") == 0) return true;       /* install scripts */
    if (strcasecmp(name, "GUIDE_APIM") == 0) return true; /* guide/tutorial app */
    if (strcasecmp(name, "TKIN") == 0) return true;       /* toolkit install */
    /* Sample app directories — build scripts, not compilable units */
    if (strcasecmp(name, "TK3") == 0) return true;
    if (strcasecmp(name, "TK4") == 0) return true;
    if (strcasecmp(name, "TK5") == 0) return true;
    return false;
}

bool tc_should_skip_file(const char *name) {
    /* Match on leaf filename only (not full path). */

    /* --- Build / install / link / doc scripts -------------------------- */
    if (strncasecmp(name, "BUILD-", 6) == 0) return true;
    if (strcasestr(name, "-BUILDLLD") != NULL) return true;  /* lib build scripts */
    if (strcasestr(name, "LINK.TEXT") != NULL) return true;  /* link command files */
    if (strcasestr(name, "linkmap") != NULL) return true;
    if (strcasestr(name, "COMP.TEXT") != NULL) return true;
    if (strcasestr(name, "INSTALL.TEXT") != NULL) return true;
    if (strcasestr(name, "DOC.TEXT") != NULL) return true;
    if (strcasestr(name, "PMdoc") != NULL) return true;
    if (strcasestr(name, "APPENDIX") != NULL) return true;
    if (strcasestr(name, "SUMMARY") != NULL) return true;
    if (strcasestr(name, "INSTRUCT") != NULL) return true;
    if (strcasestr(name, "RELEASE") != NULL) return true;
    if (strcasestr(name, "relmemo") != NULL) return true;
    /* libhw-REL / libhw-DOC etc. — documentation/release memos.
     * DOC.TEXT / APPENDIX above already cover -DOC and -APPENDIX cases;
     * -REL is more ambiguous, restrict to the libhw variant that is
     * definitely a release memo. */
    if (strncasecmp(name, "libhw-REL", 9) == 0) return true;
    if (strncasecmp(name, "LibHW-REL", 9) == 0) return true;
    if (strncasecmp(name, "LIBHW-REL", 9) == 0) return true;

    /* --- Plain-text resources / alerts / tables / lists ---------------- */
    if (strcasestr(name, "ALERT") != NULL) return true;
    if (strcasestr(name, "-TABLES.TEXT") != NULL) return true;
    if (strcasestr(name, "-LIST.TEXT") != NULL) return true;
    if (strcasestr(name, "-SIZES.TEXT") != NULL) return true;
    if (strcasestr(name, "-EXEC.TEXT") != NULL) return true;

    /* --- LIBHW include fragments (assembled via DRIVERS.TEXT master) --- */
    if (strcasestr(name, "libhw-CURSOR") != NULL) return true;
    if (strcasestr(name, "libhw-KEYBD") != NULL) return true;
    if (strcasestr(name, "libhw-LEGENDS") != NULL) return true;
    if (strcasestr(name, "libhw-MACHINE") != NULL) return true;
    if (strcasestr(name, "libhw-MOUSE") != NULL) return true;
    if (strcasestr(name, "libhw-SPRKEYBD") != NULL) return true;
    if (strcasestr(name, "libhw-TIMERS") != NULL) return true;

    /* --- LIBQD include fragments (assembled via DRAWLINE master) ------- */
    if (strcasestr(name, "FASTLINE") != NULL) return true;
    if (strcasestr(name, "LINE2") != NULL) return true;
    if (strcasestr(name, "GRAFTYPES") != NULL) return true;
    /* STRETCH stays — it's standalone assembly, not an include fragment. */

    /* --- App-level data, menus, dialogs, phrase/resource files --------- */
    if (strcasestr(name, "T5LM") != NULL) return true;
    if (strcasestr(name, "t5dbc") != NULL) return true;
    if (strcasestr(name, "t8dialogs") != NULL) return true;
    if (strcasestr(name, "t10menus") != NULL) return true;
    if (strcasestr(name, "T10DBOX") != NULL) return true;
    if (strcasestr(name, "PABC") != NULL) return true;
    if (strcasestr(name, "PASGEN") != NULL) return true;
    if (strcasestr(name, "phquickport") != NULL) return true;
    if (strcasestr(name, "INITFPFILE") != NULL) return true;
    if (strcasestr(name, "qpsample") != NULL) return true;
    if (strcasestr(name, "qpmake") != NULL) return true;
    if (strcasestr(name, "make_qp") != NULL) return true;
    if (strcasestr(name, "link_qp") != NULL) return true;
    if (strcasestr(name, "lnewFPLIB") != NULL) return true;
    if (strcasestr(name, "buildpref") != NULL) return true;
    if (strcasestr(name, "MAKEHEUR") != NULL) return true;
    if (strcasestr(name, "LETTERCODES") != NULL) return true;
    if (strcasestr(name, "KEYWORDS") != NULL) return true;
    if (strcasestr(name, "FKEYWORDS") != NULL) return true;
    if (strcasestr(name, "CNBUILD") != NULL) return true;
    if (strcasestr(name, "CIBUILD") != NULL) return true;
    if (strcasestr(name, "BUILDPR") != NULL) return true;
    if (strcasestr(name, "DWBTN") != NULL) return true;
    if (strcasestr(name, "ciBTN") != NULL) return true;
    if (strcasestr(name, "PARBTN") != NULL) return true;
    if (strcasestr(name, "CNBTN") != NULL) return true;
    if (strcasestr(name, "PASLIBDOC") != NULL) return true;
    if (strcasestr(name, "PASLIBCDOC") != NULL) return true;

    /* --- Utilities and sample programs that aren't OS components ------- */
    if (strcasestr(name, "KEYBOARD.TEXT") != NULL) return true;
    if (strcasestr(name, "STUNTS") != NULL) return true;
    if (strcasestr(name, "DRVRMAIN") != NULL) return true;
    if (strcasestr(name, "PEPSITESTS") != NULL) return true;
    if (strcasestr(name, "MAINBAUD") != NULL) return true;
    if (strcasestr(name, "copymaster") != NULL) return true;
    if (strcasestr(name, "bless") != NULL) return true;
    if (strcasestr(name, "ALERTGEN") != NULL) return true;
    if (strcasestr(name, "REALPASLIB") != NULL) return true;
    if (strcasestr(name, "FPPASLIB") != NULL) return true;
    if (strcasestr(name, "GDATALIST") != NULL) return true;
    if (strcasestr(name, "cdchar") != NULL) return true;
    if (strcasestr(name, "nwshell") != NULL) return true;
    /* Skip the cdCONFIG program (standalone app) but keep CDCONFIGASM
     * (assembly helper used by SYSTEM.OS per Apple's real link). */
    if (strcasestr(name, "cdCONFIG") != NULL &&
        strcasestr(name, "CDCONFIGASM") == NULL) return true;
    if (strcasestr(name, "TKALERT") != NULL) return true;

    return false;
}

void tc_truncate_to_interface(char *source) {
    for (char *p = source; *p; p++) {
        if (*p == '{') { while (*p && *p != '}') p++; if (!*p) return; continue; }
        if (*p == '(' && p[1] == '*') {
            p += 2;
            while (*p && !(*p == '*' && p[1] == ')')) p++;
            if (!*p) return;
            p++;
            continue;
        }
        if (*p == '\'') { p++; while (*p && *p != '\'' && *p != '\n') p++; if (!*p) return; continue; }
        if (strncasecmp(p, "IMPLEMENTATION", 14) == 0 && !isalnum((unsigned char)p[14]) && p[14] != '_' &&
            (p == source || (!isalnum((unsigned char)p[-1]) && p[-1] != '_'))) {
            /* The text after the word is at least as long as " END." in every real unit. */
            if (strlen(p + 14) >= 6) memcpy(p + 14, " END.", 6);
            return;
        }
    }
}

char *tc_excerpt_text(const char *text, const char *from_mark, const char *to_mark, const char *prelude,
                      const char *const *replace, const char *append) {
    const char *from = from_mark ? strstr(text, from_mark) : text;
    const char *to = !from ? NULL : to_mark ? strstr(from + (from_mark ? strlen(from_mark) : 0), to_mark) : NULL;
    if (from && !to_mark) {
        for (const char *e = from; (e = strcasestr(e, ".END")) != NULL; e += 4)
            if (!isalnum((unsigned char)e[4])) to = e;
    }
    if (!from || !to) return NULL;
    while (from > text && from[-1] != '\n') from--;
    while (to > from && to[-1] != '\n') to--;

    /* Every replacement can only grow the text by its own length. */
    size_t cap = strlen(prelude ? prelude : "") + strlen(append ? append : "") + 32;
    size_t longest = 0;
    for (const char *const *r = replace; r && r[0]; r += 2)
        if (strlen(r[1]) > longest) longest = strlen(r[1]);
    cap += (size_t)(to - from) * (longest + 1);
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t n = 0;
    if (prelude) { strcpy(out, prelude); n = strlen(prelude); }
    const char *p = from;
    while (p < to) {
        bool replaced = false;
        for (const char *const *r = replace; r && r[0]; r += 2) {
            size_t len = strlen(r[0]);
            if ((size_t)(to - p) >= len && strncmp(p, r[0], len) == 0) {
                memcpy(out + n, r[1], strlen(r[1]));
                n += strlen(r[1]);
                p += len;
                replaced = true;
                break;
            }
        }
        if (!replaced) out[n++] = *p++;
    }
    out[n++] = '\n';
    for (const char *m = append; m && *m; m++) {
        if (*m == '\r') { out[n++] = '\n'; if (m[1] == '\n') m++; }
        else out[n++] = *m;
    }
    if (!append) { strcpy(out + n, "        .END\n"); n += strlen("        .END\n"); }
    out[n] = '\0';
    return out;
}

/* True if the first non-blank lines of `path` look like assembly source. */
bool tc_file_starts_like_assembly(const char *path) {
    bool is_asm = false;
    FILE *probe = fopen(path, "r");
    if (!probe) return false;
    char line[256];
    int lines_checked = 0;
    while (fgets(line, sizeof(line), probe) && lines_checked < 5) {
        const char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '\0') continue;
        lines_checked++;
        if (*p == ';') { is_asm = true; break; }
        if (*p == '.' && strchr("IiPpDdTtMmSsEeRrFfBb", p[1])) {
            is_asm = true; break;
        }
        /* `DEBUGF .EQU 1` (INTRASM): a label followed by a directive. */
        const char *q = p;
        while (isalnum((unsigned char)*q) || *q == '_' || *q == '%') q++;
        if (q > p && (*q == ' ' || *q == '\t')) {
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '.' && isalpha((unsigned char)q[1])) { is_asm = true; break; }
        }
        /* PAGE directive (common asm formatting) */
        if (strncasecmp(p, "PAGE", 4) == 0 && (p[4]=='\0'||p[4]==' '||p[4]=='\n'||p[4]=='\r'))
            continue;
        break;
    }
    fclose(probe);
    return is_asm;
}

/* True if `module` appears as a whole word in the file name of `path`. */
bool tc_path_names_module(const char *path, const char *module) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    size_t mlen = strlen(module);
    for (const char *p = base; *p; p++) {
        if (strncasecmp(p, module, mlen) != 0) continue;
        if (p != base && isalnum((unsigned char)p[-1])) continue;
        if (isalnum((unsigned char)p[mlen])) continue;
        return true;
    }
    return false;
}

/* Addresses, in Apple's file, of the routines of the library segments
 * a target leaves as Apple's: entries from `entries_path`, the
 * other routines from Apple's link map of the library (`map_path`).
 *
 * The map need not be of exactly the build on the disk (LOS 3.0's
 * Sys1Lib has every entry where the map says, but its GRAFSEG is 16 bytes
 * shorter from some point on and its `alert` drifts by a few bytes). So
 * every jump-table address the map gives is compared with the entry table,
 * and a routine that is not an entry is located only between entries that
 * agree: its map address plus the difference (file minus map) of the
 * nearest entry routine before it and after it, which must be the same.
 * Returns a malloc'd array, NULL after printing why. */
typedef struct { char seg[9]; char name[9]; uint32_t at; int entry; long delta; bool anchor; } map_module_t;

static int map_module_order(const void *a, const void *b) {
    const map_module_t *x = a, *y = b;
    int c = strcmp(x->seg, y->seg);
    if (c) return c;
    return x->at < y->at ? -1 : x->at > y->at;
}

link_extern_t *tc_apple_segment_addresses(const char *entries_path, const char *map_path, const char *library,
                                          int *count, int *entries_out, int *located_out, int *unlocated_out) {
    *count = 0;
    const char *path = entries_path;
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "ERROR: target %s keeps some of Apple's segments and needs %s; `make disk` provides it\n",
                library, path);
        return NULL;
    }
    int cap = 4096, n = 0;
    link_extern_t *out = calloc((size_t)cap, sizeof(*out));
    uint32_t *routine = calloc((size_t)cap, sizeof(*routine));   /* behind entry i's slot, 0 = unknown */
    struct { char name[9]; unsigned number; } segs[LINK_MAX_SEGMENTS];
    int nsegs = 0;
    char line[256];
    bool ok = out != NULL && routine != NULL;
    while (ok && fgets(line, sizeof(line), f)) {
        char item[16];
        unsigned a = 0;
        if (line[0] == 'S' && sscanf(line, "S %8s %u", item, &a) == 2 && nsegs < LINK_MAX_SEGMENTS) {
            snprintf(segs[nsegs].name, 9, "%s", item);
            segs[nsegs++].number = a;
        } else if (line[0] == 'E' && sscanf(line, "E %8s %x", item, &a) == 2 && n < cap) {
            snprintf(out[n].name, 9, "%s", item);
            out[n].address = a;
            out[n].entry = true;
            n++;
        } else if (line[0] == 'R' && sscanf(line, "R %8s %x", item, &a) == 2) {
            for (int i = 0; i < n; i++)
                if (strcmp(out[i].name, item) == 0) routine[i] = a;
        }
    }
    fclose(f);
    int num_entries = n;
    for (int i = 0; ok && i < num_entries; i++) {
        for (int k = 0; k < nsegs; k++)
            if (segs[k].number == out[i].address >> 17) snprintf(out[i].seg, 9, "%s", segs[k].name);
        if (!out[i].seg[0]) { fprintf(stderr, "ERROR: %s: entry %s is in no segment\n", path, out[i].name); ok = false; }
    }
    path = map_path;
    f = ok ? fopen(path, "r") : NULL;
    if (ok && !f) { fprintf(stderr, "ERROR: target %s: cannot read Apple's link map %s\n", library, path); ok = false; }
    int checked = 0, mcap = 4096, nm = 0;
    map_module_t *mods = calloc((size_t)mcap, sizeof(*mods));
    if (!mods) ok = false;
    while (ok && fgets(line, sizeof(line), f)) {
        char seg[16], name[16], user[16];
        unsigned a = 0, jt = 0;
        if (sscanf(line, "%8[^ :] : %8s at %8x", seg, name, &a) == 3 && strstr(line, " at ")) {
            if (nm >= mcap) {
                mcap *= 2;
                map_module_t *grown = realloc(mods, (size_t)mcap * sizeof(*mods));
                if (!grown) { ok = false; break; }
                mods = grown;
            }
            memset(&mods[nm], 0, sizeof(mods[nm]));
            snprintf(mods[nm].seg, 9, "%s", seg);
            snprintf(mods[nm].name, 9, "%s", name);
            mods[nm].at = a;
            mods[nm].entry = -1;
            nm++;
        } else if (sscanf(line, "%8s - %8s @ %8[^ :] : %x JT: %x", name, user, seg, &a, &jt) == 5) {
            bool same = false;
            for (int i = 0; i < num_entries; i++)
                if (strcmp(out[i].name, user) == 0 && out[i].address == jt) same = true;
            if (!same) {
                fprintf(stderr, "ERROR: %s: entry %s at $%X is not in Apple's file at that address: "
                        "the link map is of another library\n", path, user, jt);
                ok = false;
            }
            checked++;
        }
    }
    if (f) fclose(f);
    if (ok && checked != num_entries) {
        fprintf(stderr, "ERROR: %s lists %d entries, Apple's file has %d\n", path, checked, num_entries);
        ok = false;
    }
    int located = 0, unlocated = 0;
    if (ok) {
        qsort(mods, (size_t)nm, sizeof(*mods), map_module_order);
        /* Anchors: entry routines whose name the map has once in the segment. */
        for (int i = 0; i < nm; i++) {
            int same_name = 0;
            for (int k = 0; k < nm; k++)
                if (strcmp(mods[k].seg, mods[i].seg) == 0 && strcmp(mods[k].name, mods[i].name) == 0) same_name++;
            unsigned number = 0;
            for (int k = 0; k < nsegs; k++) if (strcmp(segs[k].name, mods[i].seg) == 0) number = segs[k].number;
            if (!number) continue;
            for (int e = 0; e < num_entries && same_name == 1; e++)
                if (strcmp(out[e].name, mods[i].name) == 0 && strcmp(out[e].seg, mods[i].seg) == 0 && routine[e]) {
                    mods[i].entry = e;
                    mods[i].anchor = true;
                    mods[i].delta = (long)routine[e] - (long)(number * 0x20000u + mods[i].at);
                }
        }
        for (int i = 0; ok && i < nm; i++) {
            if (mods[i].anchor) continue;
            unsigned number = 0;
            for (int k = 0; k < nsegs; k++) if (strcmp(segs[k].name, mods[i].seg) == 0) number = segs[k].number;
            if (!number) continue;
            int before = -1, after = -1;
            for (int k = i - 1; k >= 0 && strcmp(mods[k].seg, mods[i].seg) == 0 && before < 0; k--)
                if (mods[k].anchor) before = k;
            for (int k = i + 1; k < nm && strcmp(mods[k].seg, mods[i].seg) == 0 && after < 0; k++)
                if (mods[k].anchor) after = k;
            if ((before < 0 && after < 0) ||
                (before >= 0 && after >= 0 && mods[before].delta != mods[after].delta)) {
                unlocated++;
                continue;
            }
            if (n >= cap) {
                cap *= 2;
                link_extern_t *grown = realloc(out, (size_t)cap * sizeof(*out));
                if (!grown) { ok = false; break; }
                out = grown;
            }
            memset(&out[n], 0, sizeof(out[n]));
            snprintf(out[n].seg, 9, "%s", mods[i].seg);
            snprintf(out[n].name, 9, "%s", mods[i].name);
            out[n].address = (uint32_t)((long)(number * 0x20000u + mods[i].at) +
                                        mods[before >= 0 ? before : after].delta);
            n++;
            located++;
        }
    }
    free(mods);
    free(routine);
    if (!ok) { free(out); return NULL; }
    *entries_out = num_entries;
    *located_out = located;
    *unlocated_out = unlocated;
    *count = n;
    return out;
}
