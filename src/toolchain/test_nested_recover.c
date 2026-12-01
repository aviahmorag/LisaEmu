/* Regression tests for nested `Recover` resolution (P117).
 *
 * Two compiler bugs left Apple's nested Recover procedures linked to the
 * $3F0 stub, so every Recover call silently did nothing:
 *   1. str_eq_nocase's 8-char significance let a parent named >= 8 chars
 *      ("Get_Resources") match its own mangled child ("Get_Resources.Recover"),
 *      so the parent's registration swallowed the child's global entry.
 *   2. A parameterless `procedure Recover;` body skipped sig registration
 *      when a sibling's Recover sig already existed, so its callers resolved
 *      to the sibling's body.
 */
#include "pascal_parser.h"
#include "pascal_codegen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static codegen_t *compile(const char *name, const char *src, parser_t *p) {
    parser_init(p, src, name);
    ast_node_t *ast = parser_parse(p);
    if (!ast || p->num_errors > 0) {
        printf("  FAIL: %s did not parse\n", name);
        failures++;
        return NULL;
    }
    codegen_t *cg = calloc(1, sizeof(codegen_t));
    codegen_init(cg);
    strncpy(cg->current_file, name, sizeof(cg->current_file) - 1);
    codegen_generate(cg, ast);
    CHECK(cg->num_errors == 0, "%s: %d codegen errors", name, cg->num_errors);
    return cg;
}

static const cg_symbol_t *find_global(const codegen_t *cg, const char *name) {
    for (int i = 0; i < cg->num_globals; i++)
        if (strcasecmp(cg->globals[i].name, name) == 0) return &cg->globals[i];
    return NULL;
}

static int count_relocs(const codegen_t *cg, const char *symbol) {
    int n = 0;
    for (int i = 0; i < cg->num_relocs; i++)
        if (strcasecmp(cg->relocs[i].symbol, symbol) == 0) n++;
    return n;
}

static void cleanup(codegen_t *cg, parser_t *p) {
    if (cg) { codegen_free(cg); free(cg); }
    parser_free(p);
}

/* Parent names >= 8 chars must keep both the parent and its mangled child. */
static void test_long_parent_keeps_child_entry(void) {
    printf("test_long_parent_keeps_child_entry\n");
    parser_t p;
    codegen_t *cg = compile("long_parent",
        "unit t; interface\n"
        "procedure Get_Resources(var errnum: integer);\n"
        "implementation\n"
        "procedure Get_Resources;\n"
        "  procedure Recover(error: integer);\n"
        "  begin errnum := error; exit(Get_Resources) end;\n"
        "begin Recover(5) end;\n"
        "end.\n", &p);
    if (!cg) { parser_free(&p); return; }
    const cg_symbol_t *parent = find_global(cg, "Get_Resources");
    const cg_symbol_t *child = find_global(cg, "Get_Resources.Recover");
    CHECK(parent != NULL, "parent entry missing");
    CHECK(child != NULL, "Get_Resources.Recover entry missing");
    if (parent && child)
        CHECK(parent->offset != child->offset, "parent and child share offset %d", parent->offset);
    CHECK(count_relocs(cg, "Get_Resources.Recover") == 1,
          "expected 1 call to Get_Resources.Recover, got %d",
          count_relocs(cg, "Get_Resources.Recover"));
    cleanup(cg, &p);
}

/* Short (< 8 char) parent names were already fine; keep them that way. */
static void test_short_parent_still_works(void) {
    printf("test_short_parent_still_works\n");
    parser_t p;
    codegen_t *cg = compile("short_parent",
        "unit t; interface\n"
        "procedure DS_OPEN(var errnum: integer);\n"
        "implementation\n"
        "procedure DS_OPEN;\n"
        "  procedure RECOVER(error: integer);\n"
        "  begin errnum := error end;\n"
        "begin RECOVER(1) end;\n"
        "end.\n", &p);
    if (!cg) { parser_free(&p); return; }
    CHECK(find_global(cg, "DS_OPEN") != NULL, "DS_OPEN entry missing");
    CHECK(find_global(cg, "DS_OPEN.RECOVER") != NULL, "DS_OPEN.RECOVER entry missing");
    CHECK(count_relocs(cg, "DS_OPEN.RECOVER") == 1, "DS_OPEN.RECOVER call not mangled");
    cleanup(cg, &p);
}

/* A parameterless Recover after a sibling's Recover(error) must be called
 * as its own mangled symbol, not the sibling's. */
static void test_parameterless_sibling_recover(void) {
    printf("test_parameterless_sibling_recover\n");
    parser_t p;
    codegen_t *cg = compile("param_sibling",
        "unit t; interface\n"
        "procedure Get_ProgInfo(var errnum: integer);\n"
        "procedure Make_SProcess(var errnum: integer);\n"
        "implementation\n"
        "procedure Get_ProgInfo;\n"
        "  procedure Recover(error: integer);\n"
        "  begin errnum := error; exit(Get_ProgInfo) end;\n"
        "begin Recover(6) end;\n"
        "procedure Make_SProcess;\n"
        "  procedure Recover;\n"
        "  begin errnum := 0 end;\n"
        "begin if errnum <> 0 then Recover end;\n"
        "end.\n", &p);
    if (!cg) { parser_free(&p); return; }
    CHECK(find_global(cg, "Get_ProgInfo.Recover") != NULL, "Get_ProgInfo.Recover entry missing");
    CHECK(find_global(cg, "Make_SProcess.Recover") != NULL, "Make_SProcess.Recover entry missing");
    CHECK(count_relocs(cg, "Get_ProgInfo.Recover") == 1,
          "expected 1 call to Get_ProgInfo.Recover, got %d (sibling's call leaked in?)",
          count_relocs(cg, "Get_ProgInfo.Recover"));
    CHECK(count_relocs(cg, "Make_SProcess.Recover") == 1,
          "expected 1 call to Make_SProcess.Recover, got %d",
          count_relocs(cg, "Make_SProcess.Recover"));
    cleanup(cg, &p);
}

int main(void) {
    test_long_parent_keeps_child_entry();
    test_short_parent_still_works();
    test_parameterless_sibling_recover();
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    printf("All nested-Recover tests passed\n");
    return 0;
}
