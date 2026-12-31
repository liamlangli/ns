NS_LIB_INC = $(NS_INC) -Ilib/include
NS_SDK_SHADER_HEADER := lib/include/ns_sdk_shaders.generated.h
NS_SDK_SHADER_JS := $(addprefix lib/wasm/,gpu_shaders.generated.js ui_shaders.generated.js xr_shaders.generated.js)
NS_SDK_SHADER_INPUTS := lib/shaders/ns.mod $(wildcard lib/shaders/src/*.ns) lib/shader.ns lib/simd.ns lib/std.ns
NS_LIB_HEADERS = $(filter-out $(NS_SDK_SHADER_HEADER),$(wildcard lib/include/*.h))

# The AST interpreter and ns_shader are built into ns. No feature library or
# device is needed to generate the platform sources. The header is written
# last and serves as the single build target, including under parallel make.
.PHONY: sdk-shaders
sdk-shaders: $(NS_SDK_SHADER_HEADER)
ifneq ($(words $(wildcard $(NS_SDK_SHADER_JS))),$(words $(NS_SDK_SHADER_JS)))
.PHONY: ns-missing-shader-js
$(NS_SDK_SHADER_HEADER): ns-missing-shader-js
endif
$(NS_SDK_SHADER_HEADER): $(TARGET)$(NS_SUFFIX) $(NS_SDK_SHADER_INPUTS)
	$(Q)$(call ns_step,SHADERS,lib/shaders,show) $(TARGET)$(NS_SUFFIX) run lib/shaders

$(NS_BINDIR)/lib/ui.o $(NS_BINDIR)/lib/gpu.dx12.o $(NS_BINDIR)/lib/desktop.win.o: $(NS_SDK_SHADER_HEADER)

NS_ZLIB_DIR = third_party/zlib
NS_ZLIB_INC = -I$(NS_ZLIB_DIR)
# Z_PREFIX renames every zlib entry point to z_*, so the copy statically linked
# into compress$(NS_DYLIB_SUFFIX) cannot collide with a system libz that is
# already in the process -- the module is dlopen'd with RTLD_GLOBAL.
NS_ZLIB_DEF = -DZ_PREFIX=1
ifneq ($(NS_OS), $(NS_WIN))
	# zlib's gz* file layer calls read/write/close/lseek directly; without this
	# its own zconf.h never pulls in <unistd.h> to declare them.
	NS_ZLIB_DEF += -DZ_HAVE_UNISTD_H
endif
NS_ZLIB_OBJDIR = $(NS_BINDIR)/zlib
NS_ZLIB_HEADERS = $(wildcard $(NS_ZLIB_DIR)/*.h)
NS_ZLIB_SCRIPT = scripts/download_zlib.ns
NS_COMPRESS_PRESENT = $(wildcard $(NS_ZLIB_DIR)/zlib.h)

ifeq ($(NS_DEBUG), 1)
	NS_LIB_DEBUG_FLAG = -g
	NS_LIB_OPT_FLAG = -O2
	NS_DYLIB_STRIP_FLAG =
else
	NS_LIB_DEBUG_FLAG =
	NS_LIB_OPT_FLAG = -Os
	ifeq ($(NS_OS), $(NS_DARWIN))
		NS_DYLIB_STRIP_FLAG = -Wl,-x
	else ifeq ($(NS_OS), $(NS_LINUX))
		NS_DYLIB_STRIP_FLAG = -Wl,-s
	else
		NS_DYLIB_STRIP_FLAG =
	endif
endif

ifeq ($(NS_OS), $(NS_DARWIN))
	NS_DYLIB_CREATE = -dynamiclib
	NS_DYLIB_COMMON = -fPIC $(NS_LIB_DEBUG_FLAG) $(NS_DYLIB_STRIP_FLAG) -Wl,-install_name,@rpath/$(@F) -Wl,-rpath,@loader_path -undefined dynamic_lookup
	NS_DYLIB_DEPS = $(NS_LDFLAGS)
	NS_IO_DYLIB_DEPS = $(NS_DYLIB_DEPS) -framework ImageIO -framework CoreGraphics -framework CoreFoundation
	NS_HTTP_DYLIB_DEPS = $(NS_DYLIB_DEPS) -framework Foundation
	NS_OS_DYLIB_DEPS = $(NS_DYLIB_DEPS) $(NS_COCOA_LDFLAGS) -framework CoreServices -framework CoreHaptics
	NS_VIEW_DYLIB_DEPS = $(NS_LDFLAGS) $(NS_COCOA_LDFLAGS) $(NS_METAL_LDFLAGS) -framework GameController
	NS_GPU_DYLIB_DEPS = $(NS_LDFLAGS) $(NS_METAL_LDFLAGS) -framework CoreVideo
	NS_AUDIO_DYLIB_DEPS = $(NS_LDFLAGS) -framework AVFAudio -framework Foundation
else ifeq ($(NS_OS), $(NS_LINUX))
	NS_DYLIB_CREATE = -shared
	NS_DYLIB_COMMON = -fPIC $(NS_LIB_DEBUG_FLAG) $(NS_DYLIB_STRIP_FLAG) -Wl,-soname,$(@F) -Wl,-rpath,'$$ORIGIN'
	NS_DYLIB_DEPS = $(NS_LDFLAGS)
	NS_IO_LINUX_LIBS ?= -lpng -ljpeg
	NS_IO_DYLIB_DEPS = $(NS_DYLIB_DEPS) $(NS_IO_LINUX_LIBS) -lm
	# Wayland and Vulkan are the Linux view and GPU backends. shaderc compiles
	# the GLSL the shader module emits into SPIR-V at runtime, exactly as the
	# Metal backend compiles MSL.
	# The LunarG SDK ships the shaderc runtime as libshaderc_shared.so; distro
	# packages (libshaderc-dev) name it libshaderc.so. Link whichever is here.
	NS_SHADERC_LIB := $(if $(filter-out libshaderc_shared.so,$(shell $(NS_CC) -print-file-name=libshaderc_shared.so)),-lshaderc_shared,-lshaderc)
	NS_WAYLAND_LDFLAGS = -lwayland-client -lwayland-cursor
	NS_VULKAN_LDFLAGS = -lvulkan $(NS_SHADERC_LIB)
	NS_VIEW_DYLIB_DEPS = $(NS_DYLIB_DEPS) $(NS_WAYLAND_LDFLAGS)
	NS_GPU_DYLIB_DEPS = $(NS_DYLIB_DEPS) $(NS_VULKAN_LDFLAGS)
else
	NS_DYLIB_CREATE = -shared
	NS_DYLIB_COMMON = -fPIC $(NS_LIB_DEBUG_FLAG) $(NS_DYLIB_STRIP_FLAG)
	NS_DYLIB_DEPS = $(NS_LDFLAGS)
	NS_IO_DYLIB_DEPS = $(NS_DYLIB_DEPS) -lwindowscodecs -lole32 -luuid
	NS_OS_DYLIB_DEPS = $(NS_DYLIB_DEPS) -lcomdlg32 -lshell32 -lole32
	NS_VIEW_DYLIB_DEPS = $(NS_DYLIB_DEPS) -lxinput1_4
	NS_GPU_DYLIB_DEPS = $(NS_LDFLAGS) $(NS_GPU_LDFLAGS)
endif

NS_IO_DYLIB_DEPS ?= $(NS_DYLIB_DEPS)
NS_OS_DYLIB_DEPS ?= $(NS_DYLIB_DEPS)
NS_HTTP_DYLIB_DEPS ?= $(NS_DYLIB_DEPS)
NS_VIEW_DYLIB_DEPS ?= $(NS_DYLIB_DEPS)
NS_GPU_DYLIB_DEPS ?= $(NS_DYLIB_DEPS)
NS_UI_DYLIB_DEPS ?= $(NS_GPU_DYLIB_DEPS)
NS_AUDIO_DYLIB_DEPS ?= $(NS_DYLIB_DEPS)

# Position-independent compile rules for the C and Objective-C feature sources.
$(NS_BINDIR)/lib/%.o: lib/src/%.c $(NS_HEADERS) $(NS_LIB_HEADERS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c -fPIC $(NS_LIB_DEBUG_FLAG) $< -o $@ $(NS_LIB_INC) $(NS_CFLAGS)

$(NS_BINDIR)/lib/%.o: lib/src/%.m $(NS_HEADERS) $(NS_LIB_HEADERS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c -fPIC $(NS_LIB_DEBUG_FLAG) $< -o $@ $(NS_LIB_INC) $(NS_CFLAGS)

NS_IO_DYLIB = $(NS_BINDIR)/io$(NS_DYLIB_SUFFIX)
NS_OS_DYLIB = $(NS_BINDIR)/os$(NS_DYLIB_SUFFIX)
NS_NET_DYLIB = $(NS_BINDIR)/net$(NS_DYLIB_SUFFIX)
NS_HTTP_DYLIB = $(NS_BINDIR)/http$(NS_DYLIB_SUFFIX)
NS_WASM_DEV_DYLIB = $(NS_BINDIR)/wasm_dev$(NS_DYLIB_SUFFIX)
NS_SCOPE_DYLIB = $(NS_BINDIR)/scope$(NS_DYLIB_SUFFIX)
NS_VIEW_DYLIB = $(NS_BINDIR)/view$(NS_DYLIB_SUFFIX)
NS_GPU_DYLIB = $(NS_BINDIR)/gpu$(NS_DYLIB_SUFFIX)
NS_UI_DYLIB = $(NS_BINDIR)/ui$(NS_DYLIB_SUFFIX)
NS_AUDIO_DYLIB = $(NS_BINDIR)/audio$(NS_DYLIB_SUFFIX)
NS_COMPRESS_DYLIB = $(NS_BINDIR)/compress$(NS_DYLIB_SUFFIX)

NS_IO_STATIC = $(NS_BINDIR)/libio.a
NS_OS_STATIC = $(NS_BINDIR)/libos.a
NS_NET_STATIC = $(NS_BINDIR)/libnet.a
NS_HTTP_STATIC = $(NS_BINDIR)/libhttp.a
NS_WASM_DEV_STATIC = $(NS_BINDIR)/libwasm_dev.a
NS_SCOPE_STATIC = $(NS_BINDIR)/libscope.a
NS_VIEW_STATIC = $(NS_BINDIR)/libview.a
NS_GPU_STATIC = $(NS_BINDIR)/libgpu.a
NS_UI_STATIC = $(NS_BINDIR)/libui.a
NS_AUDIO_STATIC = $(NS_BINDIR)/libaudio.a
NS_COMPRESS_STATIC = $(NS_BINDIR)/libcompress.a

NS_IO_OBJS = $(NS_BINDIR)/lib/io.o
NS_OS_OBJS = $(NS_BINDIR)/lib/os.o
NS_NET_OBJS = $(NS_BINDIR)/lib/net.o
NS_HTTP_OBJS = $(NS_BINDIR)/lib/http.o
NS_WASM_DEV_OBJS = $(NS_BINDIR)/lib/wasm_dev.o
NS_SCOPE_OBJS = $(NS_BINDIR)/lib/scope.o
NS_SCOPE_RT_DIR = $(NS_BINDIR)/scope_rt
NS_SCOPE_RT_SRCS = \
	src/ns_cpu.c \
	src/ns_cpu_gen.c \
	src/ns_ssa.c \
	src/ns_ast.c \
	src/ns_ast_stmt.c \
	src/ns_ast_expr.c \
	src/ns_ast_print.c \
	src/ns_token.c \
	src/ns_shader.c \
	src/ns_wgsl.c \
	src/ns_vm_parse.c \
	src/ns_vm_eval.c \
	src/ns_vm_lib.c \
	src/ns_vm_print.c \
	src/ns_task.c \
	src/ns_type.c \
	src/ns_os.c \
	src/ns_profile.c \
	src/ns_fmt.c
NS_SCOPE_RT_OBJS = $(patsubst src/%.c,$(NS_SCOPE_RT_DIR)/%.o,$(NS_SCOPE_RT_SRCS))
NS_VIEW_OBJS = $(NS_BINDIR)/lib/view.o
NS_GPU_OBJS = $(NS_BINDIR)/lib/gpu.o
NS_UI_OBJS = $(NS_BINDIR)/lib/ui.o
NS_AUDIO_OBJS =
NS_ZLIB_SRCS = $(wildcard $(NS_ZLIB_DIR)/*.c)
NS_ZLIB_OBJS = $(NS_ZLIB_SRCS:$(NS_ZLIB_DIR)/%.c=$(NS_ZLIB_OBJDIR)/%.o)
NS_COMPRESS_OBJS = $(NS_BINDIR)/lib/compress.o $(NS_ZLIB_OBJS)

ifeq ($(NS_OS), $(NS_LINUX))
	NS_IO_OBJS += $(NS_BINDIR)/lib/io.image.linux.o
	NS_OS_OBJS += $(NS_BINDIR)/lib/os.linux.o
	NS_VIEW_OBJS += $(NS_BINDIR)/lib/view.linux.o $(NS_BINDIR)/lib/xdg-shell-protocol.o
	NS_GPU_OBJS += $(NS_BINDIR)/lib/gpu.vulkan.o
else ifeq ($(NS_OS), $(NS_DARWIN))
	NS_IO_OBJS += $(NS_BINDIR)/lib/io.image.apple.o
	NS_HTTP_OBJS += $(NS_BINDIR)/lib/http.apple.o
	NS_SCOPE_OBJS += $(NS_BINDIR)/lib/scope.apple.o
	NS_OS_OBJS += $(NS_BINDIR)/lib/os.osx.o $(NS_BINDIR)/lib/os.haptic.apple.o $(NS_BINDIR)/lib/os.motion.apple.o
	NS_VIEW_OBJS += $(NS_BINDIR)/lib/view.osx.o $(NS_BINDIR)/lib/view.gamepad.apple.o
	NS_GPU_OBJS += $(NS_BINDIR)/lib/gpu.metal.o
	NS_AUDIO_OBJS = $(NS_BINDIR)/lib/audio.apple.o
else ifeq ($(NS_OS), $(NS_WIN))
	NS_IO_OBJS += $(NS_BINDIR)/lib/io.image.win.o
	# A DLL cannot import from the ns executable, so the file helpers os.c
	# shares with the host are linked into the module itself.
	NS_OS_OBJS += $(NS_BINDIR)/lib/os.win.o $(NS_BINDIR)/src/ns_os.o $(NS_BINDIR)/src/ns_type.o
	NS_VIEW_OBJS += $(NS_BINDIR)/lib/view.win.o
	NS_GPU_OBJS += $(NS_BINDIR)/lib/gpu.dx12.o
endif

$(NS_IO_OBJS): lib/include/io.internal.h

# The adapter itself sees the zlib headers, and must be built with the same
# Z_PREFIX renaming as the zlib objects it links against.
$(NS_BINDIR)/lib/compress.o: lib/src/compress.c $(NS_HEADERS) $(NS_LIB_HEADERS) $(NS_ZLIB_HEADERS) | $(NS_DIRS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c -fPIC $(NS_LIB_DEBUG_FLAG) $(NS_LIB_OPT_FLAG) $< -o $@ $(NS_LIB_INC) $(NS_ZLIB_INC) $(NS_ZLIB_DEF) $(NS_CFLAGS)

NS_STD_SHARED = \
	$(NS_IO_DYLIB) \
	$(NS_OS_DYLIB) \
	$(NS_NET_DYLIB) \
	$(NS_HTTP_DYLIB) \
	$(NS_WASM_DEV_DYLIB) \
	$(NS_GPU_DYLIB) \
	$(NS_VIEW_DYLIB) \
	$(NS_UI_DYLIB) \
	$(NS_SCOPE_DYLIB) \
	$(NS_COMPRESS_DYLIB)

NS_STD_STATIC = \
	$(NS_IO_STATIC) \
	$(NS_OS_STATIC) \
	$(NS_NET_STATIC) \
	$(NS_HTTP_STATIC) \
	$(NS_WASM_DEV_STATIC) \
	$(NS_GPU_STATIC) \
	$(NS_VIEW_STATIC) \
	$(NS_UI_STATIC) \
	$(NS_SCOPE_STATIC) \
	$(NS_COMPRESS_STATIC)

ifeq ($(NS_OS), $(NS_DARWIN))
	NS_STD_SHARED += $(NS_AUDIO_DYLIB)
	NS_STD_STATIC += $(NS_AUDIO_STATIC)
else
	# Other hosts keep the module resolvable with a silent stub, so a program
	# written for Apple audio still links and runs.
	NS_AUDIO_OBJS = $(NS_BINDIR)/lib/audio.stub.o
	NS_STD_SHARED += $(NS_AUDIO_DYLIB)
	NS_STD_STATIC += $(NS_AUDIO_STATIC)
endif

std: $(NS_STD_SHARED) $(NS_STD_STATIC)

shared: $(NS_STD_SHARED)

.PHONY: static
static: $(NS_STD_STATIC)

.PHONY: zlib compress_deps
zlib: $(NS_HOST)
	$(NS_RUN) $(NS_ZLIB_SCRIPT)

compress_deps: zlib

$(NS_ZLIB_OBJDIR):
	$(Q)$(NS_MKDIR) $@

$(NS_ZLIB_OBJDIR)/%.o: $(NS_ZLIB_DIR)/%.c $(NS_ZLIB_HEADERS) | $(NS_ZLIB_OBJDIR)
	$(Q)$(call ns_step,CC,$<,hide) $(NS_CC) -c -fPIC $(NS_LIB_DEBUG_FLAG) $(NS_LIB_OPT_FLAG) -fvisibility=hidden $< -o $@ $(NS_ZLIB_INC) $(NS_ZLIB_DEF) $(NS_PLATFORM_DEF) -Wno-error

$(NS_IO_DYLIB): $(NS_IO_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $^ -o $@ $(NS_IO_DYLIB_DEPS)

$(NS_OS_DYLIB): $(NS_OS_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $^ -o $@ $(NS_OS_DYLIB_DEPS)

$(NS_NET_DYLIB): $(NS_NET_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $^ -o $@ $(NS_DYLIB_DEPS)

$(NS_BINDIR)/lib/http.apple.o: lib/src/http.apple.m $(NS_HEADERS) $(NS_LIB_HEADERS) | $(NS_DIRS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c -fPIC -fobjc-arc $(NS_LIB_DEBUG_FLAG) $< -o $@ $(NS_LIB_INC) $(NS_CFLAGS)

$(NS_HTTP_DYLIB): $(NS_HTTP_OBJS) $(NS_NET_DYLIB) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $(NS_HTTP_OBJS) $(NS_NET_DYLIB) -o $@ $(NS_HTTP_DYLIB_DEPS)

$(NS_WASM_DEV_DYLIB): $(NS_WASM_DEV_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $^ -o $@ $(NS_DYLIB_DEPS)

$(NS_SCOPE_RT_DIR):
	$(Q)$(NS_MKDIR) $@

$(NS_SCOPE_RT_DIR)/%.o: src/%.c $(NS_HEADERS) | $(NS_SCOPE_RT_DIR)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c -fPIC -fvisibility=hidden $(NS_LIB_DEBUG_FLAG) $< -o $@ $(NS_INC) $(NS_CFLAGS)

$(NS_BINDIR)/lib/scope.apple.o: lib/src/scope.apple.m $(NS_HEADERS) $(NS_LIB_HEADERS) | $(NS_DIRS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c -fPIC -fobjc-arc $(NS_LIB_DEBUG_FLAG) $< -o $@ $(NS_LIB_INC) $(NS_CFLAGS)

NS_SCOPE_DYLIB_DEPS = $(NS_HTTP_DYLIB_DEPS)
ifeq ($(NS_OS), $(NS_LINUX))
	NS_SCOPE_DYLIB_DEPS += -Wl,--allow-shlib-undefined
endif

$(NS_SCOPE_DYLIB): $(NS_SCOPE_OBJS) $(NS_SCOPE_RT_OBJS) $(NS_VIEW_DYLIB) $(NS_GPU_DYLIB) $(NS_UI_DYLIB) $(NS_OS_DYLIB) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $(NS_SCOPE_OBJS) $(NS_SCOPE_RT_OBJS) $(NS_VIEW_DYLIB) $(NS_GPU_DYLIB) $(NS_UI_DYLIB) $(NS_OS_DYLIB) -o $@ $(NS_SCOPE_DYLIB_DEPS)

$(NS_SCOPE_STATIC): $(NS_SCOPE_OBJS) $(NS_SCOPE_RT_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^

$(NS_GPU_DYLIB): $(NS_GPU_OBJS) $(if $(filter $(NS_WIN),$(NS_OS)),$(NS_VIEW_DYLIB),) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $(NS_GPU_OBJS) $(if $(filter $(NS_WIN),$(NS_OS)),$(NS_VIEW_DYLIB),) -o $@ $(NS_GPU_DYLIB_DEPS)

$(NS_VIEW_DYLIB): $(NS_VIEW_OBJS) $(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_GPU_DYLIB),) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $(NS_VIEW_OBJS) $(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_GPU_DYLIB),) -o $@ $(NS_VIEW_DYLIB_DEPS)

$(NS_UI_DYLIB): $(NS_UI_OBJS) $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $(NS_UI_OBJS) $(NS_IO_DYLIB) $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) $(NS_COMPRESS_DYLIB) -o $@ $(NS_UI_DYLIB_DEPS)

$(NS_AUDIO_DYLIB): $(NS_AUDIO_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $^ -o $@ $(NS_AUDIO_DYLIB_DEPS)

$(NS_IO_STATIC): $(NS_IO_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
$(NS_OS_STATIC): $(NS_OS_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
$(NS_NET_STATIC): $(NS_NET_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
$(NS_HTTP_STATIC): $(NS_HTTP_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
$(NS_WASM_DEV_STATIC): $(NS_WASM_DEV_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
$(NS_GPU_STATIC): $(NS_GPU_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
$(NS_VIEW_STATIC): $(NS_VIEW_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
$(NS_UI_STATIC): $(NS_UI_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
$(NS_AUDIO_STATIC): $(NS_AUDIO_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^

# The source wildcards above are expanded before the download runs, so the first
# build downloads the sources and then re-enters make to pick them up.
ifeq ($(NS_COMPRESS_PRESENT),)
$(NS_COMPRESS_DYLIB): compress_deps | $(NS_BINDIR)
	$(MAKE) $@
else
$(NS_COMPRESS_DYLIB): $(NS_COMPRESS_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $(NS_COMPRESS_OBJS) -o $@ $(NS_DYLIB_DEPS)
endif

ifeq ($(NS_COMPRESS_PRESENT),)
$(NS_COMPRESS_STATIC): compress_deps | $(NS_BINDIR)
	$(MAKE) $@
else
$(NS_COMPRESS_STATIC): $(NS_COMPRESS_OBJS) | $(NS_BINDIR)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
endif

# Desktop capture/window services stay out of the language runtime.
NS_DESKTOP_DYLIB = $(NS_BINDIR)/desktop$(NS_DYLIB_SUFFIX)
NS_DESKTOP_STATIC = $(NS_BINDIR)/libdesktop.a
NS_STD_SHARED += $(NS_DESKTOP_DYLIB)
NS_STD_STATIC += $(NS_DESKTOP_STATIC)
ifeq ($(NS_OS), $(NS_DARWIN))
NS_DESKTOP_OBJ = $(NS_BINDIR)/lib/desktop.osx.o
NS_DESKTOP_DEPS = $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) -framework Cocoa -framework ScreenCaptureKit -framework ApplicationServices -framework Carbon -framework CoreMedia -framework CoreVideo
$(NS_DESKTOP_OBJ): lib/src/desktop.osx.m $(NS_HEADERS) $(NS_LIB_HEADERS) | $(NS_DIRS)
	$(Q)$(call ns_step,CC,$<,quiet) $(NS_CC) -c -fPIC -fobjc-arc $(NS_LIB_DEBUG_FLAG) $< -o $@ $(NS_LIB_INC) $(NS_CFLAGS) -Wno-deprecated-declarations
else ifeq ($(NS_OS), $(NS_WIN))
NS_DESKTOP_OBJ = $(NS_BINDIR)/lib/desktop.win.o
NS_DESKTOP_DEPS = $(NS_GPU_DYLIB) $(NS_VIEW_DYLIB) -luser32 -lgdi32 -lshell32 -lole32 -lcomdlg32 -ladvapi32 -luuid
else
NS_DESKTOP_OBJ = $(NS_BINDIR)/lib/desktop.stub.o
endif
$(NS_DESKTOP_DYLIB): $(NS_DESKTOP_OBJ) $(if $(filter $(NS_DARWIN),$(NS_OS)),$(NS_GPU_DYLIB) $(NS_VIEW_DYLIB),) $(if $(filter $(NS_WIN),$(NS_OS)),$(NS_GPU_DYLIB) $(NS_VIEW_DYLIB),)
	$(Q)$(call ns_step,LINK,$@,show) $(NS_CC) $(NS_DYLIB_CREATE) $(NS_DYLIB_COMMON) $(NS_DESKTOP_OBJ) -o $@ $(NS_DESKTOP_DEPS)
$(NS_DESKTOP_STATIC): $(NS_DESKTOP_OBJ)
	$(Q)$(call ns_step,AR,$@,hide) $(NS_AR) rcs $@ $^
std: $(NS_DESKTOP_DYLIB) $(NS_DESKTOP_STATIC)
shared: $(NS_DESKTOP_DYLIB)
static: $(NS_DESKTOP_STATIC)
