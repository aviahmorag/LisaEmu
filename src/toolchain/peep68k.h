/*
 * LisaEm Toolchain — 68000 peephole optimizer for one procedure body
 *
 * The Pascal code generator computes everything through D0 with word
 * branches. This pass rewrites the finished machine code of one procedure:
 * short branches, tests and extensions that change nothing, operands taken
 * straight from memory. Every rewrite is justified by the instructions
 * themselves (register liveness over the body's control flow), never by
 * what the code generator meant.
 */

#ifndef PEEP68K_H
#define PEEP68K_H

#include <stdbool.h>
#include <stdint.h>

#define P68_GONE UINT32_MAX

typedef struct {
    uint32_t start, end;
} p68_range_t;

typedef struct {
    uint8_t *code;              /* the module's code; the body is rewritten in place */
    uint32_t start, end;        /* the body: [start, end) */
    /* Bytes inside the body that are not instructions (string constants). */
    const p68_range_t *data;
    int num_data;
    /* Offsets of 16-bit fields somebody else fills in later (relocations,
     * pending fixups): their instructions are moved but never changed. */
    const uint32_t *opaque;
    int num_opaque;
    /* Offsets inside the body that code outside it jumps to. */
    const uint32_t *entries;
    int num_entries;
    /* Rules to leave out, by bit (P68_RULE_*): for tests and bisection. */
    uint32_t disable;
    /* Result: map[o - start] is where old offset o is now, for
     * start <= o <= end, or P68_GONE for a byte that no longer exists.
     * The caller provides end - start + 1 entries. */
    uint32_t *map;
    char error[200];
} p68_job_t;

#define P68_RULE_RELAX      (1u << 0)   /* Bcc.W -> Bcc.S, branch to the next instruction */
#define P68_RULE_TST        (1u << 1)   /* TST after an instruction that set the same flags */
#define P68_RULE_EXT        (1u << 2)   /* EXT whose result nobody reads */
#define P68_RULE_DEAD       (1u << 3)   /* register load nobody reads */
#define P68_RULE_FORWARD    (1u << 4)   /* MOVE ea,Dn; MOVE Dn,ea2 */
#define P68_RULE_RMW        (1u << 5)   /* load, operate, store back */
#define P68_RULE_CMPMEM     (1u << 6)   /* compare memory with a constant */
#define P68_RULE_RETARGET   (1u << 7)   /* right operand computed straight into D1 */
#define P68_RULE_OPMEM      (1u << 8)   /* operate from memory instead of through D1 */
#define P68_RULE_ADDR       (1u << 9)   /* address arithmetic folded into the operand */
#define P68_RULE_PUSHPOP    (1u << 10)  /* save/restore around code that keeps the register */
#define P68_RULE_ALL        0xFFFFFFFFu

/* Optimize the body. Returns false with job->error set if the code could
 * not be understood (the body is then unchanged); otherwise *new_end is
 * the body's new end and job->map is filled in. */
bool p68_optimize(p68_job_t *job, uint32_t *new_end);

/* Length in bytes of the 68000 instruction at `code` (`avail` bytes are
 * readable), or 0 if it is not one this pass knows. */
int p68_insn_length(const uint8_t *code, uint32_t avail);

#endif /* PEEP68K_H */
