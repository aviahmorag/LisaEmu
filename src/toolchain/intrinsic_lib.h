#ifndef INTRINSIC_LIB_H
#define INTRINSIC_LIB_H

#include <stdint.h>
#include <stdbool.h>
#include "linker.h"

/* Generate a minimal INTRINSIC.LIB in Lisa OBJ format.
 * Returns a malloc'd buffer; caller frees. *out_size set to byte count. */
uint8_t *build_intrinsic_lib(uint32_t *out_size);

/* Generate a minimal program OBJ file (e.g. SYSTEM.SHELL).
 * Contains one private code segment with a halt loop.
 * Returns a malloc'd buffer; caller frees. *out_size set to byte count. */
uint8_t *build_program_obj(uint32_t *out_size);

/* ---- Intrinsic library files (Apple's object format) ---- */

/* One intrinsic unit of a library. `interface_text` is what
 * pascal_interface_text() returns for the unit's source (may be NULL for
 * a unit with no text). */
typedef struct {
    char name[9];           /* upper case, at most 8 characters */
    int number;             /* INTRINSIC.LIB unit number */
    int type;               /* 1 intrinsic, 2 intrinsic shared */
    uint32_t data_size;     /* bytes of unit-level variables */
    const uint8_t *interface_text;
    uint32_t interface_len;
} lib_unit_t;

/* Write an intrinsic library link (linker_t.intrinsic_lib) as the file
 * Apple's linker writes with +I: VersionCtrl, SegLocation, the unit
 * index, UnitTable, SegmentTable, one UnitBlock per unit, then per segment
 * a ModuleName ("IntrinSg" + name), its EntryPoint blocks, a CodeBlock
 * and an EndBlock. `file_number` is the library's number in INTRINSIC.LIB.
 * Returns a malloc'd buffer padded to 512-byte pages, or NULL after
 * printing why. */
uint8_t *intrinsic_library_build(const linker_t *lk, int file_number,
                                 const lib_unit_t *units, int num_units, uint32_t *out_size);

/* The interface part of a unit's source as a UnitBlock carries it: the
 * text after the `UNIT name;` header up to and including IMPLEMENTATION,
 * comments removed (compiler directives kept), lines trimmed, blank lines
 * dropped, each line ended by CR, NUL-padded to an even length. Returns a
 * malloc'd buffer, or NULL if the source has no UNIT header or no
 * IMPLEMENTATION. */
uint8_t *pascal_interface_text(const char *source, uint32_t *out_len);

#endif
