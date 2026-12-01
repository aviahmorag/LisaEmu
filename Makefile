# LisaEmu: the command-line emulator and toolchain (the macOS app is built with Xcode).
#
#   make          build/lisaemu
#   make disk     build/LisaOS.image, the Lisa OS disk built from source
#   make test     unit tests
#   make check    everything: tests, the disk, and both boots to the desktop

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
          $(SRCDIR)/main_sdl.c

TOOL_SOURCES = $(TOOLDIR)/asm68k.c \
               $(TOOLDIR)/pascal_lexer.c \
               $(TOOLDIR)/pascal_parser.c \
               $(TOOLDIR)/pascal_codegen.c \
               $(TOOLDIR)/peep68k.c \
               $(TOOLDIR)/linker.c \
               $(TOOLDIR)/bootrom.c \
               $(TOOLDIR)/toolchain_fileset.c \
               $(TOOLDIR)/compile_targets.c \
               $(TOOLDIR)/intrinsic_lib.c \
               $(TOOLDIR)/toolchain_bridge.c

OBJECTS = $(patsubst $(SRCDIR)/%.c,$(BUILDDIR)/%.o,$(SOURCES))
TOOL_OBJECTS = $(patsubst $(TOOLDIR)/%.c,$(BUILDDIR)/%.o,$(TOOL_SOURCES))

TARGET = $(BUILDDIR)/lisaemu

.PHONY: all clean test test-m68k-suite disk check audit audit-parser audit-codegen audit-asm

REFERENCE_IMAGE ?= prebuilt/los_compilation_base.image
LISA_SOURCE ?= Lisa_Source

all: $(TARGET)

$(TARGET): $(OBJECTS) $(TOOL_OBJECTS)
	$(CC) $(CFLAGS) -o $@ $^ $(SDL_LIBS)

$(BUILDDIR)/%.o: $(SRCDIR)/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -c -MMD -MP -o $@ $<

$(BUILDDIR)/%.o: $(TOOLDIR)/%.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -c -MMD -MP -o $@ $<

# Header dependencies (from -MMD), so editing a header recompiles what
# includes it; -MP keeps a deleted header from stalling the build.
-include $(OBJECTS:.o=.d) $(TOOL_OBJECTS:.o=.d)

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

clean:
	rm -rf $(BUILDDIR)

# The Lisa OS disk: Apple's reference disk with every file we build from
# source put in and LisaBug left out (docs/SUBSTITUTION.md). Any target that
# fails to build stops here. Programs are linked against Apple's libraries
# where ours do not exist yet; their entry tables come from the reference disk.
APPLE_LIBRARIES = $(BUILDDIR)/apple_libraries
# One folder per target, holding the file it builds and its link map.
SYSTEM_DIR = $(BUILDDIR)/system
DISK = $(BUILDDIR)/LisaOS.image

disk: $(TARGET)
	python3 scripts/build_disk.py libraries "$(REFERENCE_IMAGE)" $(APPLE_LIBRARIES)
	./$(TARGET) --build "$(LISA_SOURCE)" $(SYSTEM_DIR) $(APPLE_LIBRARIES) > $(BUILDDIR)/toolchain.out 2> $(BUILDDIR)/toolchain.log || \
		{ grep -E "^ERROR|error:" $(BUILDDIR)/toolchain.log | head -20; exit 1; }
	python3 scripts/build_disk.py image "$(REFERENCE_IMAGE)" $(SYSTEM_DIR) $(DISK)

# The whole regression: unit tests, the disk built from source, and both
# boots to the desktop (screen compared with the stored hash; our code
# checked to be what is in memory).
check: test disk
	python3 -m unittest discover -s scripts/tests
	python3 scripts/check_boot.py run ./$(TARGET) "$(REFERENCE_IMAGE)" $(DISK) $(SYSTEM_DIR) $(BUILDDIR)/check

# ======================================================================
# Toolchain Audit — run `make audit` to check all stages
# ======================================================================

AUDIT_SRC = $(TOOLDIR)/audit_toolchain.c \
            $(TOOLDIR)/pascal_parser.c \
            $(TOOLDIR)/pascal_lexer.c \
            $(TOOLDIR)/pascal_codegen.c \
            $(TOOLDIR)/peep68k.c \
            $(TOOLDIR)/asm68k.c \
            $(TOOLDIR)/toolchain_fileset.c

AUDIT = $(BUILDDIR)/audit_toolchain

$(AUDIT): $(AUDIT_SRC) | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(AUDIT_SRC)

# Full audit (parser, code generator, assembler over the whole source tree)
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

# Toolchain unit tests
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

$(TEST_M68K): $(SRCDIR)/test_m68k.c $(SRCDIR)/m68k.c $(SRCDIR)/m68k.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

TEST_TOOLCHAIN = $(BUILDDIR)/test_toolchain

$(TEST_TOOLCHAIN): $(TOOLDIR)/test_toolchain.c $(TOOLDIR)/pascal_lexer.c $(TOOLDIR)/pascal_parser.c $(TOOLDIR)/pascal_codegen.c $(TOOLDIR)/peep68k.c $(TOOLDIR)/asm68k.c $(TOOLDIR)/linker.c $(SRCDIR)/m68k.c | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $^

TEST_INTRINSIC = $(BUILDDIR)/test_intrinsic

$(TEST_INTRINSIC): $(TOOLDIR)/test_intrinsic.c $(TOOLDIR)/linker.c $(TOOLDIR)/intrinsic_lib.c $(TOOLDIR)/toolchain_fileset.c $(TOOLDIR)/linker.h $(TOOLDIR)/intrinsic_lib.h $(TOOLDIR)/toolchain_fileset.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

test: $(TEST_TOOLCHAIN) $(TEST_INTRINSIC) $(TEST_PROFILE) $(TEST_FLOPPY) $(TEST_MMU) $(TEST_M68K)
	@./$(TEST_TOOLCHAIN) 2>/dev/null
	@./$(TEST_INTRINSIC) 2>/dev/null
	@./$(TEST_PROFILE)
	@./$(TEST_FLOPPY)
	@./$(TEST_MMU)
	@./$(TEST_M68K)

# 68000 single-step suite; needs data from scripts/fetch_m68k_tests.sh.
M68K_SUITE_DIR ?= .claude-tmp/m68k-tests
TEST_M68K_SUITE = $(BUILDDIR)/test_m68k_suite

$(TEST_M68K_SUITE): $(SRCDIR)/test_m68k_suite.c $(SRCDIR)/m68k.c $(SRCDIR)/m68k.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

test-m68k-suite: $(TEST_M68K_SUITE)
	@ls $(M68K_SUITE_DIR)/*.json.gz >/dev/null 2>&1 || { \
		echo "test-m68k-suite: no test data in $(M68K_SUITE_DIR); run scripts/fetch_m68k_tests.sh" >&2; exit 1; }
	@./$(TEST_M68K_SUITE) $(M68K_SUITE_DIR) $(M68K_SUITE_ARGS)
