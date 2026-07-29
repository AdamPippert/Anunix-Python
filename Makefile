# GDPy — Gradient Descent Python interpreter
#
# Build system following Anunix conventions:
#   - clang as C compiler and assembler
#   - lld as linker (via clang)
#   - C11, K&R style, 8-wide tabs
#   - AT&T asm syntax for x86_64; standard ARM64 / RISC-V syntax elsewhere
#
# Usage:
#   make                     build for native architecture
#   make ARCH=x86_64         build x86_64 target
#   make ARCH=aarch64        build AArch64 target
#   make ARCH=riscv          build RISC-V 64-bit (RV64IMFD) target
#   make ARCH=heteris        cross-build for Heteris (RV64IM + AI tiles)
#   make clean               remove build artifacts
#   make test                run test suite
#
# For cross-compilation (riscv, heteris) you need a RISC-V clang target
# and supporting sysroot.  Set SYSROOT to point to one if needed.

# ---------- detect native architecture ----------------------------------- #

UNAME_ARCH := $(shell uname -m)
ifeq ($(UNAME_ARCH),arm64)
  UNAME_ARCH := aarch64
endif
ARCH ?= $(UNAME_ARCH)

# ---------- toolchain ---------------------------------------------------- #

CC   := clang
AS   := clang          # clang handles .S files natively
LD   := clang          # use clang as the linker driver (invokes lld)
AR   := llvm-ar

# ---------- common flags ------------------------------------------------- #

CFLAGS  := -std=c11 -Wall -Wextra -Wpedantic
CFLAGS  += -Iinclude
CFLAGS  += -O2 -g
CFLAGS  += -fno-strict-aliasing

ASFLAGS :=
LDFLAGS :=

# Math library for pow() used in gradient.c
LDLIBS  := -lm

# ---------- per-architecture flags --------------------------------------- #

ifeq ($(ARCH),x86_64)
  CFLAGS  += -march=x86-64 -DGDPY_ARCH_X86_64=1
  ifeq ($(shell uname),Darwin)
    CFLAGS  += -target x86_64-apple-macosx
    LDFLAGS += -target x86_64-apple-macosx
  else
    CFLAGS  += -target x86_64-linux-gnu
    LDFLAGS += -target x86_64-linux-gnu -fuse-ld=lld
  endif
  ARCH_SRCS := src/arch/x86_64/dispatch.S \
               src/arch/x86_64/ops.S

else ifeq ($(ARCH),aarch64)
  CFLAGS  += -march=armv8-a -DGDPY_ARCH_AARCH64=1
  ifeq ($(shell uname),Darwin)
    CFLAGS  += -target arm64-apple-macosx
    LDFLAGS += -target arm64-apple-macosx
  else
    CFLAGS  += -target aarch64-linux-gnu
    LDFLAGS += -target aarch64-linux-gnu -fuse-ld=lld
  endif
  ARCH_SRCS := src/arch/aarch64/dispatch.S \
               src/arch/aarch64/ops.S

else ifeq ($(ARCH),riscv)
  TARGET   := riscv64-unknown-elf
  CFLAGS   += -target $(TARGET) -march=rv64imfd -mabi=lp64d
  CFLAGS   += -DGDPY_ARCH_RISCV64=1
  ASFLAGS  += -target $(TARGET) -march=rv64imfd -mabi=lp64d
  LDFLAGS  += -target $(TARGET) -fuse-ld=lld
  ifdef SYSROOT
    CFLAGS  += --sysroot=$(SYSROOT)
    LDFLAGS += --sysroot=$(SYSROOT)
  endif
  ARCH_SRCS := src/arch/riscv/dispatch.S \
               src/arch/riscv/ops.S

else ifeq ($(ARCH),heteris)
  # Heteris = RV64IM + AI tiles.  AI tile instructions are encoded as
  # .word directives (custom-0 marker + instruction encoding).
  TARGET   := riscv64-unknown-elf
  CFLAGS   += -target $(TARGET) -march=rv64im -mabi=lp64
  CFLAGS   += -DGDPY_ARCH_RISCV64=1 -DGDPY_HETERIS=1
  ASFLAGS  += -target $(TARGET) -march=rv64im -mabi=lp64
  LDFLAGS  += -target $(TARGET) -fuse-ld=lld
  ifdef SYSROOT
    CFLAGS  += --sysroot=$(SYSROOT)
    LDFLAGS += --sysroot=$(SYSROOT)
  endif
  ARCH_SRCS := src/arch/heteris/dispatch.S \
               src/arch/heteris/ops.S

else
  $(error Unsupported ARCH=$(ARCH). Choose: x86_64 aarch64 riscv heteris)
endif

# ---------- sources ------------------------------------------------------- #

FRONTEND_SRCS := \
	src/frontend/lexer.c \
	src/frontend/parser.c \
	src/frontend/compiler.c

RUNTIME_SRCS := \
	src/runtime/object.c \
	src/runtime/bytecode.c \
	src/runtime/gradient.c \
	src/runtime/vm.c \
	src/runtime/builtins.c

MAIN_SRCS := src/main.c

ALL_SRCS  := $(FRONTEND_SRCS) $(RUNTIME_SRCS) $(MAIN_SRCS)
ALL_SRCS  += $(filter %.c, $(ARCH_SRCS))

# Assembly sources (assembled by clang with -x assembler-with-cpp)
ASM_SRCS  := $(filter %.S, $(ARCH_SRCS))

# ---------- object files ------------------------------------------------- #

BUILDDIR  := build/$(ARCH)

C_OBJS    := $(patsubst src/%.c, $(BUILDDIR)/%.o, $(ALL_SRCS))
ASM_OBJS  := $(patsubst src/%.S, $(BUILDDIR)/%.o, $(ASM_SRCS))
ALL_OBJS  := $(ASM_OBJS) $(C_OBJS)

# ---------- target binary ------------------------------------------------ #

BIN := $(BUILDDIR)/gdpy

# ---------- rules -------------------------------------------------------- #

.PHONY: all clean test dirs

all: dirs $(BIN)

dirs:
	@mkdir -p $(BUILDDIR)/frontend \
	          $(BUILDDIR)/runtime  \
	          $(BUILDDIR)/arch/x86_64 \
	          $(BUILDDIR)/arch/aarch64 \
	          $(BUILDDIR)/arch/riscv \
	          $(BUILDDIR)/arch/heteris

$(BIN): $(ALL_OBJS)
	$(LD) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILDDIR)/%.o: src/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILDDIR)/%.o: src/%.S
	$(CC) $(CFLAGS) $(ASFLAGS) -x assembler-with-cpp -c -o $@ $<

clean:
	rm -rf build/

test: all
	@echo "--- running GDPy test suite (ARCH=$(ARCH)) ---"
	@fail=0; \
	for f in tests/*.py; do \
		echo -n "  $$f ... "; \
		if $(BIN) $$f; then echo OK; else echo FAIL; fail=1; fi; \
	done; \
	exit $$fail

# ---------- dependency tracking ------------------------------------------ #
# Simple auto-deps via clang -MMD.  Requires make 3.81+.
DEPFLAGS  = -MMD -MP -MF $(BUILDDIR)/$(patsubst src/%.c,%.d,$<)
$(BUILDDIR)/%.o: src/%.c
	$(CC) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

-include $(patsubst src/%.c,$(BUILDDIR)/%.d,$(ALL_SRCS))

# ---------- help --------------------------------------------------------- #
.PHONY: help
help:
	@echo "GDPy build targets:"
	@echo "  make ARCH=x86_64    native / explicit x86_64"
	@echo "  make ARCH=aarch64   ARM64"
	@echo "  make ARCH=riscv     RISC-V 64-bit (cross)"
	@echo "  make ARCH=heteris   Heteris (RV64IM + AI tiles, cross)"
	@echo "  make clean          remove build/"
	@echo "  make test           run tests/"
