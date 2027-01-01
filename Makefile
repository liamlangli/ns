# FLAGS
MAKEFLAGS += --no-print-directory
ifeq ($(findstring -j,$(MAKEFLAGS))$(findstring --jobserver,$(MAKEFLAGS)),)
MAKEFLAGS += -j
endif
.DEFAULT_GOAL := all

# PLATFORNM
OS := $(shell uname -s 2>/dev/null || echo Windows)
NS_PLATFORM_DEF =
NS_SUFFIX =
NS_DYLIB_SUFFIX =
NS_LIB_SUFFIX = 
NS_OS = 
NS_LIB = bin/libns.a
NS_INC = -Iinclude -Iinclude/asm -Iinclude/os

NS_DARWIN = darwin
NS_LINUX = linux
NS_WIN = windows

NS_CC = clang
NS_LD = clang -fuse-ld=lld
NS_AR = ar
NS_MKDIR = mkdir -p
NS_RMDIR = rm -rf
NS_CP = cp -r
NS_HOME = $(HOME)
NS_INSTALL_ROOT = $(NS_HOME)/.ns
NS_INSTALL_DISPLAY = ~/.ns

ifeq ($(OS), Linux)
	NS_DYLIB_SUFFIX = .so
	NS_LIB_SUFFIX = .a
	NS_PLATFORM_DEF = -DNS_LINUX
	NS_OS =	$(NS_LINUX)
	NS_CC = gcc
	NS_LD = gcc
else ifeq ($(OS), Darwin)
	NS_DYLIB_SUFFIX = .dylib
	NS_LIB_SUFFIX = .a
	NS_PLATFORM_DEF = -DNS_DARWIN
	NS_OS = $(NS_DARWIN)
	NS_LD = clang
else
	NS_DYLIB_SUFFIX = .dll
	NS_LIB_SUFFIX = .a
	NS_SUFFIX = .exe
	NS_PLATFORM_DEF = -DNS_WIN
	NS_OS = $(NS_WIN)
	ifneq ($(USERPROFILE),)
	NS_HOME := $(shell cygpath -u "$$USERPROFILE" 2>/dev/null || printf '%s' "$$USERPROFILE" | tr '\\' '/')
	endif
endif
# Windows compiles against the MSYS2/llvm-mingw headers. A Linux cross
# builder that also has glibc headers would otherwise pick those up first.
ifneq ($(NS_OS), $(NS_WIN))
NS_INC := -I/usr/include $(NS_INC)
endif
NS_INC += $(NS_PLATFORM_DEF)
NS_HEADERS = $(wildcard include/*.h include/asm/*.h include/os/*.h)

ifeq ($(NS_OS), $(NS_DARWIN))
	NS_APP_INSTALL_DIR ?= /Applications
else
	NS_APP_INSTALL_DIR ?=
endif

# OPTIONS
NS_DEBUG ?= 1
NS_WERROR ?= 1

# OUTPUT
# A normal build prints linked artifacts and streams compiler diagnostics.
# `make V=1` (or VERBOSE=1) echoes every raw command instead.
V ?= 0
ifneq ($(filter 1,$(V) $(VERBOSE)),)
Q =
ns_step =
else
Q = @
ns_step = $(if $(filter show,$(3)),printf '%-7s %s\n' '$(1)' '$(2)' &&)
endif
ns_say = @printf '%-7s %s\n' '$(1)' '$(2)'

# Extra include path for the Metal backend's external mapper headers
# (foundation/*, gpu/*, metal.h). Override on Apple if they live elsewhere.
NS_GPU_INC ?=

NS_WERROR_CFLAGS =
ifeq ($(NS_WERROR), 1)
	NS_WERROR_CFLAGS += -Werror
endif

NS_WARN_CFLAGS = -Wall -Wextra -Wunused-result $(NS_WERROR_CFLAGS)

ifeq ($(NS_OS), $(NS_WIN))
# MSYS2 translates /ucrt64 for the native linker, wherever MSYS2 is installed;
# the release cross build unpacks its packages at /ucrt64 for the same path.
NS_LDFLAGS = -L/ucrt64/lib -lm -lreadline -lffi -ldl -lws2_32 -lbcrypt
NS_GPU_LDFLAGS = -ld3d12 -ldxgi -ldxguid -ld3dcompiler
else ifeq ($(NS_OS), $(NS_DARWIN))
NS_LDFLAGS = -L/usr/lib -lm -lreadline -lffi -ldl
NS_COCOA_LDFLAGS = -framework Cocoa
NS_METAL_LDFLAGS = -framework Metal -framework MetalKit -framework QuartzCore
else
# -rdynamic exports bin/ns symbols to FFI-loaded modules (bin/*.so reference
# runtime helpers like _ns_malloc; macOS resolves these against the host
# executable automatically, Linux only with an exported dynamic symbol table).
# -pthread: the task runtime (src/ns_task.c) runs tasks on worker threads.
NS_LDFLAGS = -L/usr/lib -lm -lreadline -lffi -ldl -rdynamic -pthread
# Headers and linker stubs from `make deps` (no sudo) or a conda env. System
# /usr packages still win when libreadline-dev and libffi-dev
# are installed.
NS_LINUX_DEPS ?= $(HOME)/.local/ns-deps
NS_LINUX_MULTIARCH := $(shell gcc -print-multiarch 2>/dev/null)
ifeq ($(wildcard /usr/include/readline/readline.h),)
ifneq ($(wildcard $(NS_LINUX_DEPS)/usr/include/readline/readline.h),)
	NS_INC += -I$(NS_LINUX_DEPS)/usr/include
ifneq ($(NS_LINUX_MULTIARCH),)
	NS_INC += -I$(NS_LINUX_DEPS)/usr/include/$(NS_LINUX_MULTIARCH)
	NS_LDFLAGS := -L$(NS_LINUX_DEPS)/usr/lib/$(NS_LINUX_MULTIARCH) $(NS_LDFLAGS)
endif
else ifneq ($(CONDA_PREFIX),)
ifneq ($(wildcard $(CONDA_PREFIX)/include/readline/readline.h),)
	NS_INC += -I$(CONDA_PREFIX)/include
	NS_LDFLAGS := -L$(CONDA_PREFIX)/lib -Wl,-rpath,$(CONDA_PREFIX)/lib $(NS_LDFLAGS)
endif
endif
endif
endif

NS_DEBUG_CFLAGS = -g -Og $(NS_WARN_CFLAGS) -DNS_DEBUG
NS_RELEASE_CFLAGS = -Os $(NS_WARN_CFLAGS)

ifeq ($(NS_DEBUG), 1)
	NS_CFLAGS = $(NS_DEBUG_CFLAGS)
else
	NS_CFLAGS = $(NS_RELEASE_CFLAGS)
ifeq ($(NS_OS), $(NS_DARWIN))
	NS_LDFLAGS += -Wl,-x
else ifeq ($(NS_OS), $(NS_LINUX))
	NS_LDFLAGS += -Wl,-s
endif
endif
# The GPU backend is forced per platform in lib/include/gpu.h (Metal on Apple,
# DX12 on Windows); the Metal source needs its external mapper headers on the
# include path.
NS_CFLAGS += $(NS_GPU_INC)

NS_BINDIR = bin
TARGET = $(NS_BINDIR)/ns
NS_RUN = "$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu
NS_HOST = $(TARGET)$(NS_SUFFIX) $(NS_BINDIR)/os$(NS_DYLIB_SUFFIX)
NS_AGENTS_HEADER = $(NS_BINDIR)/ns_agents_md.h
NS_VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null)
NS_VERSION_HEADER = $(NS_BINDIR)/ns_version.h
ifeq ($(filter clean,$(MAKECMDGOALS)),)
_NS_VER_SYNC := $(shell mkdir -p $(NS_BINDIR) && printf '\043define NS_VERSION_STRING "%s"\n' "$(NS_VERSION)" > $(NS_VERSION_HEADER).tmp && if cmp -s $(NS_VERSION_HEADER).tmp $(NS_VERSION_HEADER) 2>/dev/null; then rm -f $(NS_VERSION_HEADER).tmp; else mv -f $(NS_VERSION_HEADER).tmp $(NS_VERSION_HEADER); fi)
endif
NS_NATIVE_RT_OBJ = $(NS_BINDIR)/ns_native_rt.o
ifeq ($(NS_OS), $(NS_DARWIN))
NS_DEV_STRTAB_OBJ = $(NS_BINDIR)/ns_dev_strtab.o
endif
NS_INC += -I$(NS_BINDIR)

NS_LIB_SRCS = src/ns_fmt.c \
	src/ns_type.c \
	src/ns_profile.c \
	src/ns_os.c \
	src/ns_token.c \
	src/ns_ast.c \
	src/ns_ast_stmt.c \
	src/ns_ast_expr.c \
	src/ns_ast_print.c \
	src/ns_ssa.c \
	src/ns_native_rt.c \
	src/ns_cpu.c \
	src/ns_cpu_gen.c \
	src/ns_aarch.c \
	src/ns_macho.c \
	src/ns_wasm.c \
	src/ns_amd64.c \
	src/ns_elf.c \
	src/ns_pe.c \
	src/ns_pe_link.c \
	src/ns_coff.c \
	src/ns_win_ffi.c \
	src/ns_vm_parse.c \
	src/ns_vm_eval.c \
	src/ns_task.c \
	src/ns_vm_lib.c \
	src/ns_vm_print.c \
	src/ns_shader.c \
	src/ns_wgsl.c \
	src/ns_lint.c \
	src/ns_project.c \
	src/ns_build_cache.c \
	src/ns_project_xcode.c \
	src/ns_project_vs.c \
	src/ns_repl.c \
	src/ns_def.c \
	src/ns_asm.c

# Language-only runtime copied into generated Apple IDE projects. Keep native
# UI, terminal, view, GPU, network/HTTP modules, the REPL, and object emitters
# out of this list.
NS_EMBED_RUNTIME_SRCS = src/ns_fmt.c \
	src/ns_type.c \
	src/ns_profile.c \
	src/ns_os.c \
	src/ns_token.c \
	src/ns_ast.c \
	src/ns_ast_stmt.c \
	src/ns_ast_expr.c \
	src/ns_ast_print.c \
	src/ns_vm_parse.c \
	src/ns_vm_eval.c \
	src/ns_task.c \
	src/ns_vm_lib.c \
	src/ns_embedded_ffi.c \
	src/ns_vm_print.c \
	src/ns_shader.c \
	src/ns_wgsl.c \
	src/ns_native_rt.c \
	src/ns_cpu.c \
	src/ns_ssa.c \
	src/ns_cpu_gen.c

# The generator is Nanoscript (tools/gen_embedded_ffi.ns); the embedded
# module and native-source lists live in its main(). It needs the interpreter
# plus the os feature dylib it reads and writes files through.
.PHONY: regen-embedded-ffi
regen-embedded-ffi: $(TARGET)$(NS_SUFFIX) $(NS_BINDIR)/os$(NS_DYLIB_SUFFIX)
	$(TARGET)$(NS_SUFFIX) run tools/gen_embedded_ffi.ns

# Fail when src/ns_embedded_ffi.c is stale against lib/*.ns or the native
# sources: regenerate it, compare with the checked-in file, then restore it.
.PHONY: check-embedded-ffi
check-embedded-ffi: $(TARGET)$(NS_SUFFIX) $(NS_BINDIR)/os$(NS_DYLIB_SUFFIX)
	$(Q)cp src/ns_embedded_ffi.c $(NS_BINDIR)/ns_embedded_ffi.c.checked
	$(Q)$(TARGET)$(NS_SUFFIX) run tools/gen_embedded_ffi.ns > /dev/null
	$(Q)if cmp -s $(NS_BINDIR)/ns_embedded_ffi.c.checked src/ns_embedded_ffi.c; then \
		rm -f $(NS_BINDIR)/ns_embedded_ffi.c.checked; \
	else \
		diff -u $(NS_BINDIR)/ns_embedded_ffi.c.checked src/ns_embedded_ffi.c | head -40; \
		mv -f $(NS_BINDIR)/ns_embedded_ffi.c.checked src/ns_embedded_ffi.c; \
		echo "src/ns_embedded_ffi.c is stale: run make regen-embedded-ffi"; exit 1; \
	fi

# iOS subset: exclude the REPL (readline is unavailable). NS_XCLIB keeps the
# VM's libffi/dlopen path out and selects its generated, statically bound FFI
# table instead; the native runtime is included for AOT archives.
NS_IOS_LIB_SRCS = src/ns_fmt.c \
	src/ns_type.c \
	src/ns_profile.c \
	src/ns_os.c \
	src/ns_token.c \
	src/ns_ast.c \
	src/ns_ast_stmt.c \
	src/ns_ast_expr.c \
	src/ns_ast_print.c \
	src/ns_ssa.c \
	src/ns_cpu.c \
	src/ns_cpu_gen.c \
	src/ns_aarch.c \
	src/ns_macho.c \
	src/ns_vm_parse.c \
	src/ns_vm_eval.c \
	src/ns_task.c \
	src/ns_vm_lib.c \
	src/ns_embedded_ffi.c \
	src/ns_vm_print.c \
	src/ns_shader.c \
	src/ns_wgsl.c \
	src/ns_native_rt.c \
	src/ns_def.c \
	src/ns_asm.c

NS_LIB_OBJS = $(NS_LIB_SRCS:%.c=$(NS_BINDIR)/%.o)

# The copy linked into the ns host tool uses src/ns_os.c for file helpers.
# Keep the standalone runtime fallbacks enabled only in bin/ns_native_rt.o,
# which is shipped for executables produced by `ns build`.
$(NS_BINDIR)/src/ns_native_rt.o: NS_CFLAGS += -DNS_HOST_TOOL

NS_TEST_SRCS = test/ns_coff_test.c test/ns_pe_link_test.c test/ns_debug_test.c test/ns_json_test.c test/ns_expr_test.c test/ns_compile_test.c test/ns_shader_test.c test/ns_wgsl_test.c test/ns_ssa_test.c test/ns_cpu_test.c test/ns_ast_cache_test.c test/ns_token_test.c test/ns_buffer_test.c test/ns_os_test.c test/ns_project_test.c test/ns_build_cache_test.c test/ns_lint_test.c test/ns_profile_test.c
NS_TEST_TARGETS = $(NS_TEST_SRCS:test/%.c=$(NS_BINDIR)/%)

NS_ENTRY = src/ns.c 
NS_ENTRY_OBJ = $(NS_BINDIR)/src/ns.o


NS_DIRS = bin bin/src bin/lib

# `make install` builds every app through install-apps; leave the duplicate
# pass out of `all` when install is on the command line.
NS_ALL_APPS = apps
ifneq ($(filter install,$(MAKECMDGOALS)),)
NS_ALL_APPS =
endif

ifeq ($(NS_OS), $(NS_DARWIN))
all: $(NS_DIRS) $(TARGET)$(NS_SUFFIX) $(NS_LIB) std nsc $(NS_ALL_APPS)

# Embedded libgit2/libssh2 checks: builds the pinned dependencies into
# bin/git-deps (slow on first run) and starts a throwaway loopback sshd, so it
# stays out of `make test`.
.PHONY: test-embedded
test-embedded: $(NS_HOST)
	$(NS_RUN) scripts/test_embedded_git.ns
else ifeq ($(NS_OS), $(NS_LINUX))
all: $(NS_DIRS) $(TARGET)$(NS_SUFFIX) $(NS_LIB) std nsc
else
all: $(NS_DIRS) $(TARGET)$(NS_SUFFIX) $(NS_LIB) std
endif

all:
	$(call ns_say,DONE,$(TARGET)$(NS_SUFFIX) and feature modules ready)

.PHONY: nsc install-nsc check-nsc-functions
# Self-hosted GPU-accelerated Nanoscript compiler (shipped in ns-core).
nsc: $(TARGET)$(NS_SUFFIX) std $(NS_BINDIR)/ns_launcher
	$(Q)$(CURDIR)/$(TARGET)$(NS_SUFFIX) build nsc
	$(Q)cp nsc/.bin/nsc $(NS_BINDIR)/.nsc.new
	$(Q)mv -f $(NS_BINDIR)/.nsc.new $(NS_BINDIR)/.nsc
	$(Q)cp $(NS_BINDIR)/ns_launcher $(NS_BINDIR)/nsc.new
	$(Q)chmod 0755 $(NS_BINDIR)/nsc.new
	$(Q)mv -f $(NS_BINDIR)/nsc.new $(NS_BINDIR)/nsc

check-nsc-functions: nsc $(NS_BINDIR)/os$(NS_DYLIB_SUFFIX)
	$(Q)"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu scripts/nsc_function_stats.ns --cpu --check nscode/ns_vision:ns_vision nscode/ns_vision:wasm nscode/ns_lens

install-nsc: nsc
	$(Q)$(NS_MKDIR) "$(NS_INSTALL_ROOT)"/bin
	$(Q)cp $(NS_BINDIR)/.nsc "$(NS_INSTALL_ROOT)"/bin/.nsc.new
	$(Q)mv -f "$(NS_INSTALL_ROOT)"/bin/.nsc.new "$(NS_INSTALL_ROOT)"/bin/.nsc
	$(Q)cp $(NS_BINDIR)/ns_launcher "$(NS_INSTALL_ROOT)"/bin/nsc.new
	$(Q)chmod 0755 "$(NS_INSTALL_ROOT)"/bin/nsc.new
	$(Q)mv -f "$(NS_INSTALL_ROOT)"/bin/nsc.new "$(NS_INSTALL_ROOT)"/bin/nsc

.PHONY: apps install-apps
# To leave a project under active development untouched, set NS_SKIP_APPS
# to its directory name or a quoted space-separated list of names.
# Build native nscode apps beside bin/ns. Web-only projects ship separately.
# `make install` installs the apps so `ns <word>` (`ns lens`, `ns cook`)
# finds it as ns_<word> or <word> (scripts/nscode_apps.ns).
apps: $(TARGET)$(NS_SUFFIX) std $(NS_BINDIR)/ns_launcher
	$(Q)$(NS_RUN) scripts/nscode_apps.ns build $(CURDIR)/$(TARGET)$(NS_SUFFIX) $(CURDIR)/$(NS_BINDIR)

# `ns build` has no Windows executable output and `ns <word>` no Windows lookup
# yet, so a Windows install has no app to install.
install-apps: $(TARGET)$(NS_SUFFIX) std $(NS_BINDIR)/ns_launcher
ifneq ($(NS_OS), $(NS_WIN))
	$(Q)$(NS_RUN) scripts/nscode_apps.ns install "$(CURDIR)/$(TARGET)$(NS_SUFFIX)" "$(NS_INSTALL_ROOT)" "$(NS_APP_INSTALL_DIR)"
endif

$(NS_DIRS):
	$(Q)$(NS_MKDIR) $(NS_DIRS)

$(NS_AGENTS_HEADER): AGENTS.md | $(NS_DIRS)
	$(Q){ \
		printf '%s\n' 'static const char ns_scaffold_agents_markdown[] ='; \
		sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$$/\\n"/' $<; \
		printf '%s\n' ';'; \
	} > $@

$(NS_ENTRY_OBJ): $(NS_ENTRY) $(NS_HEADERS) $(NS_AGENTS_HEADER) $(NS_VERSION_HEADER) | $(NS_DIRS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c $< -o $@ $(NS_INC) $(NS_CFLAGS)

$(TARGET)$(NS_SUFFIX): $(NS_LIB_OBJS) $(NS_ENTRY_OBJ) $(NS_NATIVE_RT_OBJ) | $(NS_BINDIR) $(NS_DEV_STRTAB_OBJ)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_LD) $(NS_LIB_OBJS) $(NS_ENTRY_OBJ) -o $@ $(NS_LDFLAGS)
ifneq ($(NS_SUFFIX),)
.PHONY: $(TARGET)
$(TARGET): $(TARGET)$(NS_SUFFIX)
endif

ifeq ($(NS_OS), $(NS_DARWIN))
$(NS_DEV_STRTAB_OBJ): src/ns_dev_strtab.c | $(NS_BINDIR)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c $< -o $@ $(NS_INC) $(NS_RELEASE_CFLAGS)
endif

$(NS_NATIVE_RT_OBJ): src/ns_native_rt.c include/ns_native_rt.h include/ns_fp4.h include/ns_file.h | $(NS_BINDIR)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c $< -o $@ $(NS_INC) $(NS_RELEASE_CFLAGS)

$(NS_LIB_OBJS): $(NS_BINDIR)/%.o : %.c $(NS_HEADERS) | $(NS_DIRS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c $< -o $@ $(NS_INC) $(NS_CFLAGS)

run: all
	$(TARGET)$(NS_SUFFIX)

# Apart from the SDK shader outputs, builds live in bin/. Preserve bin/ns_lens as a running ns_lens keeps
# rewriting the state of the project it has open there (panel layout, ignore
# rules, outline, caches). Leave that directory alone - removing it would drop
# the user's settings and race the running program, so a plain `rm -rf bin`
# fails with "Directory not empty" - and delete everything else.
.PHONY: clean
clean:
	$(Q)$(NS_RMDIR) $(NS_SDK_SHADER_HEADER) $(NS_SDK_SHADER_JS)
	$(Q)find $(NS_BINDIR) -mindepth 1 -maxdepth 1 ! -name ns_lens -exec $(NS_RMDIR) {} + 2>/dev/null || true
	$(Q)rmdir $(NS_BINDIR) 2>/dev/null || true
	$(call ns_say,CLEAN,$(NS_BINDIR))

# utility
count:
	cloc src include sample

# pack source files
pack:
	git ls-files -z | tar --null -T - -czvf bin/ns.tar.gz

$(NS_LIB): $(NS_LIB_OBJS)
	$(Q)$(call ns_step,AR,$@,hide) ar rcs $(NS_BINDIR)/libns$(NS_LIB_SUFFIX) $(NS_LIB_OBJS)

so: $(NS_LIB_OBJS)
	$(NS_CC) -shared $(NS_LIB_OBJS) -o $(NS_BINDIR)/ns$(NS_DYLIB_SUFFIX) $(NS_LDFLAGS)

# src/ns_json.c is a test-only helper: no shipped tool or runtime calls it, so
# it is linked into its own test rather than into libns and bin/ns.
NS_TEST_EXTRA_SRCS =
$(NS_BINDIR)/ns_json_test: NS_TEST_EXTRA_SRCS = src/ns_json.c
$(NS_BINDIR)/ns_json_test: src/ns_json.c

$(NS_TEST_TARGETS): $(NS_BINDIR)/%: test/%.c test/ns_test.h $(NS_HEADERS) $(NS_LIB)
# libns.a must precede $(NS_LDFLAGS): with ld's default --as-needed, shared
# libs listed before the archive that references them (ffi, readline) are
# dropped and the link fails with undefined references.
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_TEST_EXTRA_SRCS) $(NS_INC) $(NS_CFLAGS) -Itest -L$(NS_BINDIR) -lns $(NS_LDFLAGS)

# The Linux builder supplies a native, single-purpose XKB compiler launcher.
$(NS_BINDIR)/xkb: scripts/release/xkb_compile.ns lib/tooling.ns $(NS_HOST) | $(NS_DIRS)
	$(Q)NS_LINUX_SHARED_APP=1 "$(CURDIR)/$(TARGET)$(NS_SUFFIX)" build --exe "$<" -o "$@"

# Native packaging looks for the cooker next to ns even without a full apps build.
$(NS_BINDIR)/ns_launcher: scripts/ns_launcher.ns lib/tooling.ns $(NS_HOST) | $(NS_DIRS)
	$(Q)NS_LINUX_SHARED_APP=1 "$(CURDIR)/$(TARGET)$(NS_SUFFIX)" build --exe "$<" -o "$@.new"
	$(Q)mv -f "$@.new" "$@"

$(NS_BINDIR)/ns_os $(NS_BINDIR)/ns_cook: $(NS_BINDIR)/ns_launcher
	$(Q)cp "$<" "$@.new"
	$(Q)mv -f "$@.new" "$@"

.PHONY: check-no-node check-ns-scripts test
check-ns-scripts: $(NS_HOST)
	$(Q)$(NS_RUN) scripts/check_scripts.ns

check-no-node: $(TARGET)$(NS_SUFFIX) $(NS_BINDIR)/os$(NS_DYLIB_SUFFIX)
	$(Q)"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu scripts/check_no_node.ns

# `make test` may run without `make all`. Depend on `std` so every native
# module the .ns suites load (io, compress, os, gpu, ...) is built first.
test: check-no-node check-ns-scripts $(NS_TEST_TARGETS) $(TARGET)$(NS_SUFFIX) std $(NS_BINDIR)/ns_cook sample
	$(SAMPLE_EVAL)
	$(TARGET)$(NS_SUFFIX) lint sample/ns
	$(NS_BINDIR)/ns_coff_test
	$(NS_BINDIR)/ns_pe_link_test
	$(NS_BINDIR)/ns_debug_test
	$(NS_BINDIR)/ns_json_test
	$(NS_BINDIR)/ns_expr_test
	$(NS_BINDIR)/ns_compile_test
	$(NS_BINDIR)/ns_shader_test
	$(NS_BINDIR)/ns_wgsl_test
	$(NS_RUN) test/ns_workgroup_check_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_wgsl_derivative_check_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu test/ssa_wasm.ns "$(CURDIR)/$(NS_BINDIR)/ns_ssa_test"
	$(NS_BINDIR)/ns_cpu_test
	$(NS_BINDIR)/ns_ast_cache_test
	$(NS_RUN) test/ns_ast_cache_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_BINDIR)/ns_token_test
	$(NS_BINDIR)/ns_buffer_test
	$(NS_BINDIR)/ns_os_test
	$(NS_BINDIR)/ns_project_test
	$(NS_BINDIR)/ns_build_cache_test
ifeq ($(NS_OS), $(NS_DARWIN))
	$(NS_RUN) test/native_startup_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
endif
	$(NS_BINDIR)/ns_lint_test
	$(NS_BINDIR)/ns_profile_test
	$(NS_BINDIR)/ui_triangle_test
	$(NS_BINDIR)/ui_batch_perf_test
	$(NS_BINDIR)/gpu_cooked_test
	$(NS_BINDIR)/gpu_fx_test
	$(NS_BINDIR)/gpu_frame_write_test
	$(NS_METAL_PSO_TEST)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),NS_UI_ASSET_ROOT=$(CURDIR)/lib/assets $(NS_BINDIR)/ui_metal_test,)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_BINDIR)/desktop_metal_test,)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_BINDIR)/desktop_osx_window_test,)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_BINDIR)/view_osx_terminate_test,)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_BINDIR)/view_osx_scroll_test,)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_BINDIR)/view_osx_titlebar_test,)
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/view_key_repeat_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/view_pointer_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/gpu_fx_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/shader_float_buffer_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/shader_instance_id_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run --cpu test/shader_float_buffer_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) build --exe test/shader_float_buffer_test.ns -o $(NS_BINDIR)/shader_float_buffer_test
	$(NS_BINDIR)/shader_float_buffer_test
	$(NS_RUN) test/run_compute_parity.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	NS_COOK_TEST_NS="$(CURDIR)/$(TARGET)$(NS_SUFFIX)" NS_COOK_TEST_TOOL="$(CURDIR)/$(NS_BINDIR)/ns_cook" $(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/ns_cook_test.ns
	$(TARGET)$(NS_SUFFIX) test --cpu nscode/ns_lens/test/batch_native.ns
	$(NS_RUN) test/ns_project_cli_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_update_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_lint_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_run_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_debug_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_app_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_upgrade_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_build_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_bundle_safety_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_parity_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_fp4_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_scope_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_assert_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_profile_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nscode/ns_lens
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nscode/ns_font
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nscode/ns_cook
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) lint nscode/ns_vision
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nscode/ns_vision
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) lint nsc
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nsc
ifneq ($(NS_OS), $(NS_WIN))
	$(Q)$(MAKE) check-nsc-functions
	$(NS_RUN) test/nsc_cli_test.ns
	$(NS_RUN) test/ns_wasm_project_test.ns "$(CURDIR)/$(NS_BINDIR)/nsc"
	$(NS_RUN) test/nsc_samples_test.ns
	$(NS_RUN) test/nsc_projects_test.ns
	$(NS_RUN) test/nsc_hlsl_test.ns
	$(NS_RUN) test/ns_release_dedupe_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_release_cleanup_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
endif
	"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu test/project_shaders_test.ns
ifneq ($(NS_WEBGPU_CHROME),)
	"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu test/sdk_shaders_web_test.ns "$(NS_WEBGPU_CHROME)"
endif
	$(TARGET)$(NS_SUFFIX) test --cpu nscode/ns_cook/test/integration.ns
	$(NS_RUN) test/ns_check_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_install_test.ns
	"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu test/ns_wasm_codegen_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_wasm_project_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/ns_cross_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_RUN) test/apple_compile.ns io
	$(NS_RUN) test/apple_compile.ns view_hands
	"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu test/ns_wasm_runtime_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu test/ns_wasm_xr_test.ns
	"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu test/ns_wasm_ui_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	"$(CURDIR)/$(TARGET)$(NS_SUFFIX)" run --cpu test/ns_wasm_world_test.ns "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"

include lib/Makefile

.PHONY: check-mesh
check-mesh: $(TARGET)$(NS_SUFFIX) $(NS_NET_DYLIB) $(NS_HTTP_DYLIB) $(NS_OS_DYLIB) $(NS_COMPRESS_DYLIB)
	$(NS_RUN) test/mesh/run.ns

$(NS_BINDIR)/ns_project_test: | $(NS_SDK_SHADER_HEADER)
$(NS_BINDIR)/ns_os_test: lib/include/os_regex_win.h

# Inspect CPU-side UI geometry without creating a window or GPU device.
ifneq ($(NS_OS), $(NS_WIN))
NS_UI_TEST_LDFLAGS = -Wl,-rpath,$(CURDIR)/$(NS_BINDIR)
endif
lib/assets/cjk_sc.nsfont: lib/assets/cjk_sc.otf $(NS_HOST) $(NS_BINDIR)/compress$(NS_DYLIB_SUFFIX) $(NS_BINDIR)/gpu$(NS_DYLIB_SUFFIX)
	$(Q)$(call ns_step,FONT,$@,show) $(NS_RUN) nscode/ns_font -- -f nsfont -c zh_cn -s 42 -r 4 -o lib/assets/cjk_sc lib/assets/cjk_sc.otf

test: lib/assets/cjk_sc.nsfont
test: $(NS_BINDIR)/ui_triangle_test
$(NS_BINDIR)/ui_triangle_test: test/ui_triangle_test.c lib/src/ui.c $(NS_SDK_SHADER_HEADER) $(NS_HEADERS) $(NS_LIB) $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB) $(NS_LDFLAGS) $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/ui_batch_perf_test
$(NS_BINDIR)/ui_batch_perf_test: test/ui_batch_perf_test.c lib/src/ui.c $(NS_SDK_SHADER_HEADER) $(NS_HEADERS) $(NS_LIB) $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB) $(NS_LDFLAGS) $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/gpu_cooked_test
$(NS_BINDIR)/gpu_cooked_test: test/gpu_cooked_test.c lib/include/gpu.h lib/include/gpu_const.h $(NS_HEADERS) $(NS_LIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_LDFLAGS) $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/gpu_fx_test
$(NS_BINDIR)/gpu_fx_test: test/gpu_fx_test.c lib/include/gpu.h $(NS_HEADERS) $(NS_LIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_LDFLAGS) $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/gpu_frame_write_test
$(NS_BINDIR)/gpu_frame_write_test: test/gpu_frame_write_test.c lib/include/gpu.h $(NS_HEADERS) $(NS_LIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_LDFLAGS) $(NS_UI_TEST_LDFLAGS)

# The Metal backend's per-shader pipeline cache, driven on the default device.
# The test includes gpu.metal.m whole to reach its static cache.
ifeq ($(NS_OS), $(NS_DARWIN))
NS_METAL_PSO_TEST = $(NS_BINDIR)/gpu_metal_pso_test
test: $(NS_METAL_PSO_TEST)
$(NS_METAL_PSO_TEST): test/gpu_metal_pso_test.m $(NS_SDK_SHADER_HEADER) lib/src/gpu.metal.m lib/src/gpu.c lib/include/gpu.h $(NS_HEADERS) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< lib/src/gpu.c $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns -framework Foundation -framework Metal -framework MetalKit -framework QuartzCore -framework CoreVideo $(NS_LDFLAGS) -undefined dynamic_lookup $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/ui_metal_test
$(NS_BINDIR)/ui_metal_test: test/ui_metal_test.m lib/src/ui.c $(NS_SDK_SHADER_HEADER) lib/src/gpu.metal.m lib/src/gpu.c lib/include/gpu.h $(NS_HEADERS) $(NS_LIB) $(NS_IO_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< lib/src/gpu.c $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns $(NS_IO_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB) -framework Foundation -framework Metal -framework MetalKit -framework QuartzCore -framework CoreVideo $(NS_LDFLAGS) -undefined dynamic_lookup $(NS_UI_TEST_LDFLAGS)
endif

ifeq ($(NS_OS), $(NS_DARWIN))
test: $(NS_BINDIR)/desktop_metal_test
$(NS_BINDIR)/desktop_metal_test: test/desktop_metal_test.m lib/src/gpu.metal.m lib/src/gpu.c lib/include/gpu.h $(NS_HEADERS) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< lib/src/gpu.c $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns -framework Foundation -framework Metal -framework MetalKit -framework QuartzCore -framework CoreVideo $(NS_LDFLAGS) -undefined dynamic_lookup $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/desktop_osx_window_test
$(NS_BINDIR)/desktop_osx_window_test: test/desktop_osx_window_test.m lib/src/desktop.osx.m lib/include/desktop.h $(NS_HEADERS) $(NS_LIB_HEADERS) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -fobjc-arc -Wno-deprecated-declarations -o $@ $< $(NS_LIB_INC) $(NS_CFLAGS) -framework Cocoa -framework ScreenCaptureKit -framework ApplicationServices -framework Carbon -framework CoreMedia -framework CoreVideo -framework MetalKit -framework QuartzCore $(NS_LDFLAGS) -undefined dynamic_lookup $(NS_UI_TEST_LDFLAGS)

NS_VIEW_TEST_OBJS = $(filter-out $(NS_BINDIR)/lib/view.osx.o,$(NS_VIEW_OBJS))
test: $(NS_BINDIR)/view_osx_terminate_test
$(NS_BINDIR)/view_osx_terminate_test: test/view_osx_terminate_test.m lib/src/view.osx.m lib/include/view.h $(NS_HEADERS) $(NS_VIEW_TEST_OBJS) $(NS_GPU_DYLIB) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_VIEW_TEST_OBJS) $(NS_LIB_INC) $(NS_CFLAGS) $(NS_GPU_DYLIB) -L$(NS_BINDIR) -lns $(NS_VIEW_DYLIB_DEPS) $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/view_osx_scroll_test
$(NS_BINDIR)/view_osx_scroll_test: test/view_osx_scroll_test.m lib/src/view.osx.m lib/include/view.h $(NS_HEADERS) $(NS_VIEW_TEST_OBJS) $(NS_GPU_DYLIB) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_VIEW_TEST_OBJS) $(NS_LIB_INC) $(NS_CFLAGS) $(NS_GPU_DYLIB) -L$(NS_BINDIR) -lns $(NS_VIEW_DYLIB_DEPS) $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/view_osx_titlebar_test
$(NS_BINDIR)/view_osx_titlebar_test: test/view_osx_titlebar_test.m lib/src/view.osx.m lib/include/view.h $(NS_HEADERS) $(NS_VIEW_TEST_OBJS) $(NS_GPU_DYLIB) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_VIEW_TEST_OBJS) $(NS_LIB_INC) $(NS_CFLAGS) $(NS_GPU_DYLIB) -L$(NS_BINDIR) -lns $(NS_VIEW_DYLIB_DEPS) $(NS_UI_TEST_LDFLAGS)
endif

include sample/c/Makefile

.PHONY: deps cross-linux
NS_BOOTSTRAP ?= $(firstword $(wildcard $(NS_INSTALL_ROOT)/bin/ns) $(shell command -v ns 2>/dev/null))
deps:
ifeq ($(NS_OS), $(NS_LINUX))
ifneq ($(NS_BOOTSTRAP),)
	"$(NS_BOOTSTRAP)" run --cpu scripts/install_linux_deps.ns
else
	$(MAKE) $(NS_HOST)
	$(NS_RUN) scripts/install_linux_deps.ns
endif
else
	@echo "make deps is only needed on Linux/WSL."
endif

# Linux x86_64 feature modules for `ns build --target x86_64-linux-gnu`.
# On Linux this is a native build of the same modules `make std` produces.
# Elsewhere NS_LINUX_HOST names the machine whose gcc (and GNU ld) builds them.
cross-linux: $(NS_HOST) zlib sdk-shaders
ifeq ($(NS_OS), $(NS_LINUX))
	$(MAKE) std
else
	$(NS_RUN) scripts/build_linux_modules.ns
endif

# Build the macOS arm64, Linux x86_64 and Windows x86_64 releases from a clean
# export of this tree and upload them with the installers to liamlangli.com/ns
# (scripts/release.ns), then run `make install` locally (skipped for --dry-run
# and --installers). Runs on an arm64 Mac; Linux and Windows builds require
# Apple's `container` tool.
#   make publish                                   all three, uploaded and installed locally
#   make publish RELEASE_ARGS=--dry-run            package into bin/release only
#   make publish RELEASE_ARGS="linux-x86_64 --dry-run"  one platform, local only
#   make publish RELEASE_ARGS=--installers         only the installers and page
.PHONY: publish
publish: $(NS_HOST) $(NS_BINDIR)/compress$(NS_DYLIB_SUFFIX) check-no-node check-ns-scripts
	$(NS_RUN) scripts/release.ns $(RELEASE_ARGS)
ifeq ($(filter --dry-run --installers,$(RELEASE_ARGS)),)
	$(MAKE) install
endif

install: all $(NS_BINDIR)/ns_cook $(NS_DEV_STRTAB_OBJ)
	$(Q)$(NS_MKDIR) "$(NS_INSTALL_ROOT)"/bin "$(NS_INSTALL_ROOT)"/lib "$(NS_INSTALL_ROOT)"/ref \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/src "$(NS_INSTALL_ROOT)"/share/ns-runtime/include \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/ref "$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/src \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/include "$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/assets \
		"$(NS_INSTALL_ROOT)"/share/licenses/zlib "$(NS_INSTALL_ROOT)"/share/licenses/source-han-sans \
		"$(NS_INSTALL_ROOT)"/share/nscode/ns_font
	$(Q)cp $(TARGET)$(NS_SUFFIX) "$(NS_INSTALL_ROOT)"/bin/ns$(NS_SUFFIX).new
	$(Q)mv -f "$(NS_INSTALL_ROOT)"/bin/ns$(NS_SUFFIX).new "$(NS_INSTALL_ROOT)"/bin/ns$(NS_SUFFIX)
	$(Q)if [ -n "$(NS_VERSION)" ]; then printf '%s\n' "$(NS_VERSION)" > "$(NS_INSTALL_ROOT)"/VERSION; fi
	$(Q)$(NS_CP) lib/*.ns "$(NS_INSTALL_ROOT)"/ref
	$(Q)$(NS_RMDIR) "$(NS_INSTALL_ROOT)"/ref/wasm "$(NS_INSTALL_ROOT)"/ref/ns-wasm.js
	$(Q)$(NS_CP) lib/wasm "$(NS_INSTALL_ROOT)"/ref
	$(Q)if [ -x bin/ns_cook ]; then cp bin/ns_cook "$(NS_INSTALL_ROOT)"/bin/ns_cook; fi
	$(Q)if [ -f bin/astcenc ]; then cp bin/astcenc "$(NS_INSTALL_ROOT)"/bin/astcenc; fi
	$(Q)cp scripts/install.ns "$(NS_INSTALL_ROOT)"/share/install.ns
	$(Q)cp scripts/post_install.ns "$(NS_INSTALL_ROOT)"/share/post_install.ns
	$(Q)cp sample/ns.svg "$(NS_INSTALL_ROOT)"/ref/ns.svg
	$(Q)$(NS_MKDIR) "$(NS_INSTALL_ROOT)"/ref/assets
	$(Q)cp lib/assets/avant_garde_bold.nsfont lib/assets/latin_mono.nsfont lib/assets/cjk_sc.otf "$(NS_INSTALL_ROOT)"/ref/assets/
	$(Q)cp lib/assets/avant_garde_bold.nsfont lib/assets/latin_mono.nsfont "$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/assets/
	$(Q)cp nscode/ns_font/ns.mod "$(NS_INSTALL_ROOT)"/share/nscode/ns_font/
	$(Q)$(NS_CP) nscode/ns_font/src nscode/ns_font/charset "$(NS_INSTALL_ROOT)"/share/nscode/ns_font/
	$(Q)cp $(NS_EMBED_RUNTIME_SRCS) scripts/linux_link.ns "$(NS_INSTALL_ROOT)"/share/ns-runtime/src/
	$(Q)cp $(NS_NATIVE_RT_OBJ) "$(NS_INSTALL_ROOT)"/lib/ns_native_rt.o
ifeq ($(NS_OS), $(NS_DARWIN))
	$(Q)cp $(NS_DEV_STRTAB_OBJ) "$(NS_INSTALL_ROOT)"/lib/ns_dev_strtab.o
endif
	$(Q)$(NS_CP) include/. "$(NS_INSTALL_ROOT)"/share/ns-runtime/include/
	$(Q)cp lib/std.ns lib/nn.ns lib/shader.ns lib/simd.ns lib/task.ns lib/view.ns lib/ui.ns lib/ui_icons.ns lib/os.ns lib/gpu.ns lib/io.ns \
		lib/net.ns lib/net_wire.ns lib/net_rudp.ns lib/net_mesh.ns lib/http.ns lib/compress.ns lib/audio.ns lib/desktop.ns lib/scope.ns \
		lib/json.ns lib/tooling.ns lib/archive.ns lib/nsfont.ns lib/font.ns \
		lib/safetensors.ns \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/ref/
	$(Q)cp lib/src/io.c lib/src/io.image.apple.c lib/src/io.image.win.c lib/src/net.c lib/src/http.c lib/src/http.apple.m lib/src/os.c lib/src/os.win.c lib/src/os.git.c lib/src/os.ssh.c lib/src/os_git_build.ns lib/src/os.osx.m lib/src/os.ios.m lib/src/os.haptic.apple.m lib/src/os.motion.apple.m \
		lib/src/view.c lib/src/view.win.c lib/src/view.osx.m lib/src/view.ios.m lib/src/view.gamepad.apple.m \
		lib/src/gpu.c lib/src/gpu.metal.m lib/src/gpu.dx12.c lib/src/NSApp.swift lib/src/view.hands.vision.swift \
		lib/src/ui.c lib/src/compress.c \
		lib/src/audio.apple.m lib/src/audio.stub.c lib/src/desktop.stub.c lib/src/desktop.win.c lib/src/scope.c lib/src/scope.apple.m \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/src/
	$(Q)cp lib/include/io.internal.h lib/include/net.h lib/include/http.h lib/include/os.h lib/include/os_regex_win.h lib/include/view.h lib/include/gpu.h lib/include/gpu_const.h lib/include/gpu_dx12_capture.h \
		$(NS_SDK_SHADER_HEADER) lib/include/compress.h lib/include/audio.h lib/include/desktop.h lib/include/desktop_displays.h lib/include/scope.h \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/include/
	$(Q)cp third_party/zlib/LICENSE "$(NS_INSTALL_ROOT)"/share/licenses/zlib/LICENSE
	$(Q)cp third_party/source-han-sans/LICENSE.txt "$(NS_INSTALL_ROOT)"/share/licenses/source-han-sans/LICENSE.txt
	$(Q)$(NS_RUN) scripts/install_modules.ns "$(NS_INSTALL_ROOT)"
ifeq ($(NS_OS), $(NS_WIN))
	$(Q)$(NS_RUN) scripts/install_windows_dlls.ns "$(NS_INSTALL_ROOT)"
else
	$(Q)$(MAKE) install-nsc
endif
	$(Q)$(MAKE) install-apps
	$(Q)if [ "$${NS_SKIP_POST_INSTALL:-0}" != "1" ]; then "$(NS_INSTALL_ROOT)"/bin/ns$(NS_SUFFIX) run --cpu "$(NS_INSTALL_ROOT)"/share/post_install.ns "$(NS_INSTALL_ROOT)"; fi
	$(call ns_say,INSTALL,$(NS_INSTALL_DISPLAY))

# ===== Apple (Darwin) XCFramework packing (macOS arm64 + iOS arm64) =====
# Unique target names to avoid clashes with other included makefiles.

ifeq ($(NS_OS), $(NS_DARWIN))

APPLE_CC        = $(shell xcrun -find clang)
APPLE_LIBTOOL   = $(shell xcrun -find libtool)
MACOS_SDK       = $(shell xcrun --sdk macosx --show-sdk-path)
IOS_SDK         = $(shell xcrun --sdk iphoneos --show-sdk-path)

MACOS_MIN_VER   ?= 12.0
IOS_MIN_VER     ?= 13.0

APPLE_OUTDIR    := $(NS_BINDIR)/apple
MACOS_OBJDIR    := $(APPLE_OUTDIR)/macos-arm64/obj
IOS_OBJDIR      := $(APPLE_OUTDIR)/ios-arm64/obj
MACOS_LIB       := $(APPLE_OUTDIR)/macos-arm64/libns.a
IOS_LIB         := $(APPLE_OUTDIR)/ios-arm64/libns.a

NS_XCFRAMEWORK  := $(NS_BINDIR)/ns.xcframework
NS_HEADERS_DIR  := include

MACOS_CFLAGS = -target arm64-apple-macos$(MACOS_MIN_VER) -isysroot $(MACOS_SDK) -fPIC -g -O0 -DNS_DEBUG -DNS_XCLIB
IOS_CFLAGS   = -target arm64-apple-ios$(IOS_MIN_VER)   -isysroot $(IOS_SDK)   -fembed-bitcode -fPIC -g -O0 -DNS_DEBUG -DNS_XCLIB

MACOS_OBJS := $(NS_LIB_SRCS:%.c=$(MACOS_OBJDIR)/%.o)
IOS_OBJS   := $(NS_IOS_LIB_SRCS:%.c=$(IOS_OBJDIR)/%.o)

# Native feature modules are separate from the language runtime. Build one
# archive per module for device linking; consumers select only the modules
# their Nanoscript source imports and add the corresponding Apple frameworks.
IOS_FEATURE_OBJDIR := $(APPLE_OUTDIR)/ios-arm64/feature-obj
IOS_FEATURE_LIBDIR := $(APPLE_OUTDIR)/ios-arm64
IOS_FEATURE_INC := $(NS_INC) -Ilib/include -Ithird_party/zlib
IOS_FEATURE_HEADERS := $(NS_LIB_HEADERS) $(NS_HEADERS)
IOS_FEATURE_CFLAGS := -target arm64-apple-ios$(IOS_MIN_VER) -isysroot $(IOS_SDK) -fembed-bitcode -fPIC -g -O0 \
	-DNS_DEBUG -DNS_XCLIB -DNS_DARWIN

IOS_IO_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/io.o $(IOS_FEATURE_OBJDIR)/lib/src/io.image.apple.o
IOS_OS_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/os.o $(IOS_FEATURE_OBJDIR)/lib/src/os.ios.o \
	$(IOS_FEATURE_OBJDIR)/lib/src/os.haptic.apple.o $(IOS_FEATURE_OBJDIR)/lib/src/os.motion.apple.o
IOS_NET_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/net.o
IOS_HTTP_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/http.o $(IOS_FEATURE_OBJDIR)/lib/src/http.apple.o
IOS_WASM_DEV_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/wasm_dev.o
IOS_VIEW_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/view.o $(IOS_FEATURE_OBJDIR)/lib/src/view.ios.o \
	$(IOS_FEATURE_OBJDIR)/lib/src/view.gamepad.apple.o
IOS_GPU_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/gpu.o $(IOS_FEATURE_OBJDIR)/lib/src/gpu.metal.o
IOS_UI_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/ui.o
$(IOS_UI_OBJS): $(NS_SDK_SHADER_HEADER)
IOS_AUDIO_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/audio.apple.o
IOS_ZLIB_OBJS := $(patsubst third_party/zlib/%.c,$(IOS_FEATURE_OBJDIR)/third_party/zlib/%.o,$(NS_ZLIB_SRCS))
IOS_COMPRESS_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/compress.o $(IOS_ZLIB_OBJS)

IOS_FEATURE_LIBS := $(addprefix $(IOS_FEATURE_LIBDIR)/lib,io.a os.a net.a http.a wasm_dev.a view.a gpu.a ui.a \
	audio.a compress.a)

.PHONY: ns_xcframework ns_apple_dirs ns_apple_clean macos_arm64 ios_arm64 ios_static xcframework apple-xcframework

# Public entrypoint
xc: ns_xcframework

ns_xcframework: macos_arm64 ios_arm64
	rm -rf $(NS_XCFRAMEWORK)
	xcodebuild -create-xcframework \
		-library $(MACOS_LIB) -headers $(NS_HEADERS_DIR) \
		-library $(IOS_LIB) -headers $(NS_HEADERS_DIR) \
		-output $(NS_XCFRAMEWORK)
	@echo "📦 Signing xcframework..."
	codesign --force --sign - --timestamp=none $(NS_XCFRAMEWORK)
	@echo "✅ Built and signed $(NS_XCFRAMEWORK)"

ns_apple_dirs:
	mkdir -p $(MACOS_OBJDIR)
	mkdir -p $(IOS_OBJDIR)
	mkdir -p $(APPLE_OUTDIR)/macos-arm64
	mkdir -p $(APPLE_OUTDIR)/ios-arm64

# macOS arm64 static lib
macos_arm64: $(MACOS_LIB)

$(MACOS_LIB): ns_apple_dirs $(MACOS_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $(MACOS_OBJS)
	codesign --force --sign - --timestamp=none $@
	@echo "📦 macOS arm64 static lib -> $@"

$(MACOS_OBJDIR)/%.o: %.c | ns_apple_dirs
	mkdir -p $(dir $@)
	$(APPLE_CC) -c $< -o $@ $(NS_INC) $(MACOS_CFLAGS)

# iOS arm64 static lib
ios_arm64: $(IOS_LIB)

ios_static: ios_arm64 $(IOS_FEATURE_LIBS)

$(IOS_LIB): ns_apple_dirs $(IOS_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $(IOS_OBJS)
	codesign --force --sign - --timestamp=none $@
	@echo "📦 iOS arm64 static lib -> $@"

$(IOS_OBJDIR)/%.o: %.c | ns_apple_dirs
	mkdir -p $(dir $@)
	$(APPLE_CC) -c $< -o $@ $(NS_INC) $(IOS_CFLAGS)

$(IOS_FEATURE_OBJDIR)/lib/src/%.o: lib/src/%.c $(IOS_FEATURE_HEADERS)
	mkdir -p $(dir $@)
	$(APPLE_CC) -c $< -o $@ $(IOS_FEATURE_INC) $(IOS_FEATURE_CFLAGS)

$(IOS_FEATURE_OBJDIR)/lib/src/%.o: lib/src/%.m $(IOS_FEATURE_HEADERS)
	mkdir -p $(dir $@)
	$(APPLE_CC) -c $< -o $@ $(IOS_FEATURE_INC) $(IOS_FEATURE_CFLAGS)

$(IOS_FEATURE_OBJDIR)/lib/src/compress.o: lib/src/compress.c $(IOS_FEATURE_HEADERS) $(NS_ZLIB_HEADERS)
	mkdir -p $(dir $@)
	$(APPLE_CC) -c $< -o $@ $(IOS_FEATURE_INC) $(IOS_FEATURE_CFLAGS) $(NS_ZLIB_DEF)

$(IOS_FEATURE_OBJDIR)/third_party/zlib/%.o: third_party/zlib/%.c $(NS_ZLIB_HEADERS)
	mkdir -p $(dir $@)
	$(APPLE_CC) -c $< -o $@ $(IOS_FEATURE_INC) $(IOS_FEATURE_CFLAGS) $(NS_ZLIB_DEF) -fvisibility=hidden

$(IOS_FEATURE_LIBDIR)/libio.a: $(IOS_IO_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libos.a: $(IOS_OS_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libnet.a: $(IOS_NET_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libhttp.a: $(IOS_HTTP_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libwasm_dev.a: $(IOS_WASM_DEV_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libview.a: $(IOS_VIEW_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libgpu.a: $(IOS_GPU_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libui.a: $(IOS_UI_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libaudio.a: $(IOS_AUDIO_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
ifeq ($(NS_COMPRESS_PRESENT),)
$(IOS_FEATURE_LIBDIR)/libcompress.a: compress_deps
	$(MAKE) $@
else
$(IOS_FEATURE_LIBDIR)/libcompress.a: $(IOS_COMPRESS_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
endif

# Clean only Apple artifacts
ns_apple_clean:
	rm -rf $(APPLE_OUTDIR) $(NS_XCFRAMEWORK)

endif
# ===== end Apple (Darwin) XCFramework block =====
