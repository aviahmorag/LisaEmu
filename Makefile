# LisaEm - Apple Lisa Emulator
# Standalone SDL2 build (for testing outside Xcode)

CC = cc
CFLAGS = -Wall -Wextra -O2 -arch arm64
SDL_CFLAGS = $(shell sdl2-config --cflags)
SDL_LIBS = $(shell sdl2-config --libs)

SRCDIR = src
TOOLDIR = src/toolchain
BUILDDIR = build

SOURCES = $(SRCDIR)/m68k.c \
          $(SRCDIR)/lisa_mmu.c \
          $(SRCDIR)/via6522.c \
          $(SRCDIR)/profile.c \
          $(SRCDIR)/floppy.c \
          $(SRCDIR)/lisa.c \
          $(SRCDIR)/lisa_bridge.c \
          $(SRCDIR)/boot_progress.c \
          $(SRCDIR)/main_sdl.c

TOOL_SOURCES = $(TOOLDIR)/asm68k.c \
               $(TOOLDIR)/pascal_lexer.c \
               $(TOOLDIR)/pascal_parser.c \
               $(TOOLDIR)/pascal_codegen.c \
               $(TOOLDIR)/linker.c \
               $(TOOLDIR)/diskimage.c \
               $(TOOLDIR)/bootrom.c \
               $(TOOLDIR)/toolchain_fileset.c \
               $(TOOLDIR)/compile_targets.c \
               $(TOOLDIR)/intrinsic_lib.c \
               $(TOOLDIR)/toolchain_bridge.c

OBJECTS = $(patsubst $(SRCDIR)/%.c,$(BUILDDIR)/%.o,$(SOURCES))
TOOL_OBJECTS = $(patsubst $(TOOLDIR)/%.c,$(BUILDDIR)/%.o,$(TOOL_SOURCES))

TARGET = $(BUILDDIR)/lisaemu

.PHONY: all clean test test-m68k-suite substituted-image

REFERENCE_IMAGE ?= prebuilt/los_compilation_base.image
LISA_SOURCE ?= Lisa_Source

all: $(TARGET)

$(TARGET): $(OBJECTS) $(TOOL_OBJECTS)
	$(CC) $(CFLAGS) -o $@ $^ $(SDL_LIBS)

$(BUILDDIR)/%.o: $(SRCDIR)/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -c -MMD -MP -o $@ $<

$(BUILDDIR)/%.o: $(TOOLDIR)/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -c -MMD -MP -o $@ $<

# Auto-generated header dependencies (from -MMD). Without these, `make`
# doesn't know that editing e.g. src/toolchain/diskimage.h should
# recompile every .c that includes it. -MP emits phony targets for
# headers so a renamed/deleted header doesn't stall the build.
-include $(OBJECTS:.o=.d) $(TOOL_OBJECTS:.o=.d)

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

clean:
	rm -rf $(BUILDDIR)

# Apple's reference disk with every file we build from source put in
# (docs/SUBSTITUTION.md). Builds all targets first; any failure stops here.
# Programs are linked against Apple's libraries where ours do not exist
# yet; their entry tables come from the reference disk.
APPLE_LIBRARIES = $(BUILDDIR)/apple_libraries

substituted-image: $(TARGET)
	mkdir -p $(APPLE_LIBRARIES)
	python3 scripts/lisafs.py extract "$(REFERENCE_IMAGE)" Sys1Lib.Obj $(APPLE_LIBRARIES)/Sys1Lib.Obj
	python3 scripts/lisaobj.py entries $(APPLE_LIBRARIES)/Sys1Lib.Obj $(APPLE_LIBRARIES)/SYS1LIB.entries
	LISAEMU_APPLE_LIBRARIES=$(APPLE_LIBRARIES) \
	./$(TARGET) --headless $(LISA_SOURCE) 1 > $(BUILDDIR)/toolchain.out 2> $(BUILDDIR)/toolchain.log || \
		{ grep -E "^ERROR|error:" $(BUILDDIR)/toolchain.log | head -20; exit 1; }
	python3 scripts/make_substituted_image.py "$(REFERENCE_IMAGE)" $(BUILDDIR)/LisaOS.lisa $(BUILDDIR)/substituted.image

# Build without SDL (library only, for testing compilation)
lib: $(OBJECTS) $(TOOL_OBJECTS)

# Run
run: $(TARGET)
	./$(TARGET)

# ======================================================================
# Toolchain Audit — run `make audit` to check all stages
# ======================================================================

AUDIT_SRC = $(TOOLDIR)/audit_toolchain.c \
            $(TOOLDIR)/pascal_parser.c \
            $(TOOLDIR)/pascal_lexer.c \
            $(TOOLDIR)/pascal_codegen.c \
            $(TOOLDIR)/asm68k.c \
            $(TOOLDIR)/linker.c \
            $(TOOLDIR)/toolchain_fileset.c

AUDIT = $(BUILDDIR)/audit_toolchain

$(AUDIT): $(AUDIT_SRC) | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(AUDIT_SRC)

# Full audit (all 4 stages)
audit: $(AUDIT)
	@echo "Running toolchain audit..."
	@./$(AUDIT) ./Lisa_Source 2>$(BUILDDIR)/audit_errors.txt
	@echo "Detailed errors in $(BUILDDIR)/audit_errors.txt"

# Individual stages
audit-parser: $(AUDIT)
	@./$(AUDIT) ./Lisa_Source parser 2>/dev/null

audit-codegen: $(AUDIT)
	@./$(AUDIT) ./Lisa_Source codegen 2>/dev/null

audit-asm: $(AUDIT)
	@./$(AUDIT) ./Lisa_Source asm 2>$(BUILDDIR)/audit_asm_errors.txt

audit-linker: $(AUDIT)
	@./$(AUDIT) ./Lisa_Source linker 2>$(BUILDDIR)/audit_linker_errors.txt

# Dump instruction at address from disk image
DUMP_ADDR = $(BUILDDIR)/dump_addr

$(DUMP_ADDR): $(TOOLDIR)/dump_addr.c | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $<

dump: $(DUMP_ADDR)
	@./$(DUMP_ADDR) $(BUILDDIR)/lisa_profile.image 3015C

# Toolchain unit tests
TEST_NESTED_RECOVER = $(BUILDDIR)/test_nested_recover

$(TEST_NESTED_RECOVER): $(TOOLDIR)/test_nested_recover.c $(TOOLDIR)/pascal_lexer.c $(TOOLDIR)/pascal_parser.c $(TOOLDIR)/pascal_codegen.c | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $^

TEST_PROFILE = $(BUILDDIR)/test_profile

$(TEST_PROFILE): $(SRCDIR)/test_profile.c $(SRCDIR)/profile.c $(SRCDIR)/via6522.c $(SRCDIR)/profile.h $(SRCDIR)/via6522.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

TEST_FLOPPY = $(BUILDDIR)/test_floppy

$(TEST_FLOPPY): $(SRCDIR)/test_floppy.c $(SRCDIR)/floppy.c $(SRCDIR)/floppy.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

TEST_MMU = $(BUILDDIR)/test_mmu

$(TEST_MMU): $(SRCDIR)/test_mmu.c $(SRCDIR)/lisa_mmu.c $(SRCDIR)/lisa_mmu.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

TEST_M68K = $(BUILDDIR)/test_m68k

$(TEST_M68K): $(SRCDIR)/test_m68k.c $(SRCDIR)/m68k.c $(SRCDIR)/boot_progress.c $(SRCDIR)/m68k.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -Wno-unused-but-set-variable -o $@ $(filter %.c,$^)

TEST_APPLE_ABI = $(BUILDDIR)/test_apple_abi

$(TEST_APPLE_ABI): $(TOOLDIR)/test_apple_abi.c $(TOOLDIR)/pascal_lexer.c $(TOOLDIR)/pascal_parser.c $(TOOLDIR)/pascal_codegen.c $(TOOLDIR)/asm68k.c $(TOOLDIR)/linker.c $(SRCDIR)/m68k.c $(SRCDIR)/boot_progress.c | $(BUILDDIR)
	$(CC) $(CFLAGS) -Wno-unused-but-set-variable -o $@ $^

TEST_INTRINSIC = $(BUILDDIR)/test_intrinsic

$(TEST_INTRINSIC): $(TOOLDIR)/test_intrinsic.c $(TOOLDIR)/linker.c $(TOOLDIR)/intrinsic_lib.c $(TOOLDIR)/toolchain_fileset.c $(TOOLDIR)/linker.h $(TOOLDIR)/intrinsic_lib.h $(TOOLDIR)/toolchain_fileset.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

test: $(TEST_NESTED_RECOVER) $(TEST_APPLE_ABI) $(TEST_INTRINSIC) $(TEST_PROFILE) $(TEST_FLOPPY) $(TEST_MMU) $(TEST_M68K)
	@./$(TEST_NESTED_RECOVER)
	@./$(TEST_APPLE_ABI) 2>/dev/null
	@./$(TEST_INTRINSIC) 2>/dev/null
	@./$(TEST_PROFILE)
	@./$(TEST_FLOPPY)
	@./$(TEST_MMU)
	@./$(TEST_M68K)

# 68000 single-step suite; needs data from scripts/fetch_m68k_tests.sh.
M68K_SUITE_DIR ?= .claude-tmp/m68k-tests
TEST_M68K_SUITE = $(BUILDDIR)/test_m68k_suite

$(TEST_M68K_SUITE): $(SRCDIR)/test_m68k_suite.c $(SRCDIR)/m68k.c $(SRCDIR)/boot_progress.c $(SRCDIR)/m68k.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -Wno-unused-but-set-variable -o $@ $(filter %.c,$^)

test-m68k-suite: $(TEST_M68K_SUITE)
	@ls $(M68K_SUITE_DIR)/*.json.gz >/dev/null 2>&1 || { \
		echo "test-m68k-suite: no test data in $(M68K_SUITE_DIR); run scripts/fetch_m68k_tests.sh" >&2; exit 1; }
	@./$(TEST_M68K_SUITE) $(M68K_SUITE_DIR) $(M68K_SUITE_ARGS)
