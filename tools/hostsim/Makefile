# hostsim - the 386 engine of the Tanmatsu PC-98 emulator as a headless, deterministic Linux program.
# See README.md. Plain make, no CMake, no ESP-IDF:
#
#   make -j              build $(O)/hostsim
#   make O=<dir>         build directory (objects never go into the source tree)
#   make NP2=<dir>       core to build: another copy of components/np2 (e.g. a backup, to compare two cores)
#   make OPT=-O1         optimisation level instead of the -O2 of NP2_CORE_FLAGS (debugging; -O0 does not
#                        link: SoftFloat relies on its inline functions being inlined)
#   make clean           remove the build products in $(O)
#
# The source lists (NP2_CORE_SRCS + NP2_CORE_386_SRCS), the include directories and NP2_CORE_FLAGS are read
# from $(NP2)/CMakeLists.txt, so the host build follows the device build.

HOSTSIM := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
NP2     ?= $(abspath $(HOSTSIM)/../../components/np2)
O       ?= /tmp/claude-1000/s/353265190846/scratchpad/hostsim/build

CC  ?= gcc
CXX ?= g++

NP2_CMAKE := $(NP2)/CMakeLists.txt
ifeq ($(wildcard $(NP2_CMAKE)),)
$(error $(NP2_CMAKE) not found: NP2 must point to a copy of components/np2)
endif

# "set(NAME" ... ")" blocks of the component's CMakeLists.txt, one item per line
cmake_list = $(shell awk -v name='$(1)' \
    '$$1 == "set(" name { on = 1; next } on && /^\)/ { exit } on && index($$1, sprintf("%c", 35)) != 1 { gsub(/"/, "", $$1); print $$1 }' \
    $(NP2_CMAKE))
# "set(NP2_CORE_FLAGS a b" / "    c d)": all words after the name, up to the closing parenthesis
NP2_CORE_FLAGS := $(shell awk \
    '/^set\(NP2_CORE_FLAGS/ { on = 1; sub(/^set\(NP2_CORE_FLAGS/, "") } on { done = /\)[ \t]*$$/; sub(/\)[ \t]*$$/, ""); printf "%s ", $$0; if (done) exit }' \
    $(NP2_CMAKE))

CORE_SRCS := $(call cmake_list,NP2_CORE_SRCS) $(call cmake_list,NP2_CORE_386_SRCS)
CORE_INCS := $(call cmake_list,NP2_CORE_INCLUDE_DIRS) np21w/i386c np21w/i386c/ia32 np21w/i386c/ia32/instructions include
ifeq ($(strip $(CORE_SRCS)),)
$(error no sources found in $(NP2_CMAKE))
endif
ifeq ($(strip $(NP2_CORE_FLAGS)),)
$(error NP2_CORE_FLAGS not found in $(NP2_CMAKE))
endif
ifneq ($(OPT),)
NP2_CORE_FLAGS := $(patsubst -O%,$(OPT),$(NP2_CORE_FLAGS))
endif

# Device port files that are plain C / POSIX and are used unchanged: the settings table (the machine
# configuration and its defaults) and the file layer.
PORT_SRCS := port/cfg.c port/dosio.c

# The harness itself (compiled like the core: it reads the core's state)
HOST_SRCS := hostsim.c host_port.c host_vfs.c hooks.c state.c idiomverify.c fastfuzz.c

# -m32: ILP32 like the RV32 target (same integer and pointer sizes).
# -funsigned-char: plain char is unsigned in the RISC-V ABI (riscv32-esp-elf-gcc defines __CHAR_UNSIGNED__)
# and signed on x86. Code that keeps a displacement or an imm8 in a plain char must behave here as it
# does on the device.
# -msse2 -mfpmath=sse: IEEE single/double arithmetic like the target, no x87 excess precision.
# -std=gnu23 -D_GNU_SOURCE: as the ESP-IDF build compiles the component.
# -D_FILE_OFFSET_BITS=64: stat() must not fail on file systems with 64-bit inode numbers (host only).
ARCH     := -m32 -funsigned-char -msse2 -mfpmath=sse
DEFS     := -DNP2_ENGINE_386 -DNP2_HOSTSIM -DNP2_PROF_INSTS -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
INCS     := -I$(HOSTSIM) -I$(HOSTSIM)/stubs $(addprefix -I$(NP2)/,$(CORE_INCS))
COMMON   := $(ARCH) $(DEFS) $(INCS) -include hostsim_pre.h -include compiler.h -include hostsim_hooks.h \
            -ffunction-sections -fdata-sections -fzero-init-padding-bits=all -g -MMD -MP
CFLAGS   := $(COMMON) -std=gnu23 $(NP2_CORE_FLAGS) $(EXTRA_CFLAGS)
CXXFLAGS := $(COMMON) -std=gnu++17 -fpermissive -fno-exceptions $(NP2_CORE_FLAGS) $(EXTRA_CFLAGS)
# the harness' own files: warnings on, normal execution character set
HOSTFLAGS := $(filter-out -w -fexec-charset=%,$(CFLAGS)) -Wall -Wextra -Wno-unused-parameter -Wno-comment \
             -Wno-sign-compare -Wno-missing-field-initializers
# malloc/realloc of the core return zeroed memory (determinism); fopen/stat/fstat serve the in-memory copy
# of the hard disk image (host_vfs.c); the port dispatcher is wrapped to log every port access (hooks.c);
# the exception entry of the CPU is wrapped for --idiom-verify (idiomverify.c)
comma    := ,
WRAPS    := malloc realloc fopen fopen64 stat stat64 fstat fstat64 \
            iocore_out8 iocore_out16 iocore_out32 iocore_inp8 iocore_inp16 iocore_inp32 \
            exception
LDFLAGS  := $(ARCH) -Wl,--gc-sections $(addprefix -Wl$(comma)--wrap=,$(WRAPS)) $(EXTRA_LDFLAGS)
LDLIBS   := -lm

CORE_OBJS := $(patsubst %,$(O)/core/%.o,$(CORE_SRCS) $(PORT_SRCS))
HOST_OBJS := $(patsubst %,$(O)/host/%.o,$(HOST_SRCS))
OBJS      := $(CORE_OBJS) $(HOST_OBJS)

.PHONY: all clean info
all: $(O)/hostsim

$(O)/hostsim: $(OBJS)
	@echo "LD   $@"
	@$(CXX) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(O)/core/%.c.o: $(NP2)/%.c
	@mkdir -p $(dir $@)
	@echo "CC   $*.c"
	@$(CC) $(CFLAGS) -c -o $@ $<

$(O)/core/%.cpp.o: $(NP2)/%.cpp
	@mkdir -p $(dir $@)
	@echo "CXX  $*.cpp"
	@$(CXX) $(CXXFLAGS) -c -o $@ $<

$(O)/host/%.c.o: $(HOSTSIM)/%.c
	@mkdir -p $(dir $@)
	@echo "CC   hostsim/$*.c"
	@$(CC) $(HOSTFLAGS) -c -o $@ $<

# rebuild everything when the flags, the core directory or the source lists change
$(OBJS): $(O)/.config
$(O)/.config: FORCE
	@mkdir -p $(O)
	@echo '$(NP2) | $(CC) $(CFLAGS) | $(CXX) $(CXXFLAGS) | $(LDFLAGS)' | cmp -s - $@ || \
	    echo '$(NP2) | $(CC) $(CFLAGS) | $(CXX) $(CXXFLAGS) | $(LDFLAGS)' > $@
FORCE:

info:
	@echo "NP2            = $(NP2)"
	@echo "O              = $(O)"
	@echo "NP2_CORE_FLAGS = $(NP2_CORE_FLAGS)"
	@echo "sources        = $(words $(CORE_SRCS)) core + $(words $(PORT_SRCS)) port + $(words $(HOST_SRCS)) host"

clean:
	rm -rf $(O)/core $(O)/host $(O)/hostsim $(O)/.config

-include $(OBJS:.o=.d)
