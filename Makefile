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
# A normal build prints one tagged line per linked artifact and shows a
# command with its full output only when that command fails (or warns).
# `make V=1` (or VERBOSE=1) echoes every raw command instead.
V ?= 0
ifneq ($(filter 1,$(V) $(VERBOSE)),)
Q =
ns_step =
else
Q = @
ns_step = sh $(CURDIR)/scripts/make_step.sh $(1) '$(2)' $(3)
endif
ns_say = @sh $(CURDIR)/scripts/make_step.sh $(1) '$(2)' say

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
NS_LDFLAGS = -L/ucrt64/lib -lm -lreadline -lffi -ldl -lws2_32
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
# /usr packages still win when libreadline-dev, libffi-dev, and libsqlite3-dev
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
endif
# The GPU backend is forced per platform in lib/include/gpu.h (Metal on Apple,
# DX12 on Windows); the Metal source needs its external mapper headers on the
# include path.
NS_CFLAGS += $(NS_GPU_INC)

NS_BINDIR = bin
NS_AGENTS_HEADER = $(NS_BINDIR)/ns_agents_md.h
NS_VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null)
NS_VERSION_HEADER = $(NS_BINDIR)/ns_version.h
ifeq ($(filter clean,$(MAKECMDGOALS)),)
_NS_VER_SYNC := $(shell mkdir -p $(NS_BINDIR) && printf '\043define NS_VERSION_STRING "%s"\n' "$(NS_VERSION)" > $(NS_VERSION_HEADER).tmp && if cmp -s $(NS_VERSION_HEADER).tmp $(NS_VERSION_HEADER) 2>/dev/null; then rm -f $(NS_VERSION_HEADER).tmp; else mv -f $(NS_VERSION_HEADER).tmp $(NS_VERSION_HEADER); fi)
endif
NS_NATIVE_RT_OBJ = $(NS_BINDIR)/ns_native_rt.o
NS_INC += -I$(NS_BINDIR)

NS_LIB_SRCS = src/ns_fmt.c \
	src/ns_type.c \
	src/ns_profile.c \
	src/ns_profile_live.c \
	src/ns_profile_device.c \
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
	src/ns_compile_gpu.c \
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
	src/ns_asm.c \
	src/ns_appimage.c \
	src/ns_patch.c

# Language-only runtime copied into generated Apple IDE projects. Keep native
# UI, terminal, view, GPU, network/HTTP modules, the REPL, and object emitters
# out of this list.
NS_EMBED_RUNTIME_SRCS = src/ns_fmt.c \
	src/ns_type.c \
	src/ns_profile.c \
	src/ns_profile_live.c \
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
	src/ns_patch.c

# The generator is Nanoscript (tools/gen_embedded_ffi.ns); the embedded
# module and native-source lists live in its main(). It needs the interpreter
# plus the os/term feature dylibs it reads and writes files through.
.PHONY: regen-embedded-ffi
regen-embedded-ffi: $(TARGET)$(NS_SUFFIX) $(NS_BINDIR)/os$(NS_DYLIB_SUFFIX) $(NS_BINDIR)/term$(NS_DYLIB_SUFFIX)
	$(TARGET)$(NS_SUFFIX) run tools/gen_embedded_ffi.ns

# Fail when src/ns_embedded_ffi.c is stale against lib/*.ns or the native
# sources: regenerate it, compare with the checked-in file, then restore it.
.PHONY: check-embedded-ffi
check-embedded-ffi: $(TARGET)$(NS_SUFFIX) $(NS_BINDIR)/os$(NS_DYLIB_SUFFIX) $(NS_BINDIR)/term$(NS_DYLIB_SUFFIX)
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
	src/ns_profile_live.c \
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
	src/ns_asm.c \
	src/ns_patch.c

NS_LIB_OBJS = $(NS_LIB_SRCS:%.c=$(NS_BINDIR)/%.o)

# Linux AppImage packaging (src/ns_appimage.c) compresses its squashfs image
# with the downloaded zlib when present (`make zlib`) and stores raw blocks
# otherwise. ns-appimage-runtime is the standalone launcher at the front of
# every AppImage; it is built with the same zlib so it reads what ns writes.
NS_APPIMAGE_RUNTIME = $(NS_BINDIR)/ns-appimage-runtime
NS_HOST_ZLIB_OBJS =
NS_HOST_ZLIB_CFLAGS =
ifneq ($(wildcard third_party/zlib/zlib.h),)
NS_HOST_ZLIB_OBJS = $(patsubst third_party/zlib/%.c,$(NS_BINDIR)/zlib/%.o,$(wildcard third_party/zlib/*.c))
NS_HOST_ZLIB_CFLAGS = -Ithird_party/zlib -DZ_PREFIX=1 -DNS_ZLIB
ifneq ($(NS_OS), $(NS_WIN))
NS_HOST_ZLIB_CFLAGS += -DZ_HAVE_UNISTD_H
endif
endif
$(NS_BINDIR)/src/ns_appimage.o: NS_CFLAGS += $(NS_HOST_ZLIB_CFLAGS)

# The copy linked into the ns host tool uses src/ns_os.c for file helpers.
# Keep the standalone runtime fallbacks enabled only in bin/ns_native_rt.o,
# which is shipped for executables produced by `ns build`.
$(NS_BINDIR)/src/ns_native_rt.o: NS_CFLAGS += -DNS_HOST_TOOL

NS_TEST_SRCS = test/ns_coff_test.c test/ns_pe_link_test.c test/ns_debug_test.c test/ns_json_test.c test/ns_expr_test.c test/ns_compile_test.c test/ns_shader_test.c test/ns_wgsl_test.c test/ns_ssa_test.c test/ns_cpu_test.c test/ns_compile_gpu_test.c test/ns_ast_cache_test.c test/ns_token_test.c test/ns_buffer_test.c test/ns_os_test.c test/ns_project_test.c test/ns_build_cache_test.c test/ns_lint_test.c test/ns_profile_test.c test/ns_patch_test.c
NS_TEST_TARGETS = $(NS_TEST_SRCS:test/%.c=$(NS_BINDIR)/%)

NS_ENTRY = src/ns.c 
NS_ENTRY_OBJ = $(NS_BINDIR)/src/ns.o

TARGET = $(NS_BINDIR)/ns

NS_DIRS = bin bin/src bin/lib

# `make install` builds every app through install-apps; leave the duplicate
# pass out of `all` when install is on the command line.
NS_ALL_APPS = apps
ifneq ($(filter install,$(MAKECMDGOALS)),)
NS_ALL_APPS =
endif

ifeq ($(NS_OS), $(NS_DARWIN))
all: $(NS_DIRS) $(TARGET)$(NS_SUFFIX) $(NS_LIB) std nsc $(NS_ALL_APPS)
# Only the profiler viewer is needed by the test suite; other apps stay on
# `make apps` / `make install`.
test: test-viewer

.PHONY: test-viewer
test-viewer: $(TARGET)$(NS_SUFFIX) std
	$(Q)$(TARGET)$(NS_SUFFIX) build nscode/ns_profiler

# Embedded libgit2/libssh2 checks: builds the pinned dependencies into
# bin/git-deps (slow on first run) and starts a throwaway loopback sshd, so it
# stays out of `make test`.
.PHONY: test-embedded
test-embedded:
	sh scripts/test_embedded_git.sh
else ifeq ($(NS_OS), $(NS_LINUX))
all: $(NS_DIRS) $(TARGET)$(NS_SUFFIX) $(NS_LIB) std nsc $(NS_APPIMAGE_RUNTIME)
test: $(NS_APPIMAGE_RUNTIME)
else
all: $(NS_DIRS) $(TARGET)$(NS_SUFFIX) $(NS_LIB) std
endif

all:
	$(call ns_say,DONE,$(TARGET)$(NS_SUFFIX) and feature modules ready)

.PHONY: nsc install-nsc
# Self-hosted GPU-accelerated Nanoscript compiler (shipped in ns-core).
nsc: $(TARGET)$(NS_SUFFIX) std
	$(Q)$(CURDIR)/$(TARGET)$(NS_SUFFIX) build nsc
	$(Q)cp nsc/bin/nsc $(NS_BINDIR)/.nsc.new
	$(Q)mv -f $(NS_BINDIR)/.nsc.new $(NS_BINDIR)/.nsc
	$(Q)cp scripts/nsc_launcher.sh $(NS_BINDIR)/nsc.new
	$(Q)chmod 0755 $(NS_BINDIR)/nsc.new
	$(Q)mv -f $(NS_BINDIR)/nsc.new $(NS_BINDIR)/nsc

install-nsc: nsc
	$(Q)$(NS_MKDIR) "$(NS_INSTALL_ROOT)"/bin "$(NS_INSTALL_ROOT)"/share/nsc
	$(Q)cp $(NS_BINDIR)/.nsc "$(NS_INSTALL_ROOT)"/bin/.nsc.new
	$(Q)mv -f "$(NS_INSTALL_ROOT)"/bin/.nsc.new "$(NS_INSTALL_ROOT)"/bin/.nsc
	$(Q)cp scripts/nsc_launcher.sh "$(NS_INSTALL_ROOT)"/bin/nsc.new
	$(Q)chmod 0755 "$(NS_INSTALL_ROOT)"/bin/nsc.new
	$(Q)mv -f "$(NS_INSTALL_ROOT)"/bin/nsc.new "$(NS_INSTALL_ROOT)"/bin/nsc
	$(Q)cp nsc/ns.mod nsc/*.ns "$(NS_INSTALL_ROOT)"/share/nsc/

.PHONY: apps install-apps
# Every nscode project with an ns.mod is an app: `make` builds each one beside
# bin/ns and `make install` installs it, so `ns <word>` (`ns lens`, `ns cook`)
# finds it as ns_<word> or <word> (scripts/nscode_apps.sh).
apps: $(TARGET)$(NS_SUFFIX) std
	$(Q)sh scripts/nscode_apps.sh build $(CURDIR)/$(TARGET)$(NS_SUFFIX) $(CURDIR)/$(NS_BINDIR)

# `ns build` has no Windows executable output and `ns <word>` no Windows lookup
# yet, so a Windows install has no app to install.
install-apps: $(TARGET)$(NS_SUFFIX) std
ifneq ($(NS_OS), $(NS_WIN))
	$(Q)sh scripts/nscode_apps.sh install "$(CURDIR)/$(TARGET)$(NS_SUFFIX)" "$(NS_INSTALL_ROOT)" "$(NS_APP_INSTALL_DIR)"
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

$(TARGET)$(NS_SUFFIX): $(NS_LIB_OBJS) $(NS_ENTRY_OBJ) $(NS_NATIVE_RT_OBJ) $(NS_HOST_ZLIB_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_LD) $(NS_LIB_OBJS) $(NS_ENTRY_OBJ) $(NS_HOST_ZLIB_OBJS) -o $@ $(NS_LDFLAGS)
ifneq ($(NS_SUFFIX),)
.PHONY: $(TARGET)
$(TARGET): $(TARGET)$(NS_SUFFIX)
endif

$(NS_APPIMAGE_RUNTIME): src/ns_appimage_runtime.c $(NS_HOST_ZLIB_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) -O2 $(NS_WARN_CFLAGS) $(NS_HOST_ZLIB_CFLAGS) $< $(NS_HOST_ZLIB_OBJS) -o $@

$(NS_NATIVE_RT_OBJ): src/ns_native_rt.c include/ns_native_rt.h include/ns_fp4.h | $(NS_BINDIR)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c $< -o $@ $(NS_INC) $(NS_RELEASE_CFLAGS)

$(NS_LIB_OBJS): $(NS_BINDIR)/%.o : %.c $(NS_HEADERS) | $(NS_DIRS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c $< -o $@ $(NS_INC) $(NS_CFLAGS)

run: all
	$(TARGET)$(NS_SUFFIX)

# Generated output lives in bin/, except bin/ns_lens: a running ns_lens keeps
# rewriting the state of the project it has open there (panel layout, ignore
# rules, outline, caches). Leave that directory alone - removing it would drop
# the user's settings and race the running program, so a plain `rm -rf bin`
# fails with "Directory not empty" - and delete everything else.
.PHONY: clean
clean:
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

$(NS_TEST_TARGETS): $(NS_BINDIR)/%: test/%.c $(NS_HEADERS) $(NS_LIB)
# libns.a must precede $(NS_LDFLAGS): with ld's default --as-needed, shared
# libs listed before the archive that references them (ffi, readline) are
# dropped and the link fails with undefined references.
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_TEST_EXTRA_SRCS) $(NS_INC) $(NS_CFLAGS) -Itest -L$(NS_BINDIR) -lns $(NS_LDFLAGS)

.PHONY: test
# `make test` may run without `make all`. Depend on `std` so every native
# module the .ns suites load (io, compress, os, gpu, ...) is built first.
test: $(NS_TEST_TARGETS) $(TARGET)$(NS_SUFFIX) std
	$(NS_BINDIR)/ns_coff_test
	$(NS_BINDIR)/ns_pe_link_test
	$(NS_BINDIR)/ns_debug_test
	$(NS_BINDIR)/ns_json_test
	$(NS_BINDIR)/ns_expr_test
	$(NS_BINDIR)/ns_compile_test
	$(NS_BINDIR)/ns_shader_test
	$(NS_BINDIR)/ns_wgsl_test
	sh test/ns_workgroup_check_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_wgsl_derivative_check_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_BINDIR)/ns_ssa_test
	$(NS_BINDIR)/ns_cpu_test
	$(NS_BINDIR)/ns_compile_gpu_test
	$(NS_BINDIR)/ns_ast_cache_test
	sh test/ns_ast_cache_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(NS_BINDIR)/ns_token_test
	$(NS_BINDIR)/ns_buffer_test
	$(NS_BINDIR)/ns_os_test
	$(NS_BINDIR)/ns_project_test
	$(NS_BINDIR)/ns_build_cache_test
	$(NS_BINDIR)/ns_lint_test
	$(NS_BINDIR)/ns_profile_test
	$(NS_BINDIR)/ns_patch_test
	$(NS_BINDIR)/ui_triangle_test
	$(NS_BINDIR)/ui_batch_perf_test
	$(NS_BINDIR)/gpu_cooked_test
	$(NS_BINDIR)/gpu_fx_test
	$(NS_BINDIR)/gpu_frame_write_test
	$(NS_METAL_PSO_TEST)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_BINDIR)/desktop_metal_test,)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_BINDIR)/view_osx_terminate_test,)
	$(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_BINDIR)/view_osx_scroll_test,)
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/view_key_repeat_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/gpu_fx_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/shader_float_buffer_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/shader_instance_id_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) run --cpu test/shader_float_buffer_test.ns
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) build --exe test/shader_float_buffer_test.ns -o $(NS_BINDIR)/shader_float_buffer_test
	$(NS_BINDIR)/shader_float_buffer_test
	sh test/compute_parity/run.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	NS_COOK_TEST_NS="$(CURDIR)/$(TARGET)$(NS_SUFFIX)" NS_COOK_TEST_TOOL="$(CURDIR)/bin/ns_cook" $(CURDIR)/$(TARGET)$(NS_SUFFIX) run test/ns_cook_test.ns
	sh nscode/ns_lens/test/batch_native_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_project_cli_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_update_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_lint_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_run_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_debug_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_app_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_patch_cli_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_upgrade_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_build_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_bundle_safety_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_parity_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_fp4_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_scope_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_assert_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_profile_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nscode/ns_lens
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nscode/ns_font
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nscode/ns_cook
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nscode/ns_vision
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) lint nsc
	$(CURDIR)/$(TARGET)$(NS_SUFFIX) test nsc
	sh nscode/ns_cook/test/integration.sh
	sh test/ns_check_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_install_test.sh
	sh test/ns_wasm_project_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/ns_cross_test.sh "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	sh test/storage_apple_compile.sh
	sh test/io_apple_compile.sh
	sh test/camera_apple_compile.sh
	sh test/view_hands_apple_compile.sh
	node test/ns_wasm_runtime_test.mjs
	node test/ns_wasm_xr_test.mjs
	node test/ns_wasm_ui_test.mjs "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"
	node test/ns_wasm_world_test.mjs "$(CURDIR)/$(TARGET)$(NS_SUFFIX)"

include lib/Makefile

# Inspect CPU-side UI geometry without creating a window or GPU device.
ifneq ($(NS_OS), $(NS_WIN))
NS_UI_TEST_LDFLAGS = -Wl,-rpath,$(CURDIR)/$(NS_BINDIR)
endif
test: $(NS_BINDIR)/ui_triangle_test
$(NS_BINDIR)/ui_triangle_test: test/ui_triangle_test.c lib/src/ui.c $(NS_HEADERS) $(NS_LIB) $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB) $(NS_LDFLAGS) $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/ui_batch_perf_test
$(NS_BINDIR)/ui_batch_perf_test: test/ui_batch_perf_test.c lib/src/ui.c $(NS_HEADERS) $(NS_LIB) $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB)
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
$(NS_METAL_PSO_TEST): test/gpu_metal_pso_test.m lib/src/gpu.metal.m lib/src/gpu.c lib/include/gpu.h $(NS_HEADERS) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< lib/src/gpu.c $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns -framework Foundation -framework Metal -framework MetalKit -framework QuartzCore -framework CoreVideo $(NS_LDFLAGS) -undefined dynamic_lookup $(NS_UI_TEST_LDFLAGS)
endif

ifeq ($(NS_OS), $(NS_DARWIN))
test: $(NS_BINDIR)/desktop_metal_test
$(NS_BINDIR)/desktop_metal_test: test/desktop_metal_test.m lib/src/gpu.metal.m lib/src/gpu.c lib/include/gpu.h $(NS_HEADERS) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< lib/src/gpu.c $(NS_LIB_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns -framework Foundation -framework Metal -framework MetalKit -framework QuartzCore -framework CoreVideo $(NS_LDFLAGS) -undefined dynamic_lookup $(NS_UI_TEST_LDFLAGS)

NS_VIEW_TEST_OBJS = $(filter-out $(NS_BINDIR)/lib/view.osx.o,$(NS_VIEW_OBJS))
test: $(NS_BINDIR)/view_osx_terminate_test
$(NS_BINDIR)/view_osx_terminate_test: test/view_osx_terminate_test.m lib/src/view.osx.m lib/include/view.h $(NS_HEADERS) $(NS_VIEW_TEST_OBJS) $(NS_GPU_DYLIB) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_VIEW_TEST_OBJS) $(NS_LIB_INC) $(NS_CFLAGS) $(NS_GPU_DYLIB) -L$(NS_BINDIR) -lns $(NS_VIEW_DYLIB_DEPS) $(NS_UI_TEST_LDFLAGS)

test: $(NS_BINDIR)/view_osx_scroll_test
$(NS_BINDIR)/view_osx_scroll_test: test/view_osx_scroll_test.m lib/src/view.osx.m lib/include/view.h $(NS_HEADERS) $(NS_VIEW_TEST_OBJS) $(NS_GPU_DYLIB) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_VIEW_TEST_OBJS) $(NS_LIB_INC) $(NS_CFLAGS) $(NS_GPU_DYLIB) -L$(NS_BINDIR) -lns $(NS_VIEW_DYLIB_DEPS) $(NS_UI_TEST_LDFLAGS)
endif

include sample/c/Makefile

.PHONY: deps cross-linux
deps:
ifeq ($(NS_OS), $(NS_LINUX))
	sh scripts/install_linux_deps.sh
else
	@echo "make deps is only needed on Linux/WSL."
endif

# Linux x86_64 feature modules for `ns build --target x86_64-linux-gnu`.
# On Linux this is a native build of the same modules `make std` produces.
# Elsewhere NS_LINUX_HOST names the machine whose gcc (and GNU ld) builds them.
cross-linux:
ifeq ($(NS_OS), $(NS_LINUX))
	$(MAKE) std
else
	sh scripts/build_linux_modules.sh
endif

# Build the macOS arm64, Linux x86_64 and Windows x86_64 releases from a clean
# export of this tree and upload them with the installers to liamlangli.com/ns
# (scripts/release.sh). Runs on an arm64 Mac; Linux and Windows builds require
# Apple's `container` tool. GNU Make rejects unknown `--...` flags directly, so
# pass `--build-only` via `RELEASE_ARGS` or set `BUILD_ONLY=1`:
#   make publish                                      all three, uploaded
#   make publish RELEASE_ARGS=--build-only            package into bin/release only
#   make publish BUILD_ONLY=1                         same as above
#   make publish RELEASE_ARGS="linux-x86_64 --build-only"  one platform, local only
#   make publish RELEASE_ARGS=--installers            only the installers and page
NS_PUBLISH_ARGS = $(RELEASE_ARGS)
ifneq ($(filter 1,$(BUILD_ONLY)),)
NS_PUBLISH_ARGS += --build-only
endif
.PHONY: publish
publish:
	sh scripts/release.sh $(NS_PUBLISH_ARGS)

install: all
	$(Q)$(NS_MKDIR) "$(NS_INSTALL_ROOT)"/bin "$(NS_INSTALL_ROOT)"/lib "$(NS_INSTALL_ROOT)"/ref \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/src "$(NS_INSTALL_ROOT)"/share/ns-runtime/include \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/ref "$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/src \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/include "$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/assets \
		"$(NS_INSTALL_ROOT)"/share/licenses/zlib
	$(Q)cp $(TARGET)$(NS_SUFFIX) "$(NS_INSTALL_ROOT)"/bin/ns$(NS_SUFFIX).new
	$(Q)mv -f "$(NS_INSTALL_ROOT)"/bin/ns$(NS_SUFFIX).new "$(NS_INSTALL_ROOT)"/bin/ns$(NS_SUFFIX)
	$(Q)if [ -n "$(NS_VERSION)" ]; then printf '%s\n' "$(NS_VERSION)" > "$(NS_INSTALL_ROOT)"/VERSION; fi
	$(Q)$(NS_CP) lib/*.ns "$(NS_INSTALL_ROOT)"/ref
	$(Q)$(NS_RMDIR) "$(NS_INSTALL_ROOT)"/ref/wasm "$(NS_INSTALL_ROOT)"/ref/ns-wasm.js
	$(Q)$(NS_CP) lib/wasm "$(NS_INSTALL_ROOT)"/ref
	$(Q)if [ -x bin/ns_cook ]; then cp bin/ns_cook "$(NS_INSTALL_ROOT)"/bin/ns_cook; fi
	$(Q)if [ -f bin/astcenc ]; then cp bin/astcenc "$(NS_INSTALL_ROOT)"/bin/astcenc; fi
	$(Q)cp sample/ns.svg "$(NS_INSTALL_ROOT)"/ref/ns.svg
	$(Q)$(NS_CP) lib/assets "$(NS_INSTALL_ROOT)"/ref
	$(Q)cp $(NS_EMBED_RUNTIME_SRCS) "$(NS_INSTALL_ROOT)"/share/ns-runtime/src/
	$(Q)cp $(NS_NATIVE_RT_OBJ) "$(NS_INSTALL_ROOT)"/lib/ns_native_rt.o
	$(Q)if [ -f $(NS_APPIMAGE_RUNTIME) ]; then \
		cp $(NS_APPIMAGE_RUNTIME) "$(NS_INSTALL_ROOT)"/lib/ns-appimage-runtime.new; \
		mv -f "$(NS_INSTALL_ROOT)"/lib/ns-appimage-runtime.new "$(NS_INSTALL_ROOT)"/lib/ns-appimage-runtime; \
	fi
	$(Q)$(NS_CP) include/. "$(NS_INSTALL_ROOT)"/share/ns-runtime/include/
	$(Q)cp lib/std.ns lib/nn.ns lib/trace.ns lib/shader.ns lib/simd.ns lib/task.ns lib/view.ns lib/ui.ns lib/os.ns lib/gpu.ns lib/io.ns \
		lib/net.ns lib/secure.ns lib/compress.ns lib/storage.ns lib/audio.ns lib/camera.ns lib/sono.ns \
		lib/json.ns lib/archive.ns lib/nsfont.ns \
		lib/safetensors.ns lib/whisper_ops.ns lib/whisper_encoder.ns lib/whisper_decoder.ns \
		lib/whisper_tokenizer.ns lib/whisper.ns \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/ref/
	$(Q)cp lib/src/io.c lib/src/io.image.apple.c lib/src/secure.c lib/src/net.c lib/src/os.c lib/src/os.git.c lib/src/os.ssh.c lib/src/os.git.build.sh lib/src/os.osx.m lib/src/os.ios.m lib/src/os.haptic.apple.m lib/src/os.motion.apple.m \
		lib/src/view.c lib/src/view.osx.m lib/src/view.ios.m lib/src/view.gamepad.apple.m \
		lib/src/gpu.c lib/src/gpu.metal.m lib/src/NSApp.swift lib/src/view.hands.vision.swift \
		lib/src/ui.c lib/src/storage.db.c lib/src/storage.cache.c lib/src/storage.apple.m lib/src/compress.c \
		lib/src/audio.apple.m lib/src/camera.apple.m lib/src/sono.c \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/src/
	$(Q)cp lib/include/io.internal.h lib/include/secure.h lib/include/net.h lib/include/os.h lib/include/view.h lib/include/gpu.h lib/include/gpu_const.h \
		lib/include/storage.h lib/include/storage.internal.h lib/include/compress.h lib/include/audio.h lib/include/camera.h \
		lib/include/sono.h \
		"$(NS_INSTALL_ROOT)"/share/ns-runtime/feature/include/
	$(Q)cp third_party/zlib/LICENSE "$(NS_INSTALL_ROOT)"/share/licenses/zlib/LICENSE
	$(Q)find $(NS_BINDIR) -maxdepth 1 -type f \( -name '*.a' -o -name '*.so' -o -name '*.dylib' -o -name '*.dll' \) -exec sh -c '\
		for ns_lib_file do ns_lib_name=$$(basename "$$ns_lib_file"); \
			cp "$$ns_lib_file" "$(NS_INSTALL_ROOT)/lib/$$ns_lib_name.new"; \
			mv -f "$(NS_INSTALL_ROOT)/lib/$$ns_lib_name.new" "$(NS_INSTALL_ROOT)/lib/$$ns_lib_name"; \
		done' sh {} +
ifeq ($(NS_OS), $(NS_WIN))
	$(Q)sh scripts/install_windows_dlls.sh "$(NS_INSTALL_ROOT)"
else
	$(Q)$(MAKE) install-nsc
endif
	$(Q)$(MAKE) install-apps
	$(Q)if [ -d $(NS_BINDIR)/linux-x86_64 ]; then \
		$(NS_MKDIR) "$(NS_INSTALL_ROOT)"/lib/linux-x86_64; \
		find $(NS_BINDIR)/linux-x86_64 -maxdepth 1 -type f \( -name '*.so' -o -name ns-appimage-runtime \) -exec sh -c '\
			for ns_lib_file do ns_lib_name=$$(basename "$$ns_lib_file"); \
				cp "$$ns_lib_file" "$(NS_INSTALL_ROOT)/lib/linux-x86_64/$$ns_lib_name.new"; \
				mv -f "$(NS_INSTALL_ROOT)/lib/linux-x86_64/$$ns_lib_name.new" "$(NS_INSTALL_ROOT)/lib/linux-x86_64/$$ns_lib_name"; \
			done' sh {} +; \
	fi
	$(call ns_say,INSTALL,$(NS_INSTALL_DISPLAY))
	@case ":$$PATH:" in *":$(NS_INSTALL_ROOT)/bin:"*) exit 0 ;; esac; \
	case "$${SHELL##*/}" in \
		zsh) ns_shell_rc="~/.zshrc" ;; \
		bash) ns_shell_rc="~/.bashrc" ;; \
		*) ns_shell_rc="~/.profile" ;; \
	esac; \
	sh $(CURDIR)/scripts/make_step.sh NOTE "$(NS_INSTALL_DISPLAY)/bin is not on PATH; add it with:" say; \
	printf '        echo '\''export PATH="$(NS_INSTALL_ROOT)/bin:$$PATH"'\'' >> %s\n' "$$ns_shell_rc"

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
IOS_FEATURE_HEADERS := $(wildcard lib/include/*.h include/*.h include/asm/*.h include/os/*.h)
IOS_FEATURE_CFLAGS := -target arm64-apple-ios$(IOS_MIN_VER) -isysroot $(IOS_SDK) -fembed-bitcode -fPIC -g -O0 \
	-DNS_DEBUG -DNS_XCLIB -DNS_DARWIN

IOS_IO_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/io.o $(IOS_FEATURE_OBJDIR)/lib/src/io.image.apple.o
IOS_OS_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/os.o $(IOS_FEATURE_OBJDIR)/lib/src/os.ios.o \
	$(IOS_FEATURE_OBJDIR)/lib/src/os.haptic.apple.o $(IOS_FEATURE_OBJDIR)/lib/src/os.motion.apple.o
IOS_NET_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/net.o
IOS_HTTP_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/http.o
IOS_WASM_DEV_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/wasm_dev.o
IOS_TERM_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/term.posix.o
IOS_VIEW_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/view.o $(IOS_FEATURE_OBJDIR)/lib/src/view.ios.o \
	$(IOS_FEATURE_OBJDIR)/lib/src/view.gamepad.apple.o
IOS_GPU_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/gpu.o $(IOS_FEATURE_OBJDIR)/lib/src/gpu.metal.o
IOS_UI_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/ui.o
IOS_AUDIO_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/audio.apple.o
IOS_STORAGE_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/storage.db.o $(IOS_FEATURE_OBJDIR)/lib/src/storage.cache.o \
	$(IOS_FEATURE_OBJDIR)/lib/src/storage.apple.o
IOS_ZLIB_OBJS := $(patsubst third_party/zlib/%.c,$(IOS_FEATURE_OBJDIR)/third_party/zlib/%.o,$(NS_ZLIB_SRCS))
IOS_COMPRESS_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/compress.o $(IOS_ZLIB_OBJS)
IOS_SONO_OBJS := $(IOS_FEATURE_OBJDIR)/lib/src/sono.o

IOS_FEATURE_LIBS := $(addprefix $(IOS_FEATURE_LIBDIR)/lib,io.a os.a net.a http.a wasm_dev.a term.a view.a gpu.a ui.a \
	audio.a camera.a storage.a compress.a sono.a)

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
$(IOS_FEATURE_LIBDIR)/libterm.a: $(IOS_TERM_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libview.a: $(IOS_VIEW_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libgpu.a: $(IOS_GPU_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libui.a: $(IOS_UI_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libaudio.a: $(IOS_AUDIO_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libstorage.a: $(IOS_STORAGE_OBJS)
	$(APPLE_LIBTOOL) -static -o $@ $^
$(IOS_FEATURE_LIBDIR)/libsono.a: $(IOS_SONO_OBJS)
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

$(IOS_FEATURE_OBJDIR)/lib/src/camera.apple.o: lib/src/camera.apple.m lib/include/camera.h
	@mkdir -p $(dir $@)
	$(NS_CC) -c -fobjc-arc $< -o $@ $(NS_LIB_INC) $(IOS_FEATURE_CFLAGS)
$(IOS_FEATURE_LIBDIR)/libcamera.a: $(IOS_FEATURE_OBJDIR)/lib/src/camera.apple.o
	@mkdir -p $(dir $@)
	$(NS_AR) rcs $@ $^

# Optional compiler accelerator. The language-only host loads this service on
# demand; it never links Metal or the application GPU runtime into bin/ns.
ifeq ($(NS_OS), $(NS_DARWIN))
NS_COMPILE_GPU = $(NS_BINDIR)/ns_compile_gpu.dylib
all test: $(NS_COMPILE_GPU)
$(NS_COMPILE_GPU): src/ns_compile_gpu.m include/ns_compile_gpu_abi.h | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -shared -fobjc-arc -O2 -Wall -Wextra -Werror -Iinclude $< -o $@ -framework Foundation -framework Metal
install: install-compiler-gpu
.PHONY: install-compiler-gpu
install-compiler-gpu: $(NS_COMPILE_GPU)
	$(Q)mkdir -p "$(NS_INSTALL_ROOT)"/bin
	$(Q)cp $(NS_COMPILE_GPU) "$(NS_INSTALL_ROOT)"/bin/
endif

$(NS_BINDIR)/ns_compiler_bench: bench/compiler/compare.c $(NS_HEADERS) $(NS_LIB)
	$(Q)$(call ns_step,LINK,$@,quiet) $(NS_CC) -o $@ $< $(NS_INC) $(NS_CFLAGS) -L$(NS_BINDIR) -lns $(NS_LDFLAGS)
