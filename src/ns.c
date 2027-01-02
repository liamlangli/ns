#include <limits.h>
#include <ctype.h>
#include "ns.h"
#include "ns_ast.h"
#include "ns_token.h"
#include "ns_type.h"
#include "ns_vm.h"
#include "ns_os.h"
#include "ns_asm.h"
#include "ns_pe.h"
#include "ns_coff.h"
#include "ns_elf.h"
#include "ns_shader.h"
#include "ns_wgsl.h"
#include "ns_profile.h"
#include "ns_project.h"
#include "ns_build_cache.h"
#include "ns_lint.h"
#include "ns_ssa.h"
#include "ns_cpu.h"
#include "ns_native_rt.h"
#include "ns_agents_md.h"
#include "ns_version.h"
#include "ns_sha256_core.h"
#include "ns_incremental.h"

#if defined(_WIN32)
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#include <time.h>
#ifndef X_OK
#define X_OK 0
#endif
#ifndef access
#define access _access
#endif
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#if defined(__APPLE__) && defined(__x86_64__)
#include <sys/sysctl.h>
#endif
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#include "ns_file.h"

#if defined(NS_DARWIN)
#include <mach-o/dyld.h>
#endif

#define NS_MANIFEST_SCHEMA_CURRENT "ns.mod/v2"
#define NS_MANIFEST_SCHEMA_V1 "ns.mod/v1"
#define NS_MANIFEST_SCHEMA_LEGACY "ns.mod/v0"
#define NS_WASM_DEFAULT_PORT 9001
#if defined(_WIN32)
#define NS_COOK_TOOL "ns_cook.exe"
#else
#define NS_COOK_TOOL "ns_cook"
#endif

static ns_vm vm = {0};
static ns_ast_ctx ctx = {0};

// `--target` for this process. A named [[targets]] platform wins over it;
// `ns build` with no name skips a foreign platform unless this is set.
static ns_str ns_cli_build_target = {0};
static ns_bool ns_require_native;
static ns_bool ns_web_nsc;
static void ns_setenv(const char *name, const char *value);
static ns_bool ns_cli_build_target_set = false;

static ns_return_ptr ns_ssa_build_for_cli(ns_ast_ctx *ast) {
    return ns_ssa_build_with_runtime_paths(ast, vm.ref_path, vm.lib_path, vm.lib_fallback_path);
}

static ns_return_ptr ns_ssa_build_native_for_cli(ns_ast_ctx *ast) {
    return ns_ssa_build_with_runtime_paths_options(ast, vm.ref_path, vm.lib_path,
                                                   vm.lib_fallback_path, false);
}

typedef struct ns_compile_option_t {
    ns_bool tokenize_only: 2;
    ns_bool ast_only: 2;
    ns_bool ssa_only: 2;
    ns_bool aarch_only: 2;
    ns_bool amd64_only: 2;
    ns_bool macho_obj_only: 2;
    ns_bool elf_obj_only: 2;
    ns_bool wasm_only: 2;
    ns_bool pe_only: 2;
    ns_bool cpu: 2;      // `--cpu`: lower to ns_cpu code; with run, interpret that instead of the AST
    ns_bool cpu_dis: 2;  // `--cpu-dis`: print the ns_cpu code of a source file or image
    ns_bool symbol_only: 2;
    ns_bool show_version: 2;
    ns_bool show_help: 2;
    ns_bool profile: 2; // write a profile and print a colored hot-path summary
    ns_bool profile_cmd: 2; // `ns profile [path]` - CLI run with profiling
    ns_bool run: 2;     // `ns run <file>`  - compile project scope and execute
    ns_bool test: 2;    // `ns test <path>` - compile and run test entries
    ns_bool check: 2;   // `ns check [path|target]`
    ns_bool check_json: 2;
    ns_bool build: 2;   // `ns build <path>` - compile project scope to an artifact
    ns_bool force: 2;   // `--force` - rebuild even when the recorded inputs are unchanged
    ns_bool clean: 2;   // `ns clean [path]` - remove the files a build generates
    ns_bool project: 2; // `ns project <path>` - generate a native IDE project
    ns_bool init: 2;    // `ns init [path]` - scaffold an ns project in place
    ns_bool create: 2;  // `ns create <name>` - scaffold an ns project in a new folder
    ns_bool update: 2;  // `ns update [path]` - migrate project metadata to the current format
    ns_bool upgrade: 2; // `ns upgrade` - install the latest release of ns
    ns_bool upgrade_core: 2;   // `ns upgrade --core` - install only ns-core
    ns_bool lint: 2;    // `ns lint [path]` - report style findings
    ns_bool lint_fix: 2; // `ns lint_fix [path]` - rewrite the fixable findings
    ns_bool shader_only: 2; // `ns --shader <target> <file>` - transpile shader fns
    ns_bool shader_bin: 2;  // also compile the emitted source with the platform toolchain
    u8 build_kind;      // 0 auto, 1 executable, 2 library, 3 app, 4 ns_cpu image
    i32 positional_count;
    i32 program_argc;
    i8 **program_argv;
    ns_str debug_session;
    ns_str shader_target;
    ns_str entry;
    ns_str output;
    ns_str strtab;
    ns_str macho_platform;
    ns_bool embed_main;
    ns_str build_target; // `--target` triple, empty for the host
    ns_str filename;
    ns_str upgrade_version;
    i32 port;
    ns_bool port_set;
} ns_compile_option_t;

ns_compile_option_t parse_options(i32 argc, i8** argv) {
    ns_compile_option_t option = {0};
    for (i32 i = 1; i < argc; i++) {
        if (i == 1 && strcmp(argv[i], "run") == 0) {
            option.run = true;
        } else if (i == 1 && strcmp(argv[i], "test") == 0) {
            option.test = true;
        } else if (i == 1 && strcmp(argv[i], "check") == 0) {
            option.check = true;
        } else if (option.check && strcmp(argv[i], "--json") == 0) {
            option.check_json = true;
        } else if (i == 1 && strcmp(argv[i], "build") == 0) {
            option.build = true;
        } else if (i == 1 && strcmp(argv[i], "clean") == 0) {
            option.clean = true;
        } else if (i == 1 && strcmp(argv[i], "project") == 0) {
            option.project = true;
        } else if (i == 1 && strcmp(argv[i], "init") == 0) {
            option.init = true;
        } else if (i == 1 && strcmp(argv[i], "create") == 0) {
            option.create = true;
        } else if (i == 1 && strcmp(argv[i], "update") == 0) {
            option.update = true;
        } else if (i == 1 && strcmp(argv[i], "upgrade") == 0) {
            option.upgrade = true;
        } else if (option.upgrade && strcmp(argv[i], "--version") == 0) {
            if (i + 1 >= argc) ns_exit(1, "usage", "--version needs a version.\n");
            i++;
            option.upgrade_version = ns_str_cstr(argv[i]);
        } else if (option.upgrade && strcmp(argv[i], "--core") == 0) {
            option.upgrade_core = true;
        } else if (i == 1 && strcmp(argv[i], "profile") == 0) {
            option.profile_cmd = true;
            option.profile = true;
        } else if (i == 1 && strcmp(argv[i], "lint") == 0) {
            option.lint = true;
        } else if (i == 1 && (strcmp(argv[i], "lint_fix") == 0 || strcmp(argv[i], "lint-fix") == 0)) {
            option.lint = true;
            option.lint_fix = true;
        } else if (strcmp(argv[i], "--fix") == 0) {
            option.lint_fix = true;
        } else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--token") == 0) {
            option.tokenize_only = true;
        } else if (strcmp(argv[i], "-a") == 0 || strcmp(argv[i], "--ast") == 0) {
            option.ast_only = true;
        } else if (strcmp(argv[i], "--ssa") == 0) {
            option.ssa_only = true;
        } else if (strcmp(argv[i], "--aarch") == 0) {
            option.aarch_only = true;
        } else if (strcmp(argv[i], "--amd64") == 0) {
            option.amd64_only = true;
        } else if (strcmp(argv[i], "--elf-o") == 0 || strcmp(argv[i], "--elf-obj") == 0) {
            option.elf_obj_only = true;
        } else if (strcmp(argv[i], "--macho-o") == 0 || strcmp(argv[i], "--macho-obj") == 0) {
            option.macho_obj_only = true;
        } else if (strcmp(argv[i], "--embed-main") == 0) {
            option.embed_main = true;
        } else if (strcmp(argv[i], "--strtab") == 0) {
            if (i + 1 >= argc) ns_exit(1, "usage", "--strtab needs a path.\n");
            option.strtab = ns_str_cstr(argv[i + 1]);
            i++;
        } else if (strcmp(argv[i], "--macho-platform") == 0) {
            if (i + 1 >= argc) ns_exit(1, "usage", "--macho-platform needs a name.\n");
            option.macho_platform = ns_str_cstr(argv[i + 1]);
            i++;
        } else if (strcmp(argv[i], "--wasm") == 0) {
            option.wasm_only = true;
        } else if (strcmp(argv[i], "--pe") == 0) {
            option.pe_only = true;
        } else if (strcmp(argv[i], "--debug-session") == 0) {
            if (++i >= argc) ns_exit(1, "usage", "--debug-session needs a directory.\n");
            option.debug_session = ns_str_cstr(argv[i]);
        } else if (strcmp(argv[i], "--require-native") == 0) {
            ns_require_native = true;
        } else if (strcmp(argv[i], "--cpu") == 0) {
            option.cpu = true;
        } else if (strcmp(argv[i], "--cpu-dis") == 0) {
            option.cpu_dis = true;
        } else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--symbol") == 0) {
            option.symbol_only = true;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            option.show_version = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            option.show_help = true;
        } else if (strcmp(argv[i], "--profile") == 0) {
            option.profile = true;
        } else if (strcmp(argv[i], "--force") == 0) {
            option.force = true;
        } else if (strcmp(argv[i], "--exe") == 0) {
            option.build_kind = 1;
        } else if (strcmp(argv[i], "--app") == 0) {
            option.build_kind = 3;
        } else if (strcmp(argv[i], "--lib") == 0 || strcmp(argv[i], "--library") == 0) {
            option.build_kind = 2;
        } else if (strcmp(argv[i], "--target") == 0) {
            if (i + 1 >= argc) ns_exit(1, "usage", "--target needs a triple.\n");
            option.build_target = ns_str_cstr(argv[i + 1]);
            i++;
        } else if (strcmp(argv[i], "--shader") == 0) {
            option.shader_only = true;
            if (i + 1 < argc) { i++; option.shader_target = ns_str_cstr(argv[i]); } // ns_str_cstr is a macro: no argv[++i]
        } else if (strcmp(argv[i], "--entry") == 0) {
            if (i + 1 < argc) { i++; option.entry = ns_str_cstr(argv[i]); }
        } else if (strcmp(argv[i], "--shader-bin") == 0) {
            option.shader_bin = true;
        } else if (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) {
            if (i + 1 >= argc) ns_exit(1, "usage", "%s needs a path.\n", argv[i]);
            option.output = ns_str_cstr(argv[i + 1]);
            i++;
        } else if (strcmp(argv[i], "--port") == 0) {
            if (i + 1 >= argc) ns_exit(1, "usage", "--port needs a number.\n");
            char *end = ns_null;
            long port = strtol(argv[++i], &end, 10);
            if (!end || *end || port < 0 || port > 65535) ns_exit(1, "usage", "invalid port %s.\n", argv[i]);
            option.port = (i32)port;
            option.port_set = true;
        } else if (strcmp(argv[i], "--") == 0 && (option.run || option.profile_cmd)) {
            // Everything after `--` is for the program, including a missing file.
            option.program_argv = &argv[i + 1];
            option.program_argc = argc - i - 1;
            break;
        } else {
            if (option.filename.len == 0) {
                option.filename = ns_str_cstr(argv[i]); // unmatched argument is treated as filename
                option.positional_count++;
                // `ns run` / `ns profile` take one file or target; the rest is
                // published as NS_ARGC / NS_ARG0... for the program to read.
                if (option.run || option.profile_cmd) {
                    option.program_argv = &argv[i + 1];
                    option.program_argc = argc - i - 1;
                    if (option.program_argc > 0 && strcmp(option.program_argv[0], "--") == 0) {
                        option.program_argv++;
                        option.program_argc--;
                    }
                    break;
                }
            } else {
                option.positional_count++;
            }
        }
    }
    return option;
}

static void ns_help(ns_bool nsc) {
    const char *tool = nsc ? "nsc" : "ns";
    ns_asm_target target;
    ns_asm_get_current_target(&target);
    ns_str arch = ns_arch_str(target.arch);
    ns_str os = ns_os_str(target.os);

    ns_info("usage", "%s [option] [file.ns]\n", tool);
    printf("target: %.*s-%.*s\n", arch.len, arch.data, os.len, os.data);
    printf("  %s                start the interactive REPL with no arguments\n", tool);
    printf("  -t --token        tokenize only\n");
    printf("  -a --ast          parse ast only\n");
    printf("  --ssa             lower ast to ssa blocks\n");
    printf("  --aarch           lower ssa to aarch64 machine words\n");
    printf("  --amd64           lower ssa to amd64 machine bytes\n");
    printf("  --macho-o         emit mach-o object file (.o, arm64)\n");
    printf("  --elf-o           emit elf object file (.o, amd64)\n");
    printf("  --embed-main      with --macho-o, export fn main as ns_program_main\n");
    printf("  --strtab <path>   with --macho-o or --elf-o, write the string-table constructor\n");
    printf("  --macho-platform  with --macho-o, Xcode PLATFORM_NAME for LC_BUILD_VERSION\n");
    printf("  --wasm            emit webassembly module (.wasm)\n");
    printf("  --cpu             emit an ns_cpu bytecode image (.nsc, default .bin/a.nsc);\n");
    printf("                    with run, execute on the ns_cpu interpreter instead\n");
    printf("  --debug-session <dir>  run with Lens source-breakpoint protocol\n");
    printf("  --cpu-dis         print the ns_cpu code of a .ns file or .nsc image\n");
    printf("  --shader <target> transpile shader fns to msl | glsl | gles | hlsl | wgsl source\n");
    printf("  --entry <name>    shader entry fn (default: every vs_*/fs_*/ps_*/cs_* fn)\n");
    printf("  --shader-bin      also compile the shader source when the platform\n");
    printf("                    toolchain is installed (xcrun metal / glslc / dxc)\n");
    printf("  -s --symbol       print symbol table\n");
    printf("  -v --version      show version\n");
    printf("  -h --help         show this help\n");
    printf("  --profile         profile execution or build phases; writes .bin/ns.profile\n");
    printf("                    and print a hot-path summary\n");
    printf("  -o --output       output path\n");
    printf("\ncommands:\n");
    printf("  init [path]       scaffold an ns project in place (default: cwd)\n");
    printf("                    writes ns.mod, src/main.ns, README.md, AGENTS.md and .gitignore\n");
    printf("  create <name>     scaffold an ns project in a new <name> folder\n");
    printf("  update [path]     migrate ns.mod, refresh support files and generated ns dependencies\n");
    printf("  upgrade           upgrade the installed ns SDK to the latest release (full SDK)\n");
    printf("       --version <v>  install a specific release version\n");
    printf("       --force        reinstall even when already on that version\n");
    printf("       --core         install only ns-core (skip apps, assets, ns-rt and post-install)\n");
    printf("  run  [file|target] [args...] run source directly, or a target's mode\n");
    if (nsc) {
        printf("                    nsc run compiles source to NSCPU or runs a .nsc image\n");
    } else {
        printf("                    target = \"exec\" builds and launches a native binary;\n");
        printf("                    a .nsc image runs on the ns_cpu interpreter; so does\n");
        printf("                    source with --cpu (ns run --cpu [file|target])\n");
    }
    printf("                    wasm projects build and serve .bin/\n");
    printf("                    a bare name selects a [[targets]] entry of ns.mod\n");
    printf("                    arguments after the file or target become NS_ARG0...\n");
    printf("       --require-native  require a host exec target and launch its binary (before target)\n");
    printf("       --port <n>    wasm server port (default 9001; 0 chooses an available port)\n");
    printf("  profile [path]    run like `%s run` with profiling; print a CLI hot-path summary\n", tool);
    printf("                    the report is written to .bin/ns.profile\n");
    printf("  <app> [args...]   any other word that names no file opens the installed\n");
    printf("                    nscode app ns_<app> or <app> beside %s (`%s lens`, `%s cook`)\n", tool, tool, tool);
    printf("  test [path]       run <project>/test/*_test.ns, a test file, or a test dir\n");
    printf("                    --cpu runs each entry on the ns_cpu interpreter\n");
    printf("                    a .nsc test image runs directly and checks main's status\n");
    printf("  check [path|target] check a file or the selected project entry without running it\n");
    printf("       --target <eval|native|cpu|wasm>  override the manifest mode\n");
    printf("       --json     print compiler diagnostics as JSON\n");
    if (nsc) {
        printf("  build [path|target] nsc build writes an NSCPU image or a WebAssembly bundle\n");
        printf("                    --cpu, --gpu and --verify select the compilation backend\n");
    } else {
        printf("  build [path|target] compile and link a script/module to an executable or static lib\n");
        printf("                    uses ns.mod type when path is omitted or a module dir\n");
        printf("                    type app | cli | library picks app | executable | .a\n");
    }
    printf("                    builds every [[targets]] table; a bare name builds one\n");
    printf("                    defaults to .bin/ or .bin/<target>/ for named targets\n");
    printf("                    --exe/--app or --lib/--library can force artifact type\n");
    printf("                    --cpu writes an ns_cpu image .bin/<name>.nsc instead\n");
    printf("                    --target x86_64-linux-gnu cross-compiles a native build\n");
    printf("  cook [path]       cook an app's textures into --output <dir>\n");
    printf("                    --platform <ios|macos|windows|linux|android|visionos|wasm|wasm_mobile|web>\n");
    printf("                    web builds matching bc/ and astc/ texture packs for WebGPU\n");
    printf("                    uses ns_cook beside ns (Xcode textureconverter for Apple ASTC)\n");
    printf("  clean [path]      remove .bin/ and the profiles a build generates\n");
    printf("                    keeps .bin/ns_lens, the open project's ns_lens state\n");
    printf("  project [path]    generate a native IDE project from ns.mod\n");
    printf("                    Darwin: .bin/<name>.xcodeproj; Windows: .bin/<name>.sln\n");
    printf("  lint [path]       check the style of a file, a directory or the whole project\n");
    printf("  lint_fix [path]   rewrite the fixable findings in place (`%s lint --fix`)\n", tool);
    printf("                    rules come from the [lint] table of ns.mod\n");

}

static const char *ns_version_string(void) {
#ifdef NS_VERSION_STRING
    if (NS_VERSION_STRING[0] != '\0') return NS_VERSION_STRING;
#endif
    static char fallback[32];
    snprintf(fallback, sizeof(fallback), "v%d.%d", (int)VERSION_MAJOR, (int)VERSION_MINOR);
    return fallback;
}

void ns_version() {
    ns_info("nanoscript", "%s\n", ns_version_string());
}

static f64 ns_profile_start_ms = 0.0;
static i32 ns_profile_argc = 0;
static i8 **ns_profile_argv = ns_null;
static ns_bool ns_profile_registered = false;
static ns_bool ns_profile_written = false;
static ns_str ns_profile_output_path = {0};

static void ns_mkdir_p(ns_str dir);
static ns_str ns_path_dirname_safe(ns_str path);

// A profile always lands in a `.bin/` directory, never beside the sources, so
// create the directory the report is about to be written into.
static void ns_profile_ensure_output_dir(const char *path) {
    ns_str dir = ns_path_dirname_safe(ns_str_cstr(path));
    ns_mkdir_p(dir);
    ns_str_free(dir);
}

static void ns_profile_emit(f64 start_ms, i32 argc, i8 **argv) {
    if (ns_profile_written) return;
    ns_profile_written = true;

    f64 elapsed_ms = ns_profile_now_ms() - start_ms;
    // Without a resolved project scope the report still goes to `.bin/`, taken
    // relative to the working directory the command ran in.
    const char *path = ns_profile_output_path.data ? ns_profile_output_path.data : NS_PROJECT_OUTPUT_DIR "/ns.profile";
    ns_profile_ensure_output_dir(path);
    FILE *f = fopen(path, "w");
    if (!f) {
        ns_warn("profile", "failed to write %s.\n", path);
        return;
    }
    ns_profile_write_report(f, path, elapsed_ms, argc, argv);
    fclose(f);

    f64 ffi_ms = ns_profile.ffi_total_ms;
    f64 ffi_pct = elapsed_ms > 0.0 ? (ffi_ms / elapsed_ms) * 100.0 : 0.0;
    ns_info("profile", "wrote %s (%.3f ms total, %llu scopes, %llu ffi calls, %.3f ms / %.1f%% in ffi)\n",
            path, elapsed_ms, (unsigned long long)ns_profile.scope_calls,
            (unsigned long long)ns_profile.ffi_calls, ffi_ms, ffi_pct);
    ns_profile_print_summary(stdout, elapsed_ms);
}

static void ns_profile_emit_at_exit(void) {
    if (!ns_profile.enabled) return;
    ns_profile_emit(ns_profile_start_ms, ns_profile_argc, ns_profile_argv);
}

static void ns_profile_begin(i32 argc, i8 **argv) {
    ns_profile_reset();
    ns_profile_start_ms = ns_profile_now_ms();
    ns_profile_enable(ns_profile_start_ms);
    ns_profile_argc = argc;
    ns_profile_argv = argv;

    if (!ns_profile_registered) {
        if (atexit(ns_profile_emit_at_exit) != 0) {
            ns_warn("profile", "failed to register exit hook; profile only writes on normal return.\n");
        } else {
            ns_profile_registered = true;
        }
    }
}

// Build profiling uses the same nested scope model as interpreted functions,
// with a module label that keeps compiler phases distinct in the tables and
// viewer. Literal phase names remain valid until the report is written.
static f64 ns_build_profile_begin(const char *name) {
    if (!ns_profile.enabled) return 0.0;
    f64 start_ms = ns_profile_now_ms();
    ns_profile_scope_enter(ns_str_cstr((char *)name), ns_str_cstr("compiler"));
    return start_ms;
}

static void ns_build_profile_end(const char *name, f64 start_ms) {
    if (!ns_profile.enabled || start_ms == 0.0) return;
    f64 elapsed_ms = ns_profile_now_ms() - start_ms;
    ns_profile_record_scope(ns_str_cstr((char *)name), ns_str_cstr("compiler"), 0, start_ms, elapsed_ms);
}

void ns_exec_run(ns_str filename, i32 port, ns_bool port_set, ns_bool honor_link);

void ns_exec_tokenize(ns_str filename) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) { 
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }
    ns_token(source, filename);
}

void ns_exec_ast(ns_str filename) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) { 
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }
    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);
    ns_ast_ctx_print(&ctx, true);
}

void ns_exec_symbol(ns_str filename) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) { 
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }
    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    if (ns_return_is_error(ret)) ns_return_assert(ret);

    ret = ns_vm_parse(&vm, &ctx);
    if (ns_return_is_error(ret)) ns_return_assert(ret);
    ns_vm_symbol_print(&vm);
}

void ns_exec_ssa(ns_str filename) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) {
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }

    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);

    ns_return_ptr ssa_ret = ns_ssa_build_for_cli(&ctx);
    if (ns_return_is_error(ssa_ret)) ns_return_assert(ssa_ret);
    ns_ssa_module *m = ssa_ret.r;
    ns_ssa_print(m);
    ns_ssa_module_free(m);
}

void ns_exec_aarch(ns_str filename) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) {
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }

    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);

    ns_return_ptr ssa_ret = ns_ssa_build_native_for_cli(&ctx);
    if (ns_return_is_error(ssa_ret)) ns_return_assert(ssa_ret);
    ns_ssa_module *ssa = ssa_ret.r;

    ns_return_ptr bin_ret = ns_aarch_from_ssa(ssa);
    if (ns_return_is_error(bin_ret)) {
        ns_ssa_module_free(ssa);
        ns_return_assert(bin_ret);
    }

    ns_aarch_module_bin *bin = bin_ret.r;
    ns_aarch_print(bin);
    ns_aarch_free(bin);
    ns_ssa_module_free(ssa);
}

void ns_exec_amd64(ns_str filename) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) {
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }

    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);

    ns_return_ptr ssa_ret = ns_ssa_build_native_for_cli(&ctx);
    if (ns_return_is_error(ssa_ret)) ns_return_assert(ssa_ret);
    ns_ssa_module *ssa = ssa_ret.r;

    ns_return_ptr bin_ret = ns_amd64_from_ssa(ssa);
    if (ns_return_is_error(bin_ret)) {
        ns_ssa_module_free(ssa);
        ns_return_assert(bin_ret);
    }

    ns_amd64_module_bin *bin = bin_ret.r;
    ns_amd64_print(bin);
    ns_amd64_free(bin);
    ns_ssa_module_free(ssa);
}

// `ns_cpu`: lower merged source through SSA into a bytecode image. Returns
// NULL, having reported why, when the source does not compile.
static u8 *ns_cpu_try_image_from_source(ns_str source, ns_str filename, ns_line_loc *line_map) {
    ctx.line_map = line_map;
    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    if (ns_return_is_error(ret)) {
        ns_return_assert(ret);
        return ns_null;
    }
    ctx.cpu_target = true;
    ns_return_ptr ssa_ret = ns_ssa_build_native_for_cli(&ctx);
    ctx.cpu_target = false;
    if (ns_return_is_error(ssa_ret)) {
        ns_return_assert(ssa_ret);
        return ns_null;
    }
    ns_ssa_module *ssa = ssa_ret.r;
    ns_return_ptr image_ret = ns_cpu_image_from_ssa(ssa);
    ns_ssa_module_free(ssa);
    return ns_return_is_error(image_ret) ? ns_null : image_ret.r;
}

static u8 *ns_cpu_image_from_source(ns_str source, ns_str filename, ns_line_loc *line_map) {
    u8 *image = ns_cpu_try_image_from_source(source, filename, line_map);
    if (!image) ns_exit(1, "cpu", "failed to lower %.*s to ns_cpu code.\n", filename.len, filename.data);
    return image;
}

static ns_cpu_module *ns_cpu_try_load_for_cli(const u8 *image, szt size) {
    ns_cpu_host host = {0};
    host.lib_path = vm.lib_path;
    host.lib_fallback_path = vm.lib_fallback_path;
    ns_return_ptr loaded = ns_cpu_load(image, size, &host, ns_null);
    return ns_return_is_error(loaded) ? ns_null : loaded.r;
}

static ns_cpu_module *ns_cpu_load_for_cli(const u8 *image, szt size) {
    ns_cpu_module *m = ns_cpu_try_load_for_cli(image, size);
    if (!m) ns_exit(1, "cpu", "cannot load the ns_cpu image.\n");
    return m;
}

// `ns test --cpu`: the status main returns, or 1 when the entry does not
// compile, load or run to completion.
static i32 ns_cpu_test_source(ns_str source, ns_str filename, ns_line_loc *line_map) {
    u8 *image = ns_cpu_try_image_from_source(source, filename, line_map);
    if (!image) return 1;
    ns_cpu_module *m = ns_cpu_try_load_for_cli(image, ns_array_length(image));
    ns_array_free(image);
    if (!m) return 1;
    i64 status = 0;
    ns_return_bool ran = ns_cpu_run_main(m, &status);
    ns_cpu_unload(m);
    // Every entry of a test run shares this process's ns_rt heap, which never
    // shrinks: without a reset a long run exhausts its 4 GB of addresses. No
    // value of the unloaded program outlives it.
    ns_rt_reset();
    if (ns_return_is_error(ran)) return 1;
    return (i32)status;
}

// Load and run an image as `ns run` runs a program: module globals, then main.
// Only tests consume main's status. Ordinary runs fail only on a fault.
static i32 ns_cpu_run_image(const u8 *image, szt size) {
    ns_cpu_module *m = ns_cpu_load_for_cli(image, size);
    i64 status = 0;
    ns_return_bool ran = ns_cpu_run_main(m, &status);
    ns_cpu_unload(m);
    if (ns_return_is_error(ran)) exit(1);
    return (i32)status;
}

static void ns_exec_cpu_source(ns_str source, ns_str filename, ns_line_loc *line_map) {
    u8 *image = ns_cpu_image_from_source(source, filename, line_map);
    ns_cpu_run_image(image, ns_array_length(image));
    ns_array_free(image);
}

static u8 *ns_cpu_image_for_file(ns_str filename) {
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) ns_exit(1, "cpu", "empty file %.*s.\n", filename.len, filename.data);
    if (ns_cpu_image_is((const u8 *)source.data, (szt)source.len)) {
        u8 *image = ns_null;
        ns_array_set_length(image, source.len);
        memcpy(image, source.data, (szt)source.len);
        return image;
    }
    return ns_cpu_image_from_source(source, filename, ns_null);
}

static ns_str ns_default_cli_output(const char *path) {
    ns_mkdir_p(ns_str_cstr(NS_PROJECT_OUTPUT_DIR));
    return ns_str_cstr(path);
}

void ns_exec_cpu(ns_str filename, ns_str output) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    if (output.len == 0) output = ns_default_cli_output(NS_PROJECT_OUTPUT_DIR "/a.nsc");
    u8 *image = ns_cpu_image_for_file(filename);
    ns_return_bool wrote = ns_cpu_image_write(output, image, ns_array_length(image));
    if (ns_return_is_error(wrote)) ns_exit(1, "cpu", "cannot write %.*s.\n", output.len, output.data);
    ns_info("cpu", "image %.*s (%zu bytes)\n", output.len, output.data, (szt)ns_array_length(image));
    ns_array_free(image);
}

void ns_exec_cpu_dis(ns_str filename) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    u8 *image = ns_cpu_image_for_file(filename);
    ns_cpu_module *m = ns_cpu_load_for_cli(image, ns_array_length(image));
    ns_cpu_disasm(m);
    ns_cpu_unload(m);
    ns_array_free(image);
}

void ns_exec_macho_object(ns_str filename, ns_str output, ns_bool embed_main, ns_str strtab, ns_str platform) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) {
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }

    if (output.len == 0) {
        output = ns_default_cli_output(NS_PROJECT_OUTPUT_DIR "/a.out.o");
    }

    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);

    ns_return_ptr ssa_ret = ns_ssa_build_native_for_cli(&ctx);
    if (ns_return_is_error(ssa_ret)) ns_return_assert(ssa_ret);
    ns_ssa_module *ssa = ssa_ret.r;

    ns_return_bool emit_ret = ns_macho_emit_object_with_strtab(ssa, output, embed_main, platform, strtab);
    ns_ssa_module_free(ssa);
    if (ns_return_is_error(emit_ret)) ns_return_assert(emit_ret);

    ns_info("macho", "object %.*s\n", output.len, output.data);
}

void ns_exec_elf_object(ns_str filename, ns_str output, ns_str strtab) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) {
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }

    if (output.len == 0) {
        output = ns_default_cli_output(NS_PROJECT_OUTPUT_DIR "/a.out.o");
    }

    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);

    ns_return_ptr ssa_ret = ns_ssa_build_native_for_cli(&ctx);
    if (ns_return_is_error(ssa_ret)) ns_return_assert(ssa_ret);
    ns_ssa_module *ssa = ssa_ret.r;

    ns_return_bool emit_ret = ns_elf_emit_object_with_strtab(ssa, output, strtab);
    ns_ssa_module_free(ssa);
    if (ns_return_is_error(emit_ret)) ns_return_assert(emit_ret);

    ns_info("elf", "object %.*s\n", output.len, output.data);
}

void ns_exec_wasm(ns_str filename, ns_str output) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) {
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }

    if (output.len == 0) {
        output = ns_default_cli_output(NS_PROJECT_OUTPUT_DIR "/a.wasm");
    }

    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);

    ns_return_ptr ssa_ret = ns_ssa_build_for_cli(&ctx);
    if (ns_return_is_error(ssa_ret)) ns_return_assert(ssa_ret);
    ns_ssa_module *ssa = ssa_ret.r;

    ns_return_bool emit_ret = ns_wasm_emit(ssa, output);
    ns_ssa_module_free(ssa);
    if (ns_return_is_error(emit_ret)) ns_return_assert(emit_ret);

    ns_info("wasm", "output %.*s\n", output.len, output.data);
}

void ns_exec_pe(ns_str filename, ns_str output) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) {
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }

    if (output.len == 0) {
        output = ns_default_cli_output(NS_PROJECT_OUTPUT_DIR "/a.exe");
    }

    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);

    ns_return_ptr ssa_ret = ns_ssa_build_native_for_cli(&ctx);
    if (ns_return_is_error(ssa_ret)) ns_return_assert(ssa_ret);
    ns_ssa_module *ssa = ssa_ret.r;

    ns_return_bool emit_ret = ns_pe_emit(ssa, output, false);
    ns_ssa_module_free(ssa);
    if (ns_return_is_error(emit_ret)) ns_return_assert(emit_ret);

    ns_info("pe", "output %.*s\n", output.len, output.data);
}

// ---------------------------------------------------------------------------
// Scope-based project compile
// ---------------------------------------------------------------------------
// A manifest project is one translation unit: every .ns file below its source
// directory is linked recursively unless `exclude` in ns.mod removes it.
// Project-local `use` lines are therefore optional and are stripped when
// present; external imports (for example `use std`) are hoisted and deduped.
// A standalone file keeps the older sibling-module import behavior.

typedef struct ns_project_source {
    ns_str path;
    ns_str relative;
} ns_project_source;

typedef struct ns_linker {
    ns_str scope;          // directory used to resolve local modules
    ns_bool project_all;   // source set is complete; never pull excluded siblings
    ns_str *seen;          // module names already inlined (dedup)
    ns_str *local_names;   // module names supplied by the project source set
    ns_str *ext_seen;      // external lib names already emitted (dedup)
    ns_str body;           // accumulated module + entry bodies
    ns_str ext;            // accumulated external `use` lines
    ns_line_loc *body_map; // origin (file, line) for each emitted body line
    ns_line_loc *ext_map;  // origin (file, line) for each emitted external line
} ns_linker;

static ns_bool ns_name_in(ns_str *names, ns_str name) {
    for (i32 i = 0, l = ns_array_length(names); i < l; i++) {
        if (ns_str_equals(names[i], name)) return true;
    }
    return false;
}

static ns_bool ns_is_ident_char(i8 c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static ns_bool ns_str_has_suffix(ns_str s, const char *suffix) {
    i32 n = (i32)strlen(suffix);
    return s.len >= n && strncmp(s.data + s.len - n, suffix, n) == 0;
}

static ns_bool ns_is_dir(ns_str path);

static ns_str ns_path_dirname_safe(ns_str path) {
    for (i32 i = path.len - 1; i >= 0; i--) {
        if (path.data[i] == NS_PATH_SEPARATOR || path.data[i] == '/') {
            if (i == 0) return ns_str_cstr("/");
            return ns_str_slice(path, 0, i);
        }
    }
    return ns_str_cstr(".");
}

static ns_str ns_path_parent(ns_str dir) {
    if (dir.len == 0 || ns_str_equals(dir, ns_str_cstr(".")) || ns_str_equals(dir, ns_str_cstr("/"))) {
        return dir;
    }
    return ns_path_dirname_safe(dir);
}

static ns_bool ns_file_exists(ns_str path) {
    ns_str data = ns_os_read_file(path);
    if (data.data == ns_null) return false;
    ns_str_free(data);
    return true;
}

static ns_str ns_project_root(ns_str path) {
    ns_str dir = ns_is_dir(path) ? path : ns_path_dirname_safe(path);
    while (true) {
        ns_str manifest = ns_path_join(dir, ns_str_cstr("ns.mod"));
        ns_bool found = ns_file_exists(manifest);
        ns_str_free(manifest);
        if (found) return dir;

        ns_str parent = ns_path_parent(dir);
        if (ns_str_equals(parent, dir)) break;
        dir = parent;
    }
    ns_exit(1, "ns", "scope project requires ns.mod at project root for %.*s.\n", path.len, path.data);
    return ns_str_null;
}

static void ns_link_source(ns_linker *lk, ns_str src, ns_str file);

// Inline the local module `name` (resolved as `<scope>/<name>.ns`) once.
static void ns_link_module(ns_linker *lk, ns_str name, ns_str src, ns_str file) {
    if (ns_name_in(lk->seen, name)) return;
    ns_array_push(lk->seen, name);
    ns_link_source(lk, src, file);
}

// Append `src` to the merged body, recording each emitted line's origin
// (`file` + its 1-based line in that file) into the linker's source map so the
// merged translation unit can be mapped back for diagnostics. `line` counts
// every physical line in `src`, including the `use`/`mod` lines that are
// stripped, so it always matches the source file's real line numbers.
static void ns_link_source(ns_linker *lk, ns_str src, ns_str file) {
    i32 i = 0;
    i32 line = 0;
    while (i < src.len) {
        i32 ls = i;
        while (i < src.len && src.data[i] != '\n') i++;
        i32 le = i;            // line end (exclusive of '\n')
        if (i < src.len) i++;  // consume newline
        line++;                // 1-based physical line in `file`

        // first non-blank column of the line
        i32 t = ls;
        while (t < le && (src.data[t] == ' ' || src.data[t] == '\t' || src.data[t] == '\r')) t++;

        ns_bool is_use = (le - t >= 4) && strncmp(src.data + t, "use ", 4) == 0;
        ns_bool is_mod = (le - t >= 4) && strncmp(src.data + t, "mod ", 4) == 0;

        if (is_use) {
            i32 ns_s = t + 3;
            while (ns_s < le && (src.data[ns_s] == ' ' || src.data[ns_s] == '\t')) ns_s++;
            i32 ns_e = ns_s;
            while (ns_e < le && ns_is_ident_char(src.data[ns_e])) ns_e++;
            ns_str name = ns_str_slice(src, ns_s, ns_e);

            if (ns_name_in(lk->local_names, name)) {
                // Every local source is already part of the project
                // translation unit, so the import is redundant.
            } else if (!ns_name_in(lk->ext_seen, name)) {
                ns_str path = ns_str_null;
                ns_str mod_src = ns_str_null;
                if (!lk->project_all) {
                    path = ns_path_join(lk->scope, ns_str_concat(name, ns_str_cstr(".ns")));
                    mod_src = ns_os_read_file(path);
                }
                if (mod_src.data != ns_null) {
                    ns_link_module(lk, name, mod_src, path); // standalone sibling module
                } else {
                    ns_array_push(lk->ext_seen, name);   // external lib -> keep `use`
                    ns_str_append_len(&lk->ext, "use ", 4);
                    ns_str_append_len(&lk->ext, name.data, name.len);
                    ns_str_append_len(&lk->ext, "\n", 1);
                    ns_array_push(lk->ext_map, ((ns_line_loc){.f = file, .l = line}));
                }
            }
            continue; // the `use` line itself never reaches the merged body
        }

        if (is_mod) continue; // module markers are meaningless once inlined

        ns_str_append_len(&lk->body, src.data + ls, le - ls);
        ns_str_append_len(&lk->body, "\n", 1);
        ns_array_push(lk->body_map, ((ns_line_loc){.f = file, .l = line}));
    }
}

// Finish a linked translation unit (external `use`s hoisted to the top). The
// result is null-terminated and owns its buffer. When `out_map` is non-NULL it
// receives one source location per output line for diagnostic remapping.
static ns_str ns_link_finish(ns_linker *lk, ns_line_loc **out_map, ns_str **out_external_modules) {
    ns_str out = ns_str_null;
    if (lk->ext.len > 0) ns_str_append_len(&out, lk->ext.data, lk->ext.len);
    if (lk->body.len > 0) ns_str_append_len(&out, lk->body.data, lk->body.len);
    ns_array_push(out.data, '\0');
    out.dynamic = false; // backed by ns_array, freed at process exit

    // The map mirrors `out`: external `use` lines first, then the body lines.
    if (out_map != ns_null) {
        ns_line_loc *map = ns_null;
        for (i32 i = 0, l = ns_array_length(lk->ext_map); i < l; i++) ns_array_push(map, lk->ext_map[i]);
        for (i32 i = 0, l = ns_array_length(lk->body_map); i < l; i++) ns_array_push(map, lk->body_map[i]);
        *out_map = map;
    }

    if (out_external_modules != ns_null) {
        ns_str *modules = ns_null;
        for (i32 i = 0, l = ns_array_length(lk->ext_seen); i < l; i++) {
            ns_array_push(modules, ns_str_concat(lk->ext_seen[i], ns_str_cstr("")));
        }
        *out_external_modules = modules;
    }

    ns_str_free(lk->ext);
    ns_str_free(lk->body);
    ns_array_free(lk->seen);
    ns_array_free(lk->local_names);
    ns_array_free(lk->ext_seen);
    ns_array_free(lk->ext_map);
    ns_array_free(lk->body_map);
    return out;
}

static ns_str ns_project_link(ns_str scope, ns_str entry_src, ns_str entry_file,
                              ns_line_loc **out_map, ns_str **out_external_modules) {
    ns_linker lk = {0};
    lk.scope = scope.len > 0 ? scope : ns_str_cstr(".");
    ns_link_source(&lk, entry_src, entry_file);
    return ns_link_finish(&lk, out_map, out_external_modules);
}

// Absolute current working directory (heap-owned), or "." if it can't be read.
static ns_str ns_getcwd(void) {
    char buf[4096];
#if defined(_WIN32)
    if (!_getcwd(buf, sizeof(buf)) || strchr(buf, '?')) {
        // Narrow CRT paths lose non-ACP characters. Prefer a representable
        // short path when the volume supplies one, otherwise stay relative.
        wchar_t wide[4096], short_path[4096];
        DWORD n = GetCurrentDirectoryW(4096, wide);
        if (!n || n >= 4096) return ns_str_cstr(".");
        n = GetShortPathNameW(wide, short_path, 4096);
        if (!n || n >= 4096 || !WideCharToMultiByte(CP_ACP, 0, short_path, -1, buf,
                sizeof(buf), NULL, NULL) || strchr(buf, '?')) return ns_str_cstr(".");
    }
#else
    if (getcwd(buf, sizeof(buf)) == ns_null) return ns_str_cstr(".");
#endif
    return ns_str_concat(ns_str_cstr(buf), ns_str_cstr(""));
}

static ns_bool ns_path_is_absolute(ns_str path) {
    if (path.len == 0) return false;
#if defined(_WIN32)
    return path.data[0] == '\\' || path.data[0] == '/' ||
           (path.len >= 3 && path.data[1] == ':' && (path.data[2] == '\\' || path.data[2] == '/'));
#else
    return path.data[0] == '/';
#endif
}

static ns_str ns_path_resolve(ns_str root, ns_str path) {
    if (path.data == ns_null || path.len == 0) return ns_str_null;
    if (ns_path_is_absolute(path)) return ns_str_concat(path, ns_str_cstr(""));
    return ns_path_join(root, path);
}

// The top-level keys of a manifest: everything before its first `[table]` or
// `[[table]]` header. Restricting lookups to that slice keeps a key such as
// `name` or `target` inside a `[[targets]]` table from being read as the
// project-wide value.
static ns_str ns_manifest_head(ns_str src) {
    for (i32 i = 0; i < src.len;) {
        i32 ls = i;
        while (i < src.len && src.data[i] != '\n') i++;
        i32 t = ls;
        while (t < i && (src.data[t] == ' ' || src.data[t] == '\t')) t++;
        if (t < i && src.data[t] == '[') return (ns_str){.data = src.data, .len = ls};
        if (i < src.len) i++;
    }
    return src;
}

// Extract the first quoted string that follows `key =` in a TOML manifest.
// Handles both `key = "value"` and `key = ["value", ...]`; the key must be the
// first token on its line so `entry` never matches `entries`. Returns a
// heap-owned ns_str, or ns_str_null when the key is absent.
static ns_str ns_manifest_value(ns_str src, const char *key) {
    src = ns_manifest_head(src);
    i32 klen = (i32)strlen(key);
    i32 i = 0;
    while (i < src.len) {
        i32 ls = i;
        while (i < src.len && src.data[i] != '\n') i++;
        i32 le = i;
        if (i < src.len) i++;

        i32 t = ls;
        while (t < le && (src.data[t] == ' ' || src.data[t] == '\t' || src.data[t] == '\r')) t++;
        if (le - t < klen || strncmp(src.data + t, key, klen) != 0) continue;

        i32 p = t + klen;
        while (p < le && (src.data[p] == ' ' || src.data[p] == '\t')) p++;
        if (p >= le || src.data[p] != '=') continue; // not `key = ...`
        p++;

        while (p < le && src.data[p] != '"') p++; // first quote on the line
        if (p >= le) continue;
        i32 vs = ++p;
        while (p < le && src.data[p] != '"') p++;
        if (p >= le) continue;
        return ns_str_concat(ns_str_slice(src, vs, p), ns_str_cstr(""));
    }
    return ns_str_null;
}

// Return every quoted value assigned to a top-level TOML key. This is used for
// string arrays such as `exclude = ["generated.ns", "vendor/**"]`.
static ns_str *ns_manifest_values(ns_str src, const char *key) {
    src = ns_manifest_head(src);
    ns_str *values = ns_null;
    i32 klen = (i32)strlen(key);
    for (i32 i = 0; i < src.len;) {
        i32 ls = i;
        while (i < src.len && src.data[i] != '\n') i++;
        i32 le = i;
        if (i < src.len) i++;

        i32 p = ls;
        while (p < le && (src.data[p] == ' ' || src.data[p] == '\t' || src.data[p] == '\r')) p++;
        if (le - p < klen || strncmp(src.data + p, key, klen) != 0) continue;
        p += klen;
        while (p < le && (src.data[p] == ' ' || src.data[p] == '\t')) p++;
        if (p >= le || src.data[p++] != '=') continue;
        while (p < le && src.data[p] != '[' && src.data[p] != '"') p++;
        ns_bool array = p < le && src.data[p] == '[';
        if (array) p++;
        i32 end = array ? src.len : le;
        while (p < end) {
            if (array && src.data[p] == ']') break;
            if (!array && src.data[p] == '\n') break;
            if (src.data[p] != '"') { p++; continue; }
            i32 start = ++p;
            while (p < end && src.data[p] != '"') p++;
            if (p >= end) break;
            ns_array_push(values, ns_str_slice(src, start, p));
            p++;
        }
        break;
    }
    return values;
}

// ---------------------------------------------------------------------------
// `[[targets]]` manifest tables
// ---------------------------------------------------------------------------
// A manifest may declare several runnable targets, each with its own entry:
//
//   [[targets]]
//   name = "editor"
//   entry = "main.ns"
//   default = true
//
//   [[targets]]
//   name = "editor-web"
//   entry = "web_main.ns"
//   platform = "wasm"
//
// `ns run <name>` and `ns build <name>` select one by name; without a name the
// target marked `default = true`, otherwise the first declared one, is used.
// Every target keeps the project source set, minus the entries owned by the
// targets that were not selected, so each target declares its own `main`.
// How a target runs, the `target` key of ns.mod/v2:
//   eval  `ns run` interprets the source (the default)
//   exec  `ns run` builds native machine code and launches it; `target_os`
//         and `target_arch` pick a machine other than the host for `ns build`
//   emu   the program compiles to an ns_cpu image and runs on the ns_cpu
//         interpreter (doc/cpu.md), on the desktop and in a generated app
//   wasm  a browser bundle
// ns.mod/v1 spelled these as `link = true|false`, `platform = "<triple>"` and
// `target = "wasm"|"<triple>"`; both spellings are read, and `ns update`
// rewrites the old one.
typedef enum ns_run_mode {
    NS_RUN_EVAL = 0,
    NS_RUN_EXEC,
    NS_RUN_EMU,
    NS_RUN_WASM,
} ns_run_mode;

typedef struct ns_manifest_target {
    ns_str name;        // selector, and the default artifact name
    ns_str entry;       // entry source, relative to the manifest `source` dir
    ns_str type;        // app | library; inherits the top-level `type`
    ns_str platform;    // `target` as written (a mode, or a v1 triple / wasm)
    ns_str legacy_platform; // v1 `platform = "<triple>"`
    ns_str target_os;   // exec: the machine a build targets; inherits
    ns_str target_arch;
    ns_str icon;        // inherits the top-level `icon`
    ns_str macos_icon;
    ns_str shell;       // inherits the top-level `shell`
    ns_str output;      // artifact and display name; defaults to `name`
    ns_str *exclude;    // sources removed for this target only
    ns_str *orientation;      // mobile orientations this target enables
    ns_bool has_orientation;  // distinguishes an inherited list from an empty one
    ns_bool is_default; // `default = true`
    ns_bool link;       // `ns run` builds and launches the native artifact
    ns_bool has_link;   // distinguishes an inherited value from `link = false`
} ns_manifest_target;

// Offset just past `key =` on `line`, or -1 when the line assigns another key.
// The key must be the first token so `entry` never matches `entries`.
static i32 ns_manifest_line_assign(ns_str line, const char *key) {
    i32 klen = (i32)strlen(key);
    i32 p = 0;
    while (p < line.len && (line.data[p] == ' ' || line.data[p] == '\t')) p++;
    if (line.len - p < klen || strncmp(line.data + p, key, klen) != 0) return -1;
    p += klen;
    while (p < line.len && (line.data[p] == ' ' || line.data[p] == '\t')) p++;
    if (p >= line.len || line.data[p] != '=') return -1;
    return p + 1;
}

// First quoted value assigned to `key` on `line`, heap-owned, or ns_str_null.
static ns_str ns_manifest_line_str(ns_str line, const char *key) {
    i32 p = ns_manifest_line_assign(line, key);
    if (p < 0) return ns_str_null;
    while (p < line.len && line.data[p] != '"') p++;
    if (p >= line.len) return ns_str_null;
    i32 start = ++p;
    while (p < line.len && line.data[p] != '"') p++;
    if (p >= line.len) return ns_str_null;
    return ns_str_slice(line, start, p);
}

// Every quoted value of a single-line array such as `exclude = ["a", "b"]`.
static ns_bool ns_manifest_line_strs(ns_str line, const char *key, ns_str **out) {
    i32 p = ns_manifest_line_assign(line, key);
    if (p < 0) return false;
    while (p < line.len) {
        if (line.data[p] == ']') break;
        if (line.data[p] != '"') { p++; continue; }
        i32 start = ++p;
        while (p < line.len && line.data[p] != '"') p++;
        if (p >= line.len) break;
        ns_array_push(*out, ns_str_slice(line, start, p));
        p++;
    }
    return true;
}

static ns_bool ns_manifest_line_bool(ns_str line, const char *key, ns_bool *out) {
    i32 p = ns_manifest_line_assign(line, key);
    if (p < 0) return false;
    while (p < line.len && (line.data[p] == ' ' || line.data[p] == '\t')) p++;
    *out = line.len - p >= 4 && strncmp(line.data + p, "true", 4) == 0;
    return true;
}

// Read a boolean from the top-level manifest table. The return value says
// whether the key was present; `out` holds its value when it was.
static ns_bool ns_manifest_bool(ns_str src, const char *key, ns_bool *out) {
    src = ns_manifest_head(src);
    for (i32 i = 0; i < src.len;) {
        i32 start = i;
        while (i < src.len && src.data[i] != '\n') i++;
        ns_str line = ns_str_slice(src, start, i);
        if (i < src.len) i++;
        if (ns_manifest_line_bool(line, key, out)) return true;
    }
    return false;
}

// Match a `[name]` or `[[name]]` table header.
static ns_bool ns_manifest_table_is(ns_str line, const char *name) {
    i32 p = 0;
    while (p < line.len && (line.data[p] == ' ' || line.data[p] == '\t')) p++;
    i32 depth = 0;
    while (p < line.len && line.data[p] == '[') { depth++; p++; }
    if (depth == 0) return false;
    i32 nlen = (i32)strlen(name);
    if (line.len - p < nlen || strncmp(line.data + p, name, nlen) != 0) return false;
    p += nlen;
    while (p < line.len && (line.data[p] == ' ' || line.data[p] == '\t')) p++;
    return p < line.len && line.data[p] == ']';
}

// Parse every `[[targets]]` table of a manifest, in declaration order.
static ns_manifest_target *ns_manifest_targets(ns_str src) {
    ns_manifest_target *targets = ns_null;
    ns_bool inside = false;
    for (i32 i = 0; i < src.len;) {
        i32 ls = i;
        while (i < src.len && src.data[i] != '\n') i++;
        ns_str line = (ns_str){.data = src.data + ls, .len = i - ls};
        if (i < src.len) i++;
        while (line.len > 0 && (line.data[line.len - 1] == '\r' || line.data[line.len - 1] == ' ')) line.len--;

        i32 t = 0;
        while (t < line.len && (line.data[t] == ' ' || line.data[t] == '\t')) t++;
        if (t >= line.len || line.data[t] == '#') continue;
        if (line.data[t] == '[') {
            inside = ns_manifest_table_is(line, "targets") || ns_manifest_table_is(line, "target");
            if (inside) ns_array_push(targets, ((ns_manifest_target){0}));
            continue;
        }
        if (!inside) continue;

        ns_manifest_target *target = &targets[ns_array_length(targets) - 1];
        ns_str value;
        if ((value = ns_manifest_line_str(line, "name")).data != ns_null) { target->name = value; continue; }
        if ((value = ns_manifest_line_str(line, "entry")).data != ns_null) { target->entry = value; continue; }
        if ((value = ns_manifest_line_str(line, "type")).data != ns_null) { target->type = value; continue; }
        // `platform` is the canonical key; `target` inside the table is the
        // same value spelled like the top-level key it inherits from.
        if ((value = ns_manifest_line_str(line, "platform")).data != ns_null) { target->legacy_platform = value; continue; }
        if ((value = ns_manifest_line_str(line, "target")).data != ns_null) { target->platform = value; continue; }
        if ((value = ns_manifest_line_str(line, "target_os")).data != ns_null) { target->target_os = value; continue; }
        if ((value = ns_manifest_line_str(line, "target_arch")).data != ns_null) { target->target_arch = value; continue; }
        if ((value = ns_manifest_line_str(line, "icon")).data != ns_null) { target->icon = value; continue; }
        if ((value = ns_manifest_line_str(line, "macos_icon")).data != ns_null) { target->macos_icon = value; continue; }
        if ((value = ns_manifest_line_str(line, "shell")).data != ns_null) { target->shell = value; continue; }
        if ((value = ns_manifest_line_str(line, "output")).data != ns_null) { target->output = value; continue; }
        if (ns_manifest_line_bool(line, "default", &target->is_default)) continue;
        if (ns_manifest_line_bool(line, "link", &target->link)) { target->has_link = true; continue; }
        if (ns_manifest_line_strs(line, "exclude", &target->exclude)) continue;
        if (ns_manifest_line_strs(line, "orientation", &target->orientation)) { target->has_orientation = true; continue; }
    }
    return targets;
}

static void ns_manifest_targets_free(ns_manifest_target *targets) {
    for (i32 i = 0, count = ns_array_length(targets); i < count; i++) {
        ns_str_free(targets[i].name);
        ns_str_free(targets[i].entry);
        ns_str_free(targets[i].type);
        ns_str_free(targets[i].platform);
        ns_str_free(targets[i].legacy_platform);
        ns_str_free(targets[i].target_os);
        ns_str_free(targets[i].target_arch);
        ns_str_free(targets[i].icon);
        ns_str_free(targets[i].macos_icon);
        ns_str_free(targets[i].shell);
        ns_str_free(targets[i].output);
        for (i32 e = 0, l = ns_array_length(targets[i].exclude); e < l; e++) ns_str_free(targets[i].exclude[e]);
        ns_array_free(targets[i].exclude);
        for (i32 o = 0, l = ns_array_length(targets[i].orientation); o < l; o++) ns_str_free(targets[i].orientation[o]);
        ns_array_free(targets[i].orientation);
    }
    ns_array_free(targets);
}

// Index of the target named `name`, or -1. An empty name selects the default:
// the target marked `default = true`, otherwise the first declared one.
static i32 ns_manifest_target_index(ns_manifest_target *targets, ns_str name) {
    i32 count = ns_array_length(targets);
    if (count == 0) return -1;
    if (name.len == 0) {
        for (i32 i = 0; i < count; i++) {
            if (targets[i].is_default) return i;
        }
        return 0;
    }
    for (i32 i = 0; i < count; i++) {
        if (ns_str_equals(targets[i].name, name)) return i;
    }
    return -1;
}

static void ns_str_append_cstr(ns_str *s, const char *cstr);

// `a, b, c` over the declared target names, for diagnostics.
static ns_str ns_manifest_target_names(ns_manifest_target *targets) {
    ns_str list = ns_str_null;
    for (i32 i = 0, count = ns_array_length(targets); i < count; i++) {
        if (i > 0) ns_str_append_cstr(&list, ", ");
        ns_str_append(&list, targets[i].name);
    }
    ns_array_push(list.data, '\0');
    return list;
}

// Heap-owned copy of a manifest value, keeping an absent value absent.
static ns_str ns_str_dup(ns_str s) {
    return s.data == ns_null ? ns_str_null : ns_str_concat(s, ns_str_cstr(""));
}

// The directory manifest entries are relative to: `<root>/<source>`.
static ns_str ns_manifest_source_base(ns_str root, ns_str mod) {
    ns_str source = ns_manifest_value(mod, "source");
    ns_str base = (source.data != ns_null && !ns_str_equals(source, ns_str_cstr(".")))
                      ? ns_path_join(root, source)
                      : ns_str_concat(root, ns_str_cstr(""));
    ns_str_free(source);
    return base;
}

// The top-level `entry = "..."` or first of `entries = ["...", ...]`.
static ns_str ns_manifest_top_entry(ns_str mod) {
    ns_str entry = ns_manifest_value(mod, "entry");
    if (entry.data == ns_null) entry = ns_manifest_value(mod, "entries");
    return entry;
}

static ns_str ns_project_source_dir(ns_str root) {
    ns_str manifest_path = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str manifest = ns_os_read_file(manifest_path);
    ns_str source = ns_manifest_value(manifest, "source");
    ns_str result;
    if (source.data == ns_null || ns_str_equals(source, ns_str_cstr("."))) {
        result = ns_str_concat(root, ns_str_cstr(""));
    } else {
        result = ns_path_join(root, source);
    }
    ns_str_free(source);
    ns_str_free(manifest);
    ns_str_free(manifest_path);
    return result;
}

static ns_bool ns_glob_match(const char *pattern, const char *text) {
    while (*pattern) {
        if (*pattern == '*') {
            ns_bool recursive = pattern[1] == '*';
            pattern += recursive ? 2 : 1;
            if (recursive && *pattern == '/') pattern++;
            do {
                if (ns_glob_match(pattern, text)) return true;
                if (!*text || (!recursive && *text == '/')) break;
                text++;
            } while (true);
            return false;
        }
        if (!*text || (*pattern != '?' && *pattern != *text)) return false;
        pattern++;
        text++;
    }
    return *text == '\0';
}

static ns_str ns_path_normalized(ns_str path) {
    i32 start = path.len >= 2 && path.data[0] == '.' &&
                (path.data[1] == '/' || path.data[1] == '\\') ? 2 : 0;
    i8 *data = ns_malloc(path.len - start + 1);
    for (i32 i = start; i < path.len; i++) {
        data[i - start] = path.data[i] == '\\' ? '/' : path.data[i];
    }
    data[path.len - start] = '\0';
    return ns_str_range(data, path.len - start);
}

static ns_bool ns_project_path_excluded(ns_str *patterns, ns_str relative, ns_str source_relative) {
    ns_str paths[2] = {ns_path_normalized(relative), ns_path_normalized(source_relative)};
    ns_bool excluded = false;
    for (i32 p = 0, count = ns_array_length(patterns); p < count && !excluded; p++) {
        ns_str normalized = ns_path_normalized(patterns[p]);
        while (normalized.len > 0 && normalized.data[normalized.len - 1] == '/') normalized.len--;
        normalized.data[normalized.len] = '\0';
        for (i32 i = 0; i < 2 && !excluded; i++) {
            ns_str candidate = paths[i];
            ns_bool directory = patterns[p].len > 0 &&
                                (patterns[p].data[patterns[p].len - 1] == '/' ||
                                 patterns[p].data[patterns[p].len - 1] == '\\');
            if (directory) {
                excluded = candidate.len >= normalized.len &&
                           strncmp(candidate.data, normalized.data, normalized.len) == 0 &&
                           (candidate.len == normalized.len || candidate.data[normalized.len] == '/');
            } else {
                excluded = ns_glob_match(normalized.data, candidate.data);
            }
        }
        ns_str_free(normalized);
    }
    ns_str_free(paths[0]);
    ns_str_free(paths[1]);
    return excluded;
}

static ns_str ns_relative_join(ns_str lhs, const char *rhs) {
    i32 rhs_len = (i32)strlen(rhs);
    i32 slash = lhs.len > 0 ? 1 : 0;
    i8 *data = ns_malloc(lhs.len + slash + rhs_len + 1);
    if (lhs.len > 0) memcpy(data, lhs.data, lhs.len);
    if (slash) data[lhs.len] = '/';
    memcpy(data + lhs.len + slash, rhs, rhs_len);
    data[lhs.len + slash + rhs_len] = '\0';
    return ns_str_range(data, lhs.len + slash + rhs_len);
}

static void ns_project_sources_scan(ns_str dir, ns_str project_relative, ns_str source_relative,
                                    ns_str *excludes, ns_project_source **out) {
#if defined(_WIN32)
    ns_str pattern = ns_path_join(dir, ns_str_cstr("*"));
    WIN32_FIND_DATAA fd;
    HANDLE handle = FindFirstFileA(pattern.data, &fd);
    if (handle == INVALID_HANDLE_VALUE) return;
    do {
        const char *name = fd.cFileName;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
#else
    DIR *handle = opendir(dir.data);
    if (!handle) return;
    struct dirent *entry;
    while ((entry = readdir(handle)) != ns_null) {
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
#endif
        ns_str path = ns_path_join(dir, ns_str_cstr((char*)name));
        ns_str rel = ns_relative_join(project_relative, name);
        ns_str source_rel = ns_relative_join(source_relative, name);
        ns_bool directory = ns_is_dir(path);
        // Skip nested project outputs and the previous top-level build directory.
        ns_bool generated = directory && (strcmp(name, NS_PROJECT_OUTPUT_DIR) == 0 ||
                                           (project_relative.len == 0 && strcmp(name, "bin") == 0));
        ns_bool excluded = generated || ns_project_path_excluded(excludes, rel, source_rel);
        if (!excluded && directory) {
            ns_project_sources_scan(path, rel, source_rel, excludes, out);
        } else if (!excluded && ns_str_has_suffix(path, ".ns")) {
            ns_array_push(*out, ((ns_project_source){.path = path, .relative = rel}));
            continue;
        }
        ns_str_free(path);
        ns_str_free(rel);
        ns_str_free(source_rel);
#if defined(_WIN32)
    } while (FindNextFileA(handle, &fd));
    FindClose(handle);
#else
    }
    closedir(handle);
#endif
}

static int ns_project_source_cmp(const void *a, const void *b) {
    const ns_project_source *lhs = a;
    const ns_project_source *rhs = b;
    i32 n = lhs->relative.len < rhs->relative.len ? lhs->relative.len : rhs->relative.len;
    i32 order = strncmp(lhs->relative.data, rhs->relative.data, n);
    return order != 0 ? order : lhs->relative.len - rhs->relative.len;
}

static ns_str ns_project_module_name(ns_str path) {
    i32 start = 0;
    for (i32 i = 0; i < path.len; i++) {
        if (path.data[i] == '/' || path.data[i] == '\\') start = i + 1;
    }
    i32 end = path.len;
    if (end - start >= 3 && strncmp(path.data + end - 3, ".ns", 3) == 0) end -= 3;
    return ns_str_slice(path, start, end);
}

static ns_str ns_manifest_entry_file_for_root(ns_str root);

// Sources under test/ and files named *_test.ns are not part of an ordinary
// project build; `ns test` adds back only the selected test entry.
static ns_bool ns_project_source_is_test(ns_project_source source) {
    return ns_str_has_suffix(source.relative, "_test.ns") ||
           strncmp(source.relative.data, "test/", 5) == 0 ||
           strstr(source.relative.data, "/test/") != ns_null;
}

static void ns_project_target_excludes(ns_str root, ns_str manifest, ns_str entry_file,
                                       ns_bool test_entry, ns_str **excludes);

// Collect the manifest source set of `root` without linking it. The scan is
// deterministic and reads no source file, so a build can compare the set
// against its recorded inputs before deciding to compile. `entry_file` is the
// entry being built, so the set matches what linking that target compiles.
static ns_project_source *ns_project_sources(ns_str root, ns_str entry_file) {
    ns_str manifest_path = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str manifest = ns_os_read_file(manifest_path);
    ns_str *excludes = ns_manifest_values(manifest, "exclude");
    ns_project_target_excludes(root, manifest, entry_file, false, &excludes);
    ns_str source_dir = ns_project_source_dir(root);
    ns_str source_value = ns_manifest_value(manifest, "source");
    ns_str project_relative = (source_value.data == ns_null || ns_str_equals(source_value, ns_str_cstr(".")))
                                  ? ns_str_cstr("") : source_value;
    ns_project_source *sources = ns_null;
    ns_project_sources_scan(source_dir, project_relative, ns_str_cstr(""), excludes, &sources);
    qsort(sources, ns_array_length(sources), sizeof(ns_project_source), ns_project_source_cmp);

    for (i32 i = 0, count = ns_array_length(excludes); i < count; i++) ns_str_free(excludes[i]);
    ns_array_free(excludes);
    ns_str_free(manifest);
    ns_str_free(manifest_path);
    ns_str_free(source_value);
    ns_str_free(source_dir);
    return sources;
}

static void ns_project_sources_free(ns_project_source *sources) {
    for (i32 i = 0, count = ns_array_length(sources); i < count; i++) {
        ns_str_free(sources[i].path);
        ns_str_free(sources[i].relative);
    }
    ns_array_free(sources);
}

// True when a manifest entry declaration names the file being linked. Both
// paths are built the same way for a manifest-driven run, but an explicit
// `ns run path/to/entry.ns` can spell the same file differently.
static ns_bool ns_manifest_entry_matches(ns_str entry_path, ns_str entry_file, ns_str entry_relative) {
    if (ns_str_equals(entry_path, entry_file)) return true;
    ns_str declared = ns_path_normalized(entry_path);
    ns_str selected = ns_path_normalized(entry_file);
    ns_str relative = ns_path_normalized(entry_relative);
    ns_bool same = ns_str_equals(declared, selected);
    if (!same && selected.len > relative.len) {
        i32 at = selected.len - relative.len;
        same = selected.data[at - 1] == '/' &&
               strncmp(selected.data + at, relative.data, relative.len) == 0;
    }
    ns_str_free(declared);
    ns_str_free(selected);
    ns_str_free(relative);
    return same;
}

// The entries a manifest declares that the selected target does not own. Each
// target keeps its own `main`, so linking one removes the others' entries from
// the source set; the selected target adds its own `exclude` list. A test entry
// is not itself a manifest target, so it inherits the default target's source
// set while replacing that target's app entry. A `<target>_test.ns` entry uses
// the matching target instead, so target-specific source sets stay testable.
static void ns_project_target_excludes(ns_str root, ns_str manifest, ns_str entry_file,
                                       ns_bool test_entry, ns_str **excludes) {
    ns_manifest_target *targets = ns_manifest_targets(manifest);
    if (ns_array_length(targets) == 0) {
        ns_manifest_targets_free(targets);
        return;
    }

    ns_str base = ns_manifest_source_base(root, manifest);
    ns_bool matched = false;
    for (i32 i = 0, count = ns_array_length(targets); i < count; i++) {
        ns_str entry = targets[i].entry;
        if (entry.data == ns_null) continue;
        ns_str path = ns_path_join(base, entry);
        if (!matched && ns_manifest_entry_matches(path, entry_file, entry)) {
            matched = true;
            for (i32 e = 0, l = ns_array_length(targets[i].exclude); e < l; e++) {
                ns_array_push(*excludes, ns_str_dup(targets[i].exclude[e]));
            }
        } else {
            ns_array_push(*excludes, ns_str_dup(entry));
        }
        ns_str_free(path);
    }

    if (test_entry && !matched) {
        i32 selected = ns_manifest_target_index(targets, ns_str_null);
        ns_str test_name = ns_project_module_name(entry_file);
        if (ns_str_has_suffix(test_name, "_test")) test_name.len -= 5;
        for (i32 i = 0, count = ns_array_length(targets); i < count; i++) {
            if (ns_str_equals(targets[i].name, test_name)) {
                selected = i;
                break;
            }
        }
        for (i32 e = 0, count = ns_array_length(targets[selected].exclude); e < count; e++) {
            ns_array_push(*excludes, ns_str_dup(targets[selected].exclude[e]));
        }
        ns_str_free(test_name);
    }

    // A top-level `entry` beside `[[targets]]` is one more competing main.
    ns_str top = ns_manifest_top_entry(manifest);
    if (top.data != ns_null) {
        ns_str path = ns_path_join(base, top);
        if (!ns_manifest_entry_matches(path, entry_file, top)) ns_array_push(*excludes, ns_str_dup(top));
        ns_str_free(path);
        ns_str_free(top);
    }
    ns_str_free(base);
    ns_manifest_targets_free(targets);
}

// Link all project sources. Files under test/ and other *_test.ns entries are
// excluded by default. Test execution adds only the selected test entry.
static ns_bool ns_build_type_is_library(ns_str t);

static ns_str ns_project_link_all(ns_str root, ns_str entry_src, ns_str entry_file, ns_bool test_entry,
                                  ns_line_loc **out_map, ns_str **out_external_modules) {
    ns_str manifest_path = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str manifest = ns_os_read_file(manifest_path);
    ns_str *excludes = ns_manifest_values(manifest, "exclude");
    ns_project_target_excludes(root, manifest, entry_file, test_entry, &excludes);
    ns_str source_dir = ns_project_source_dir(root);
    ns_str source_value = ns_manifest_value(manifest, "source");
    ns_str project_relative = (source_value.data == ns_null || ns_str_equals(source_value, ns_str_cstr(".")))
                                  ? ns_str_cstr("") : source_value;
    ns_str project_type = ns_manifest_value(manifest, "type");
    ns_bool app_project = !ns_build_type_is_library(project_type);
    // An app's or a cli's manifest entry owns its own main and must not shadow
    // the main in a selected test. Library entries remain part of their
    // testable API.
    ns_str project_entry = test_entry && app_project ? ns_manifest_entry_file_for_root(root) : ns_str_null;
    ns_project_source *sources = ns_null;
    ns_project_sources_scan(source_dir, project_relative, ns_str_cstr(""), excludes, &sources);
    qsort(sources, ns_array_length(sources), sizeof(ns_project_source), ns_project_source_cmp);

    ns_linker lk = {0};
    lk.scope = source_dir;
    lk.project_all = true;
    for (i32 i = 0, count = ns_array_length(sources); i < count; i++) {
        ns_project_source source = sources[i];
        ns_bool selected = ns_str_equals(source.path, entry_file);
        ns_bool app_entry = test_entry && !selected && ns_str_equals(source.path, project_entry);
        if (app_entry) continue;
        if (ns_project_source_is_test(source) && !(test_entry && selected)) continue;
        ns_str name = ns_project_module_name(source.path);
        if (!ns_name_in(lk.local_names, name)) ns_array_push(lk.local_names, name);
        else ns_str_free(name);
    }
    ns_str selected_name = ns_project_module_name(entry_file);
    if (!ns_name_in(lk.local_names, selected_name)) ns_array_push(lk.local_names, selected_name);
    else ns_str_free(selected_name);

    // Put the selected entry last so project declarations are available before
    // its executable top-level code, while preserving deterministic ordering.
    for (i32 i = 0, count = ns_array_length(sources); i < count; i++) {
        ns_project_source source = sources[i];
        ns_bool selected = ns_str_equals(source.path, entry_file);
        ns_bool app_entry = test_entry && !selected && ns_str_equals(source.path, project_entry);
        if (selected) continue;
        if (app_entry) continue;
        if (ns_project_source_is_test(source)) continue;
        ns_str text = ns_os_read_file(source.path);
        if (text.data != ns_null) ns_link_source(&lk, text, source.path);
        ns_str_free(text);
    }
    ns_link_source(&lk, entry_src, entry_file);

    for (i32 i = 0, count = ns_array_length(sources); i < count; i++) {
        // Source-map entries retain file names through parsing/evaluation.
        // Keep those path buffers alive when a map was requested.
        if (out_map == ns_null) ns_str_free(sources[i].path);
        ns_str_free(sources[i].relative);
    }
    for (i32 i = 0, count = ns_array_length(excludes); i < count; i++) ns_str_free(excludes[i]);
    ns_array_free(sources);
    ns_array_free(excludes);
    ns_str_free(manifest);
    ns_str_free(manifest_path);
    ns_str_free(source_value);
    ns_str_free(project_type);
    ns_str_free(project_entry);
    return ns_link_finish(&lk, out_map, out_external_modules);
}

// Fold `orientation = ["portrait", "landscape_left"]` into the flag set a
// generated mobile application enables. Every name a manifest omits stays
// disabled, and a name that is not one of the four supported orientations is a
// manifest error rather than a silently ignored key.
static u32 ns_manifest_orientation_mask(ns_str *names, ns_str root) {
    u32 mask = NS_PROJECT_ORIENTATION_NONE;
    for (i32 i = 0, count = ns_array_length(names); i < count; i++) {
        ns_project_orientation flag = ns_project_orientation_from_name(names[i]);
        if (flag == NS_PROJECT_ORIENTATION_NONE) {
            ns_exit(1, "ns", "ns.mod at %.*s declares unknown orientation `%.*s`; expected portrait, "
                             "portrait_upside_down, landscape_left or landscape_right.\n",
                    root.len, root.data, names[i].len, names[i].data);
        }
        mask |= (u32)flag;
    }
    return mask;
}

static u32 ns_manifest_orientations(ns_str mod, ns_str root) {
    ns_str *names = ns_manifest_values(mod, "orientation");
    u32 mask = ns_manifest_orientation_mask(names, root);
    ns_array_free(names);
    return mask;
}

// What a manifest declares for one selected target: its entry plus the fields
// a build or a run reads, each already resolved against the top-level value it
// inherits when the target leaves it out.
typedef struct ns_manifest_selection {
    ns_bool has_target; // a [[targets]] table was selected
    ns_str target_name; // selected target name, empty without targets
    ns_str entry_file;  // entry source path, joined onto the `source` dir
    ns_str name;        // artifact and display name
    ns_str type;        // app | library
    ns_str platform;    // wasm, or empty for a native target
    ns_str icon;        // resolved against the project root
    ns_str macos_icon;  // optional override for the macOS app
    ns_str shell;       // resolved against the project root
    u32 orientations;   // mobile orientations enabled; none declared keeps all
    ns_bool macos_agent;
    ns_run_mode mode;   // eval | exec | emu | wasm
    ns_bool link;       // exec: `ns run` builds and launches instead of evaluating
} ns_manifest_selection;

static ns_bool ns_run_mode_parse(ns_str s, ns_run_mode *out) {
    if (ns_str_equals_STR(s, "eval")) { *out = NS_RUN_EVAL; return true; }
    if (ns_str_equals_STR(s, "exec")) { *out = NS_RUN_EXEC; return true; }
    if (ns_str_equals_STR(s, "emu")) { *out = NS_RUN_EMU; return true; }
    if (ns_str_equals_STR(s, "wasm")) { *out = NS_RUN_WASM; return true; }
    return false;
}

static const char *ns_run_mode_name(ns_run_mode m) {
    switch (m) {
    case NS_RUN_EXEC: return "exec";
    case NS_RUN_EMU: return "emu";
    case NS_RUN_WASM: return "wasm";
    default: return "eval";
    }
}

static ns_bool ns_target_os_parse(ns_str s, ns_os *out) {
    if (ns_str_equals_STR(s, "linux")) { *out = NS_OS_LINUX; return true; }
    if (ns_str_equals_STR(s, "darwin") || ns_str_equals_STR(s, "macos")) { *out = NS_OS_DARWIN; return true; }
    if (ns_str_equals_STR(s, "windows")) { *out = NS_OS_WINDOWS; return true; }
    return false;
}

static ns_bool ns_target_arch_parse(ns_str s, ns_arch *out) {
    if (ns_str_equals_STR(s, "x86_64") || ns_str_equals_STR(s, "amd64") || ns_str_equals_STR(s, "x64")) {
        *out = NS_ARCH_X64;
        return true;
    }
    if (ns_str_equals_STR(s, "arm64") || ns_str_equals_STR(s, "aarch64")) { *out = NS_ARCH_AARCH64; return true; }
    return false;
}

static ns_bool ns_build_parse_triple(ns_str spec, ns_asm_target *out);

// The raw `target` / `target_os` / `target_arch` of one manifest table, with
// the v1 `link` and `platform` keys it may still carry.
typedef struct ns_manifest_mode_keys {
    ns_str target, legacy_platform, os, arch;
    ns_bool has_link, link;
} ns_manifest_mode_keys;

// Resolve a table's run mode and the platform string a build targets: "" for
// the host, "wasm", or a `<arch>-<os>` machine. Keys the table leaves out come
// from `inherit` (the top level); `where` names the table in errors.
static void ns_manifest_mode_resolve(ns_manifest_mode_keys keys, const ns_manifest_selection *inherit,
                                     ns_str inherit_os, ns_str inherit_arch, ns_str where,
                                     ns_run_mode *mode_out, ns_str *platform_out) {
    ns_run_mode mode = inherit ? inherit->mode : NS_RUN_EVAL;
    ns_str platform = inherit && inherit->platform.data ? ns_str_dup(inherit->platform) : ns_str_null;
    ns_bool explicit_mode = false;
    ns_str raw = keys.target.len > 0 ? keys.target : keys.legacy_platform;
    if (raw.len > 0) {
        explicit_mode = true;
        ns_asm_target triple;
        if (ns_run_mode_parse(raw, &mode)) {
            ns_str_free(platform);
            platform = mode == NS_RUN_WASM ? ns_str_cstr("wasm") : ns_str_null;
        } else if (ns_build_parse_triple(raw, &triple)) {
            // v1: a machine triple is a native build for that machine.
            mode = keys.has_link && !keys.link ? NS_RUN_EVAL : NS_RUN_EXEC;
            ns_str_free(platform);
            platform = ns_str_dup(raw);
        } else {
            ns_exit(1, "ns", "%.*s: unknown target `%.*s`; expected eval, exec, emu or wasm.\n",
                    where.len, where.data, raw.len, raw.data);
        }
    }
    if (!explicit_mode && keys.has_link) {
        mode = keys.link ? NS_RUN_EXEC : NS_RUN_EVAL;
        if (platform.len > 0 && ns_str_equals_STR(platform, "wasm")) { ns_str_free(platform); platform = ns_str_null; }
    }

    // exec: `target_os` / `target_arch` name the machine; either one alone
    // keeps the host's value for the other.
    ns_str os = keys.os.len > 0 ? keys.os : inherit_os;
    ns_str arch = keys.arch.len > 0 ? keys.arch : inherit_arch;
    if ((os.len > 0 || arch.len > 0) && mode != NS_RUN_WASM) {
        ns_asm_target host;
        ns_asm_get_host_target(&host);
        ns_asm_target want = host;
        if (os.len > 0 && !ns_target_os_parse(os, &want.os)) {
            ns_exit(1, "ns", "%.*s: unknown target_os `%.*s`; expected linux, darwin or windows.\n",
                    where.len, where.data, os.len, os.data);
        }
        if (arch.len > 0 && !ns_target_arch_parse(arch, &want.arch)) {
            ns_exit(1, "ns", "%.*s: unknown target_arch `%.*s`; expected x86_64 or arm64.\n",
                    where.len, where.data, arch.len, arch.data);
        }
        ns_str_free(platform);
        if (want.os == host.os && want.arch == host.arch) {
            platform = ns_str_null;
        } else {
            ns_str a = ns_arch_str(want.arch), o = ns_os_str(want.os);
            platform = ns_str_concat(ns_str_concat(a, ns_str_cstr("-")), o);
        }
    }
    *mode_out = mode;
    *platform_out = platform;
}

static ns_str ns_manifest_read(ns_str root) {
    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str mod = ns_os_read_file(manifest);
    if (mod.data == ns_null)
        ns_exit(1, "ns", "cannot read manifest %.*s.\n", manifest.len, manifest.data);
    ns_str_free(manifest);
    return mod;
}

// ns.mod/v1 `link` / `platform` keys still read, but the next schema drops
// them. Say so once per process, on stderr so program output stays clean.
static void ns_manifest_warn_legacy_keys(ns_str root) {
    static ns_bool warned = false;
    if (warned) return;
    warned = true;
    fprintf(stderr, "ns: ns.mod at %.*s uses the v1 `link` / `platform` keys; "
                    "run `ns update` to rewrite them as `target`, `target_os` and `target_arch`.\n",
            root.len, root.data);
}

// Resolve what `root/ns.mod` declares for `target_name`. An empty name selects
// the default target, or the top-level `entry` when no `[[targets]]` table is
// declared. An unknown name is a usage error that lists what is declared.
static ns_manifest_selection ns_manifest_select(ns_str root, ns_str target_name) {
    ns_str mod = ns_manifest_read(root);
    ns_manifest_target *targets = ns_manifest_targets(mod);
    ns_manifest_selection sel = {0};
    // The top level first: every target inherits the mode it declares.
    ns_manifest_mode_keys top_keys = {0};
    top_keys.target = ns_manifest_value(mod, "target");
    top_keys.legacy_platform = ns_manifest_value(mod, "platform");
    top_keys.has_link = ns_manifest_bool(mod, "link", &top_keys.link);
    ns_str top_os = ns_manifest_value(mod, "target_os");
    ns_str top_arch = ns_manifest_value(mod, "target_arch");
    ns_manifest_selection top = {0};
    ns_manifest_mode_resolve(top_keys, ns_null, ns_str_null, ns_str_null, ns_str_cstr("ns.mod"),
                             &top.mode, &top.platform);

    i32 index = ns_manifest_target_index(targets, target_name);
    if (index < 0 && target_name.len > 0) {
        ns_str names = ns_manifest_target_names(targets);
        if (names.len == 0) {
            ns_exit(1, "ns", "ns.mod at %.*s declares no targets; `%.*s` is not a file either.\n",
                    root.len, root.data, target_name.len, target_name.data);
        }
        ns_exit(1, "ns", "unknown target `%.*s`; ns.mod at %.*s declares %.*s.\n",
                target_name.len, target_name.data, root.len, root.data, names.len, names.data);
    }

    ns_bool legacy = top_keys.has_link || top_keys.legacy_platform.len > 0;
    for (i32 t = 0; t < (i32)ns_array_length(targets); ++t) {
        if (targets[t].has_link || targets[t].legacy_platform.len > 0) legacy = true;
    }
    if (legacy) ns_manifest_warn_legacy_keys(root);

    ns_str entry = ns_str_null;
    if (index >= 0) {
        ns_manifest_target *target = &targets[index];
        sel.has_target = true;
        sel.target_name = ns_str_dup(target->name);
        entry = ns_str_dup(target->entry);
        sel.name = ns_str_dup(target->output.data != ns_null ? target->output : target->name);
        sel.type = ns_str_dup(target->type);
        ns_manifest_mode_keys keys = {.target = target->platform, .legacy_platform = target->legacy_platform,
                                      .os = target->target_os, .arch = target->target_arch,
                                      .has_link = target->has_link, .link = target->link};
        ns_manifest_mode_resolve(keys, &top, top_os, top_arch, target->name, &sel.mode, &sel.platform);
        sel.icon = ns_path_resolve(root, target->icon);
        sel.macos_icon = ns_path_resolve(root, target->macos_icon);
        sel.shell = ns_path_resolve(root, target->shell);
        if (target->has_orientation) sel.orientations = ns_manifest_orientation_mask(target->orientation, root);
        if (entry.data == ns_null || entry.len == 0) {
            ns_exit(1, "ns", "target `%.*s` of ns.mod at %.*s declares no `entry`.\n",
                    target->name.len, target->name.data, root.len, root.data);
        }
    } else {
        // No targets: the top-level entry. It stays optional here, so reading a
        // manifest for its other fields never depends on a declared entry.
        entry = ns_manifest_top_entry(mod);
        ns_manifest_mode_keys keys = top_keys;
        keys.os = top_os;
        keys.arch = top_arch;
        ns_manifest_mode_resolve(keys, ns_null, ns_str_null, ns_str_null, ns_str_cstr("ns.mod"),
                                 &sel.mode, &sel.platform);
    }
    sel.link = sel.mode == NS_RUN_EXEC;
    ns_str_free(top.platform);
    ns_str_free(top_keys.target);
    ns_str_free(top_keys.legacy_platform);
    ns_str_free(top_os);
    ns_str_free(top_arch);

    // Anything the selected target leaves out comes from the top-level key.
    if (sel.name.len == 0) { ns_str_free(sel.name); sel.name = ns_manifest_value(mod, "name"); }
    if (sel.type.len == 0) { ns_str_free(sel.type); sel.type = ns_manifest_value(mod, "type"); }
    if (sel.icon.data == ns_null) {
        sel.icon = ns_path_resolve(root, ns_manifest_value(mod, "icon"));
        if (!sel.macos_icon.data) sel.macos_icon = ns_path_resolve(root, ns_manifest_value(mod, "macos_icon"));
    }
    if (sel.macos_icon.data && !sel.icon.data) {
        ns_exit(1, "ns", "macos_icon requires an icon in %.*s/ns.mod.\n", root.len, root.data);
    }
    if (sel.shell.data == ns_null) sel.shell = ns_path_resolve(root, ns_manifest_value(mod, "shell"));
    if (sel.orientations == NS_PROJECT_ORIENTATION_NONE) sel.orientations = ns_manifest_orientations(mod, root);
    ns_manifest_bool(mod, "macos_agent", &sel.macos_agent);

    if (entry.data != ns_null) {
        ns_str base = ns_manifest_source_base(root, mod);
        sel.entry_file = ns_path_join(base, entry);
        ns_str_free(base);
    }
    ns_str_free(entry);
    ns_manifest_targets_free(targets);
    ns_str_free(mod);
    return sel;
}

// True when `root/ns.mod` declares a `[[targets]]` table named `name`.
static ns_bool ns_manifest_has_target(ns_str root, ns_str name) {
    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str mod = ns_os_read_file(manifest);
    ns_str_free(manifest);
    if (mod.data == ns_null) return false;
    ns_manifest_target *targets = ns_manifest_targets(mod);
    ns_bool found = false;
    for (i32 i = 0, count = ns_array_length(targets); i < count && !found; i++) {
        found = ns_str_equals(targets[i].name, name);
    }
    ns_manifest_targets_free(targets);
    ns_str_free(mod);
    return found;
}

// Every `[[targets]]` name declared by `root/ns.mod`, in declaration order.
static ns_str *ns_manifest_target_list(ns_str root) {
    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str mod = ns_os_read_file(manifest);
    ns_str_free(manifest);
    if (mod.data == ns_null) return ns_null;

    ns_manifest_target *targets = ns_manifest_targets(mod);
    ns_str *names = ns_null;
    for (i32 i = 0, count = ns_array_length(targets); i < count; i++) {
        if (targets[i].name.data != ns_null) ns_array_push(names, ns_str_dup(targets[i].name));
    }
    ns_manifest_targets_free(targets);
    ns_str_free(mod);
    return names;
}

// The target that owns `entry_file`, so an explicit entry path selects the same
// target the manifest declares for it. Empty when no declared target matches.
static ns_str ns_manifest_target_for_entry(ns_str root, ns_str entry_file) {
    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str mod = ns_os_read_file(manifest);
    ns_str_free(manifest);
    if (mod.data == ns_null) return ns_str_null;

    ns_manifest_target *targets = ns_manifest_targets(mod);
    ns_str base = ns_manifest_source_base(root, mod);
    ns_str name = ns_str_null;
    for (i32 i = 0, count = ns_array_length(targets); i < count && name.data == ns_null; i++) {
        if (targets[i].entry.data == ns_null) continue;
        ns_str path = ns_path_join(base, targets[i].entry);
        if (ns_manifest_entry_matches(path, entry_file, targets[i].entry)) name = ns_str_dup(targets[i].name);
        ns_str_free(path);
    }
    ns_str_free(base);
    ns_manifest_targets_free(targets);
    ns_str_free(mod);
    return name;
}

// Resolve the entry source file declared by `root/ns.mod`, relative to its
// `source` dir. Supports `entry = "..."`, `entries = ["...", ...]`, and the
// default `[[targets]]` table.
static ns_str ns_manifest_entry_file_for_root(ns_str root) {
    ns_str entry = ns_manifest_select(root, ns_str_null).entry_file;
    if (entry.data == ns_null)
        ns_exit(1, "ns", "ns.mod at %.*s declares no `entry` to run.\n", root.len, root.data);
    return entry;
}

// Resolve the entry source file `ns run` should execute when no file is given.
// A manifest in the current directory takes precedence over main.ns. Unlike
// project/build discovery, bare `ns run` deliberately does not walk upward:
// its implicit input is always selected from the current directory.
static ns_str ns_default_run_entry(void) {
    ns_str cwd = ns_getcwd();
    ns_str manifest = ns_path_join(cwd, ns_str_cstr("ns.mod"));
    if (ns_file_exists(manifest)) return ns_manifest_entry_file_for_root(cwd);

    ns_str main = ns_path_join(cwd, ns_str_cstr("main.ns"));
    if (ns_file_exists(main)) return main;

    ns_exit(1, "ns", "cannot run %.*s: neither ns.mod nor main.ns was found.\n",
            cwd.len, cwd.data);
    return ns_str_null;
}

typedef enum {
    NS_BUILD_AUTO = 0,
    NS_BUILD_EXE = 1,
    NS_BUILD_LIB = 2,
    NS_BUILD_APP = 3,
    NS_BUILD_CPU = 4, // `ns build --cpu`: an ns_cpu image (.nsc)
} ns_build_kind;

static ns_bool ns_build_target_is_wasm(ns_str target);
static ns_str ns_path_last_component(ns_str path);
static ns_str ns_wasm_safe_name(ns_str name);

typedef struct ns_build_input {
    ns_str filename;
    ns_str source;
    ns_str scope;
    ns_str name;
    ns_str module_type;
    ns_str target;
    ns_str icon;
    ns_str macos_icon;
    ns_str shell;
    ns_str target_name; // selected [[targets]] name, empty when none
    ns_bool has_manifest;
    ns_bool macos_agent;
    ns_run_mode mode;   // the target's `target` mode
    // `link = false` marks a target the manifest declares interpreted. A build
    // then packages a launcher that runs it through `ns run` instead of asking
    // a native code generator for machine code it may not have.
    ns_bool link;
} ns_build_input;

static ns_bool ns_find_project_root(ns_str path, ns_str *out) {
    ns_str dir = ns_is_dir(path) ? path : ns_path_dirname_safe(path);
    while (true) {
        ns_str manifest = ns_path_join(dir, ns_str_cstr("ns.mod"));
        ns_bool found = ns_file_exists(manifest);
        ns_str_free(manifest);
        if (found) {
            if (out) *out = dir;
            return true;
        }

        ns_str parent = ns_path_parent(dir);
        if (ns_str_equals(parent, dir)) break;
        dir = parent;
    }
    return false;
}

static ns_str ns_build_manifest_value(ns_str root, const char *key) {
    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str mod = ns_os_read_file(manifest);
    if (mod.data == ns_null) return ns_str_null;
    return ns_manifest_value(mod, key);
}

// A bare word (no path separator, no `.ns` suffix) that names a `[[targets]]`
// table of the nearest project selects that target for `ns run` and
// `ns build`. Anything shaped like a path stays a path, so `./web` and
// `web.ns` still name files even when a target `web` is declared.
static ns_bool ns_target_arg_select(ns_str arg, ns_str *out_root, ns_str *out_target) {
    if (arg.len == 0) return false;
    for (i32 i = 0; i < arg.len; i++) {
        if (arg.data[i] == '/' || arg.data[i] == '\\') return false;
    }
    if (ns_str_has_suffix(arg, ".ns")) return false;

    ns_str root = ns_str_null;
    if (!ns_find_project_root(ns_getcwd(), &root)) return false;
    if (!ns_manifest_has_target(root, arg)) return false;
    *out_root = root;
    *out_target = arg;
    return true;
}

static ns_str ns_build_default_name(ns_build_input *in) {
    if (in->has_manifest) {
        ns_str name = ns_build_manifest_value(in->scope, "name");
        if (name.data != ns_null) return name;
    }
    return ns_path_filename(in->filename);
}

// A target name as a single path component. Any separator becomes a dash so a
// manifest can never name a directory outside `.bin/`, and a name made only of
// dots keeps a fixed fallback instead of resolving to `.bin/` itself.
static ns_str ns_build_target_dir_name(ns_str target_name) {
    ns_str dir = ns_str_concat(target_name, ns_str_cstr(""));
    ns_bool dots = dir.len > 0;
    for (i32 i = 0; i < dir.len; ++i) {
        i8 c = dir.data[i];
        if (c == '/' || c == '\\' || c == ':') dir.data[i] = '-';
        if (c != '.') dots = false;
    }
    if (dir.len == 0 || dots) {
        ns_str_free(dir);
        dir = ns_str_concat(ns_str_cstr("target"), ns_str_cstr(""));
    }
    return dir;
}

// The Linux release sets this so an SDK app loads ../lib/*.so instead of
// copying feature modules and assets beside the executable.
static ns_bool ns_linux_shared_sdk_app(void) {
    const char *value = getenv("NS_LINUX_SHARED_APP");
    return value != ns_null && value[0] == '1' && value[1] == '\0';
}

// The directory a build writes into. Every `[[targets]]` table owns
// `.bin/<target>`, so an app bundle, a cli executable, a browser page, and the
// build caches of each stay apart even when sibling targets package files under
// the same names. A manifest that declares no target has nothing to separate
// and keeps `.bin/` itself.
static ns_str ns_build_output_root(ns_str scope, ns_str target_name) {
    ns_str bin = ns_path_join(scope, ns_str_cstr(NS_PROJECT_OUTPUT_DIR));
    if (target_name.data == ns_null || target_name.len == 0) return bin;
    ns_str dir = ns_build_target_dir_name(target_name);
    ns_str root = ns_path_join(bin, dir);
    ns_str_free(bin);
    ns_str_free(dir);
    return root;
}

static ns_str ns_build_default_output(ns_build_input *in, ns_build_kind kind) {
    ns_str name = in->name.data != ns_null ? in->name : ns_build_default_name(in);
    ns_str artifact;
    if (ns_build_target_is_wasm(in->target)) {
        ns_str safe = ns_wasm_safe_name(name);
        artifact = ns_str_concat(safe, ns_str_cstr(".wasm"));
        ns_str_free(safe);
    } else if (kind == NS_BUILD_CPU) {
        artifact = ns_str_concat(name, ns_str_cstr(".nsc"));
    } else if (kind == NS_BUILD_LIB) {
        artifact = ns_str_concat(ns_str_cstr("lib"), name);
        artifact = ns_str_concat(artifact, ns_str_cstr(".a"));
    } else if (kind == NS_BUILD_APP) {
        ns_asm_target app_target;
        ns_asm_get_current_target(&app_target);
        if (app_target.os == NS_OS_DARWIN) {
            artifact = ns_str_concat(name, ns_str_cstr(".app"));
        } else {
            artifact = ns_str_concat(name, ns_str_cstr(""));
#if defined(_WIN32)
            artifact = ns_str_concat(artifact, ns_str_cstr(".exe"));
#endif
        }
    } else {
        artifact = ns_str_concat(name, ns_str_cstr(""));
#if defined(_WIN32)
        artifact = ns_str_concat(artifact, ns_str_cstr(".exe"));
#endif
    }

    ns_str root = ns_build_output_root(in->scope, in->target_name);
    ns_str path = ns_path_join(root, artifact);
    ns_str_free(root);
    ns_str_free(artifact);
    return path;
}

static ns_str ns_wasm_safe_name(ns_str name) {
    ns_str safe = ns_str_null;
    for (i32 i = 0; i < name.len; ++i) {
        i8 c = name.data[i];
        ns_bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        i8 value = ok ? c : '-';
        ns_str_append_len(&safe, &value, 1);
    }
    if (safe.len == 0) ns_str_append_len(&safe, "app", 3);
    ns_array_push(safe.data, '\0');
    return safe;
}

static ns_str ns_path_basename_with_extension(ns_str path) {
    i32 start = 0;
    for (i32 i = 0; i < path.len; ++i) {
        if (path.data[i] == '/' || path.data[i] == '\\') start = i + 1;
    }
    return ns_str_slice(path, start, path.len);
}

static void ns_mkdir_one(ns_str dir) {
    if (dir.len == 0) return;
#if defined(_WIN32)
    wchar_t path[4096];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir.data, -1, path, 4096))
        CreateDirectoryW(path, NULL);
    else
        CreateDirectoryA(dir.data, NULL);
#else
    mkdir(dir.data, 0755);
#endif
}

static void ns_mkdir_p(ns_str dir) {
    if (dir.len == 0 || ns_str_equals(dir, ns_str_cstr("."))) return;
    ns_str tmp = ns_str_concat(dir, ns_str_cstr(""));
    for (i32 i = 1; i < tmp.len; i++) {
        if (tmp.data[i] == NS_PATH_SEPARATOR || tmp.data[i] == '/') {
            char separator = tmp.data[i];
            tmp.data[i] = '\0';
            ns_mkdir_one(ns_str_cstr(tmp.data));
            tmp.data[i] = separator;
        }
    }
    ns_mkdir_one(tmp);
    ns_str_free(tmp);
}

static void ns_build_ensure_output_dir(ns_str output) {
    ns_str dir = ns_path_dirname_safe(output);
    ns_mkdir_p(dir);
    ns_str_free(dir);
}

// Point the profile report at `<scope>/.bin/ns.profile`. Every profiled command
// resolves its scope this way, so builds and runs alike keep the report inside
// `.bin/` instead of dropping `ns.profile` at the root of the project.
static void ns_profile_set_output_scope(ns_str scope) {
    if (!ns_profile.enabled) return;
    ns_str base = scope;
    ns_bool owned = false;
    if (base.len == 0) {
        base = ns_getcwd();
        owned = true;
    }
    ns_str bin = ns_path_join(base, ns_str_cstr(NS_PROJECT_OUTPUT_DIR));
    ns_mkdir_p(bin);
    ns_str_free(ns_profile_output_path);
    ns_profile_output_path = ns_path_join(bin, ns_str_cstr("ns.profile"));
    ns_str_free(bin);
    if (owned) {
        ns_str_free(base);
    }
}

static void ns_write_text_file(ns_str path, ns_str text) {
    FILE *file = ns_os_fopen(path.data, "wb");
    if (!file) ns_exit(1, "build", "failed to write %.*s.\n", path.len, path.data);
    if (text.len > 0 && fwrite(text.data, 1, text.len, file) != (size_t)text.len) {
        fclose(file);
        ns_exit(1, "build", "failed to write %.*s.\n", path.len, path.data);
    }
    fclose(file);
}

static void ns_copy_file_contents(ns_str src, ns_str dst) {
    ns_str data = ns_os_read_file(src);
    if (data.data == ns_null) ns_exit(1, "build", "failed to read %.*s.\n", src.len, src.data);
    ns_build_ensure_output_dir(dst);
    FILE *file = fopen(dst.data, "wb");
    if (!file || (data.len > 0 && fwrite(data.data, 1, data.len, file) != (size_t)data.len)) {
        if (file) fclose(file);
        ns_str_free(data);
        ns_exit(1, "build", "failed to copy %.*s to %.*s.\n", src.len, src.data, dst.len, dst.data);
    }
    fclose(file);
    ns_str_free(data);
}

static void ns_copy_tree(ns_str src, ns_str dst) {
    if (!ns_is_dir(src)) return;
    ns_mkdir_p(dst);
#if defined(_WIN32)
    ns_str pattern = ns_path_join(src, ns_str_cstr("*"));
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern.data, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        ns_str from = ns_path_join(src, ns_str_cstr(fd.cFileName));
        ns_str to = ns_path_join(dst, ns_str_cstr(fd.cFileName));
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (strcmp(fd.cFileName, NS_PROJECT_OUTPUT_DIR) != 0) ns_copy_tree(from, to);
        } else ns_copy_file_contents(from, to);
        ns_str_free(from); ns_str_free(to);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *dir = opendir(src.data);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != ns_null) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        ns_str from = ns_path_join(src, ns_str_cstr(entry->d_name));
        ns_str to = ns_path_join(dst, ns_str_cstr(entry->d_name));
        if (ns_is_dir(from)) {
            if (strcmp(entry->d_name, NS_PROJECT_OUTPUT_DIR) != 0) ns_copy_tree(from, to);
        } else ns_copy_file_contents(from, to);
        ns_str_free(from); ns_str_free(to);
    }
    closedir(dir);
#endif
}

static void ns_remove_tree(ns_str path) {
#if defined(_WIN32)
    DWORD attributes = GetFileAttributesA(path.data);
    if (attributes == INVALID_FILE_ATTRIBUTES) return;
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        ns_str pattern = ns_path_join(path, ns_str_cstr("*"));
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern.data, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
                ns_str child = ns_path_join(path, ns_str_cstr(fd.cFileName));
                ns_remove_tree(child);
                ns_str_free(child);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        ns_str_free(pattern);
        RemoveDirectoryA(path.data);
    } else {
        DeleteFileA(path.data);
    }
#else
    struct stat st;
    if (lstat(path.data, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path.data);
        if (dir) {
            struct dirent *entry;
            while ((entry = readdir(dir)) != ns_null) {
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
                ns_str child = ns_path_join(path, ns_str_cstr(entry->d_name));
                ns_remove_tree(child);
                ns_str_free(child);
            }
            closedir(dir);
        }
        rmdir(path.data);
    } else {
        remove(path.data);
    }
#endif
}

static void ns_str_append_cstr(ns_str *s, const char *cstr) {
    ns_str_append_len(s, cstr, (i32)strlen(cstr));
}

static ns_str ns_html_escape(ns_str s) {
    ns_str out = ns_str_null;
    for (i32 i = 0; i < s.len; i++) {
        switch (s.data[i]) {
            case '&': ns_str_append_len(&out, "&amp;", 5); break;
            case '<': ns_str_append_len(&out, "&lt;", 4); break;
            case '>': ns_str_append_len(&out, "&gt;", 4); break;
            case '"': ns_str_append_len(&out, "&quot;", 6); break;
            default: ns_str_append_len(&out, s.data + i, 1); break;
        }
    }
    ns_array_push(out.data, '\0');
    return out;
}

static ns_bool ns_str_ends_with(ns_str s, ns_str suffix) {
    return s.len >= suffix.len && strncmp(s.data + s.len - suffix.len, suffix.data, suffix.len) == 0;
}

#if defined(NS_DARWIN)
static ns_str ns_build_app_output(ns_str output) {
    if (ns_str_ends_with(output, ns_str_cstr(".app"))) return output;
    return ns_str_concat(output, ns_str_cstr(".app"));
}

static void ns_copy_file_or_exit(ns_str src, ns_str dst) {
    ns_str data = ns_os_read_file(src);
    if (data.data == ns_null) ns_exit(1, "build", "failed to read icon %.*s.\n", src.len, src.data);

    FILE *file = fopen(dst.data, "wb");
    if (!file) ns_exit(1, "build", "failed to copy icon to %.*s.\n", dst.len, dst.data);
    if (data.len > 0 && fwrite(data.data, 1, data.len, file) != (size_t)data.len) {
        fclose(file);
        ns_exit(1, "build", "failed to copy icon to %.*s.\n", dst.len, dst.data);
    }
    fclose(file);
    ns_str_free(data);
}

static ns_str ns_xml_escape(ns_str s) {
    ns_str out = ns_str_null;
    for (i32 i = 0; i < s.len; i++) {
        switch (s.data[i]) {
            case '&': ns_str_append_len(&out, "&amp;", 5); break;
            case '<': ns_str_append_len(&out, "&lt;", 4); break;
            case '>': ns_str_append_len(&out, "&gt;", 4); break;
            case '"': ns_str_append_len(&out, "&quot;", 6); break;
            default: ns_str_append_len(&out, s.data + i, 1); break;
        }
    }
    ns_array_push(out.data, '\0');
    return out;
}
#endif

static ns_str ns_shell_quote(ns_str s) {
    ns_str q = ns_str_null;
    ns_str_append_len(&q, "'", 1);
    for (i32 i = 0; i < s.len; i++) {
        if (s.data[i] == '\'') {
            ns_str_append_len(&q, "'\\''", 4);
        } else {
            ns_str_append_len(&q, s.data + i, 1);
        }
    }
    ns_str_append_len(&q, "'", 1);
    ns_array_push(q.data, '\0');
    return q;
}

static void ns_archive_object(ns_str output, ns_str object) {
    ns_str q_output = ns_shell_quote(output);
    ns_str q_object = ns_shell_quote(object);
    ns_str cmd = ns_str_null;
    ns_str_append_len(&cmd, "ar rcs ", 7);
    ns_str_append_len(&cmd, q_output.data, q_output.len);
    ns_str_append_len(&cmd, " ", 1);
    ns_str_append_len(&cmd, q_object.data, q_object.len);
    ns_array_push(cmd.data, '\0');

    f64 archive_start = ns_build_profile_begin("archive_library");
    i32 ret = system(cmd.data);
    ns_build_profile_end("archive_library", archive_start);
    if (ret != 0) {
        ns_exit(1, "build", "failed to archive %.*s.\n", output.len, output.data);
    }

    remove(object.data);
}

static ns_ssa_module *ns_compile_source_to_ssa(ns_str source, ns_str filename, ns_line_loc *line_map,
                                               ns_bool wasm_target) {
    ctx.line_map = line_map;
    f64 parse_start = ns_build_profile_begin("parse");
    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    ns_return_assert(ret);
    ns_build_profile_end("parse", parse_start);

    f64 ssa_start = ns_build_profile_begin("lower_ssa");
    ns_return_ptr ssa_ret = ns_ssa_build_with_runtime_paths_options(
        &ctx, vm.ref_path, vm.lib_path, vm.lib_fallback_path, wasm_target);
    if (ns_return_is_error(ssa_ret)) ns_return_assert(ssa_ret);
    ns_build_profile_end("lower_ssa", ssa_start);
    return ssa_ret.r;
}

// Installed declaration file of an external `use` module, resolved the same
// way the SSA builder resolves it. The path is returned even when the file is
// absent so that installing the module later invalidates a recorded build.
static ns_str ns_build_module_ref_path(ns_str name) {
    if (vm.ref_path.data == ns_null || vm.ref_path.len == 0) return ns_str_null;
    ns_str file = ns_str_concat(name, ns_str_cstr(".ns"));
    ns_str path = ns_path_join(vm.ref_path, file);
    ns_str_free(file);
    return path;
}

// Stamp what the linker read: every file that contributed a line, plus the
// declaration of each external module the merged unit still imports. Sibling
// modules pulled in by `use` are only known here, after linking.
static void ns_build_cache_add_linked(ns_build_cache *cache, ns_line_loc *map, ns_str *external) {
    ns_str previous = ns_str_null;
    for (i32 i = 0, l = (i32)ns_array_length(map); i < l; i++) {
        // Lines of one file are contiguous, so this skips the repeat lookups.
        if (previous.data != ns_null && ns_str_equals(previous, map[i].f)) continue;
        previous = map[i].f;
        ns_build_cache_add(cache, map[i].f);
    }
    for (i32 i = 0, l = (i32)ns_array_length(external); i < l; i++) {
        ns_str path = ns_build_module_ref_path(external[i]);
        ns_build_cache_add(cache, path);
        ns_str_free(path);
    }
}

static ns_str ns_link_build_input(ns_build_input *in, ns_build_cache *cache, ns_line_loc **map) {
    ns_str *external = ns_null;
    f64 link_start = ns_build_profile_begin("link_sources");
    ns_str merged = in->has_manifest
                        ? ns_project_link_all(in->scope, in->source, in->filename, false, map, &external)
                        : ns_project_link(in->scope, in->source, in->filename, map, &external);
    ns_build_profile_end("link_sources", link_start);

    f64 dependency_start = ns_build_profile_begin("track_dependencies");
    if (cache != ns_null) ns_build_cache_add_linked(cache, *map, external);
    for (i32 i = 0, l = (i32)ns_array_length(external); i < l; i++) ns_str_free(external[i]);
    ns_array_free(external);
    ns_build_profile_end("track_dependencies", dependency_start);
    return merged;
}

static ns_ssa_module *ns_compile_build_input(ns_build_input *in, ns_build_cache *cache) {
    ns_line_loc *map = ns_null;
    ns_str merged = ns_link_build_input(in, cache, &map);
    return ns_compile_source_to_ssa(merged, in->filename, map, ns_build_target_is_wasm(in->target));
}

// Resolve what a build compiles. `target_name` selects one `[[targets]]` table
// of the manifest; an empty name uses the default target, or the top-level
// `entry` of a manifest that declares no targets. An explicit file path keeps
// its own entry, but still inherits the manifest fields of its project.
static ns_build_input ns_build_input_resolve(ns_str path, ns_str target_name) {
    ns_build_input in = {0};
    // A loose script has no manifest to declare otherwise, so it asks for a
    // native artifact the way it always has.
    in.link = true;
    in.mode = NS_RUN_EXEC;
    ns_bool manifest_entry = false;

    if (path.len == 0) {
        ns_str cwd = ns_getcwd();
        in.scope = ns_project_root(cwd);
        in.has_manifest = true;
        manifest_entry = true;
    } else if (ns_is_dir(path)) {
        in.scope = ns_project_root(path);
        in.has_manifest = true;
        manifest_entry = true;
    } else {
        in.filename = path;
        if (!ns_find_project_root(path, &in.scope)) in.scope = ns_path_dirname_safe(path);
        in.has_manifest = ns_file_exists(ns_path_join(in.scope, ns_str_cstr("ns.mod")));
        // An explicit path to a declared entry builds that target.
        if (in.has_manifest && target_name.len == 0) {
            target_name = ns_manifest_target_for_entry(in.scope, path);
        }
    }

    if (in.has_manifest) {
        ns_manifest_selection sel = ns_manifest_select(in.scope, target_name);
        if (manifest_entry) {
            if (sel.entry_file.data == ns_null)
                ns_exit(1, "build", "ns.mod at %.*s declares no `entry` to build.\n",
                        in.scope.len, in.scope.data);
            in.filename = sel.entry_file;
        }
        in.name = sel.name;
        in.module_type = sel.type;
        in.target = sel.platform;
        in.icon = sel.icon;
        in.macos_icon = sel.macos_icon;
        in.shell = sel.shell;
        in.target_name = sel.target_name;
        in.macos_agent = sel.macos_agent;
        in.link = sel.link;
        in.mode = sel.mode;
    }

    in.source = ns_os_read_file(in.filename);
    if (in.source.data == ns_null || in.source.len == 0) {
        ns_exit(1, "build", "empty file or folder %.*s.\n", in.filename.len, in.filename.data);
    }
    if (in.name.data == ns_null) in.name = ns_path_filename(in.filename);
    return in;
}

static ns_str ns_project_current_executable(void);
static ns_bool ns_build_type_is_app(ns_str t);

// The file or bundle directory a build produces. `ns build` keeps it when
// every recorded input is unchanged, so the artifact must be checked by the
// same path the emitters write.
static ns_str ns_build_artifact_path(ns_build_kind kind, ns_str output) {
    if (kind == NS_BUILD_APP) {
        ns_asm_target target;
        ns_asm_get_current_target(&target);
        if (target.os == NS_OS_DARWIN) {
            if (!ns_str_has_suffix(output, ".app")) return ns_str_concat(output, ns_str_cstr(".app"));
        }
    }
    return ns_str_concat(output, ns_str_cstr(""));
}

// Everything besides the input files that decides what the artifact contains:
// the toolchain version, the artifact kind, the host and project targets, and
// the output path. A change here rebuilds even when no source changed.
static ns_str ns_build_config(ns_build_input *in, ns_build_kind kind, ns_str output) {
    ns_asm_target target;
    ns_asm_get_current_target(&target);
    ns_str arch = ns_arch_str(target.arch);
    ns_str os = ns_os_str(target.os);

    ns_str config = ns_str_null;
    ns_str_append_cstr(&config, "ns ");
    ns_str_append_i32(&config, (i32)VERSION_MAJOR);
    ns_str_append_cstr(&config, ".");
    ns_str_append_i32(&config, (i32)VERSION_MINOR);
    ns_str_append_cstr(&config, " kind ");
    ns_str_append_i32(&config, (i32)kind);
    ns_str_append_cstr(&config, " host ");
    ns_str_append(&config, arch);
    ns_str_append_cstr(&config, "-");
    ns_str_append(&config, os);
    ns_str_append_cstr(&config, " target ");
    ns_str_append(&config, in->target.len > 0 ? in->target : ns_str_cstr("native"));
    ns_str_append_cstr(&config, " output ");
    ns_str_append(&config, output);
    if (ns_linux_shared_sdk_app()) ns_str_append_cstr(&config, " shared-app");
    if (ns_shader_mesh_enabled()) ns_str_append_cstr(&config, " frame-mesh-v1");
    if (ns_shader_debug_enabled()) ns_str_append_cstr(&config, " frame-debug-v2");
    ns_array_push(config.data, '\0');
    return config;
}

// What `assets = ["res", "data/levels"]` names: the files and directories a
// bundle packages, as paths relative to the project root. A manifest that
// declares none returns nothing; ns_project_asset_paths adds the conventional
// directories in that case.
static ns_str *ns_project_asset_declared(ns_str root) {
    ns_str manifest_path = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str manifest = ns_os_read_file(manifest_path);
    ns_str *declared = ns_manifest_values(manifest, "assets");
    ns_str *paths = ns_null;
    for (i32 i = 0, count = ns_array_length(declared); i < count; i++) {
        if (declared[i].len > 0) ns_array_push(paths, ns_str_dup(declared[i]));
    }
    ns_array_free(declared);
    ns_str_free(manifest);
    ns_str_free(manifest_path);
    return paths;
}

// Every packaged path, declared or conventional. A path keeps the name it has
// in the project, because an app bundle enters its resource directory before
// the program runs: one relative path then reads the same file whether the
// project was interpreted from its root or launched as a bundle.
static ns_str *ns_project_asset_paths(ns_str root) {
    ns_str *paths = ns_project_asset_declared(root);
    if (ns_array_length(paths) > 0) return paths;

    ns_array_push(paths, ns_str_dup(ns_str_cstr("assets")));
    ns_str manifest_path = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str manifest = ns_os_read_file(manifest_path);
    ns_str source = ns_manifest_value(manifest, "source");
    if (source.data != ns_null && source.len > 0 && !ns_str_equals(source, ns_str_cstr("."))) {
        ns_array_push(paths, ns_path_join(source, ns_str_cstr("assets")));
    }
    ns_str_free(source);
    ns_str_free(manifest);
    ns_str_free(manifest_path);
    return paths;
}

static void ns_project_asset_paths_free(ns_str *paths) {
    for (i32 i = 0, count = ns_array_length(paths); i < count; i++) ns_str_free(paths[i]);
    ns_array_free(paths);
}

// Stamp the inputs a build reads before it links: the running toolchain, the
// entry, and the manifest and its source set compile into the artifact, while
// the page shell, the icon, and the resources a bundle packages only travel
// beside it. Files the linker discovers are added afterwards by
// ns_compile_build_input, and remain guarded by the recorded stamps of the
// previous build.
static ns_str ns_cook_project_path(ns_str executable) {
    ns_str directory = ns_path_dirname_safe(executable);
    ns_str project = ns_path_join(directory, ns_str_cstr("../nscode/ns_cook"));
    ns_str manifest = ns_path_join(project, ns_str_cstr("ns.mod"));
    if (!ns_file_exists(manifest)) {
        ns_str_free(project);
        project = ns_path_join(directory, ns_str_cstr("../share/nscode/ns_cook"));
    }
    ns_str_free(manifest);
    ns_str_free(directory);
    return project;
}

static void ns_build_cache_collect(ns_build_cache *cache, ns_build_input *in) {
    // A rebuilt ns emits different code from the same sources.
    ns_str executable = ns_project_current_executable();
    ns_build_cache_add(cache, executable);
    ns_str_free(executable);

    // A shader bundle changes the strings folded into the executable.
    const char *bundle = getenv("NS_SHADER_BUNDLE");
    if (bundle && *bundle) ns_build_cache_add(cache, ns_str_cstr((char *)bundle));
    ns_build_cache_add(cache, in->filename);
    if (!in->has_manifest) return;

    ns_str manifest = ns_path_join(in->scope, ns_str_cstr("ns.mod"));
    ns_build_cache_add(cache, manifest);
    ns_str_free(manifest);
    ns_build_cache_add_package(cache, in->icon);
    ns_build_cache_add_package(cache, in->shell);
    // Packaging delegates to ns_cook. A change to its launcher, rules or
    // encoders must refresh the bundle even when application sources are intact.
    ns_str self = ns_project_current_executable();
    ns_str tool_project = ns_cook_project_path(self);
    ns_str directory = ns_path_dirname_safe(self);
    ns_str launcher = ns_path_join(directory, ns_str_cstr(NS_COOK_TOOL));
    ns_str tool_manifest = ns_path_join(tool_project, ns_str_cstr("ns.mod"));
    ns_str tool_sources = ns_path_join(tool_project, ns_str_cstr("src"));
    ns_build_cache_add_package(cache, launcher);
    ns_build_cache_add_package(cache, tool_manifest);
    ns_build_cache_add_package_tree(cache, tool_sources);
    ns_str_free(tool_sources);
    ns_str_free(tool_manifest);
    ns_str_free(launcher);
    ns_str_free(directory);
    ns_str_free(tool_project);
    ns_str_free(self);

    ns_project_source *sources = ns_project_sources(in->scope, in->filename);
    for (i32 i = 0, count = ns_array_length(sources); i < count; i++) {
        if (!ns_project_source_is_test(sources[i])) ns_build_cache_add(cache, sources[i].path);
    }
    ns_project_sources_free(sources);

    // Assets are copied into app and browser bundles rather than compiled, so
    // a browser build refreshes them without rebuilding the module.
    ns_str *assets = ns_project_asset_paths(in->scope);
    for (i32 i = 0, count = ns_array_length(assets); i < count; i++) {
        ns_str path = ns_path_join(in->scope, assets[i]);
        // A packaged path is a directory or a single file; only one of these
        // records anything for either kind.
        ns_build_cache_add_package_tree(cache, path);
        if (!ns_is_dir(path)) ns_build_cache_add_package(cache, path);
        ns_str_free(path);
    }
    ns_project_asset_paths_free(assets);
}

enum {
    NS_WASM_MOD_STD      = 1u << 0,
    NS_WASM_MOD_WASM     = 1u << 1,
    NS_WASM_MOD_VIEW     = 1u << 2,
    NS_WASM_MOD_GPU      = 1u << 3,
    NS_WASM_MOD_SHADER   = 1u << 4,
    NS_WASM_MOD_UI       = 1u << 5,
    NS_WASM_MOD_OS       = 1u << 6,
    NS_WASM_MOD_IO       = 1u << 7,
    NS_WASM_MOD_NET      = 1u << 8,
    NS_WASM_MOD_RTC      = 1u << 9,
    NS_WASM_MOD_COMPRESS = 1u << 10,
    NS_WASM_MOD_AUDIO    = 1u << 11,
    NS_WASM_MOD_XR       = 1u << 12,
    NS_WASM_MOD_HTTP     = 1u << 13,
    NS_WASM_MOD_WEB      = 1u << 14,
    NS_WASM_MOD_ALL      = 0x7FFFu,
};

static ns_bool ns_wasm_has_runtime_dir(ns_str dir) {
    if (!ns_is_dir(dir)) return false;
    ns_str marker = ns_path_join(dir, ns_str_cstr("core.js"));
    ns_bool ok = ns_file_exists(marker);
    ns_str_free(marker);
    return ok;
}

static ns_str ns_wasm_runtime_dir(void) {
    ns_str executable = ns_project_current_executable();
    ns_str bin = ns_path_dirname_safe(executable);
    ns_str root = ns_path_parent(bin);
    ns_str_free(executable);
    ns_str_free(bin);
    ns_str dir = ns_path_join(root, ns_str_cstr("lib/wasm"));
    if (ns_wasm_has_runtime_dir(dir)) {
        ns_str_free(root);
        return dir;
    }
    ns_str_free(dir);
    dir = ns_path_join(root, ns_str_cstr("ref/wasm"));
    ns_str_free(root);
    if (ns_wasm_has_runtime_dir(dir)) return dir;
    ns_str_free(dir);
    ns_exit(1, "build", "installed wasm middleware directory lib/wasm was not found.\n");
    return ns_str_null;
}

static ns_bool ns_wasm_read_u32(const u8 *data, i32 end, i32 *pos, u32 *out) {
    u32 value = 0;
    i32 shift = 0;
    for (;;) {
        if (*pos >= end || shift > 28) return false;
        u8 byte = data[(*pos)++];
        if (shift == 28 && (byte & 0xF0u) != 0) return false;
        value |= (u32)(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            *out = value;
            return true;
        }
        shift += 7;
    }
}

static ns_bool ns_wasm_skip_limits(const u8 *data, i32 end, i32 *pos) {
    if (*pos >= end) return false;
    u8 flags = data[(*pos)++];
    u32 ignored = 0;
    if (!ns_wasm_read_u32(data, end, pos, &ignored)) return false;
    if ((flags & 0x01u) != 0 && !ns_wasm_read_u32(data, end, pos, &ignored)) return false;
    return true;
}

static u32 ns_wasm_module_bit(ns_str module) {
    if (ns_str_equals_STR(module, "std")) return NS_WASM_MOD_STD;
    if (ns_str_equals_STR(module, "wasm")) return NS_WASM_MOD_WASM;
    if (ns_str_equals_STR(module, "view")) return NS_WASM_MOD_VIEW;
    if (ns_str_equals_STR(module, "gpu")) return NS_WASM_MOD_GPU;
    if (ns_str_equals_STR(module, "shader")) return NS_WASM_MOD_SHADER;
    if (ns_str_equals_STR(module, "ui")) return NS_WASM_MOD_UI;
    if (ns_str_equals_STR(module, "os")) return NS_WASM_MOD_OS;
    if (ns_str_equals_STR(module, "io")) return NS_WASM_MOD_IO;
    if (ns_str_equals_STR(module, "net")) return NS_WASM_MOD_NET;
    if (ns_str_equals_STR(module, "http")) return NS_WASM_MOD_HTTP;
    if (ns_str_equals_STR(module, "web")) return NS_WASM_MOD_WEB;
    if (ns_str_equals_STR(module, "compress")) return NS_WASM_MOD_COMPRESS;
    if (ns_str_equals_STR(module, "audio")) return NS_WASM_MOD_AUDIO;
    return NS_WASM_MOD_ALL;
}

static u32 ns_wasm_scan_imports(ns_str wasm_path) {
    ns_str bytes = ns_os_read_file(wasm_path);
    if (bytes.data == ns_null || bytes.len < 8) {
        ns_str_free(bytes);
        return NS_WASM_MOD_ALL;
    }
    const u8 *data = (const u8 *)bytes.data;
    if (data[0] != 0x00 || data[1] != 'a' || data[2] != 's' || data[3] != 'm' ||
        data[4] != 0x01 || data[5] != 0x00 || data[6] != 0x00 || data[7] != 0x00) {
        ns_str_free(bytes);
        return NS_WASM_MOD_ALL;
    }
    i32 pos = 8;
    u32 mask = 0;
    while (pos < bytes.len) {
        u8 section_id = data[pos++];
        u32 section_size = 0;
        if (!ns_wasm_read_u32(data, bytes.len, &pos, &section_size) ||
            section_size > (u32)(bytes.len - pos)) {
            mask = NS_WASM_MOD_ALL;
            break;
        }
        i32 section_end = pos + (i32)section_size;
        if (section_id == 2) {
            u32 count = 0;
            if (!ns_wasm_read_u32(data, section_end, &pos, &count)) {
                mask = NS_WASM_MOD_ALL;
                break;
            }
            for (u32 i = 0; i < count; ++i) {
                u32 mod_len = 0, name_len = 0;
                if (!ns_wasm_read_u32(data, section_end, &pos, &mod_len) ||
                    mod_len > (u32)(section_end - pos)) {
                    mask = NS_WASM_MOD_ALL;
                    goto done;
                }
                ns_str mod_name = ns_str_range((i8 *)bytes.data + pos, (i32)mod_len);
                pos += (i32)mod_len;
                mask |= ns_wasm_module_bit(mod_name);
                if (!ns_wasm_read_u32(data, section_end, &pos, &name_len) ||
                    name_len > (u32)(section_end - pos)) {
                    mask = NS_WASM_MOD_ALL;
                    goto done;
                }
                ns_str imp_name = ns_str_range((i8 *)bytes.data + pos, (i32)name_len);
                pos += (i32)name_len;
                if (ns_str_equals_STR(mod_name, "net") && imp_name.len >= 8 &&
                    memcmp(imp_name.data, "net_rtc_", 8) == 0) mask |= NS_WASM_MOD_RTC;
                if (ns_str_equals_STR(mod_name, "view") &&
                    ((imp_name.len >= 15 && memcmp(imp_name.data, "view_immersive_", 15) == 0) ||
                     (imp_name.len >= 9 && memcmp(imp_name.data, "view_hand", 9) == 0))) {
                    mask |= NS_WASM_MOD_XR;
                }
                if (pos >= section_end) {
                    mask = NS_WASM_MOD_ALL;
                    goto done;
                }
                u8 kind = data[pos++];
                u32 ignored = 0;
                if (kind == 0x00) {
                    if (!ns_wasm_read_u32(data, section_end, &pos, &ignored)) {
                        mask = NS_WASM_MOD_ALL;
                        goto done;
                    }
                } else if (kind == 0x01) {
                    if (pos >= section_end) {
                        mask = NS_WASM_MOD_ALL;
                        goto done;
                    }
                    pos++;
                    if (!ns_wasm_skip_limits(data, section_end, &pos)) {
                        mask = NS_WASM_MOD_ALL;
                        goto done;
                    }
                } else if (kind == 0x02) {
                    if (!ns_wasm_skip_limits(data, section_end, &pos)) {
                        mask = NS_WASM_MOD_ALL;
                        goto done;
                    }
                } else if (kind == 0x03) {
                    if (section_end - pos < 2) {
                        mask = NS_WASM_MOD_ALL;
                        goto done;
                    }
                    pos += 2;
                } else if (kind == 0x04) {
                    if (pos >= section_end) {
                        mask = NS_WASM_MOD_ALL;
                        goto done;
                    }
                    pos++;
                    if (!ns_wasm_read_u32(data, section_end, &pos, &ignored)) {
                        mask = NS_WASM_MOD_ALL;
                        goto done;
                    }
                } else {
                    mask = NS_WASM_MOD_ALL;
                    goto done;
                }
            }
            break;
        }
        pos = section_end;
    }
done:
    ns_str_free(bytes);
    return mask;
}

static void ns_wasm_assemble_runtime(ns_str runtime_dir, u32 imports, ns_str dst, ns_build_cache *cache) {
    static const struct {
        const char *file;
        u32 mask;
    } parts[] = {
        {"abi.js", 0},
        {"view.js", NS_WASM_MOD_VIEW | NS_WASM_MOD_GPU | NS_WASM_MOD_UI},
        {"xr_shaders.generated.js", NS_WASM_MOD_XR},
        {"xr.js", NS_WASM_MOD_XR},
        {"assets.js", NS_WASM_MOD_OS | NS_WASM_MOD_IO | NS_WASM_MOD_UI | NS_WASM_MOD_AUDIO | NS_WASM_MOD_COMPRESS},
        {"net.js", NS_WASM_MOD_RTC},
        {"http.js", NS_WASM_MOD_HTTP},
        {"web.js", NS_WASM_MOD_WEB},
        {"host.js", NS_WASM_MOD_STD | NS_WASM_MOD_WASM | NS_WASM_MOD_OS | NS_WASM_MOD_IO | NS_WASM_MOD_NET | NS_WASM_MOD_COMPRESS},
        {"audio.js", NS_WASM_MOD_AUDIO},
        {"gpu_wgsl.js", NS_WASM_MOD_GPU | NS_WASM_MOD_SHADER},
        {"gpu_pipeline.js", NS_WASM_MOD_GPU | NS_WASM_MOD_SHADER},
        {"gpu_shaders.generated.js", NS_WASM_MOD_GPU | NS_WASM_MOD_SHADER},
        {"gpu.js", NS_WASM_MOD_GPU | NS_WASM_MOD_SHADER},
        {"ui_canvas.js", NS_WASM_MOD_UI},
        {"ui_shaders.generated.js", NS_WASM_MOD_UI},
        {"ui_webgpu.js", NS_WASM_MOD_UI},
        {"ui_commands.js", NS_WASM_MOD_UI},
        {"ui_widgets.js", NS_WASM_MOD_UI},
        {"core.js", 0},
    };
    ns_str assembled = ns_str_null;
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        if (parts[i].mask != 0 && (imports & parts[i].mask) == 0) continue;
        ns_str part_path = ns_path_join(runtime_dir, ns_str_cstr(parts[i].file));
        ns_str chunk = ns_os_read_file(part_path);
        if (chunk.data == ns_null) {
            ns_exit(1, "build", "failed to read wasm middleware %.*s.\n", part_path.len, part_path.data);
        }
        // Each included fragment is a packaged input: editing one refreshes
        // the bundle without recompiling the module.
        ns_build_cache_add_package(cache, part_path);
        ns_str_append_cstr(&assembled, "// --- wasm/");
        ns_str_append_cstr(&assembled, parts[i].file);
        ns_str_append_cstr(&assembled, " ---\n");
        if (chunk.len > 0) {
            ns_str_append_len(&assembled, chunk.data, chunk.len);
            if (chunk.data[chunk.len - 1] != '\n') ns_str_append_len(&assembled, "\n", 1);
        }
        ns_str_free(chunk);
        ns_str_free(part_path);
    }
    ns_build_ensure_output_dir(dst);
    ns_write_text_file(dst, assembled);
    ns_str_free(assembled);
}

static ns_str ns_build_default_icon_source(void) {
    ns_str executable = ns_project_current_executable();
    ns_str bin = ns_path_dirname_safe(executable);
    ns_str root = ns_path_parent(bin);
    ns_str sample = ns_path_join(root, ns_str_cstr("sample"));
    ns_str source = ns_path_join(sample, ns_str_cstr("ns.svg"));
    if (ns_file_exists(source)) return source;
    ns_str_free(source);
    source = ns_path_join(root, ns_str_cstr("ref/ns.svg"));
    if (ns_file_exists(source)) return source;
    ns_exit(1, "build", "installed default icon ns.svg was not found.\n");
    return ns_str_null;
}

static ns_str ns_wasm_favicon_filename(ns_str icon) {
    ns_str basename = ns_path_basename_with_extension(icon);
    i32 dot = -1;
    for (i32 i = 0; i < basename.len; ++i) {
        if (basename.data[i] == '.') dot = i;
    }
    ns_str filename = ns_str_null;
    ns_str_append_cstr(&filename, "favicon");
    if (dot >= 0) {
        ns_bool safe = true;
        for (i32 i = dot + 1; i < basename.len; ++i) {
            i8 c = basename.data[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
                safe = false;
                break;
            }
        }
        if (safe && dot + 1 < basename.len) {
            ns_str_append_len(&filename, ".", 1);
            for (i32 i = dot + 1; i < basename.len; ++i) {
                i8 c = basename.data[i];
                if (c >= 'A' && c <= 'Z') c = (i8)(c - 'A' + 'a');
                ns_str_append_len(&filename, &c, 1);
            }
        }
    }
    ns_array_push(filename.data, '\0');
    return filename;
}

// Expand the stable placeholders accepted by a custom Wasm HTML shell.
// Keeping this deliberately small makes the shell a static asset rather than
// introducing a template language into the project manifest.
static ns_str ns_wasm_shell_replace(ns_str source, const char *token, ns_str value) {
    ns_str out = ns_str_null;
    i32 token_len = (i32)strlen(token);
    for (i32 i = 0; i < source.len;) {
        if (i + token_len <= source.len && strncmp(source.data + i, token, (size_t)token_len) == 0) {
            ns_str_append_len(&out, value.data, value.len);
            i += token_len;
        } else {
            ns_str_append_len(&out, source.data + i, 1);
            i++;
        }
    }
    return out;
}

static ns_ssa_fn *ns_wasm_find_function(ns_ssa_module *ssa, const char *name) {
    for (i32 i = 0, l = (i32)ns_array_length(ssa->fns); i < l; ++i) {
        if (ns_str_equals(ssa->fns[i].name, ns_str_cstr((char *)name))) return &ssa->fns[i];
    }
    return ns_null;
}

static void ns_wasm_validate_browser_entry(ns_ssa_module *ssa) {
    ns_ssa_fn *main_fn = ns_wasm_find_function(ssa, "main");
    if (!main_fn) ns_exit(1, "build", "wasm app requires fn main() or fn main() i32.\n");
    if (ns_array_length(main_fn->params) != 0 ||
        (!ns_type_is(main_fn->ret, NS_TYPE_VOID) && !ns_type_is(main_fn->ret, NS_TYPE_I32))) {
        ns_exit(1, "build", "wasm main must have signature fn main() or fn main() i32.\n");
    }
    ns_ssa_fn *frame = ns_wasm_find_function(ssa, "frame");
    if (frame && (ns_array_length(frame->params) != 3 ||
                  !ns_type_is(frame->params[0], NS_TYPE_F64) ||
                  !ns_type_is(frame->params[1], NS_TYPE_I32) ||
                  !ns_type_is(frame->params[2], NS_TYPE_I32) ||
                  !ns_type_is(frame->ret, NS_TYPE_VOID))) {
        ns_exit(1, "build", "optional wasm frame must be fn frame(time_ms: f64, width: i32, height: i32).\n");
    }
}

// Resolve existing directories through symlinks and Windows junctions.
// Call only after creating the output directory, before writing any files.
static ns_str ns_bundle_real(ns_str path) {
    ns_str z = ns_str_dup(path);
#ifdef _WIN32
    char buf[32768];
    HANDLE h = CreateFileA(z.data, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD n = h == INVALID_HANDLE_VALUE ? 0 : GetFinalPathNameByHandleA(h, buf, sizeof(buf), 0);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!n || n >= sizeof(buf))
#else
    char buf[PATH_MAX];
    if (!realpath(z.data, buf))
#endif
        ns_exit(1, "build", "cannot resolve bundle path %s.\n", z.data);
    ns_str_free(z);
    return ns_str_dup(ns_str_cstr(buf));
}

static ns_bool ns_bundle_contains(ns_str parent, ns_str child) {
    if (child.len < parent.len) return false;
    for (i32 i = 0; i < parent.len; ++i) {
        if (tolower((unsigned char)parent.data[i]) != tolower((unsigned char)child.data[i])) return false;
    }
    return child.len == parent.len || child.data[parent.len] == NS_PATH_SEPARATOR ||
           parent.data[parent.len - 1] == NS_PATH_SEPARATOR;
}

static void ns_bundle_guard(ns_str root, ns_str dir, ns_str *paths) {
    ns_str out = ns_bundle_real(dir);
    ns_str project = ns_bundle_real(root);
    ns_str src = ns_project_source_dir(root);
    ns_str source = ns_bundle_real(src);
    if (ns_bundle_contains(out, project) || ns_bundle_contains(out, source) ||
        (!ns_str_equals(project, source) && ns_bundle_contains(source, out)))
        ns_exit(1, "build", "bundle output overlaps project or source directory: %s.\n", out.data);

    ns_str *inputs = ns_null;
    ns_array_push(inputs, ns_path_join(root, ns_str_cstr("assets")));
    ns_array_push(inputs, ns_path_join(src, ns_str_cstr("assets")));
    for (i32 i = 0; i < (i32)ns_array_length(paths); ++i)
        ns_array_push(inputs, ns_path_join(root, paths[i]));
    for (i32 i = 0; i < (i32)ns_array_length(inputs); ++i) {
        if (!ns_is_dir(inputs[i]) && !ns_file_exists(inputs[i])) continue;
        ns_str input = ns_bundle_real(inputs[i]);
        if (ns_bundle_contains(input, out) || ns_bundle_contains(out, input))
            ns_exit(1, "build", "bundle output overlaps source asset %s.\n", input.data);
        ns_str_free(input);
    }
    // No existing destination component may redirect cleanup outside the bundle.
    for (i32 i = -1; i < (i32)ns_array_length(paths); ++i) {
        ns_str rel = i < 0 ? ns_str_cstr("assets") : paths[i];
        if (!rel.len || ns_path_is_absolute(rel)) ns_exit(1, "build", "invalid bundle asset path.\n");
        for (i32 a = 0, b = 0; b <= rel.len; ++b) {
            if (b < rel.len && rel.data[b] != '/' && rel.data[b] != '\\') continue;
            ns_str part = ns_str_range(rel.data + a, b - a);
#ifdef _WIN32
            if (b > a && (rel.data[b - 1] == '.' || rel.data[b - 1] == ' ' || memchr(part.data, ':', part.len)))
                ns_exit(1, "build", "invalid Windows asset path.\n");
#endif
            if (ns_str_equals_STR(part, "..") || ns_str_equals_STR(part, ".") || a == b)
                ns_exit(1, "build", "unsafe bundle asset path %.*s.\n", rel.len, rel.data);
            ns_str dst = ns_path_join(dir, ns_str_range(rel.data, b));
#ifdef _WIN32
            DWORD attr = GetFileAttributesA(dst.data);
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT))
#else
            struct stat st;
            if (!lstat(dst.data, &st) && S_ISLNK(st.st_mode))
#endif
                ns_exit(1, "build", "refusing linked bundle destination %s.\n", dst.data);
            ns_str_free(dst);
            a = b + 1;
        }
    }
    ns_project_asset_paths_free(inputs);
    ns_str_free(source);
    ns_str_free(src);
    ns_str_free(project);
    ns_str_free(out);
}

static void ns_wasm_build_status(const char *status, ns_str dir) {
    // nsc shares the Wasm packager. Respect its stdout mode for the Web
    // target too, including cached builds and asset-only changes.
    const char *style = ns_web_nsc ? getenv("NS_NSC_CONSOLE") : NULL;
    if (style && strcmp(style, "color") != 0) {
        printf("build: %s %.*s\n", status, dir.len, dir.data);
    } else {
        ns_info("build", "%s %.*s\n", status, dir.len, dir.data);
    }
}

static void ns_exec_build_wasm(ns_build_input *in, ns_str output, u8 requested_kind, ns_bool force) {
    if (!in->has_manifest) ns_exit(1, "build", "target = \"wasm\" requires ns.mod.\n");
    if (!ns_build_type_is_app(in->module_type) || requested_kind == NS_BUILD_LIB) {
        ns_exit(1, "build", "wasm v1 supports type = \"app\" only.\n");
    }
    if (requested_kind == NS_BUILD_EXE || ns_cli_build_target_set ||
        (output.len && !ns_str_has_suffix(output, ".wasm")))
        ns_exit(1, "build", "wasm target requires a .wasm output and no native flags. Select an exec target for .exe.\n");
    if (output.len == 0) output = ns_build_default_output(in, NS_BUILD_APP);
#ifdef _WIN32
    output = ns_str_dup(output);
    for (i32 i = 0; i < output.len; i++) if (output.data[i] == '/') output.data[i] = NS_PATH_SEPARATOR;
#endif
    ns_build_ensure_output_dir(output);

    ns_str *bundle_paths = ns_project_asset_declared(in->scope);
    ns_str bundle_dir = ns_path_dirname_safe(output);
    ns_bundle_guard(in->scope, bundle_dir, bundle_paths);
    ns_str_free(bundle_dir);
    ns_project_asset_paths_free(bundle_paths);

    // The module guards the whole bundle: everything else in .bin/ is copied or
    // generated from the same inputs. A packaged file is not one of them, so
    // editing a script, model or page only re-packages the bundle around the
    // module that is already there.
    f64 cache_start = ns_build_profile_begin("check_cache");
    ns_build_cache cache;
    ns_str config = ns_build_config(in, NS_BUILD_APP, output);
    ns_build_cache_open(&cache, output, config);
    ns_array_free(config.data);
    ns_build_cache_collect(&cache, in);
    ns_build_cache_state state = force ? (ns_build_cache_state){.compile = true, .package = true}
                                       : ns_build_cache_state_of(&cache);
    ns_build_profile_end("check_cache", cache_start);
    if (!state.compile && !state.package) {
        ns_str current = ns_path_dirname_safe(output);
        ns_wasm_build_status("up to date", current);
        ns_build_cache_free(&cache);
        ns_str_free(current);
        return;
    }

    ns_str artifact = ns_path_basename_with_extension(output);
    if (state.compile) {
        f64 compile_start = ns_build_profile_begin("compile");
        ns_ssa_module *ssa = ns_compile_build_input(in, &cache);
        ns_wasm_validate_browser_entry(ssa);
        ns_build_profile_end("compile", compile_start);

        ns_str map_url = ns_str_concat(artifact, ns_str_cstr(".map"));
        ns_str map_output = ns_str_concat(output, ns_str_cstr(".map"));
        ns_str temporary = ns_str_concat(output, ns_str_cstr(".tmp"));
        ns_str map_temporary = ns_str_concat(map_output, ns_str_cstr(".tmp"));
        f64 emit_start = ns_build_profile_begin("emit_wasm");
        ns_return_bool emitted = ns_wasm_emit_source_mapped(ssa, temporary, map_temporary,
                                                            map_url, in->scope);
        ns_ssa_module_free(ssa);
        ns_build_profile_end("emit_wasm", emit_start);
        if (ns_return_is_error(emitted)) {
            remove(temporary.data);
            remove(map_temporary.data);
            ns_return_assert(emitted);
        }
#if defined(_WIN32)
        remove(output.data);
        remove(map_output.data);
#endif
        if (rename(temporary.data, output.data) != 0) {
            remove(temporary.data);
            remove(map_temporary.data);
            ns_exit(1, "build", "failed to replace %.*s.\n", output.len, output.data);
        }
        if (rename(map_temporary.data, map_output.data) != 0) {
            remove(map_temporary.data);
            ns_exit(1, "build", "failed to replace %.*s.\n", map_output.len, map_output.data);
        }
    }

    f64 package_start = ns_build_profile_begin("package_wasm");
    ns_str out_dir = ns_path_dirname_safe(output);
    ns_str runtime_dst = ns_path_join(out_dir, ns_str_cstr("ns-wasm.js"));
    ns_str runtime_dir = ns_wasm_runtime_dir();
    u32 runtime_imports = ns_wasm_scan_imports(output);
    ns_wasm_assemble_runtime(runtime_dir, runtime_imports, runtime_dst, &cache);
    ns_str_free(runtime_dir);

    ns_bool uses_default_icon = in->icon.data == ns_null || in->icon.len == 0;
    ns_str icon_src = uses_default_icon ? ns_build_default_icon_source() : in->icon;
    ns_str favicon = uses_default_icon ? ns_str_cstr("ns.svg") : ns_wasm_favicon_filename(icon_src);
    ns_copy_file_contents(icon_src, ns_path_join(out_dir, favicon));
    ns_build_cache_add_package(&cache, icon_src);

    ns_str title = ns_html_escape(in->name);
    ns_str html = ns_str_null;
    ns_bool bundle_fonts = false;
    if (in->shell.data != ns_null && in->shell.len > 0) {
        ns_str custom = ns_os_read_file(in->shell);
        if (custom.data == ns_null) {
            ns_exit(1, "build", "wasm shell file not found: %.*s.\n", in->shell.len, in->shell.data);
        }
        bundle_fonts = strstr(custom.data, "{{ui_fonts}}") != NULL;
        if (bundle_fonts) {
            ns_str page = ns_wasm_shell_replace(custom, "{{ui_fonts}}", ns_str_cstr("assets/ns-fonts"));
            ns_str_free(custom);
            custom = page;
        }
        ns_str expanded = ns_wasm_shell_replace(custom, "{{wasm}}", artifact);
        ns_str_free(custom);
        custom = ns_wasm_shell_replace(expanded, "{{title}}", title);
        ns_str_free(expanded);
        expanded = ns_wasm_shell_replace(custom, "{{favicon}}", favicon);
        ns_str_free(custom);
        html = expanded;
    } else {
        ns_str_append_cstr(&html, "<!doctype html>\n<meta charset=\"utf-8\">\n<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n");
        ns_str_append_cstr(&html, "<title>");
        ns_str_append_len(&html, title.data, title.len);
        ns_str_append_cstr(&html, "</title>\n<link rel=\"icon\" href=\"./");
        ns_str_append_len(&html, favicon.data, favicon.len);
        ns_str_append_cstr(&html, "\">\n<style>html,body,canvas{width:100%;height:100%;margin:0;display:block;background:#111}canvas{outline:none}</style>\n");
        ns_str_append_cstr(&html, "<canvas id=\"ns-canvas\"></canvas>\n<script type=\"module\">import { boot } from './ns-wasm.js'; boot('./");
        ns_str_append_len(&html, artifact.data, artifact.len);
        ns_str_append_cstr(&html, "');</script>\n");
    }
    ns_write_text_file(ns_path_join(out_dir, ns_str_cstr("index.html")), html);

    ns_str source_dir = ns_project_source_dir(in->scope);
    ns_str assets = ns_path_join(source_dir, ns_str_cstr("assets"));
    ns_str output_assets = ns_path_join(out_dir, ns_str_cstr("assets"));
    if (!ns_str_equals(assets, output_assets)) {
        ns_remove_tree(output_assets);
        ns_copy_tree(assets, output_assets);
    }
    // A manifest that names its own packaged paths puts each of them beside the
    // page under the same relative name, which is the path the fetching program
    // already uses.
    ns_str *declared = ns_project_asset_declared(in->scope);
    for (i32 i = 0, count = ns_array_length(declared); i < count; i++) {
        ns_str source = ns_path_join(in->scope, declared[i]);
        ns_str destination = ns_path_join(out_dir, declared[i]);
        if (ns_str_equals(source, destination)) {
            // Nothing to do: the project already keeps them where the bundle
            // wants them.
        } else if (ns_is_dir(source)) {
            ns_remove_tree(destination);
            ns_copy_tree(source, destination);
        } else if (ns_file_exists(source)) {
            ns_copy_file_contents(source, destination);
        }
        ns_str_free(source);
        ns_str_free(destination);
    }
    ns_project_asset_paths_free(declared);
    if (bundle_fonts) {
        ns_str runtime = ns_wasm_runtime_dir();
        ns_str parent = ns_path_parent(runtime);
        ns_str fonts = ns_path_join(parent, ns_str_cstr("assets"));
        ns_str destination = ns_path_join(output_assets, ns_str_cstr("ns-fonts"));
        ns_copy_tree(fonts, destination);
        ns_build_cache_add_package_tree(&cache, fonts);
        ns_str_free(destination);
        ns_str_free(fonts);
        ns_str_free(parent);
        ns_str_free(runtime);
    }
    ns_build_profile_end("package_wasm", package_start);
    ns_wasm_build_status(state.compile ? "wasm bundle" : "packaged", out_dir);
    f64 write_cache_start = ns_build_profile_begin("write_cache");
    ns_build_cache_write(&cache);
    ns_build_profile_end("write_cache", write_cache_start);
    ns_build_cache_free(&cache);
}

static ns_bool ns_build_type_is_library(ns_str t) {
    return ns_str_equals(t, ns_str_cstr("library")) || ns_str_equals(t, ns_str_cstr("lib"));
}

static ns_bool ns_build_type_is_app(ns_str t) {
    return ns_str_equals(t, ns_str_cstr("app")) || ns_str_equals(t, ns_str_cstr("application"));
}

// A command-line program: a plain executable, never a host app bundle.
static ns_bool ns_build_type_is_cli(ns_str t) {
    return ns_str_equals(t, ns_str_cstr("cli")) || ns_str_equals(t, ns_str_cstr("exe")) ||
           ns_str_equals(t, ns_str_cstr("executable"));
}

static ns_bool ns_build_target_is_wasm(ns_str target) {
    return ns_str_equals(target, ns_str_cstr("wasm"));
}

static ns_build_kind ns_build_resolve_kind(ns_build_input *in, u8 requested) {
    // An emu target builds its ns_cpu image unless a kind is asked for.
    if (requested == NS_BUILD_AUTO && in->mode == NS_RUN_EMU) return NS_BUILD_CPU;
    if (requested == NS_BUILD_CPU) return NS_BUILD_CPU;
    if (requested == NS_BUILD_EXE) return NS_BUILD_EXE;
    if (requested == NS_BUILD_LIB) return NS_BUILD_LIB;
    if (requested == NS_BUILD_APP || ns_build_type_is_app(in->module_type)) {
        ns_asm_target target, host;
        ns_asm_get_current_target(&target);
        ns_asm_get_host_target(&host);
        if (target.os == NS_OS_DARWIN || target.os == NS_OS_WINDOWS ||
            (target.os == NS_OS_LINUX && host.os == NS_OS_LINUX)) return NS_BUILD_APP;
        return NS_BUILD_EXE;
    }
    if (ns_build_type_is_library(in->module_type)) return NS_BUILD_LIB;
    if (ns_build_type_is_cli(in->module_type)) return NS_BUILD_EXE;
    return NS_BUILD_EXE;
}

#if defined(NS_DARWIN)
// True when `candidate` exists and is at least as new as `reference`. Used to
// keep a bundle's generated .icns when the icon input did not change.
static ns_bool ns_path_newer_or_equal(ns_str candidate, ns_str reference) {
    struct stat a, b;
    if (stat(candidate.data, &a) != 0 || stat(reference.data, &b) != 0) return false;
    if (a.st_mtime != b.st_mtime) return a.st_mtime > b.st_mtime;
#if defined(__APPLE__)
    return a.st_mtimespec.tv_nsec >= b.st_mtimespec.tv_nsec;
#else
    return true;
#endif
}

static ns_bool ns_build_darwin_make_icns(ns_build_input *in, ns_str resources_dir, ns_str *out_icon_file) {
    ns_str icon = in->icon;
    if (icon.data == ns_null) return false;
    if (!ns_file_exists(icon)) ns_exit(1, "build", "icon file not found: %.*s.\n", icon.len, icon.data);

    ns_str icon_file = ns_str_cstr("AppIcon.icns");
    ns_str icns_path = ns_path_join(resources_dir, icon_file);
    // A manifest edit can select older artwork. A tool upgrade can change
    // which representations we package even when the artwork is unchanged.
    ns_str manifest = ns_path_join(in->scope, ns_str_cstr("ns.mod"));
    ns_str tool = ns_project_current_executable();
    ns_bool fresh = ns_path_newer_or_equal(icns_path, icon) && ns_path_newer_or_equal(icns_path, manifest) &&
                    ns_path_newer_or_equal(icns_path, tool);
    ns_str_free(tool);
    ns_str_free(manifest);
    if (!fresh && ns_str_ends_with(icon, ns_str_cstr(".icns"))) {
        ns_copy_file_or_exit(icon, icns_path);
    } else if (!fresh) {
        ns_str stage = ns_path_join(resources_dir, ns_str_cstr(".icon-XXXXXX"));
        if (!mkdtemp(stage.data)) ns_exit(1, "build", "cannot stage app icon: %s.\n", strerror(errno));
        ns_str iconset = ns_path_join(stage, ns_str_cstr("AppIcon.iconset"));
        ns_str output = ns_path_join(stage, icon_file);
        ns_bool ok = ns_project_macos_icns(icon.data, iconset.data, output.data) &&
                     rename(output.data, icns_path.data) == 0;
        ns_remove_tree(stage);
        ns_str_free(output);
        ns_str_free(iconset);
        ns_str_free(stage);
        if (!ok) ns_exit(1, "build", "failed to create icon %.*s.\n", icns_path.len, icns_path.data);
    }
    ns_str_free(icns_path);
    *out_icon_file = icon_file;
    return true;
}

static void ns_build_darwin_write_plist(ns_build_input *in, ns_str app_dir, ns_str executable_name, ns_str icon_file) {
    ns_str contents_dir = ns_path_join(app_dir, ns_str_cstr("Contents"));
    ns_str plist_path = ns_path_join(contents_dir, ns_str_cstr("Info.plist"));
    ns_str display_src = in->has_manifest ? ns_build_manifest_value(in->scope, "display_name") : ns_str_null;
    ns_str name = (display_src.data != ns_null && display_src.len > 0) ? ns_xml_escape(display_src) : ns_xml_escape(in->name);
    ns_str executable = ns_xml_escape(executable_name);
    ns_str identifier_src = ns_str_concat(ns_str_cstr("ns."), in->name);
    ns_str identifier = ns_xml_escape(identifier_src);
    ns_str icon = icon_file.data != ns_null ? ns_xml_escape(icon_file) : ns_str_null;

    ns_str plist = ns_str_null;
    ns_str_append_cstr(&plist, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    ns_str_append_cstr(&plist, "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n");
    ns_str_append_cstr(&plist, "<plist version=\"1.0\">\n<dict>\n");
    ns_str_append_cstr(&plist, "  <key>CFBundleName</key>\n  <string>");
    ns_str_append(&plist, name);
    ns_str_append_cstr(&plist, "</string>\n");
    ns_str_append_cstr(&plist, "  <key>CFBundleDisplayName</key>\n  <string>");
    ns_str_append(&plist, name);
    ns_str_append_cstr(&plist, "</string>\n");
    ns_str_append_cstr(&plist, "  <key>CFBundleExecutable</key>\n  <string>");
    ns_str_append(&plist, executable);
    ns_str_append_cstr(&plist, "</string>\n");
    ns_str_append_cstr(&plist, "  <key>CFBundleIdentifier</key>\n  <string>");
    ns_str_append(&plist, identifier);
    ns_str_append_cstr(&plist, "</string>\n");
    ns_str_append_cstr(&plist, "  <key>CFBundlePackageType</key>\n  <string>APPL</string>\n");
    if (in->macos_agent) ns_str_append_cstr(&plist, "  <key>LSUIElement</key>\n  <true/>\n");
    ns_str_append_cstr(&plist, "  <key>CFBundleVersion</key>\n  <string>1</string>\n");
    ns_str_append_cstr(&plist, "  <key>CFBundleShortVersionString</key>\n  <string>1.0</string>\n");
    if (icon_file.data != ns_null) {
        ns_str_append_cstr(&plist, "  <key>CFBundleIconFile</key>\n  <string>");
        ns_str_append(&plist, icon);
        ns_str_append_cstr(&plist, "</string>\n");
    }
    ns_str_append_cstr(&plist, "</dict>\n</plist>\n");
    ns_array_push(plist.data, '\0');
    ns_write_text_file(plist_path, plist);

    ns_str_free(contents_dir);
    ns_str_free(plist_path);
    ns_str_free(display_src);
    ns_str_free(name);
    ns_str_free(executable);
    ns_str_free(identifier_src);
    ns_str_free(identifier);
    ns_str_free(icon);
    ns_str_free(plist);
}

// An ad-hoc signature's designated requirement is its cdhash, so macOS privacy
// grants (Screen Recording, Accessibility) would stop matching after every
// rebuild. Pin the requirement to the bundle identifier instead, or sign with
// the certificate NS_CODESIGN_IDENTITY names.
static void ns_build_darwin_codesign_app(ns_str app_dir, ns_str identifier) {
    ns_str q_app_dir = ns_shell_quote(app_dir);
    const char *identity = getenv("NS_CODESIGN_IDENTITY");
    ns_str cmd = ns_str_null;
    if (identity != ns_null && identity[0] != '\0' && strcmp(identity, "-") != 0) {
        ns_str q_identity = ns_shell_quote(ns_str_cstr((char *)identity));
        ns_str_append_cstr(&cmd, "/usr/bin/codesign --force --timestamp=none --sign ");
        ns_str_append(&cmd, q_identity);
        ns_str_append_cstr(&cmd, " ");
        ns_str_free(q_identity);
    } else {
        ns_str requirement = ns_str_null;
        ns_str_append_cstr(&requirement, "=designated => identifier \"");
        ns_str_append(&requirement, identifier);
        ns_str_append_cstr(&requirement, "\"");
        ns_str q_requirement = ns_shell_quote(requirement);
        ns_str_append_cstr(&cmd, "/usr/bin/codesign --force --sign - --timestamp=none --requirements ");
        ns_str_append(&cmd, q_requirement);
        ns_str_append_cstr(&cmd, " ");
        ns_str_free(q_requirement);
        ns_str_free(requirement);
    }
    ns_str_append(&cmd, q_app_dir);
    ns_array_push(cmd.data, '\0');

    i32 ret = system(cmd.data);
    if (ret != 0) {
        ns_exit(1, "build", "failed to codesign app %.*s.\n", app_dir.len, app_dir.data);
    }

    ns_str_free(q_app_dir);
    ns_str_free(cmd);
}

#endif // NS_DARWIN

#if defined(NS_DARWIN) || defined(NS_LINUX)

static ns_str ns_native_rt_c_path(void) {
    ns_str exe = ns_project_current_executable();
    if (exe.data == ns_null) return ns_str_null;
    ns_str bin = ns_path_dirname_safe(exe);
    ns_str root = ns_path_parent(bin);
    ns_str src = ns_path_join(root, ns_str_cstr("src/ns_native_rt.c"));
    if (ns_file_exists(src)) return src;
    ns_str_free(src);
    return ns_path_join(root, ns_str_cstr("share/ns-runtime/src/ns_native_rt.c"));
}

static ns_str ns_native_rt_object_path(void) {
    ns_str exe = ns_project_current_executable();
    if (exe.data == ns_null) return ns_str_null;
    ns_str bin = ns_path_dirname_safe(exe);
    ns_str root = ns_path_parent(bin);
    ns_str object = ns_path_join(bin, ns_str_cstr("ns_native_rt.o"));
    if (!ns_file_exists(object)) {
        ns_str_free(object);
        ns_str lib = ns_path_join(root, ns_str_cstr("lib"));
        object = ns_path_join(lib, ns_str_cstr("ns_native_rt.o"));
        ns_str_free(lib);
    }
    ns_str_free(exe);
    ns_str_free(bin);
    ns_str_free(root);
    return object;
}

#endif // NS_DARWIN || NS_LINUX

#if !defined(_WIN32)
// True when `name` is executable on PATH or names an executable file.
static ns_bool ns_command_exists(const char *name) {
    ns_str cmd = ns_str_null;
    ns_str quoted = ns_shell_quote(ns_str_cstr((char *)name));
    ns_str_append_cstr(&cmd, "command -v ");
    ns_str_append(&cmd, quoted);
    ns_str_append_cstr(&cmd, " >/dev/null 2>&1");
    ns_array_push(cmd.data, '\0');
    i32 ret = system(cmd.data);
    ns_str_free(cmd);
    ns_str_free(quoted);
    return ret == 0;
}

// A GNU compiler for the Linux target. A named cross gcc on PATH is used as
// itself. Otherwise NS_LINUX_HOST is the Linux machine whose own gcc (and
// its GNU ld) performs the link; the returned text is just "gcc" because the
// command runs over ssh, not on this host. NS_CROSS_CC replaces either.
static ns_str ns_linux_cross_cc(void) {
    const char *env = getenv("NS_CROSS_CC");
    if (env != ns_null && env[0] != '\0') return ns_str_concat(ns_str_cstr(env), ns_str_cstr(""));
    if (ns_command_exists("x86_64-linux-gnu-gcc")) {
        return ns_str_concat(ns_str_cstr("x86_64-linux-gnu-gcc"), ns_str_cstr(""));
    }
    const char *host = getenv("NS_LINUX_HOST");
    if (host != ns_null && host[0] != '\0') return ns_str_concat(ns_str_cstr("gcc"), ns_str_cstr(""));
    ns_exit(1, "build",
            "cross compile to x86_64-linux-gnu links with that machine's gcc.\n"
            "Set NS_LINUX_HOST to the Linux host (its gcc drives GNU ld),\n"
            "or put x86_64-linux-gnu-gcc on PATH, or set NS_CROSS_CC.\n");
    return ns_str_null;
}

// Link a compiled module into an ELF executable. On a Linux host the pieces
// are compiled with the system `cc` and the host feature modules. A cross
// build (Darwin to Linux, or a different Linux arch) uses ns_linux_cross_cc
// and the modules from `make cross-linux`, then copies those modules beside
// the executable so `$ORIGIN` finds them on the target machine.
// `cross` is true when the build triple is not the host triple.
// `sdk_lib` is the release layout: the executable is installed in bin/ and
// loads the one copy of each feature module from ../lib.
static void ns_build_linux_link_executable(ns_ssa_module *ssa, ns_str executable_path,
                                           ns_bool cross, ns_bool package, ns_bool sdk_lib) {
    ns_str object_path = ns_str_concat(executable_path, ns_str_cstr(".o"));
    ns_str strtab_path = ns_str_concat(executable_path, ns_str_cstr(".strtab.c"));
    f64 object_start = ns_build_profile_begin("emit_object");
    ns_return_bool emit_ret = ns_elf_emit_object_with_strtab(ssa, object_path, strtab_path);
    if (ns_return_is_error(emit_ret)) ns_return_assert(emit_ret);
    ns_build_profile_end("emit_object", object_start);

    f64 runtime_start = ns_build_profile_begin("prepare_native_runtime");
    ns_str rt_object = ns_native_rt_object_path();
    ns_bool use_rt_object = !cross && ns_file_exists(rt_object);
    ns_str rt_path = ns_str_null;
    ns_str rt_dir = ns_str_null;
    ns_str inc_dir = ns_str_null;
    if (!use_rt_object) {
        rt_path = ns_native_rt_c_path();
        if (rt_path.data == ns_null || !ns_file_exists(rt_path)) {
            ns_exit(1, "build", "cannot find ns_native_rt.c; run `ns upgrade`.\n");
        }
        rt_dir = ns_path_dirname_safe(rt_path);
        inc_dir = ns_path_join(ns_path_parent(rt_dir), ns_str_cstr("include"));
    }
    ns_str q_object = ns_shell_quote(object_path);
    ns_str q_executable = ns_shell_quote(executable_path);
    ns_str q_rt = use_rt_object ? ns_str_null : ns_shell_quote(rt_path);
    ns_str q_rt_object = ns_shell_quote(rt_object);
    ns_str q_strtab = ns_shell_quote(strtab_path);
    ns_str q_inc = use_rt_object ? ns_str_null : ns_shell_quote(inc_dir);
    const char *linux_host = cross ? getenv("NS_LINUX_HOST") : ns_null;
    ns_bool remote = linux_host != ns_null && linux_host[0] != '\0' && !ns_command_exists("x86_64-linux-gnu-gcc") &&
                     (getenv("NS_CROSS_CC") == ns_null || getenv("NS_CROSS_CC")[0] == '\0');
    ns_str cc = cross ? ns_linux_cross_cc() : ns_str_concat(ns_str_cstr("cc"), ns_str_cstr(""));
    ns_str cmd = ns_str_null;
    if (remote) {
        // Names are relative to the directory copied to the Linux host.
        // That host's gcc drives its own GNU ld.
        ns_str_append_cstr(&cmd, "-Iinclude program.o ns_native_rt.c strtab.c");
    } else {
        ns_str_append(&cmd, cc);
        if (!use_rt_object) {
            ns_str_append_cstr(&cmd, " -I");
            ns_str_append(&cmd, q_inc);
        }
        ns_str_append_cstr(&cmd, " ");
        ns_str_append(&cmd, q_object);
        ns_str_append_cstr(&cmd, " ");
        // The host object is the host architecture. A cross link always compiles
        // the runtime source with the cross compiler.
        ns_str_append(&cmd, use_rt_object ? q_rt_object : q_rt);
        ns_str_append_cstr(&cmd, " ");
        ns_str_append(&cmd, q_strtab);
    }

    ns_str exe = ns_project_current_executable();
    ns_str bin = ns_path_dirname_safe(exe);
    ns_str root = ns_path_parent(bin);
    ns_str lib_dirs[6];
    i32 nlib_dirs = 0;
    ns_str installed_lib = ns_path_join(root, ns_str_cstr("lib"));
    ns_str home = ns_path_home();
    ns_str home_lib = ns_path_join(home, ns_str_cstr("ns/lib"));
    ns_str cross_lib_env = ns_str_null;
    ns_str cross_lib_bin = ns_str_null;
    ns_str cross_lib_install = ns_str_null;
    ns_str cross_lib_home = ns_str_null;
    if (cross) {
        // Host bin/*.so is the host architecture. A cross link only accepts
        // modules built by `make cross-linux`.
        const char *env_lib = getenv("NS_LINUX_LIB");
        if (env_lib != ns_null && env_lib[0] != '\0') {
            cross_lib_env = ns_str_concat(ns_str_cstr(env_lib), ns_str_cstr(""));
            lib_dirs[nlib_dirs++] = cross_lib_env;
        }
        cross_lib_bin = ns_path_join(bin, ns_str_cstr("linux-x86_64"));
        cross_lib_install = ns_path_join(installed_lib, ns_str_cstr("linux-x86_64"));
        cross_lib_home = ns_path_join(home_lib, ns_str_cstr("linux-x86_64"));
        lib_dirs[nlib_dirs++] = cross_lib_bin;
        lib_dirs[nlib_dirs++] = cross_lib_install;
        lib_dirs[nlib_dirs++] = cross_lib_home;
    } else {
        lib_dirs[nlib_dirs++] = bin;
        lib_dirs[nlib_dirs++] = installed_lib;
        lib_dirs[nlib_dirs++] = home_lib;
    }
    ns_str *linked = ns_null;
    ns_str *shipped = ns_null;
    ns_str rpath_dir = ns_str_null;
    for (i32 i = 0, l = (i32)ns_array_length(ssa->imports); i < l; ++i) {
        ns_str module = ssa->imports[i].module;
        if (module.len == 0) continue;
        if (ns_str_equals(module, ns_str_cstr("std")) ||
            ns_str_equals(module, ns_str_cstr("task")) ||
            ns_str_equals(module, ns_str_cstr("nn")) ||
            ns_str_equals(module, ns_str_cstr("simd")) ||
            ns_str_equals(module, ns_str_cstr("shader"))) continue;
        ns_bool already = false;
        for (i32 k = 0, kl = (i32)ns_array_length(linked); k < kl; ++k) {
            if (ns_str_equals(linked[k], module)) { already = true; break; }
        }
        if (already) continue;
        ns_str shared = ns_str_null;
        ns_str so_name = ns_str_concat(module, ns_str_cstr(".so"));
        for (i32 d = 0; d < nlib_dirs; ++d) {
            ns_str cand = ns_path_join(lib_dirs[d], so_name);
            if (ns_file_exists(cand)) {
                shared = cand;
                if (rpath_dir.data == ns_null) rpath_dir = ns_str_concat(lib_dirs[d], ns_str_cstr(""));
                break;
            }
            ns_str_free(cand);
        }
        ns_str_free(so_name);
        if (shared.data == ns_null) {
            if (cross) {
                ns_exit(1, "build",
                        "linux module %.*s.so was not found. Run `make cross-linux` in the ns toolchain.\n",
                        module.len, module.data);
            }
            continue;
        }
        if (remote) {
            ns_str base = ns_path_last_component(shared);
            ns_str_append_cstr(&cmd, " ");
            ns_str_append(&cmd, base);
            ns_str_free(base);
        } else {
            ns_str q_shared = ns_shell_quote(shared);
            ns_str_append_cstr(&cmd, " ");
            ns_str_append(&cmd, q_shared);
            ns_str_free(q_shared);
        }
        ns_array_push(shipped, shared);
        ns_array_push(linked, module);
    }
    if (sdk_lib) {
        ns_str_append_cstr(&cmd, " -Wl,-rpath,'$ORIGIN/../lib'");
    } else if (!package && !cross && rpath_dir.data) {
        ns_str_append_cstr(&cmd, " -Wl,-rpath,");
        ns_str_append(&cmd, rpath_dir);
    }
    ns_str_append_cstr(&cmd, " -Wl,-rpath,'$ORIGIN'");
    // A feature module resolves the runtime helpers it is handed out of the
    // program image, the way it does out of bin/ns when ns runs the program.
    ns_str_append_cstr(&cmd, " -Wl,--export-dynamic -lm -lpthread -ldl");
    ns_array_free(linked);
    ns_str_free(exe);
    ns_str_free(bin);
    ns_str_free(root);
    ns_str_free(installed_lib);
    ns_str_free(home);
    ns_str_free(home_lib);
    ns_str_free(cross_lib_env);
    ns_str_free(cross_lib_bin);
    ns_str_free(cross_lib_install);
    ns_str_free(cross_lib_home);
    ns_str_free(rpath_dir);

    if (remote) ns_str_append_cstr(&cmd, " -o program");
    else {
        ns_str_append_cstr(&cmd, " -o ");
        ns_str_append(&cmd, q_executable);
    }
    ns_build_profile_end("prepare_native_runtime", runtime_start);

    ns_str stage = ns_str_null;
    if (remote) {
        char stage_buf[64];
        snprintf(stage_buf, sizeof(stage_buf), "/tmp/ns-link-%d", (int)getpid());
        stage = ns_str_concat(ns_str_cstr(stage_buf), ns_str_cstr(""));
        ns_mkdir_p(stage);
        ns_str stage_inc = ns_path_join(stage, ns_str_cstr("include"));
        ns_remove_tree(stage_inc);
        ns_copy_tree(inc_dir, stage_inc);
        ns_str_free(stage_inc);
        ns_str staged_object = ns_path_join(stage, ns_str_cstr("program.o"));
        ns_str staged_rt = ns_path_join(stage, ns_str_cstr("ns_native_rt.c"));
        ns_str staged_strtab = ns_path_join(stage, ns_str_cstr("strtab.c"));
        ns_copy_file_contents(object_path, staged_object);
        ns_copy_file_contents(rt_path, staged_rt);
        ns_copy_file_contents(strtab_path, staged_strtab);
        ns_str_free(staged_object);
        ns_str_free(staged_rt);
        ns_str_free(staged_strtab);
        for (i32 i = 0, n = (i32)ns_array_length(shipped); i < n; ++i) {
            ns_str base = ns_path_last_component(shipped[i]);
            ns_str dest = ns_path_join(stage, base);
            ns_copy_file_contents(shipped[i], dest);
            ns_str_free(base);
            ns_str_free(dest);
        }
        ns_str response = ns_path_join(stage, ns_str_cstr("link.rsp"));
        ns_array_push(cmd.data, '\0');
        ns_write_text_file(response, cmd);
        ns_str_free(response);
        ns_str driver = ns_path_join(rt_dir, ns_str_cstr("linux_link.ns"));
        if (!ns_file_exists(driver)) {
            ns_str_free(driver);
            driver = ns_path_join(rt_dir, ns_str_cstr("../scripts/linux_link.ns"));
        }
        if (!ns_file_exists(driver)) {
            ns_str_free(driver);
            ns_str sdk_root = ns_path_parent(ns_path_dirname_safe(ns_project_current_executable()));
            driver = ns_path_join(sdk_root, ns_str_cstr("share/linux_link.ns"));
        }
        ns_str staged_driver = ns_path_join(stage, ns_str_cstr("linux_link.ns"));
        ns_copy_file_contents(driver, staged_driver);
        ns_str_free(driver);
        ns_str_free(staged_driver);

        ns_str wrapped = ns_str_null;
        ns_str q_host = ns_shell_quote(ns_str_cstr((char *)linux_host));
        ns_str q_stage = ns_shell_quote(stage);
        ns_str_append_cstr(&wrapped, "ssh ");
        ns_str_append(&wrapped, q_host);
        ns_str_append_cstr(&wrapped, " mkdir -p ns-link/job && rsync -a --delete ");
        ns_str_append(&wrapped, q_stage);
        ns_str_append_cstr(&wrapped, "/ ");
        ns_str_append(&wrapped, q_host);
        ns_str_append_cstr(&wrapped, ":ns-link/job/ && ssh ");
        ns_str_append(&wrapped, q_host);
        const char *remote_ns = getenv("NS_REMOTE_NS");
        if (!remote_ns || !*remote_ns) remote_ns = ".ns/bin/nsc";
        ns_str remote_exe = ns_shell_quote(ns_str_cstr((char *)remote_ns));
        ns_str remote_cmd = ns_str_concat(remote_exe, ns_str_cstr(" run --cpu ns-link/job/linux_link.ns ns-link/job"));
        ns_str q_remote = ns_shell_quote(remote_cmd);
        ns_str_append_cstr(&wrapped, " ");
        ns_str_append(&wrapped, q_remote);
        ns_str_append_cstr(&wrapped, " && rsync -a ");
        ns_str_free(remote_exe);
        ns_str_free(remote_cmd);
        ns_str_free(q_remote);
        ns_str_append(&wrapped, q_host);
        ns_str_append_cstr(&wrapped, ":ns-link/job/program ");
        ns_str_append(&wrapped, q_executable);
        ns_str_free(cmd);
        cmd = wrapped;
        ns_str_free(q_host);
        ns_str_free(q_stage);
    }
    ns_array_push(cmd.data, '\0');

    f64 link_start = ns_build_profile_begin("system_link");
    i32 ret = system(cmd.data);
    ns_build_profile_end("system_link", link_start);
    if (stage.data != ns_null) {
        ns_remove_tree(stage);
        ns_str_free(stage);
    }
    if (ret != 0) {
        ns_exit(1, "build", "failed to link executable %.*s.\n", executable_path.len, executable_path.data);
    }

    if (package) {
        ns_str exe_dir = ns_path_dirname_safe(executable_path);
        for (i32 i = 0, n = (i32)ns_array_length(shipped); i < n; ++i) {
            ns_str base = ns_path_last_component(shipped[i]);
            ns_str dest = ns_path_join(exe_dir, base);
            if (!ns_str_equals(shipped[i], dest)) ns_copy_file_contents(shipped[i], dest);
            chmod(dest.data, 0755);
            ns_str_free(base);
            ns_str_free(dest);
        }
        ns_str_free(exe_dir);
    }
    for (i32 i = 0, n = (i32)ns_array_length(shipped); i < n; ++i) ns_str_free(shipped[i]);
    ns_array_free(shipped);

    remove(object_path.data);
    remove(strtab_path.data);
    ns_str_free(object_path);
    ns_str_free(rt_path);
    ns_str_free(rt_object);
    ns_str_free(strtab_path);
    ns_str_free(inc_dir);
    ns_str_free(q_object);
    ns_str_free(q_executable);
    ns_str_free(q_rt);
    ns_str_free(q_rt_object);
    ns_str_free(q_strtab);
    ns_str_free(q_inc);
    ns_str_free(cc);
    ns_str_free(cmd);
}
#endif // !_WIN32

#if defined(NS_DARWIN)

#ifdef NS_INCREMENTAL_DARWIN
// A staging driver owns final assembly and signing. It supplies the link key
// only from a verified previous bundle with the same compiler, SDK and options.
static void ns_dev_link_input(ns_inc_hash *h, ns_str path) {
    ns_str bytes = ns_os_read_file(path);
    if (!bytes.data || !bytes.len) ns_exit(1, "build", "cannot read link input %s.\n", path.data);
    ns_inc_string(h, bytes);
    ns_str_free(bytes);
}

static ns_bool ns_dev_link_hit(ns_inc_hash h, ns_str resources, ns_str object, ns_str name, ns_str args) {
    ns_inc_string(&h, name);
    ns_inc_string(&h, args);
    ns_dev_link_input(&h, object);
    ns_inc_digest key = ns_inc_end(h);
    char hex[65];
    ns_sha256_core_hex(key.bytes, hex);
    ns_str path = ns_path_join(resources, ns_str_cstr("ns.link"));
    FILE *out = fopen(path.data, "wb");
    if (!out || fwrite(hex, 1, 64, out) != 64 || fclose(out))
        ns_exit(1, "build", "cannot write link inputs.\n");
    ns_str_free(path);
    const char *previous = getenv("NS_DEV_VERIFIED_LINK");
    return previous && !strcmp(previous, hex);
}
#endif

static void ns_build_darwin_link_executable(ns_ssa_module *ssa, ns_str executable_path, ns_str resources, ns_str loader) {
    ns_bool staged = loader.len > 0;
    ns_str object_path = ns_str_concat(executable_path, ns_str_cstr(".o"));
    ns_str strtab_path = staged ? ns_path_join(resources, ns_str_cstr("ns.strtab")) :
        ns_str_concat(executable_path, ns_str_cstr(".strtab.c"));
    f64 object_start = ns_build_profile_begin("emit_object");
    ns_return_bool emit_ret = ns_macho_emit_object_with_table(ssa, object_path, false, ns_str_null, strtab_path, staged);
    if (ns_return_is_error(emit_ret)) ns_return_assert(emit_ret);
    ns_build_profile_end("emit_object", object_start);

    f64 runtime_start = ns_build_profile_begin("prepare_native_runtime");
    ns_str rt_object = ns_native_rt_object_path();
    ns_bool use_rt_object = ns_file_exists(rt_object);
    ns_str rt_path = ns_str_null;
    ns_str rt_dir = ns_str_null;
    ns_str inc_dir = ns_str_null;
    if (!use_rt_object) {
        rt_path = ns_native_rt_c_path();
        if (rt_path.data == ns_null || !ns_file_exists(rt_path)) {
            ns_exit(1, "build", "cannot find ns_native_rt.c; run `ns upgrade`.\n");
        }
        rt_dir = ns_path_dirname_safe(rt_path);
        inc_dir = ns_path_join(ns_path_parent(rt_dir), ns_str_cstr("include"));
    }
    ns_str q_object = ns_shell_quote(object_path);
    ns_str q_executable = ns_shell_quote(executable_path);
    ns_str q_rt = use_rt_object ? ns_str_null : ns_shell_quote(rt_path);
    ns_str q_rt_object = ns_shell_quote(rt_object);
    ns_str q_strtab = ns_shell_quote(staged ? loader : strtab_path);
    ns_str q_inc = use_rt_object ? ns_str_null : ns_shell_quote(inc_dir);
    ns_str cmd = ns_str_null;
    ns_str_append_cstr(&cmd, "/usr/bin/clang");
    if (!use_rt_object) {
        ns_str_append_cstr(&cmd, " -I");
        ns_str_append(&cmd, q_inc);
    }
    ns_str_append_cstr(&cmd, " ");
    ns_str_append(&cmd, q_object);
#ifdef NS_INCREMENTAL_DARWIN
    i32 args_start = cmd.len;
#endif
    ns_str_append_cstr(&cmd, " ");
    ns_str_append(&cmd, use_rt_object ? q_rt_object : q_rt);
    ns_str_append_cstr(&cmd, " ");
    ns_str_append(&cmd, q_strtab);
#ifdef NS_INCREMENTAL_DARWIN
    // Only the temporary program.o and output locations vary between stages.
    ns_inc_hash inputs;
    if (staged) {
        inputs = ns_inc_begin();
        ns_inc_string(&inputs, ns_str_cstr(ns_inc_dir()));
        ns_dev_link_input(&inputs, use_rt_object ? rt_object : rt_path);
        ns_dev_link_input(&inputs, loader);
    }
#endif

    ns_str exe = ns_project_current_executable();
    ns_str bin = ns_path_dirname_safe(exe);
    ns_str root = ns_path_parent(bin);
    ns_str lib_dirs[3];
    i32 nlib_dirs = 0;
    ns_str installed_lib = ns_path_join(root, ns_str_cstr("lib"));
    ns_str home = ns_path_home();
    ns_str home_lib = home.data != ns_null ? ns_path_join(home, ns_str_cstr("ns/lib")) : ns_str_null;
    ns_str dot_ns_lib = home.data != ns_null ? ns_path_join(home, ns_str_cstr(".ns/lib")) : ns_str_null;
    lib_dirs[nlib_dirs++] = bin;
    lib_dirs[nlib_dirs++] = installed_lib;
    if (home_lib.data != ns_null) lib_dirs[nlib_dirs++] = home_lib;
    ns_str *linked = ns_null;
    ns_str rpath_dir = ns_str_null;
    for (i32 i = 0, l = (i32)ns_array_length(ssa->imports); i < l; ++i) {
        ns_str module = ssa->imports[i].module;
        if (module.len == 0) continue;
        if (ns_str_equals(module, ns_str_cstr("std")) ||
            ns_str_equals(module, ns_str_cstr("task")) ||
            ns_str_equals(module, ns_str_cstr("nn")) ||
            ns_str_equals(module, ns_str_cstr("simd")) ||
            ns_str_equals(module, ns_str_cstr("shader"))) continue;
        ns_bool already = false;
        for (i32 k = 0, kl = (i32)ns_array_length(linked); k < kl; ++k) {
            if (ns_str_equals(linked[k], module)) { already = true; break; }
        }
        if (already) continue;
        ns_str dylib = ns_str_null;
        for (i32 d = 0; d < nlib_dirs; ++d) {
            ns_str cand = ns_path_join(lib_dirs[d], ns_str_concat(module, ns_str_cstr(".dylib")));
            if (ns_file_exists(cand)) {
                dylib = cand;
                if (rpath_dir.data == ns_null) rpath_dir = ns_str_concat(lib_dirs[d], ns_str_cstr(""));
                break;
            }
            ns_str_free(cand);
        }
        if (dylib.data == ns_null) continue;
#ifdef NS_INCREMENTAL_DARWIN
        if (staged) ns_dev_link_input(&inputs, dylib);
#endif
        ns_str q_dylib = ns_shell_quote(dylib);
        ns_str_append_cstr(&cmd, " ");
        ns_str_append(&cmd, q_dylib);
        ns_str_free(q_dylib);
        ns_str_free(dylib);
        ns_array_push(linked, module);
    }
    ns_str_append_cstr(&cmd, " -Wl,-rpath,@executable_path/../lib");
    if (rpath_dir.data) {
        ns_str_append_cstr(&cmd, " -Wl,-rpath,");
        ns_str_append(&cmd, rpath_dir);
    }
    if (dot_ns_lib.data != ns_null && (rpath_dir.data == ns_null || !ns_str_equals(dot_ns_lib, rpath_dir))) {
        ns_str q_dot_ns_lib = ns_shell_quote(dot_ns_lib);
        ns_str_append_cstr(&cmd, " -Wl,-rpath,");
        ns_str_append(&cmd, q_dot_ns_lib);
        ns_str_free(q_dot_ns_lib);
    }
    ns_str_append_cstr(&cmd, " -Wl,-rpath,@executable_path");
    ns_str_append_cstr(&cmd, " -Wl,-rpath,@executable_path/../../../");
    ns_str_append_cstr(&cmd, " -Wl,-rpath,@executable_path/../../../../lib");
    ns_str_append_cstr(&cmd, " -Wl,-rpath,@executable_path/../../../../bin");
    ns_array_free(linked);
    ns_str_free(exe);
    ns_str_free(bin);
    ns_str_free(root);
    ns_str_free(installed_lib);
    ns_str_free(home);
    ns_str_free(home_lib);
    ns_str_free(dot_ns_lib);
    ns_str_free(rpath_dir);

    ns_bool reuse = false;
#ifdef NS_INCREMENTAL_DARWIN
    if (staged) {
        ns_str name = ns_path_basename_with_extension(executable_path);
        ns_str args = ns_str_slice(cmd, args_start, cmd.len);
        reuse = ns_dev_link_hit(inputs, resources, object_path, name, args);
        ns_str_free(name);
        ns_str_free(args);
        ns_info("build", "incremental link %s\n", reuse ? "hit" : "miss");
    }
#endif
    ns_str_append_cstr(&cmd, " -o ");
    ns_str_append(&cmd, q_executable);
    ns_array_push(cmd.data, '\0');
    ns_build_profile_end("prepare_native_runtime", runtime_start);

    if (!reuse) {
        f64 link_start = ns_build_profile_begin("system_link");
        i32 ret = system(cmd.data);
        ns_build_profile_end("system_link", link_start);
        if (ret != 0) ns_exit(1, "build", "failed to link executable %.*s.\n", executable_path.len, executable_path.data);
    }

    remove(object_path.data);
    if (!staged) remove(strtab_path.data);
    ns_str_free(object_path);
    ns_str_free(rt_path);
    ns_str_free(rt_object);
    ns_str_free(strtab_path);
    ns_str_free(inc_dir);
    ns_str_free(q_object);
    ns_str_free(q_executable);
    ns_str_free(q_rt);
    ns_str_free(q_rt_object);
    ns_str_free(q_strtab);
    ns_str_free(q_inc);
    ns_str_free(cmd);
}

static ns_str ns_build_darwin_current_executable(void) {
    u32 size = 0;
    _NSGetExecutablePath(ns_null, &size);
    if (size == 0) return ns_str_null;

    char *buf = (char*)ns_malloc(size + 1);
    if (_NSGetExecutablePath(buf, &size) != 0) {
        ns_free(buf);
        return ns_str_null;
    }
    buf[size] = '\0';

    char resolved[4096];
    if (realpath(buf, resolved)) {
        ns_free(buf);
        return ns_str_concat(ns_str_cstr(resolved), ns_str_cstr(""));
    }

    ns_str path = ns_str_concat(ns_str_cstr(buf), ns_str_cstr(""));
    ns_free(buf);
    if (ns_path_is_absolute(path)) return path;

    ns_str cwd = ns_getcwd();
    ns_str absolute = ns_path_join(cwd, path);
    ns_str_free(cwd);
    ns_str_free(path);
    return absolute;
}
#endif // NS_DARWIN

#if defined(_WIN32)
static i32 ns_win_run_program(const wchar_t *exe, char *const args[]);
#endif

// The cooker is a build-time tool; image codecs never enter the language VM.
static i32 ns_cook_launch(const char *root, const char *platform, const char *output) {
#if defined(_WIN32)
    wchar_t launcher[32768];
    DWORD length = GetModuleFileNameW(NULL, launcher, 32768);
    wchar_t *name = length && length < 32768 ? wcsrchr(launcher, L'\\') : NULL;
    if (!name || wcscpy_s(name + 1, 32768 - (name + 1 - launcher), L"ns_cook.exe") ||
        GetFileAttributesW(launcher) == INVALID_FILE_ATTRIBUTES)
        ns_exit(1, "cook", "missing ns_cook.exe beside ns; run `ns upgrade`.\n");
    char *args[] = {NS_COOK_TOOL, (char *)root, (char *)platform, (char *)output, NULL};
    return ns_win_run_program(launcher, args);
#else
    ns_str self = ns_project_current_executable();
    ns_str directory = ns_path_dirname_safe(self);
    ns_str launcher = ns_path_join(directory, ns_str_cstr(NS_COOK_TOOL));
    if (access(launcher.data, X_OK)) {
        ns_str_free(launcher);
        ns_str_free(directory);
        ns_str_free(self);
        ns_exit(1, "cook", "missing cooker beside ns; run make or make install.\n");
    }
    ns_str command = ns_str_null;
    ns_str_append_cstr(&command, "NS_EXECUTABLE=");
    ns_str quoted = ns_shell_quote(self);
    ns_str_append(&command, quoted);
    ns_str_free(quoted);
    const char *arguments[] = {launcher.data, root, platform, output};
    for (i32 i = 0; i < 4; i++) {
        quoted = ns_shell_quote(ns_str_cstr((char *)arguments[i]));
        ns_str_append_cstr(&command, " ");
        ns_str_append(&command, quoted);
        ns_str_free(quoted);
    }
    ns_array_push(command.data, '\0');
    i32 result = system(command.data);
    ns_str_free(command);
    ns_str_free(launcher);
    ns_str_free(directory);
    ns_str_free(self);
    return result == 0 ? 0 : 1;
#endif
}

static i32 ns_cook_command(i32 argc, const char **argv) {
    const char *platform = ns_null, *output = ns_null, *root = ".";
    ns_bool valid = true, has_root = false;
    for (i32 i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--platform") && i + 1 < argc) platform = argv[++i];
        else if (!strcmp(argv[i], "--output") && i + 1 < argc) output = argv[++i];
        else if (argv[i][0] != '-' && !has_root) { root = argv[i]; has_root = true; }
        else valid = false;
    }
    if (!valid || !platform || !output)
        ns_exit(1, "cook", "usage: ns cook [path] --platform <ios|macos|windows|linux|android|visionos|wasm|wasm_mobile|web> --output <resources>\n");
    return ns_cook_launch(root, platform, output);
}

static void ns_cook_assets(ns_str root, ns_str destination, const char *platform) {
    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str text = ns_os_read_file(manifest);
    // Projects without cook rules need no texture tool.
    ns_bool enabled = text.data && strstr(text.data, "[cook.") != ns_null;
    ns_str_free(text);
    ns_str_free(manifest);
    if (!enabled) return;
    const char *args[] = {root.data, "--platform", platform, "--output", destination.data};
    if (ns_cook_command(5, args)) ns_exit(1, "cook", "texture cooking failed.\n");
}

#if defined(NS_DARWIN)
// Copy the packaged paths into the bundle's resource directory under the names
// they have in the project. The launched executable enters that directory, so
// a program keeps reading `res/house.vox` whether it was interpreted from the
// project root or double-clicked as a bundle.
static void ns_build_darwin_copy_assets(ns_build_input *in, ns_str resources_dir) {
    if (!in->has_manifest) return;
    ns_str *assets = ns_project_asset_paths(in->scope);
    ns_bundle_guard(in->scope, resources_dir, assets);
    for (i32 i = 0, count = ns_array_length(assets); i < count; i++) {
        ns_str source = ns_path_join(in->scope, assets[i]);
        ns_str destination = ns_path_join(resources_dir, assets[i]);
        if (ns_is_dir(source)) {
            // A file dropped from the project must not survive in the bundle.
            ns_remove_tree(destination);
            ns_copy_tree(source, destination);
        } else if (ns_file_exists(source)) {
            ns_copy_file_contents(source, destination);
        }
        ns_str_free(source);
        ns_str_free(destination);
    }
    ns_project_asset_paths_free(assets);
    ns_cook_assets(in->scope, resources_dir, "macos");
}

static void ns_build_darwin_app(ns_build_input *in, ns_str output, ns_ssa_module *ssa) {
    f64 bundle_start = ns_build_profile_begin("prepare_app_bundle");
    ns_str app_dir = ns_build_app_output(output);
    ns_str contents_dir = ns_path_join(app_dir, ns_str_cstr("Contents"));
    ns_str macos_dir = ns_path_join(contents_dir, ns_str_cstr("MacOS"));
    ns_str resources_dir = ns_path_join(contents_dir, ns_str_cstr("Resources"));
    ns_mkdir_p(macos_dir);
    ns_mkdir_p(resources_dir);

    ns_str executable_name = ns_str_concat(in->name, ns_str_cstr(""));
    ns_str executable_path = ns_path_join(macos_dir, executable_name);
    ns_build_profile_end("prepare_app_bundle", bundle_start);
    ns_str loader = ns_str_null;
#ifdef NS_INCREMENTAL_DARWIN
    const char *stage = getenv("NS_DEV_STAGE"), *obj = getenv("NS_DEV_LOADER");
    const char *temp = getenv("NS_EPHEMERAL_BUILD");
    if (stage && obj && obj[0] == '/' && temp && !strcmp(temp, "1") && ns_inc_dir() &&
        ns_str_equals(in->scope, ns_str_cstr(stage)) && !ns_file_exists(executable_path)) {
        loader = ns_str_cstr(obj);
    }
#endif
    ns_build_darwin_link_executable(ssa, executable_path, resources_dir, loader);

    f64 icon_start = ns_build_profile_begin("package_icon");
    ns_str icon_file = ns_str_null;
    ns_build_darwin_make_icns(in, resources_dir, &icon_file);
    ns_build_profile_end("package_icon", icon_start);
    f64 assets_start = ns_build_profile_begin("package_assets");
    ns_build_darwin_copy_assets(in, resources_dir);
    ns_build_profile_end("package_assets", assets_start);
    f64 metadata_start = ns_build_profile_begin("write_app_metadata");
    ns_build_darwin_write_plist(in, app_dir, executable_name, icon_file);
    ns_build_profile_end("write_app_metadata", metadata_start);
    if (!loader.len) {
        f64 sign_start = ns_build_profile_begin("codesign_app");
        ns_str bundle_identifier = ns_str_concat(ns_str_cstr("ns."), in->name);
        ns_build_darwin_codesign_app(app_dir, bundle_identifier);
        ns_str_free(bundle_identifier);
        ns_build_profile_end("codesign_app", sign_start);
    }

    ns_info("build", "app %.*s\n", app_dir.len, app_dir.data);
    ns_str_free(app_dir);
    ns_str_free(contents_dir);
    ns_str_free(macos_dir);
    ns_str_free(resources_dir);
    ns_str_free(executable_name);
    ns_str_free(executable_path);
    ns_str_free(icon_file);
}
#endif

static ns_bool ns_wasm_bundle_reserved(ns_str relative, ns_str wasm_name) {
    i32 first_end = 0;
    while (first_end < relative.len && relative.data[first_end] != '/' && relative.data[first_end] != '\\') first_end++;
    ns_str first = ns_str_slice(relative, 0, first_end);
    return ns_str_equals(first, wasm_name) ||
           ns_str_equals(first, ns_str_cstr("ns.runtime.js")) ||
           ns_str_equals(first, ns_str_cstr("__ns")) ||
           ns_str_equals(first, ns_str_cstr(".ns-wasm-files"));
}

static void ns_copy_binary_file(ns_str source, ns_str destination) {
    ns_str data = ns_os_read_file(source);
    if (data.data == ns_null) ns_exit(1, "wasm", "failed to read %.*s.\n", source.len, source.data);
    ns_build_ensure_output_dir(destination);
    FILE *file = fopen(destination.data, "wb");
    if (!file) ns_exit(1, "wasm", "failed to write %.*s.\n", destination.len, destination.data);
    if (data.len > 0 && fwrite(data.data, 1, (size_t)data.len, file) != (size_t)data.len) {
        fclose(file);
        ns_exit(1, "wasm", "failed to write %.*s.\n", destination.len, destination.data);
    }
    fclose(file);
    ns_str_free(data);
}

static ns_str ns_wasm_relative_join(ns_str lhs, ns_str rhs) {
    if (lhs.len == 0) return ns_str_concat(rhs, ns_str_cstr(""));
    ns_str out = ns_str_concat(lhs, ns_str_cstr("/"));
    return ns_str_concat(out, rhs);
}

static void ns_wasm_copy_tree(ns_str source, ns_str destination, ns_str relative,
                              ns_str wasm_name, ns_bool reserved_check, ns_bool validate_only,
                              ns_str **owned) {
    if (!ns_is_dir(source)) return;
#if defined(_WIN32)
    ns_str pattern = ns_path_join(source, ns_str_cstr("*"));
    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern.data, &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        const char *name_c = fd.cFileName;
        if (strcmp(name_c, ".") == 0 || strcmp(name_c, "..") == 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && strcmp(name_c, NS_PROJECT_OUTPUT_DIR) == 0) continue;
        ns_str name = ns_str_cstr((char*)name_c);
        ns_str child_source = ns_path_join(source, name);
        ns_str child_relative = ns_wasm_relative_join(relative, name);
        ns_str child_destination = ns_path_join(destination, name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ns_wasm_copy_tree(child_source, child_destination, child_relative, wasm_name,
                              reserved_check, validate_only, owned);
        } else {
            if (reserved_check && ns_wasm_bundle_reserved(child_relative, wasm_name))
                ns_exit(1, "wasm", "web overlay cannot replace reserved file `%.*s`.\n",
                        child_relative.len, child_relative.data);
            if (!validate_only) {
                ns_copy_binary_file(child_source, child_destination);
                ns_array_push(*owned, ns_str_concat(child_relative, ns_str_cstr("")));
            }
        }
        ns_str_free(child_source);
        ns_str_free(child_relative);
        ns_str_free(child_destination);
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    ns_str_free(pattern);
#else
    DIR *dir = opendir(source.data);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != ns_null) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        ns_str name = ns_str_cstr(entry->d_name);
        ns_str child_source = ns_path_join(source, name);
        ns_str child_relative = ns_wasm_relative_join(relative, name);
        ns_str child_destination = ns_path_join(destination, name);
        struct stat st;
        if (lstat(child_source.data, &st) != 0 || S_ISLNK(st.st_mode) ||
            (S_ISDIR(st.st_mode) && strcmp(entry->d_name, NS_PROJECT_OUTPUT_DIR) == 0)) {
            ns_str_free(child_source);
            ns_str_free(child_relative);
            ns_str_free(child_destination);
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            ns_wasm_copy_tree(child_source, child_destination, child_relative, wasm_name,
                              reserved_check, validate_only, owned);
        } else if (S_ISREG(st.st_mode)) {
            if (reserved_check && ns_wasm_bundle_reserved(child_relative, wasm_name))
                ns_exit(1, "wasm", "web overlay cannot replace reserved file `%.*s`.\n",
                        child_relative.len, child_relative.data);
            if (!validate_only) {
                ns_copy_binary_file(child_source, child_destination);
                ns_array_push(*owned, ns_str_concat(child_relative, ns_str_cstr("")));
            }
        }
        ns_str_free(child_source);
        ns_str_free(child_relative);
        ns_str_free(child_destination);
    }
    closedir(dir);
#endif
}

static void ns_wasm_remove_old_owned(ns_str bundle_dir) {
    ns_str manifest_path = ns_path_join(bundle_dir, ns_str_cstr(".ns-wasm-files"));
    ns_str manifest = ns_os_read_file(manifest_path);
    for (i32 i = 0; manifest.data != ns_null && i < manifest.len;) {
        i32 start = i;
        while (i < manifest.len && manifest.data[i] != '\n' && manifest.data[i] != '\r') i++;
        ns_str rel = ns_str_slice(manifest, start, i);
        while (i < manifest.len && (manifest.data[i] == '\n' || manifest.data[i] == '\r')) i++;
        if (rel.len == 0 || rel.data[0] == '/' || rel.data[0] == '\\') continue;
        ns_bool safe = true;
        for (i32 p = 0; p + 1 < rel.len; p++) {
            if (rel.data[p] == '.' && rel.data[p + 1] == '.') { safe = false; break; }
        }
        if (!safe) continue;
        ns_str path = ns_path_join(bundle_dir, rel);
        remove(path.data);
        ns_str_free(path);
    }
    remove(manifest_path.data);
    ns_str_free(manifest);
    ns_str_free(manifest_path);
}

static const char *ns_wasm_embedded_runtime_source =
"const decoder = new TextDecoder();\n"
"function text(memory, ptr, len = -1) {\n"
"  if (!ptr) return ''; const bytes = new Uint8Array(memory.buffer);\n"
"  if (len < 0) { len = 0; while (bytes[ptr + len]) len++; }\n"
"  return decoder.decode(bytes.subarray(ptr, ptr + len));\n"
"}\n"
"function reloadSocket() {\n"
"  if (location.hostname !== '127.0.0.1' && location.hostname !== 'localhost') return null;\n"
"  let stopped = false, socket = null;\n"
"  const connect = () => {\n"
"    if (stopped) return; const protocol = location.protocol === 'https:' ? 'wss:' : 'ws:';\n"
"    socket = new WebSocket(`${protocol}//${location.host}/__ns/reload`);\n"
"    socket.onmessage = e => { if (e.data === 'reload') location.reload(); else if (e.data === 'build-error') console.error('Nanoscript rebuild failed; keeping the last good app.'); };\n"
"    socket.onclose = () => { if (!stopped) setTimeout(connect, 500); };\n"
"  }; connect(); return () => { stopped = true; if (socket) socket.close(); };\n"
"}\n"
"export async function start(options = {}) {\n"
"  if (!navigator.gpu) throw new Error('WebGPU is required by this Nanoscript application.');\n"
"  const adapter = await navigator.gpu.requestAdapter();\n"
"  if (!adapter) throw new Error('No WebGPU adapter is available.');\n"
"  const device = await adapter.requestDevice();\n"
"  const canvas = options.canvas || document.querySelector('canvas');\n"
"  const url = options.wasmURL || './app.wasm';\n"
"  const bytes = await (await fetch(url)).arrayBuffer();\n"
"  const module = await WebAssembly.compile(bytes);\n"
"  let exports = null;\n"
"  const host = {};\n"
"  for (const item of WebAssembly.Module.imports(module)) {\n"
"    if (item.module !== 'ns' || item.kind !== 'function') continue;\n"
"    host[item.name] = (...args) => {\n"
"      if (item.name === 'print') { console.log(text(exports.memory, args[0])); return 0; }\n"
"      if (item.name === 'gpu_shader_target') return 0;\n"
"      throw new Error(`Unsupported Nanoscript browser import: ${item.name}`);\n"
"    };\n"
"  }\n"
"  const instance = await WebAssembly.instantiate(module, { ns: host }); exports = instance.exports;\n"
"  if (exports.__ns_init) exports.__ns_init(); if (exports.main) exports.main();\n"
"  const stopReload = reloadSocket();\n"
"  return { exports, memory: exports.memory, device, canvas, stop() { if (stopReload) stopReload(); } };\n"
"}\n";

static ns_str ns_wasm_default_index(ns_str wasm_name) {
    ns_str html = ns_str_null;
    ns_str_append_cstr(&html, "<!doctype html>\n<html><head><meta charset=\"utf-8\">\n");
    ns_str_append_cstr(&html, "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n");
    ns_str_append_cstr(&html, "<style>html,body,canvas{margin:0;width:100%;height:100%;display:block;background:#1e1e24}</style></head>\n");
    ns_str_append_cstr(&html, "<body><canvas></canvas><script type=\"module\">\nimport { start } from './ns.runtime.js';\n");
    ns_str_append_cstr(&html, "start({ wasmURL: './");
    ns_str_append(&html, wasm_name);
    ns_str_append_cstr(&html, "', canvas: document.querySelector('canvas') }).catch(error => { console.error(error); document.body.textContent = error.message; });\n");
    ns_str_append_cstr(&html, "</script></body></html>\n");
    return html;
}

static void ns_wasm_write_owned_manifest(ns_str bundle_dir, ns_str *owned) {
    ns_str body = ns_str_null;
    for (i32 i = 0, count = (i32)ns_array_length(owned); i < count; i++) {
        ns_str_append(&body, owned[i]);
        ns_str_append_cstr(&body, "\n");
    }
    ns_str path = ns_path_join(bundle_dir, ns_str_cstr(".ns-wasm-files"));
    ns_write_text_file(path, body);
    ns_str_free(path);
    ns_str_free(body);
}

static void ns_build_wasm_app(ns_build_input *in, ns_str output, ns_ssa_module *ssa) {
    if (!ns_build_type_is_app(in->module_type)) {
        ns_ssa_module_free(ssa);
        ns_exit(1, "build", "target = \"wasm\" currently supports type = \"app\" only.\n");
    }
    ns_str bundle_dir = ns_path_dirname_safe(output);
    ns_str wasm_name = ns_path_last_component(output);
    ns_mkdir_p(bundle_dir);

    ns_str web = ns_path_join(in->scope, ns_str_cstr("web"));
    ns_wasm_copy_tree(web, bundle_dir, ns_str_cstr(""), wasm_name, true, true, ns_null);

    ns_str temporary = ns_str_concat(output, ns_str_cstr(".tmp"));
    f64 emit_start = ns_build_profile_begin("emit_wasm");
    ns_return_bool emitted = ns_wasm_emit(ssa, temporary);
    ns_ssa_module_free(ssa);
    ns_build_profile_end("emit_wasm", emit_start);
    if (ns_return_is_error(emitted)) ns_return_assert(emitted);

    f64 package_start = ns_build_profile_begin("package_wasm");
    ns_wasm_remove_old_owned(bundle_dir);
    if (rename(temporary.data, output.data) != 0) {
        remove(temporary.data);
        ns_exit(1, "build", "failed to replace %.*s.\n", output.len, output.data);
    }

    ns_str *owned = ns_null;
    ns_array_push(owned, ns_str_concat(wasm_name, ns_str_cstr("")));
    ns_str runtime_path = ns_path_join(bundle_dir, ns_str_cstr("ns.runtime.js"));
    ns_write_text_file(runtime_path, ns_str_cstr((char*)ns_wasm_embedded_runtime_source));
    ns_array_push(owned, ns_str_cstr("ns.runtime.js"));
    ns_str index_path = ns_path_join(bundle_dir, ns_str_cstr("index.html"));
    ns_write_text_file(index_path, ns_wasm_default_index(wasm_name));
    ns_array_push(owned, ns_str_cstr("index.html"));

    ns_str assets = ns_path_join(in->scope, ns_str_cstr("assets"));
    ns_str assets_out = ns_path_join(bundle_dir, ns_str_cstr("assets"));
    ns_wasm_copy_tree(assets, assets_out, ns_str_cstr("assets"), wasm_name, false, false, &owned);
    ns_wasm_copy_tree(web, bundle_dir, ns_str_cstr(""), wasm_name, true, false, &owned);

    ns_wasm_write_owned_manifest(bundle_dir, owned);
    for (i32 i = 0, count = (i32)ns_array_length(owned); i < count; i++) {
        if (owned[i].dynamic) ns_str_free(owned[i]);
    }
    ns_array_free(owned);
    ns_str_free(web);
    ns_str_free(assets);
    ns_str_free(assets_out);
    ns_str_free(runtime_path);
    ns_str_free(index_path);
    ns_str_free(temporary);
    ns_build_profile_end("package_wasm", package_start);
    ns_info("build", "wasm app %.*s\n", bundle_dir.len, bundle_dir.data);
    ns_str_free(bundle_dir);
}

// The current host has a native executable backend. A host without one emits a
// portable launcher for interpreted targets instead.
static ns_bool ns_build_host_emits_executable(void) {
    ns_asm_target target;
    ns_asm_get_current_target(&target);
    return target.os == NS_OS_DARWIN || target.os == NS_OS_WINDOWS ||
           target.os == NS_OS_LINUX;
}

#ifdef _WIN32
static const GUID ns_clsid_wic_factory = {
    0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}
};
static const GUID ns_iid_wic_factory = {
    0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}
};
static const GUID ns_wic_fmt_32bpp_bgra = {
    0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f}
};
static const GUID ns_wic_container_png = {
    0x1b7cfaf4, 0x713f, 0x473c, {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}
};

static void ns_win_wr16(u8 *p, u16 v) { memcpy(p, &v, 2); }
static void ns_win_wr32(u8 *p, u32 v) { memcpy(p, &v, 4); }

static ns_bool ns_win_icon_is_ico(ns_str icon) {
    if (!icon.data || icon.len < 4) return false;
    const char *ext = icon.data + icon.len - 4;
    return ext[0] == '.' &&
           (ext[1] == 'i' || ext[1] == 'I') &&
           (ext[2] == 'c' || ext[2] == 'C') &&
           (ext[3] == 'o' || ext[3] == 'O');
}

static u8 *ns_win_pack_dib_icon(const u8 *bgra, u32 sz, size_t *out_len) {
    u32 xor_bytes = sz * sz * 4u;
    u32 mask_stride = ((sz + 31u) / 32u) * 4u;
    u32 mask_bytes = mask_stride * sz;
    size_t total = 40u + (size_t)xor_bytes + (size_t)mask_bytes;
    u8 *buf = (u8 *)calloc(1, total);
    if (!buf) return NULL;
    // BITMAPINFOHEADER (40 bytes); biHeight is doubled to cover XOR + AND masks.
    ns_win_wr32(buf + 0, 40u);
    ns_win_wr32(buf + 4, sz);
    ns_win_wr32(buf + 8, sz * 2u);
    ns_win_wr16(buf + 12, 1u);
    ns_win_wr16(buf + 14, 32u);
    ns_win_wr32(buf + 16, 0u);
    ns_win_wr32(buf + 20, xor_bytes + mask_bytes);
    u8 *xor_dst = buf + 40u;
    u8 *and_dst = xor_dst + xor_bytes;
    for (u32 y = 0; y < sz; y++) {
        const u8 *src_row = bgra + (size_t)(sz - 1u - y) * (size_t)sz * 4u;
        memcpy(xor_dst + (size_t)y * (size_t)sz * 4u, src_row, (size_t)sz * 4u);
        u8 *mask_row = and_dst + (size_t)y * (size_t)mask_stride;
        for (u32 x = 0; x < sz; x++) {
            if (src_row[x * 4u + 3u] == 0) {
                mask_row[x >> 3] |= (u8)(0x80u >> (x & 7u));
            }
        }
    }
    *out_len = total;
    return buf;
}

static u8 *ns_win_encode_png_icon(IWICImagingFactory *factory, const u8 *bgra, u32 sz, size_t *out_len) {
    IStream *stream = NULL;
    IWICBitmapEncoder *encoder = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    u8 *result = NULL;
    if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &stream))) return NULL;
    GUID fmt = ns_wic_fmt_32bpp_bgra;
    UINT stride = sz * 4u;
    UINT bytes = stride * sz;
    if (SUCCEEDED(IWICImagingFactory_CreateEncoder(factory, &ns_wic_container_png, NULL, &encoder)) &&
        SUCCEEDED(IWICBitmapEncoder_Initialize(encoder, stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(encoder, &frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, sz, sz)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt)) &&
        IsEqualGUID(&fmt, &ns_wic_fmt_32bpp_bgra) &&
        SUCCEEDED(IWICBitmapFrameEncode_WritePixels(frame, sz, stride, bytes, (BYTE *)(uintptr_t)bgra)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Commit(frame)) &&
        SUCCEEDED(IWICBitmapEncoder_Commit(encoder))) {
        HGLOBAL hmem = NULL;
        if (SUCCEEDED(GetHGlobalFromStream(stream, &hmem)) && hmem) {
            SIZE_T hsz = GlobalSize(hmem);
            const void *ptr = GlobalLock(hmem);
            if (ptr && hsz > 0) {
                result = (u8 *)malloc(hsz);
                if (result) {
                    memcpy(result, ptr, hsz);
                    *out_len = (size_t)hsz;
                }
            }
            if (ptr) GlobalUnlock(hmem);
        }
    }
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (encoder) IWICBitmapEncoder_Release(encoder);
    if (stream) IStream_Release(stream);
    return result;
}

static u8 *ns_win_build_ico(ns_str icon, size_t *out_size) {
    *out_size = 0;
    if (!icon.data || icon.len <= 0) return NULL;
    if (!ns_file_exists(icon)) ns_exit(1, "build", "icon file not found: %.*s.\n", icon.len, icon.data);

    if (ns_win_icon_is_ico(icon)) {
        FILE *f = fopen(icon.data, "rb");
        if (!f) ns_exit(1, "build", "failed to read icon %.*s.\n", icon.len, icon.data);
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); ns_exit(1, "build", "failed to seek icon %.*s.\n", icon.len, icon.data); }
        long len = ftell(f);
        if (len <= 0) { fclose(f); ns_exit(1, "build", "empty icon %.*s.\n", icon.len, icon.data); }
        rewind(f);
        u8 *raw = (u8 *)malloc((size_t)len);
        if (!raw || fread(raw, 1, (size_t)len, f) != (size_t)len) {
            free(raw);
            fclose(f);
            ns_exit(1, "build", "failed to read icon %.*s.\n", icon.len, icon.data);
        }
        fclose(f);
        *out_size = (size_t)len;
        return raw;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, icon.data, icon.len, NULL, 0);
    if (wlen <= 0) ns_exit(1, "build", "failed to convert icon %.*s.\n", icon.len, icon.data);
    wchar_t *wpath = (wchar_t *)malloc(((size_t)wlen + 1u) * sizeof(wchar_t));
    if (!wpath) ns_exit(1, "build", "out of memory converting icon %.*s.\n", icon.len, icon.data);
    MultiByteToWideChar(CP_UTF8, 0, icon.data, icon.len, wpath, wlen);
    wpath[wlen] = L'\0';

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    ns_bool need_uninit = (co_hr == S_OK || co_hr == S_FALSE);
    if (FAILED(co_hr) && co_hr != RPC_E_CHANGED_MODE) {
        free(wpath);
        ns_exit(1, "build", "failed to convert icon %.*s.\n", icon.len, icon.data);
    }

    static const u32 sizes[4] = {16u, 32u, 48u, 256u};
    u32 chosen[4] = {0};
    u8 *blobs[4] = {0};
    size_t blob_sizes[4] = {0};
    size_t entry_count = 0;
    ns_bool ok = false;

    IWICImagingFactory *factory = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    if (SUCCEEDED(CoCreateInstance(&ns_clsid_wic_factory, NULL, CLSCTX_INPROC_SERVER,
                                   &ns_iid_wic_factory, (void **)&factory)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(factory, wpath, NULL, GENERIC_READ,
                                                               WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(decoder, 0, &frame))) {
        UINT src_w = 0, src_h = 0;
        IWICBitmapFrameDecode_GetSize(frame, &src_w, &src_h);
        u32 src_max = src_w > src_h ? src_w : src_h;
        ok = true;
        for (size_t i = 0; i < 4; i++) {
            u32 sz = sizes[i];
            if (i > 0 && src_max >= 16u && sz > src_max) continue;
            IWICBitmapScaler *scaler = NULL;
            IWICFormatConverter *conv = NULL;
            u8 *bgra = (u8 *)malloc((size_t)sz * (size_t)sz * 4u);
            ns_bool entry_ok = false;
            if (bgra && SUCCEEDED(IWICImagingFactory_CreateBitmapScaler(factory, &scaler))) {
                HRESULT shr = IWICBitmapScaler_Initialize(scaler, (IWICBitmapSource *)frame, sz, sz,
                                                          WICBitmapInterpolationModeFant);
                if (FAILED(shr)) {
                    shr = IWICBitmapScaler_Initialize(scaler, (IWICBitmapSource *)frame, sz, sz,
                                                      WICBitmapInterpolationModeLinear);
                }
                if (SUCCEEDED(shr) &&
                    SUCCEEDED(IWICImagingFactory_CreateFormatConverter(factory, &conv)) &&
                    SUCCEEDED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)scaler,
                                                             &ns_wic_fmt_32bpp_bgra,
                                                             WICBitmapDitherTypeNone, NULL, 0.0,
                                                             WICBitmapPaletteTypeCustom)) &&
                    SUCCEEDED(IWICFormatConverter_CopyPixels(conv, NULL, sz * 4u,
                                                             sz * sz * 4u, bgra))) {
                    blobs[entry_count] = ns_win_encode_png_icon(factory, bgra, sz, &blob_sizes[entry_count]);
                    if (!blobs[entry_count]) {
                        blobs[entry_count] = ns_win_pack_dib_icon(bgra, sz, &blob_sizes[entry_count]);
                    }
                    if (blobs[entry_count] != NULL && blob_sizes[entry_count] > 0) {
                        chosen[entry_count] = sz;
                        entry_count++;
                        entry_ok = true;
                    }
                }
            }
            free(bgra);
            if (conv) IWICFormatConverter_Release(conv);
            if (scaler) IWICBitmapScaler_Release(scaler);
            if (!entry_ok) { ok = false; break; }
        }
    }

    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (factory) IWICImagingFactory_Release(factory);
    if (need_uninit) CoUninitialize();
    free(wpath);

    u8 *ico = NULL;
    if (ok && entry_count > 0) {
        size_t total = 6u + entry_count * 16u;
        for (size_t i = 0; i < entry_count; i++) total += blob_sizes[i];
        ico = (u8 *)calloc(1, total);
        if (ico) {
            ns_win_wr16(ico + 0, 0u);
            ns_win_wr16(ico + 2, 1u);
            ns_win_wr16(ico + 4, (u16)entry_count);
            u32 off = (u32)(6u + entry_count * 16u);
            for (size_t i = 0; i < entry_count; i++) {
                u8 *e = ico + 6u + i * 16u;
                u32 sz = chosen[i];
                e[0] = (sz >= 256u) ? 0u : (u8)sz;
                e[1] = (sz >= 256u) ? 0u : (u8)sz;
                e[2] = 0u;
                e[3] = 0u;
                ns_win_wr16(e + 4, 1u);
                ns_win_wr16(e + 6, 32u);
                ns_win_wr32(e + 8, (u32)blob_sizes[i]);
                ns_win_wr32(e + 12, off);
                memcpy(ico + off, blobs[i], blob_sizes[i]);
                off += (u32)blob_sizes[i];
            }
            *out_size = total;
        }
    }
    for (size_t i = 0; i < 4; i++) free(blobs[i]);
    if (!ico) ns_exit(1, "build", "failed to convert icon %.*s.\n", icon.len, icon.data);
    return ico;
}

static void ns_win_link(ns_ssa_module *ssa, ns_str output, ns_str icon, ns_bool windowed) {
    ns_return_ptr lowered = ns_amd64_from_ssa(ssa);
    if (ns_return_is_error(lowered)) ns_return_assert(lowered);
    ns_amd64_module_bin *m = lowered.r;
    char temp[MAX_PATH], stage[MAX_PATH];
    DWORD n = GetTempPathA(MAX_PATH, temp);
    if (!n || n >= MAX_PATH || !GetTempFileNameA(temp, "nsc", 0, stage) ||
        !DeleteFileA(stage) || !CreateDirectoryA(stage, NULL))
        ns_exit(1, "build", "cannot create native link directory.\n");
    ns_str obj = ns_path_join(ns_str_cstr(stage), ns_str_cstr("program.obj"));
    if (!ns_coff_write(m, obj)) ns_exit(1, "build", "cannot emit AMD64 COFF object.\n");
    ns_amd64_free(m);
    ns_str bin = ns_path_dirname_safe(ns_project_current_executable());
    ns_str lib = ns_path_join(ns_path_parent(bin), ns_str_cstr("lib"));
    ns_str rt = ns_path_join(lib, ns_str_cstr("ns_native_rt.o"));
    if (!ns_file_exists(rt)) {
        lib = bin;
        rt = ns_path_join(lib, ns_str_cstr("ns_native_rt.o"));
    }
    const char **args = ns_null;
    ns_array_push(args, obj.data);
    ns_array_push(args, rt.data);
    ns_str sdk = ns_path_join(lib, ns_str_cstr("win64"));
    ns_str crt_lib = ns_path_join(sdk, ns_str_cstr("ns_win_crt.lib"));
    ns_str imports_txt = ns_path_join(sdk, ns_str_cstr("imports.txt"));
    if (!ns_file_exists(crt_lib))
        ns_exit(1, "build", "missing Windows runtime support library %s.\n", crt_lib.data);
    if (!ns_file_exists(imports_txt))
        ns_exit(1, "build", "missing Windows import manifest %s.\n", imports_txt.data);
    ns_array_push(args, crt_lib.data);
    ns_array_push(args, imports_txt.data);
    ns_array_push(args, NULL);
    size_t ico_size = 0;
    u8 *ico_data = ns_win_build_ico(icon, &ico_size);
    ns_pe_link_ex_rpath(args, output.data, ico_data, ico_size, windowed, lib.data);
    free(ico_data);
    ns_array_free(args);
    remove(obj.data);
    RemoveDirectoryA(stage);
}
#endif

static ns_bool ns_build_host_links_executable(void) {
    ns_asm_target target;
    ns_asm_get_current_target(&target);
    return target.os == NS_OS_DARWIN || target.os == NS_OS_LINUX ||
           (target.os == NS_OS_WINDOWS && target.arch == NS_ARCH_X64);
}

#ifdef _WIN32
static void ns_cmd_quote_path(ns_str *script, ns_str path) {
    ns_str_append_cstr(script, "\"");
    for (i32 i = 0; i < path.len; ++i) {
        if (path.data[i] == '%') ns_str_append_cstr(script, "%");
        ns_str_append_len(script, path.data + i, 1);
    }
    ns_str_append_cstr(script, "\"");
}
#endif

static void ns_build_write_launcher(ns_build_input *in, ns_str output) {
#ifdef _WIN32
    ns_str script = ns_str_null;
    ns_str exe = ns_project_current_executable();
    ns_str_append_cstr(&script, "@echo off\r\nsetlocal DisableDelayedExpansion\r\npushd ");
    ns_cmd_quote_path(&script, in->scope);
    ns_str_append_cstr(&script, "\r\nif errorlevel 1 exit /b 1\r\n");
    ns_cmd_quote_path(&script, exe);
    ns_str_append_cstr(&script, " run ");
    ns_cmd_quote_path(&script, in->filename);
    ns_str_append_cstr(&script, " %*\r\nset rc=%errorlevel%\r\npopd\r\nexit /b %rc%\r\n");
    ns_str_free(exe);
#else
    ns_str name = in->name.data != ns_null ? in->name : ns_build_default_name(in);

    ns_str script = ns_str_null;
    ns_str_append_cstr(&script, "#!/bin/sh\n");
    ns_str_append_cstr(&script, "# `");
    ns_str_append(&script, name);
    ns_str_append_cstr(&script, "` is declared `link = false`, so it runs interpreted.\n");
    ns_str_append_cstr(&script, "# This launcher enters the project and hands the program to `ns run`\n");
    ns_str_append_cstr(&script, "# instead of being a native executable, which lets `ns build` work on\n");
    ns_str_append_cstr(&script, "# hosts whose native code generator cannot emit an executable.\n");
    ns_str_append_cstr(&script, "here=$(CDPATH= cd -- \"$(dirname -- \"$0\")\" && pwd) || exit 1\n");
    ns_str_append_cstr(&script, "root=$here\n");
    ns_str_append_cstr(&script, "while [ \"$root\" != \"/\" ] && [ ! -f \"$root/ns.mod\" ]; do\n");
    ns_str_append_cstr(&script, "    root=$(dirname -- \"$root\")\n");
    ns_str_append_cstr(&script, "done\n");
    ns_str_append_cstr(&script, "if [ -f \"$root/ns.mod\" ]; then cd \"$root\" || exit 1; fi\n");
    // The entry path is absolute, so `ns run` finds the project and the target
    // that owns it from any working directory, including one the build placed
    // the launcher in with `-o`.
    ns_str_append_cstr(&script, "exec ns run \"");
    for (i32 i = 0; i < in->filename.len; ++i) {
        i8 ch = in->filename.data[i];
        if (ch == '"' || ch == '\\' || ch == '$' || ch == '`') ns_str_append_len(&script, "\\", 1);
        ns_str_append_len(&script, &ch, 1);
    }
    ns_str_append_cstr(&script, "\" \"$@\"\n");

#endif
    ns_str path = ns_str_concat(output, ns_str_cstr(""));
    ns_write_text_file(path, script);
#if !defined(_WIN32)
    chmod(path.data, 0755);
#endif
    ns_info("build", "interpreted launcher %.*s\n", output.len, output.data);
    ns_str_free(path);
    ns_str_free(script);
}

// Compile `in` and write its artifact. Every branch either emits the artifact
// or exits, so the caller records the build inputs only after a real build.
// UI fonts travel with the feature module. A Darwin bundle copies them into
// Contents/Resources; a Linux or Windows build copies them beside the module
// or executable (`<dir>/assets/<file>`), where ui_resolve_asset looks.
static void ns_build_copy_ui_assets(ns_str package_dir) {
    ns_str exe = ns_project_current_executable();
    ns_str bin = ns_path_dirname_safe(exe);
    ns_str root = ns_path_parent(bin);
    ns_str home = ns_path_home();
#if defined(_WIN32)
    if (home.data == ns_null || home.len == 0) {
        const char *up = getenv("USERPROFILE");
        if (up && up[0]) home = ns_str_cstr((char *)up);
    }
#endif
    const char *ns_home_env = getenv("NS_HOME");
    ns_str candidates[8];
    i32 count = 0;
    candidates[count++] = ns_path_join(root, ns_str_cstr("lib/assets"));
    candidates[count++] = ns_path_join(root, ns_str_cstr("ref/assets"));
    if (ns_home_env && ns_home_env[0]) {
        ns_str ns_home = ns_str_cstr((char *)ns_home_env);
        candidates[count++] = ns_path_join(ns_home, ns_str_cstr(".ns/ref/assets"));
        candidates[count++] = ns_path_join(ns_home, ns_str_cstr(".ns/lib/assets"));
    }
    if (home.data != ns_null && home.len > 0) {
        candidates[count++] = ns_path_join(home, ns_str_cstr(".ns/ref/assets"));
        candidates[count++] = ns_path_join(home, ns_str_cstr(".ns/lib/assets"));
        candidates[count++] = ns_path_join(home, ns_str_cstr("ns/ref/assets"));
        candidates[count++] = ns_path_join(home, ns_str_cstr("ns/lib/assets"));
    }
    ns_str source = ns_str_null;
    for (i32 i = 0; i < count; ++i) {
        if (source.data == ns_null && ns_is_dir(candidates[i])) source = ns_str_concat(candidates[i], ns_str_cstr(""));
        ns_str_free(candidates[i]);
    }
    ns_str_free(exe);
    ns_str_free(bin);
    ns_str_free(root);
    ns_str_free(home);
    if (source.data == ns_null) return;
    ns_str destination = ns_path_join(package_dir, ns_str_cstr("assets"));
    if (!ns_str_equals(source, destination)) {
        ns_copy_tree(source, destination);
    }
    ns_str_free(source);
    ns_str_free(destination);
}

#if !defined(_WIN32)
// An app packaged for another machine keeps its assets beside the executable
// and a marker the runtime uses to enter that directory, the way a Darwin
// bundle enters Contents/Resources. A command-line program has no marker, so
// it keeps the working directory it was started from.
static void ns_build_linux_package_app(ns_build_input *in, ns_str executable_path) {
    if (!in->has_manifest) return;
    ns_str dir = ns_path_dirname_safe(executable_path);
    ns_str *assets = ns_project_asset_paths(in->scope);
    ns_bundle_guard(in->scope, dir, assets);
    for (i32 i = 0, count = ns_array_length(assets); i < count; i++) {
        ns_str source = ns_path_join(in->scope, assets[i]);
        ns_str destination = ns_path_join(dir, assets[i]);
        if (ns_str_equals(source, destination)) {
            ns_str_free(source);
            ns_str_free(destination);
            continue;
        }
        if (ns_is_dir(source)) {
            ns_remove_tree(destination);
            ns_copy_tree(source, destination);
        } else if (ns_file_exists(source)) {
            ns_copy_file_contents(source, destination);
        }
        ns_str_free(source);
        ns_str_free(destination);
    }
    ns_project_asset_paths_free(assets);
    ns_cook_assets(in->scope, dir, "linux");
    ns_build_copy_ui_assets(dir);
    ns_str marker = ns_path_join(dir, ns_str_cstr(".ns-resources"));
    ns_write_text_file(marker, ns_str_cstr(""));
    ns_str_free(marker);
    ns_str_free(dir);
}

// Release SDK apps (NS_LINUX_SHARED_APP=1) link against ../lib and stay bare:
// nscode_apps.ns hides them as bin/.<name> and execs them from
// share/nscode/<project>, with no .ns-resources marker beside the ELF.
static void ns_build_linux_app(ns_build_input *in, ns_str output, ns_ssa_module *ssa) {
    ns_asm_target host;
    ns_asm_get_host_target(&host);
    ns_asm_target target;
    ns_asm_get_current_target(&target);
    ns_bool cross = host.os != target.os || host.arch != target.arch;
    ns_bool sdk_lib = !cross && ns_linux_shared_sdk_app();
    ns_str artifact = ns_build_artifact_path(NS_BUILD_APP, output);
    ns_build_linux_link_executable(ssa, artifact, cross, !sdk_lib, sdk_lib);
    if (!sdk_lib) ns_build_linux_package_app(in, artifact);
    if (chmod(artifact.data, 0755) != 0) {
        ns_exit(1, "build", "failed to make %.*s executable.\n", artifact.len, artifact.data);
    }
    ns_info("build", "app %.*s\n", artifact.len, artifact.data);
    ns_str_free(artifact);
}
#endif

static void ns_build_emit(ns_build_input *in, ns_build_kind kind, ns_str output, ns_ssa_module *ssa) {
    if (kind == NS_BUILD_CPU) {
        ns_return_ptr image_ret = ns_cpu_image_from_ssa(ssa);
        ns_ssa_module_free(ssa);
        if (ns_return_is_error(image_ret)) ns_exit(1, "build", "failed to lower to ns_cpu code.\n");
        u8 *image = image_ret.r;
        ns_return_bool wrote = ns_cpu_image_write(output, image, ns_array_length(image));
        ns_array_free(image);
        if (ns_return_is_error(wrote)) ns_exit(1, "build", "cannot write %.*s.\n", output.len, output.data);
        ns_info("build", "ns_cpu image %.*s\n", output.len, output.data);
        return;
    }
    if (ns_build_target_is_wasm(in->target)) {
        ns_build_wasm_app(in, output, ssa);
        return;
    }

    if (kind == NS_BUILD_LIB) {
        ns_asm_target target;
        ns_asm_get_current_target(&target);
        if (target.os != NS_OS_DARWIN && target.os != NS_OS_LINUX) {
            ns_ssa_module_free(ssa);
            ns_exit(1, "build", "static library output is currently supported for mach-o and elf targets only.\n");
        }

        ns_str object = ns_str_concat(output, ns_str_cstr(".o"));
        f64 object_start = ns_build_profile_begin("emit_object");
        ns_return_bool emit_ret = target.os == NS_OS_LINUX
            ? ns_elf_emit_object(ssa, object)
            : ns_macho_emit_object(ssa, object);
        ns_ssa_module_free(ssa);
        if (ns_return_is_error(emit_ret)) ns_return_assert(emit_ret);
        ns_build_profile_end("emit_object", object_start);

        ns_archive_object(output, object);
        ns_info("build", "library %.*s\n", output.len, output.data);
        return;
    }

    ns_asm_target target;
    ns_asm_get_current_target(&target);
    // Windows apps are single executables. Keep their kind through linking
    // so Explorer starts them without allocating a console.
    if (kind == NS_BUILD_APP && target.os != NS_OS_WINDOWS) {
        if (target.os == NS_OS_LINUX) {
#if !defined(_WIN32)
            ns_build_linux_app(in, output, ssa);
            ns_ssa_module_free(ssa);
            return;
#endif
        }
#if defined(NS_DARWIN)
        ns_str app_output = ns_build_app_output(output);
        ns_build_darwin_app(in, app_output, ssa);
        ns_ssa_module_free(ssa);
        return;
#else
        ns_ssa_module_free(ssa);
        ns_exit(1, "build", "app bundle output is only available on Darwin builds.\n");
#endif
    }

    ns_return_bool emit_ret;
    if (target.os == NS_OS_DARWIN) {
#if defined(NS_DARWIN)
        ns_build_darwin_link_executable(ssa, output, ns_str_null, ns_str_null);
        ns_ssa_module_free(ssa);
        ns_info("build", "executable %.*s\n", output.len, output.data);
        return;
#else
        ns_ssa_module_free(ssa);
        ns_exit(1, "build", "darwin executables are built on a Darwin host.\n");
#endif
    } else if (target.os == NS_OS_WINDOWS) {
        f64 executable_start = ns_build_profile_begin("emit_executable");
#ifdef _WIN32
        if (target.arch != NS_ARCH_X64) ns_exit(1, "build", "Windows native linking requires x64.\n");
        ns_win_link(ssa, output, in->icon, kind == NS_BUILD_APP);
        ns_bool uses_ui = false;
        for (i32 i = 0; i < (i32)ns_array_length(ssa->imports); ++i) {
            if (ns_str_equals_STR(ssa->imports[i].module, "ui")) {
                uses_ui = true;
                break;
            }
        }
        if (uses_ui) {
            ns_str dir = ns_path_dirname_safe(output);
            if (!in->has_manifest || !ns_str_equals(dir, in->scope)) {
                ns_build_copy_ui_assets(dir);
            }
            ns_str_free(dir);
        }
        emit_ret = ns_return_ok(bool, true);
#else
        emit_ret = ns_pe_emit(ssa, output, kind == NS_BUILD_APP);
#endif
        ns_build_profile_end("emit_executable", executable_start);
    } else if (target.os == NS_OS_LINUX) {
#if !defined(_WIN32)
        ns_asm_target host_target;
        ns_asm_get_host_target(&host_target);
        ns_bool cross = host_target.os != target.os || host_target.arch != target.arch;
        ns_build_linux_link_executable(ssa, output, cross, cross, !cross && ns_linux_shared_sdk_app());
        ns_ssa_module_free(ssa);
        if (cross && ns_build_type_is_app(in->module_type)) ns_build_linux_package_app(in, output);
        ns_info("build", "executable %.*s\n", output.len, output.data);
        return;
#else
        ns_ssa_module_free(ssa);
        ns_exit(1, "build", "linux executables are built on Darwin or Linux hosts.\n");
#endif
    } else {
        ns_ssa_module_free(ssa);
        ns_str arch_name = ns_arch_str(target.arch);
        ns_str os_name = ns_os_str(target.os);
        ns_exit(1, "build", "executable output is not yet supported for target `%.*s-%.*s`.\n",
                arch_name.len, arch_name.data, os_name.len, os_name.data);
        return;
    }

    ns_ssa_module_free(ssa);
    if (ns_return_is_error(emit_ret)) ns_return_assert(emit_ret);
    ns_info("build", "executable %.*s\n", output.len, output.data);
}

// `linux`, `x86_64-linux`, `x86_64-linux-gnu` and `linux-x86_64` are the
// Linux x86_64 triple. Anything else, including `wasm` and an empty string,
// is not a native cross target.
static ns_bool ns_build_parse_triple(ns_str spec, ns_asm_target *out) {
    if (ns_str_equals(spec, ns_str_cstr("linux")) ||
        ns_str_equals(spec, ns_str_cstr("x86_64-linux")) ||
        ns_str_equals(spec, ns_str_cstr("x86_64-linux-gnu")) ||
        ns_str_equals(spec, ns_str_cstr("linux-x86_64"))) {
        out->arch = NS_ARCH_X64;
        out->os = NS_OS_LINUX;
        return true;
    }
    // `<arch>-<os>`, as ns.mod's target_os / target_arch resolve.
    for (i32 i = 0; i < spec.len; ++i) {
        if (spec.data[i] != '-') continue;
        ns_asm_target t = {0};
        if (ns_target_arch_parse(ns_str_range(spec.data, i), &t.arch) &&
            ns_target_os_parse(ns_str_range(spec.data + i + 1, spec.len - i - 1), &t.os)) {
            *out = t;
            return true;
        }
        break;
    }
    return false;
}

// A [[targets]] platform names the machine. `--target` fills in a target
// that left the platform empty. Wasm stays wasm either way.
static void ns_build_select_target(ns_build_input *in) {
    ns_asm_clear_target_override();
    if (ns_build_target_is_wasm(in->target)) return;

    ns_asm_target selected;
    ns_bool have = false;
    if (in->target.len > 0) {
        ns_asm_target host;
        ns_asm_get_host_target(&host);
        if (!ns_build_parse_triple(in->target, &selected)) {
            ns_exit(1, "build", "unsupported project target `%.*s`; expected `wasm`, `x86_64-linux-gnu`, or omit target for a native build.\n",
                    in->target.len, in->target.data);
        }
        // Cross builds exist for Linux x86_64; any other machine is the host.
        if ((selected.os != host.os || selected.arch != host.arch) &&
            !(selected.os == NS_OS_LINUX && selected.arch == NS_ARCH_X64)) {
            ns_exit(1, "build", "no cross build to %.*s from this host; set target_os/target_arch to the host or to linux/x86_64.\n",
                    in->target.len, in->target.data);
        }
        have = true;
    } else if (ns_cli_build_target_set) {
        if (!ns_build_parse_triple(ns_cli_build_target, &selected)) {
            ns_exit(1, "build", "unsupported --target `%.*s`; expected `x86_64-linux-gnu`.\n",
                    ns_cli_build_target.len, ns_cli_build_target.data);
        }
        have = true;
    }
    if (!have) return;

    ns_asm_target host;
    ns_asm_get_host_target(&host);
    if (selected.os != host.os || selected.arch != host.arch) ns_asm_set_target_override(selected);
}

static ns_bool ns_build_platform_is_foreign(ns_str platform) {
    ns_asm_target parsed;
    ns_asm_target host;
    if (!ns_build_parse_triple(platform, &parsed)) return false;
    ns_asm_get_host_target(&host);
    return parsed.os != host.os || parsed.arch != host.arch;
}

static const char *ns_check_target_name;

static void ns_check_json_result(ns_return_state state, ns_return diagnostic) {
    ns_str json = ns_str_null;
    ns_str_append(&json, ns_str_cstr("{\"target\":"));
    ns_str_append_json_string(&json, ns_str_cstr(ns_check_target_name));
    if (state == NS_OK) {
        ns_str_append(&json, ns_str_cstr(",\"ok\":true,\"diagnostics\":[]}"));
    } else {
        ns_str_append(&json, ns_str_cstr(",\"ok\":false,\"diagnostics\":[{\"code\":"));
        ns_str_append_i32(&json, state);
        ns_str_append(&json, ns_str_cstr(",\"message\":"));
        ns_str_append_json_string(&json, diagnostic.msg);
        if (diagnostic.loc.f.len > 0) {
            ns_str_append(&json, ns_str_cstr(",\"file\":"));
            ns_str_append_json_string(&json, diagnostic.loc.f);
            ns_str_append(&json, ns_str_cstr(",\"line\":"));
            ns_str_append_i32(&json, diagnostic.loc.l);
            ns_str_append(&json, ns_str_cstr(",\"column\":"));
            ns_str_append_i32(&json, diagnostic.loc.o);
        }
        ns_str_append(&json, ns_str_cstr("}]}"));
    }
    printf("%.*s\n", json.len, json.data);
    ns_str_free(json);
}

static void ns_check_json_error(ns_return_state state, ns_return diagnostic) {
    ns_check_json_result(state, diagnostic);
    exit(1);
}

static void ns_exec_check(ns_str path, ns_str target, ns_bool json) {
    ns_str root = ns_str_null, target_name = ns_str_null;
    if (ns_target_arg_select(path, &root, &target_name)) path = root;
    ns_build_input in = ns_build_input_resolve(path, target_name);
    ns_run_mode mode = in.mode;
    if (target.len > 0) {
        if (ns_str_equals_STR(target, "eval")) mode = NS_RUN_EVAL;
        else if (ns_str_equals_STR(target, "native")) mode = NS_RUN_EXEC;
        else if (ns_str_equals_STR(target, "cpu")) mode = NS_RUN_EMU;
        else if (ns_str_equals_STR(target, "wasm")) mode = NS_RUN_WASM;
        else ns_exit(1, "check", "unknown target %.*s, expected eval, native, cpu or wasm.\n",
                     target.len, target.data);
    }
    ns_check_target_name = mode == NS_RUN_WASM ? "wasm" : mode == NS_RUN_EMU ? "cpu" :
                           mode == NS_RUN_EVAL ? "eval" : "native";
    if (json) ns_return_set_error_handler(ns_check_json_error);

    ns_line_loc *map = ns_null;
    ns_str merged = ns_link_build_input(&in, ns_null, &map);
    ctx.check_workgroups = mode != NS_RUN_WASM;
    if (mode == NS_RUN_EVAL) {
        ctx.line_map = map;
        ns_return_bool parsed = ns_ast_parse(&ctx, merged, in.filename);
        ns_return_assert(parsed);
        ns_return_bool checked = ns_vm_parse(&vm, &ctx);
        ns_return_assert(checked);
    } else {
        ctx.cpu_target = mode == NS_RUN_EMU;
        ns_ssa_module *ssa = ns_compile_source_to_ssa(merged, in.filename, map, mode == NS_RUN_WASM);
        ctx.cpu_target = false;
        if (mode == NS_RUN_WASM) {
            ns_return_bool checked = ns_wasm_check(ssa);
            ns_return_assert(checked);
        } else if (mode == NS_RUN_EMU) {
            ns_return_ptr image = ns_cpu_image_from_ssa(ssa);
            ns_return_assert(image);
            ns_array_free(image.r);
        }
        ns_ssa_module_free(ssa);
    }
    if (json) ns_check_json_result(NS_OK, (ns_return){0});
}

// `ns build [path|target]`. `target_name` is the manifest target to compile;
// pass ns_str_null to let the positional argument decide.
void ns_exec_build_target(ns_str path, ns_str output, u8 requested_kind, ns_bool force, ns_str target_name) {
    f64 target_start = ns_build_profile_begin("build_target");
    f64 resolve_start = ns_build_profile_begin("resolve_input");
    ns_build_input in = ns_build_input_resolve(path, target_name);
    ns_build_profile_end("resolve_input", resolve_start);
    ns_profile_set_output_scope(in.scope);
    // An ns_cpu image is lowered for the host layout whatever platform the
    // target names; the image itself runs anywhere the interpreter does.
    if (requested_kind == NS_BUILD_CPU || (requested_kind == NS_BUILD_AUTO && in.mode == NS_RUN_EMU)) {
        in.target = ns_str_null;
    }
    ns_build_select_target(&in);
    if (ns_build_target_is_wasm(in.target)) {
        ns_asm_clear_target_override();
        ns_exec_build_wasm(&in, output, requested_kind, force);
        ns_build_profile_end("build_target", target_start);
        return;
    }

    ns_build_kind kind = ns_build_resolve_kind(&in, requested_kind);
#if defined(NS_DARWIN)
    ns_asm_target native_target;
    ns_asm_get_current_target(&native_target);
    if (kind == NS_BUILD_APP && native_target.os == NS_OS_DARWIN && in.macos_icon.data) {
        in.icon = in.macos_icon;
    }
#endif
    ns_bool launcher = kind == NS_BUILD_EXE && in.has_manifest && !in.link && !ns_build_host_emits_executable();
#ifdef _WIN32
    ns_asm_target target;
    ns_asm_get_current_target(&target);
    // Keep ordinary eval projects as command scripts.
    if (target.os == NS_OS_WINDOWS && requested_kind == NS_BUILD_AUTO &&
        (kind == NS_BUILD_EXE || kind == NS_BUILD_APP) && in.has_manifest && in.mode == NS_RUN_EVAL) {
        if (output.len && !ns_str_has_suffix(output, ".cmd"))
            ns_exit(1, "build", "Windows eval targets produce .cmd launchers. Select an exec target for .exe.\n");
        launcher = true;
        if (output.len == 0) {
            ns_str root = ns_build_output_root(in.scope, in.target_name);
            ns_str filename = ns_str_concat(in.name, ns_str_cstr(".cmd"));
            output = ns_path_join(root, filename);
            ns_str_free(filename);
            ns_str_free(root);
        }
    }
#endif
    if (output.len == 0) output = ns_build_default_output(&in, kind);
    ns_build_ensure_output_dir(output);

    ns_str artifact = ns_build_artifact_path(kind, output);
    f64 cache_start = ns_build_profile_begin("check_cache");
    ns_build_cache cache;
    ns_str config = ns_build_config(&in, kind, output);
    ns_build_cache_open(&cache, artifact, config);
    ns_array_free(config.data);
    // A caller that builds in a disposable, new app staging directory
    // cannot reuse its artifact manifest. Still compile and package normally.
    const char *staging = getenv("NS_EPHEMERAL_BUILD");
    ns_bool ephemeral = staging && !strcmp(staging, "1") && kind == NS_BUILD_APP &&
                        !launcher && !ns_file_exists(cache.path) && !ns_file_exists(artifact);
    if (!ephemeral) ns_build_cache_collect(&cache, &in);
    ns_bool fresh = !ephemeral && !force && ns_build_cache_fresh(&cache);
    ns_build_profile_end("check_cache", cache_start);
    if (fresh) {
        ns_info("build", "up to date %.*s\n", artifact.len, artifact.data);
        ns_build_cache_free(&cache);
        ns_str_free(artifact);
        ns_asm_clear_target_override();
        ns_build_profile_end("build_target", target_start);
        return;
    }

    // A `link = false` target is interpreted, so on a host without a native
    // executable backend its build is a launcher rather than a failed compile.
    if (launcher) {
        f64 emit_start = ns_build_profile_begin("emit_artifact");
        ns_build_write_launcher(&in, output);
        ns_build_profile_end("emit_artifact", emit_start);
        f64 write_cache_start = ns_build_profile_begin("write_cache");
        ns_build_cache_write(&cache);
        ns_build_profile_end("write_cache", write_cache_start);
        ns_build_cache_free(&cache);
        ns_str_free(artifact);
        ns_asm_clear_target_override();
        ns_build_profile_end("build_target", target_start);
        return;
    }

    f64 compile_start = ns_build_profile_begin("compile");
    ctx.cpu_target = kind == NS_BUILD_CPU;
    ns_ssa_module *ssa = ns_compile_build_input(&in, ephemeral ? ns_null : &cache);
    ctx.cpu_target = false;
    ns_build_profile_end("compile", compile_start);
    f64 emit_start = ns_build_profile_begin("emit_artifact");
    ns_build_emit(&in, kind, output, ssa);
    ns_build_profile_end("emit_artifact", emit_start);
    f64 write_cache_start = ns_build_profile_begin("write_cache");
    if (!ephemeral) ns_build_cache_write(&cache);
    ns_build_profile_end("write_cache", write_cache_start);
    ns_build_cache_free(&cache);
    ns_str_free(artifact);
    ns_asm_clear_target_override();
    ns_build_profile_end("build_target", target_start);
}

#if !defined(_WIN32)
static ns_bool ns_build_targets_can_parallel(ns_str project, ns_str *names, i32 count,
                                             u8 requested_kind) {
    ns_str *artifacts = ns_null;
    ns_bool safe = true;
    for (i32 i = 0; i < count && safe; ++i) {
        ns_manifest_selection sel = ns_manifest_select(project, names[i]);
        ns_build_input in = {
            .scope = project,
            .name = sel.name,
            .module_type = sel.type,
            .target = sel.platform,
            .target_name = sel.target_name,
            .has_manifest = true,
            .mode = sel.mode,
        };
        // A browser target writes one bundle directory around its module, so
        // the module path identifies it the way an artifact path identifies a
        // native target.
        ns_bool browser = ns_build_target_is_wasm(in.target);
        ns_build_select_target(&in);
        ns_build_kind kind = browser ? NS_BUILD_APP : ns_build_resolve_kind(&in, requested_kind);
        ns_str output = ns_build_default_output(&in, kind);
        ns_asm_clear_target_override();
        ns_str artifact = browser ? ns_str_concat(output, ns_str_cstr(""))
                                  : ns_build_artifact_path(kind, output);
        for (i32 previous = 0, n = (i32)ns_array_length(artifacts); previous < n; ++previous) {
            if (ns_str_equals(artifacts[previous], artifact)) safe = false;
        }
        ns_array_push(artifacts, artifact);
        ns_str_free(output);
        ns_str_free(sel.target_name);
        ns_str_free(sel.entry_file);
        ns_str_free(sel.name);
        ns_str_free(sel.type);
        ns_str_free(sel.platform);
        ns_str_free(sel.icon);
        ns_str_free(sel.macos_icon);
        ns_str_free(sel.shell);
    }
    for (i32 i = 0, n = (i32)ns_array_length(artifacts); i < n; ++i) ns_str_free(artifacts[i]);
    ns_array_free(artifacts);
    return safe;
}

// Build manifest targets in isolated processes. Compilation still owns a few
// CLI-lifetime contexts, while targets share no artifacts or cache files - each
// one owns `.bin/<target>` - so processes let independent targets saturate the
// host without putting locks through the parser and SSA builder. Profiling
// stays serial because its open scope stack is process-local and must describe
// one complete nested timeline.
static void ns_exec_build_targets_parallel(ns_str project, ns_str *names, i32 count,
                                           u8 requested_kind, ns_bool force) {
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    i32 workers = online > 0 && online < count ? (i32)online : count;
    i32 next = 0;
    i32 active = 0;
    ns_bool failed = false;
    fflush(ns_null);

    while (next < count || active > 0) {
        while (next < count && active < workers) {
            pid_t pid = fork();
            if (pid == 0) {
                ns_exec_build_target(project, ns_str_null, requested_kind, force, names[next]);
                fflush(ns_null);
                _exit(0);
            }
            if (pid < 0) {
                // Resource pressure should cost parallelism, not make a valid
                // build fail. Finish this target in the parent and keep going.
                ns_exec_build_target(project, ns_str_null, requested_kind, force, names[next]);
            } else {
                active++;
            }
            next++;
        }

        if (active > 0) {
            i32 status = 0;
            pid_t done;
            do {
                done = wait(&status);
            } while (done < 0 && errno == EINTR);
            if (done < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) failed = true;
            active--;
        }
    }

    if (failed) ns_exit(1, "build", "one or more targets failed.\n");
}
#endif

static void ns_manifest_selection_free_build(ns_manifest_selection sel) {
    ns_str_free(sel.target_name);
    ns_str_free(sel.entry_file);
    ns_str_free(sel.name);
    ns_str_free(sel.type);
    ns_str_free(sel.platform);
    ns_str_free(sel.icon);
    ns_str_free(sel.macos_icon);
    ns_str_free(sel.shell);
}

// `ns build` with no name skips a target whose platform is a machine other
// than this host, so a Linux cross target does not fail a host build that
// has no cross compiler. Naming the target, or passing `--target`, builds it.
static ns_str *ns_build_targets_for_invocation(ns_str project, ns_str *names) {
    if (ns_cli_build_target_set) return names;
    ns_str *kept = ns_null;
    for (i32 i = 0, n = (i32)ns_array_length(names); i < n; ++i) {
        ns_manifest_selection sel = ns_manifest_select(project, names[i]);
        if (ns_build_platform_is_foreign(sel.platform)) {
            ns_info("build", "skip %.*s (cross target %.*s; build it by name)\n",
                    names[i].len, names[i].data, sel.platform.len, sel.platform.data);
            ns_str_free(names[i]);
        } else {
            ns_array_push(kept, names[i]);
        }
        ns_manifest_selection_free_build(sel);
    }
    ns_array_free(names);
    return kept;
}

// `ns build [path|target]`. A target name builds that target alone; a project
// (an explicit directory, or none at all) builds every target it declares, so
// each one emits its own artifact kind under `.bin/`.
void ns_exec_build(ns_str path, ns_str output, u8 requested_kind, ns_bool force) {
    ns_str target_name = ns_str_null;
    ns_str root = ns_str_null;
    if (ns_target_arg_select(path, &root, &target_name)) {
        ns_exec_build_target(root, output, requested_kind, force, target_name);
        return;
    }

    ns_str project = ns_str_null;
    if (path.len == 0) project = ns_project_root(ns_getcwd());
    else if (ns_is_dir(path)) project = ns_project_root(path);

    ns_str *names = project.data != ns_null ? ns_manifest_target_list(project) : ns_null;
    i32 declared = ns_array_length(names);
    names = ns_build_targets_for_invocation(project, names);
    i32 count = ns_array_length(names);
    if (count > 1 && output.len > 0) {
        ns_exit(1, "build", "-o takes a single target; %.*s declares %d. Name one, or drop -o.\n",
                project.len, project.data, count);
    }
#if !defined(_WIN32)
    if (count > 1 && !ns_profile.enabled &&
        ns_build_targets_can_parallel(project, names, count, requested_kind)) {
        ns_exec_build_targets_parallel(project, names, count, requested_kind, force);
        for (i32 i = 0; i < count; i++) ns_str_free(names[i]);
        ns_array_free(names);
        return;
    }
#endif
    for (i32 i = 0; i < count; i++) {
        ns_exec_build_target(project, output, requested_kind, force, names[i]);
        ns_str_free(names[i]);
    }
    ns_array_free(names);
    if (declared > 0) return;

    ns_exec_build_target(path, output, requested_kind, force, ns_str_null);
}

static ns_str ns_project_absolute_path(ns_str path) {
    if (ns_path_is_absolute(path)) return ns_str_concat(path, ns_str_cstr(""));
    ns_str cwd = ns_getcwd();
    if (path.len == 0 || ns_str_equals(path, ns_str_cstr("."))) return cwd;
    ns_str absolute = ns_path_join(cwd, path);
    ns_str_free(cwd);
    return absolute;
}

// Everything `ns` generates for a project: the .bin/ output directory, which
// also holds generated IDE projects, the build cache, and build profiles, plus
// the old profile location beside the manifest. Source and user files are
// never touched.
// `ns.profile.json` is leftover Chrome-trace output from older ns versions.
static const char *ns_clean_generated[] = {NS_PROJECT_OUTPUT_DIR, "ns.profile", "ns.profile.json"};

// ns_lens keeps the state of the project it has open - the panel layout, the
// ignore rules, the outline and the layout/source caches - in .bin/ns_lens, and
// a running Lens rewrites it as it edits. A clean leaves that directory in
// place: it holds user settings, and deleting a tree an application is still
// writing to would discard them and race the removal (`rm -rf` then fails with
// "Directory not empty", which is what made `make clean` fail).
static const char *ns_clean_keep = "ns_lens";

// A file or directory link named .bin is not a build tree.
static ns_bool ns_clean_output_directory(ns_str path) {
#if defined(_WIN32)
    DWORD attrs = GetFileAttributesA(path.data);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    struct stat st;
    return lstat(path.data, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

// Remove the children of `path` except the one named `keep`, and report whether
// that child was left behind. The directory itself is not removed.
static ns_bool ns_remove_children_except(ns_str path, const char *keep) {
    ns_bool kept = false;
#if defined(_WIN32)
    ns_str pattern = ns_path_join(path, ns_str_cstr("*"));
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern.data, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        ns_str_free(pattern);
        return false;
    }
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        if (strcmp(fd.cFileName, keep) == 0) {
            kept = true;
            continue;
        }
        ns_str child = ns_path_join(path, ns_str_cstr(fd.cFileName));
        ns_remove_tree(child);
        ns_str_free(child);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    ns_str_free(pattern);
#else
    DIR *dir = opendir(path.data);
    if (!dir) return false;
    struct dirent *entry;
    while ((entry = readdir(dir)) != ns_null) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (strcmp(entry->d_name, keep) == 0) {
            kept = true;
            continue;
        }
        ns_str child = ns_path_join(path, ns_str_cstr(entry->d_name));
        ns_remove_tree(child);
        ns_str_free(child);
    }
    closedir(dir);
#endif
    return kept;
}

// `ns clean [path]` - remove the generated files of the nearest project,
// keeping the ns_lens state directory inside .bin/.
void ns_exec_clean(ns_str path) {
    ns_str base = ns_project_absolute_path(path);
    if (!ns_is_dir(base)) base = ns_path_dirname_safe(base);

    // A directory outside any project is cleaned on its own.
    ns_str root = base;
    ns_find_project_root(base, &root);

    i32 removed = 0;
    for (i32 i = 0; i < (i32)(sizeof(ns_clean_generated) / sizeof(ns_clean_generated[0])); i++) {
        const char *name = ns_clean_generated[i];
        ns_str target = ns_path_join(root, ns_str_cstr(name));
        if (!ns_is_dir(target) && !ns_file_exists(target)) {
            ns_str_free(target);
            continue;
        }

        ns_bool kept = false;
        if (strcmp(name, NS_PROJECT_OUTPUT_DIR) == 0) {
            if (!ns_clean_output_directory(target)) {
                ns_str_free(target);
                continue;
            }
            kept = ns_remove_children_except(target, ns_clean_keep);
            if (!kept) ns_remove_tree(target);
        } else {
            ns_remove_tree(target);
        }
        if (kept) {
            ns_str state = ns_path_join(target, ns_str_cstr(ns_clean_keep));
            ns_info("clean", "removed %.*s (kept %.*s)\n", target.len, target.data, state.len, state.data);
            ns_str_free(state);
        } else {
            ns_info("clean", "removed %.*s\n", target.len, target.data);
        }
        removed++;
        ns_str_free(target);
    }
    if (removed == 0) ns_info("clean", "nothing to remove in %.*s\n", root.len, root.data);
}

static ns_bool ns_project_runtime_root_valid(ns_str root) {
    if (root.data == ns_null || root.len == 0) return false;
    ns_str source = ns_path_join(root, ns_str_cstr("src/ns_vm_eval.c"));
    ns_str header = ns_path_join(root, ns_str_cstr("include/ns_vm.h"));
    ns_str std_ref = ns_path_join(root, ns_str_cstr("ref/std.ns"));
    ns_str std_sdk_ref = ns_path_join(root, ns_str_cstr("../../ref/std.ns"));
    ns_str std_lib = ns_path_join(root, ns_str_cstr("lib/std.ns"));
    ns_bool valid = ns_file_exists(source) && ns_file_exists(header) &&
                    (ns_file_exists(std_ref) || ns_file_exists(std_sdk_ref) || ns_file_exists(std_lib));
    ns_str_free(source);
    ns_str_free(header);
    ns_str_free(std_ref);
    ns_str_free(std_sdk_ref);
    ns_str_free(std_lib);
    return valid;
}

static ns_str ns_project_current_executable(void) {
#if defined(NS_DARWIN)
    return ns_build_darwin_current_executable();
#elif defined(_WIN32)
    // The host compiler must find its sibling SDK modules even when the
    // installation directory is outside the active Windows code page.
    wchar_t path[4096];
    DWORD len = GetModuleFileNameW(NULL, path, _countof(path));
    if (!len || len >= _countof(path)) return ns_str_null;
    char utf8[3 * _countof(path)];
    int bytes = WideCharToMultiByte(CP_UTF8, 0, path, (int)len, utf8, sizeof(utf8), NULL, NULL);
    if (!bytes) return ns_str_null;
    return ns_str_concat(ns_str_range(utf8, bytes), ns_str_cstr(""));
#else
    char buf[4096];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len <= 0) return ns_str_null;
    buf[len] = '\0';
    return ns_str_concat(ns_str_range(buf, (i32)len), ns_str_cstr(""));
#endif
}

// Configure module declarations and FFI libraries relative to the running ns
// executable, so debug builds keep working after `make install` and commands
// can be launched from any working directory. Supported layouts are:
//   installed: <root>/bin/ns, <root>/ref/*.ns, <root>/lib/*.{dylib,so,dll}
//   source:    <repo>/bin/ns, <repo>/lib/*.ns, preferring matching FFI libs
//              in <repo>/bin and falling back to the installed runtime
static void ns_configure_vm_runtime_paths(ns_vm *target) {
    ns_str executable = ns_project_current_executable();
    if (executable.data == ns_null) return;

    ns_str bin = ns_path_dirname_safe(executable);
    ns_str root = ns_path_parent(bin);
    ns_str installed_ref = ns_path_join(root, ns_str_cstr("ref"));
    ns_str installed_std = ns_path_join(installed_ref, ns_str_cstr("std.ns"));
    if (ns_file_exists(installed_std)) {
#ifdef _WIN32
        // LOAD_WITH_ALTERED_SEARCH_PATH replaces the executable directory with
        // the feature DLL's directory, so add bin/ explicitly for sibling DLLs.
        wchar_t wide_bin[MAX_PATH];
        if (MultiByteToWideChar(CP_UTF8, 0, bin.data, -1, wide_bin, MAX_PATH) > 0) {
            SetDllDirectoryW(wide_bin);
        }
#endif
        ns_vm_set_ref_path(target, installed_ref);
        ns_vm_set_lib_path(target, ns_path_join(root, ns_str_cstr("lib")));
        return;
    }

    ns_str source_ref = ns_path_join(root, ns_str_cstr("lib"));
    ns_str source_std = ns_path_join(source_ref, ns_str_cstr("std.ns"));
    if (ns_file_exists(source_std)) {
        ns_vm_set_ref_path(target, source_ref);
        // Source declarations and native modules must stay in sync. Prefer
        // this build's bin directory, while remaining usable before the first
        // native-module build when an installed runtime is available.
        ns_vm_set_lib_path(target, ns_str_concat(bin, ns_str_cstr("")));
        ns_str home = ns_path_home();
        ns_vm_set_lib_fallback_path(target, ns_path_join(home, ns_str_cstr("ns/lib")));
    }
}

static ns_str ns_project_runtime_root(ns_str executable) {
    const char *override = getenv("NS_RUNTIME_ROOT");
    if (override && override[0]) {
        ns_str root = ns_project_absolute_path(ns_str_cstr((char*)override));
        if (ns_project_runtime_root_valid(root)) return root;
        ns_exit(1, "project", "NS_RUNTIME_ROOT is not a valid ns runtime SDK: %s\n", override);
    }

    ns_str bin = ns_path_dirname_safe(executable);
    ns_str install = ns_path_parent(bin);
    ns_str shared = ns_path_join(install, ns_str_cstr("share/ns-runtime"));
    if (ns_project_runtime_root_valid(shared)) return shared;
    ns_str_free(shared);

    // Development-tree layout: <repo>/bin/ns with src/, include/, and lib/ at
    // the repository root.
    if (ns_project_runtime_root_valid(install)) {
        return ns_str_concat(install, ns_str_cstr(""));
    }

    ns_str cwd = ns_getcwd();
    if (ns_project_runtime_root_valid(cwd)) return cwd;
    ns_str_free(cwd);
    return ns_str_null;
}

static ns_bool ns_project_module_embeddable(ns_str module) {
    return ns_str_equals(module, ns_str_cstr("std")) ||
           ns_str_equals(module, ns_str_cstr("task")) ||
           ns_str_equals(module, ns_str_cstr("shader")) ||
           ns_str_equals(module, ns_str_cstr("nn")) ||
           ns_str_equals(module, ns_str_cstr("simd")) ||
           ns_str_equals(module, ns_str_cstr("view")) ||
           ns_str_equals(module, ns_str_cstr("ui")) ||
           ns_str_equals(module, ns_str_cstr("ui_icons")) ||
           ns_str_equals(module, ns_str_cstr("os")) ||
           ns_str_equals(module, ns_str_cstr("gpu")) ||
           ns_str_equals(module, ns_str_cstr("net")) ||
           ns_str_equals(module, ns_str_cstr("net_wire")) ||
           ns_str_equals(module, ns_str_cstr("net_rudp")) ||
           ns_str_equals(module, ns_str_cstr("net_mesh")) ||
           ns_str_equals(module, ns_str_cstr("http")) ||
           ns_str_equals(module, ns_str_cstr("json")) ||
           ns_str_equals(module, ns_str_cstr("io")) ||
           ns_str_equals(module, ns_str_cstr("compress")) ||
           ns_str_equals(module, ns_str_cstr("audio")) ||
           ns_str_equals(module, ns_str_cstr("nsfont")) ||
           ns_str_equals(module, ns_str_cstr("font")) ||
           ns_str_equals(module, ns_str_cstr("desktop")) ||
           ns_str_equals(module, ns_str_cstr("scope")) ||
           ns_str_equals(module, ns_str_cstr("safetensors"));
}

static ns_bool ns_project_has_generated_artifacts(ns_str root, ns_str safe_name) {
    ns_str bin = ns_path_join(root, ns_str_cstr(NS_PROJECT_OUTPUT_DIR));
    ns_str managed = ns_path_join(bin, ns_str_concat(safe_name, ns_str_cstr(".nsproject")));
    ns_bool exists = ns_is_dir(managed);
    ns_str_free(managed);
#if defined(NS_DARWIN)
    if (!exists) {
        ns_str xcodeproj = ns_path_join(bin, ns_str_concat(safe_name, ns_str_cstr(".xcodeproj")));
        exists = ns_is_dir(xcodeproj);
        ns_str_free(xcodeproj);
    }
#elif defined(_WIN32) || defined(NS_WIN)
    if (!exists) {
        ns_str sln = ns_path_join(bin, ns_str_concat(safe_name, ns_str_cstr(".sln")));
        ns_str vcxproj = ns_path_join(bin, ns_str_concat(safe_name, ns_str_cstr(".vcxproj")));
        exists = ns_file_exists(sln) || ns_file_exists(vcxproj);
        ns_str_free(sln);
        ns_str_free(vcxproj);
    }
#endif
    ns_str_free(bin);
    return exists;
}

static ns_bool ns_project_generate_for_root(ns_str root, ns_bool only_if_existing, i32 *out_changed,
                                            ns_str *out_managed_dir) {
    if (out_changed) *out_changed = 0;
    if (out_managed_dir) *out_managed_dir = ns_str_null;
    const char *tag = only_if_existing ? "update" : "project";

    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str name = ns_build_manifest_value(root, "name");
    if (only_if_existing) {
        if (name.data == ns_null || name.len == 0) {
            ns_str_free(manifest);
            ns_str_free(name);
            return false;
        }
        ns_str check_safe = ns_project_safe_name(name);
        if (!ns_project_has_generated_artifacts(root, check_safe)) {
            ns_str_free(check_safe);
            ns_str_free(manifest);
            ns_str_free(name);
            return false;
        }
        ns_str_free(check_safe);
    }

    // A browser-first app can select a native IDE entry without changing ns run.
    ns_str target_name = ns_build_manifest_value(root, "project_target");
    ns_manifest_selection selection = ns_manifest_select(root, target_name);
    ns_str_free(target_name);
    ns_str schema = ns_build_manifest_value(root, "schema");
    ns_str module_type = selection.type;
    ns_str project_target = selection.platform;
    ns_str version = ns_build_manifest_value(root, "version");
    ns_str icon = selection.icon;
    // v1 still reads (its link/platform keys resolve to the same modes);
    // `ns update` rewrites it.
    if (!ns_str_equals(schema, ns_str_cstr(NS_MANIFEST_SCHEMA_CURRENT)) &&
        !ns_str_equals(schema, ns_str_cstr(NS_MANIFEST_SCHEMA_V1))) {
        ns_exit(1, tag, "%.*s must declare schema = \"" NS_MANIFEST_SCHEMA_CURRENT "\"; run `ns update`.\n",
                manifest.len, manifest.data);
    }
    if (name.data == ns_null || name.len == 0) {
        ns_exit(1, tag, "%.*s must declare a non-empty project name.\n", manifest.len, manifest.data);
    }

    if (ns_build_target_is_wasm(project_target)) {
        if (only_if_existing) return false;
        if (!ns_build_type_is_app(module_type))
            ns_exit(1, tag, "target = \"wasm\" currently supports type = \"app\" only.\n");
        ns_exec_build_target(root, ns_str_null, NS_BUILD_AUTO, false, selection.target_name);
        return true;
    }

#if !defined(NS_DARWIN) && !defined(_WIN32) && !defined(NS_WIN)
    if (only_if_existing) {
        ns_info("update", "skipping IDE dependency refresh on this platform.\n");
        return false;
    }
#endif

    // A `cli` target has an entry and an executable artifact like an app, but
    // no host app bundle, so it generates the host build/test targets instead
    // of the platform application targets.
    ns_bool cli_project = ns_build_type_is_cli(module_type);
    ns_project_kind kind;
    if (ns_build_type_is_app(module_type) || cli_project) kind = NS_PROJECT_APP;
    else if (ns_build_type_is_library(module_type)) kind = NS_PROJECT_LIBRARY;
    else {
        ns_exit(1, tag, "%.*s has unsupported type `%.*s`; expected app, cli or library.\n",
                manifest.len, manifest.data, module_type.len, module_type.data);
    }
    if (version.data == ns_null || version.len == 0) version = ns_str_cstr("0.1.0");

    ns_str source_value = ns_build_manifest_value(root, "source");
    ns_str source_dir = (source_value.data != ns_null && !ns_str_equals(source_value, ns_str_cstr(".")))
                            ? ns_path_join(root, source_value)
                            : ns_str_concat(root, ns_str_cstr(""));
    ns_str *external_modules = ns_null;
    ns_str linked = ns_str_null;
    if (kind == NS_PROJECT_APP) {
        ns_build_input in = ns_build_input_resolve(root, selection.target_name);
        linked = ns_project_link_all(root, in.source, in.filename, false, ns_null, &external_modules);
    }

    // `exec` compiles the program into the generated Apple app and `emu`
    // builds its ns_cpu image into it. A CLI, or an
    // app that imports a module the portable runtime cannot embed, still
    // delegates to the host `ns build` / `ns test` utility targets.
    ns_bool host_build = cli_project;
    if (kind == NS_PROJECT_APP) {
        for (i32 i = 0, l = ns_array_length(external_modules); i < l; i++) {
            if (!ns_project_module_embeddable(external_modules[i])) host_build = true;
        }
    }
    ns_bool link_native = kind == NS_PROJECT_APP && !cli_project && !host_build && selection.mode == NS_RUN_EXEC;
    ns_bool link_emu = kind == NS_PROJECT_APP && !cli_project && !host_build && selection.mode == NS_RUN_EMU;

    ns_str executable = ns_project_current_executable();
    if (executable.data == ns_null) ns_exit(1, tag, "failed to locate the ns executable.\n");
    ns_str runtime_root = kind == NS_PROJECT_APP && !host_build ? ns_project_runtime_root(executable) : ns_str_null;
#if defined(NS_DARWIN)
    if (kind == NS_PROJECT_APP && !host_build && runtime_root.data == ns_null) {
        ns_exit(1, tag, "language runtime SDK not found; run `ns upgrade` or set NS_RUNTIME_ROOT.\n");
    }
#endif

    ns_str safe_name = ns_project_safe_name(name);

    i32 dep_changed = 0;
    ns_project_spec spec = {
        .kind = kind,
        .host_build = host_build,
        .link_native = link_native,
        .link_emu = link_emu,
        .root = root,
        .manifest = manifest,
        .source_dir = source_dir,
        .name = name,
        .safe_name = safe_name,
        .display_name = ns_build_manifest_value(root, "display_name"),
        .version = version,
        .icon = icon,
        .macos_icon = selection.macos_icon,
        .linked_source = linked,
        .ns_executable = executable,
        .runtime_root = runtime_root,
        // The IDE's app carries the same packaged paths `ns build` puts in a
        // bundle, so a program run from Xcode reads its own files the way it
        // does from the project directory.
        .assets = ns_project_asset_paths(root),
        // A manifest that declares no `orientation` keeps every mobile
        // orientation; any declared set disables the ones it leaves out.
        .orientations = selection.orientations,
        .macos_agent = selection.macos_agent,
        .changed_files = &dep_changed,
    };

    ns_bool generated = false;
#if defined(NS_DARWIN)
    generated = ns_project_generate_xcode(&spec);
#elif defined(_WIN32) || defined(NS_WIN)
    generated = ns_project_generate_visual_studio(&spec);
#else
    ns_exit(1, tag, "IDE project generation is supported on Darwin and Windows hosts only.\n");
#endif
    ns_project_asset_paths_free(spec.assets);
    if (!generated) {
        ns_exit(1, tag, "%s\n", only_if_existing ? "failed to refresh generated ns dependencies." : "failed to generate IDE project.");
    }

    if (out_changed) *out_changed = dep_changed;
    if (out_managed_dir) {
        ns_str bin = ns_path_join(root, ns_str_cstr(NS_PROJECT_OUTPUT_DIR));
        *out_managed_dir = ns_path_join(bin, ns_str_concat(spec.safe_name, ns_str_cstr(".nsproject")));
        ns_str_free(bin);
    }

    if (!only_if_existing) {
#if defined(NS_DARWIN)
        ns_info("project", "Xcode project %.*s/.bin/%.*s.xcodeproj\n",
                root.len, root.data, spec.safe_name.len, spec.safe_name.data);
#else
        ns_info("project", "Visual Studio solution %.*s/.bin/%.*s.sln\n",
                root.len, root.data, spec.safe_name.len, spec.safe_name.data);
#endif
    }
    return true;
}

void ns_exec_project(ns_str path) {
    ns_str start = path;
    if (start.len == 0) start = ns_getcwd();
    ns_str root = ns_project_root(start);
    root = ns_project_absolute_path(root);
    ns_project_generate_for_root(root, false, ns_null, ns_null);
}

// ---------------------------------------------------------------------------
// `ns init [path]` / `ns create <name>` project scaffolding
// ---------------------------------------------------------------------------
// Both commands write the same skeleton (ns.mod, src/main.ns, README.md,
// AGENTS.md, .gitignore). `init` targets an existing directory (default: cwd)
// and keeps any file already present; `create` requires a fresh directory so
// it never collides with user content.

// Script files live in their own directory, so the project root keeps only the
// manifest and support files. The manifest `source` field points at it and
// `entry` stays relative to it.
#define NS_SCAFFOLD_SOURCE_DIR "src"

// Last path component, trailing separators ignored. Unlike ns_path_filename
// this keeps dots, so a directory like `my.app` yields its full name.
static ns_str ns_path_last_component(ns_str path) {
    i32 end = path.len;
    while (end > 0 && path.data[end - 1] == NS_PATH_SEPARATOR) end--;
    i32 start = end;
    while (start > 0 && path.data[start - 1] != NS_PATH_SEPARATOR) start--;
    return ns_str_slice(path, start, end);
}

// Scaffold names are embedded in TOML strings and generated source, so keep
// them to characters that need no escaping in either.
static ns_bool ns_scaffold_name_valid(ns_str name) {
    if (name.len == 0) return false;
    for (i32 i = 0; i < name.len; i++) {
        i8 c = name.data[i];
        if (!(ns_is_ident_char(c) || c == '-' || c == '.')) return false;
    }
    return true;
}

static ns_str ns_scaffold_manifest_text(ns_str name) {
    ns_str s = ns_str_null;
    ns_str_append_cstr(&s, "schema = \"" NS_MANIFEST_SCHEMA_CURRENT "\"\n");
    ns_str_append_cstr(&s, "name = \"");
    ns_str_append(&s, name);
    ns_str_append_cstr(&s, "\"\n");
    ns_str_append_cstr(&s, "version = \"0.1.0\"\n");
    ns_str_append_cstr(&s, "type = \"app\"\n");
    ns_str_append_cstr(&s, "description = \"A Nanoscript project.\"\n");
    ns_str_append_cstr(&s, "source = \"" NS_SCAFFOLD_SOURCE_DIR "\"\n");
    ns_str_append_cstr(&s, "entry = \"main.ns\"\n");
    return s;
}

static ns_str ns_scaffold_main_text(ns_str name) {
    ns_str s = ns_str_null;
    ns_str_append_cstr(&s, "use std\n");
    ns_str_append_cstr(&s, "\n");
    ns_str_append_cstr(&s, "fn main() {\n");
    ns_str_append_cstr(&s, "    print(\"hello, ");
    ns_str_append(&s, name);
    ns_str_append_cstr(&s, "!\\n\")\n");
    ns_str_append_cstr(&s, "}\n");
    return s;
}

static ns_str ns_scaffold_readme_text(ns_str name) {
    ns_str s = ns_str_null;
    ns_str_append_cstr(&s, "# ");
    ns_str_append(&s, name);
    ns_str_append_cstr(&s, "\n");
    ns_str_append_cstr(&s, "\n");
    ns_str_append_cstr(&s, "A Nanoscript project.\n");
    ns_str_append_cstr(&s, "\n");
    ns_str_append_cstr(&s, "## Run\n");
    ns_str_append_cstr(&s, "\n");
    ns_str_append_cstr(&s, "```bash\n");
    ns_str_append_cstr(&s, "ns run\n");
    ns_str_append_cstr(&s, "```\n");
    ns_str_append_cstr(&s, "\n");
    ns_str_append_cstr(&s, "## Build\n");
    ns_str_append_cstr(&s, "\n");
    ns_str_append_cstr(&s, "```bash\n");
    ns_str_append_cstr(&s, "ns build\n");
    ns_str_append_cstr(&s, "```\n");
    return s;
}

static const char *ns_scaffold_gitignore_rules[] = {NS_PROJECT_OUTPUT_DIR "/", ".DS_Store", "*.log", "ns.profile"};

static ns_str ns_scaffold_gitignore_text(void) {
    ns_str s = ns_str_null;
    for (i32 i = 0; i < (i32)(sizeof(ns_scaffold_gitignore_rules) / sizeof(ns_scaffold_gitignore_rules[0])); i++) {
        ns_str_append_cstr(&s, ns_scaffold_gitignore_rules[i]);
        ns_str_append_cstr(&s, "\n");
    }
    return s;
}

static ns_str ns_scaffold_agents_text(void) {
    ns_str s = ns_str_null;
    ns_str_append_cstr(&s, ns_scaffold_agents_markdown);
    return s;
}

// Write one scaffold file unless it already exists; existing files are kept
// so `ns init` can fill in the gaps of a partially set up directory. `dir` is
// a project-relative directory, or ns_null for the project root; it is created
// on demand so a scaffold may nest files.
static void ns_scaffold_write(ns_str root, const char *dir, const char *filename, ns_str text, const char *tag) {
    ns_str parent = dir == ns_null ? ns_str_concat(root, ns_str_cstr("")) : ns_path_join(root, ns_str_cstr((char*)dir));
    if (!ns_is_dir(parent)) {
        ns_mkdir_p(parent);
        if (!ns_is_dir(parent)) ns_exit(1, tag, "failed to create directory %.*s.\n", parent.len, parent.data);
    }

    ns_str path = ns_path_join(parent, ns_str_cstr((char*)filename));
    if (ns_file_exists(path)) {
        ns_warn(tag, "skip existing %.*s.\n", path.len, path.data);
    } else {
        ns_write_text_file(path, text);
        ns_info(tag, "wrote %.*s\n", path.len, path.data);
    }
    ns_str_free(path);
    ns_str_free(parent);
    ns_str_free(text);
}

static void ns_scaffold_project(ns_str root, ns_str name, const char *tag) {
    if (!ns_scaffold_name_valid(name)) {
        ns_exit(1, tag, "invalid project name `%.*s`; use letters, digits, `_`, `-` or `.`.\n", name.len, name.data);
    }
    ns_scaffold_write(root, ns_null, "ns.mod", ns_scaffold_manifest_text(name), tag);
    ns_scaffold_write(root, NS_SCAFFOLD_SOURCE_DIR, "main.ns", ns_scaffold_main_text(name), tag);
    ns_scaffold_write(root, ns_null, "README.md", ns_scaffold_readme_text(name), tag);
    ns_scaffold_write(root, ns_null, "AGENTS.md", ns_scaffold_agents_text(), tag);
    ns_scaffold_write(root, ns_null, ".gitignore", ns_scaffold_gitignore_text(), tag);
}

void ns_exec_init(ns_str path) {
    ns_str root = path.len == 0 ? ns_getcwd() : ns_str_concat(path, ns_str_cstr(""));
    if (!ns_is_dir(root)) {
        ns_mkdir_p(root);
        if (!ns_is_dir(root)) ns_exit(1, "init", "failed to create directory %.*s.\n", root.len, root.data);
    }

    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    if (ns_file_exists(manifest)) {
        ns_exit(1, "init", "%.*s already exists; already an ns project.\n", manifest.len, manifest.data);
    }
    ns_str_free(manifest);

    // resolve to an absolute path so `.` still yields a meaningful name
    ns_str name = ns_path_last_component(ns_project_absolute_path(root));
    ns_scaffold_project(root, name, "init");
    ns_info("init", "project %.*s ready; run it with `ns run`.\n", name.len, name.data);
}

void ns_exec_create(ns_str path) {
    if (path.len == 0) ns_exit(1, "create", "no project name; usage: ns create <name>.\n");
    if (ns_is_dir(path) || ns_file_exists(path)) {
        ns_exit(1, "create", "%.*s already exists; use `ns init %.*s` to scaffold in place.\n",
                path.len, path.data, path.len, path.data);
    }

    ns_str name = ns_path_last_component(path);
    if (!ns_scaffold_name_valid(name)) {
        ns_exit(1, "create", "invalid project name `%.*s`; use letters, digits, `_`, `-` or `.`.\n", name.len, name.data);
    }

    ns_mkdir_p(path);
    if (!ns_is_dir(path)) ns_exit(1, "create", "failed to create directory %.*s.\n", path.len, path.data);

    ns_scaffold_project(path, name, "create");
    ns_info("create", "project %.*s created; `cd %.*s` then `ns run`.\n", name.len, name.data, path.len, path.data);
}

// ---------------------------------------------------------------------------
// `ns update [path]` project metadata migration
// ---------------------------------------------------------------------------
// Application source and README content are never rewritten. The command owns
// the manifest schema marker, the canonical agent guide, and additive ignore
// rules. Original changed files are retained below .bin/ns-update-backup.

static ns_bool ns_update_line_equals(ns_str text, const char *wanted) {
    i32 wanted_len = (i32)strlen(wanted);
    for (i32 i = 0; i < text.len;) {
        i32 start = i;
        while (i < text.len && text.data[i] != '\n') i++;
        i32 end = i;
        if (end > start && text.data[end - 1] == '\r') end--;
        if (end - start == wanted_len && strncmp(text.data + start, wanted, wanted_len) == 0) return true;
        if (i < text.len) i++;
    }
    return false;
}

static void ns_update_write_text(ns_str path, ns_str text) {
    FILE *file = fopen(path.data, "wb");
    if (!file) ns_exit(1, "update", "failed to write %.*s.\n", path.len, path.data);
    if (text.len > 0 && fwrite(text.data, 1, text.len, file) != (size_t)text.len) {
        fclose(file);
        ns_exit(1, "update", "failed to write %.*s.\n", path.len, path.data);
    }
    fclose(file);
}

static void ns_update_backup(ns_str root, const char *filename, ns_str text) {
    ns_str bin = ns_path_join(root, ns_str_cstr(NS_PROJECT_OUTPUT_DIR));
    ns_str backup_dir = ns_path_join(bin, ns_str_cstr("ns-update-backup"));
    ns_mkdir_p(backup_dir);
    ns_str backup = ns_path_join(backup_dir, ns_str_cstr((char*)filename));
    i32 revision = 0;
    while (ns_file_exists(backup)) {
        ns_str previous = ns_os_read_file(backup);
        ns_bool already_saved = previous.data != ns_null && ns_str_equals(previous, text);
        ns_str_free(previous);
        if (already_saved) {
            ns_str_free(backup);
            ns_str_free(backup_dir);
            ns_str_free(bin);
            return;
        }
        ns_str_free(backup);
        revision++;
        char backup_name[4096];
        snprintf(backup_name, sizeof(backup_name), "%s.%d", filename, revision);
        backup = ns_path_join(backup_dir, ns_str_cstr(backup_name));
    }
    ns_update_write_text(backup, text);
    ns_info("update", "backed up %s to %.*s\n", filename, backup.len, backup.data);
    ns_str_free(backup);
    ns_str_free(backup_dir);
    ns_str_free(bin);
}

// Return the byte span inside the quoted value assigned to a top-level key.
static ns_bool ns_update_manifest_value_span(ns_str src, const char *key, i32 *start, i32 *end) {
    i32 key_len = (i32)strlen(key);
    for (i32 i = 0; i < src.len;) {
        i32 line_start = i;
        while (i < src.len && src.data[i] != '\n') i++;
        i32 line_end = i;
        if (i < src.len) i++;

        i32 p = line_start;
        while (p < line_end && (src.data[p] == ' ' || src.data[p] == '\t' || src.data[p] == '\r')) p++;
        if (line_end - p < key_len || strncmp(src.data + p, key, key_len) != 0) continue;
        p += key_len;
        while (p < line_end && (src.data[p] == ' ' || src.data[p] == '\t')) p++;
        if (p >= line_end || src.data[p++] != '=') continue;
        while (p < line_end && src.data[p] != '"') p++;
        if (p >= line_end) continue;
        *start = ++p;
        while (p < line_end && src.data[p] != '"') p++;
        if (p >= line_end) continue;
        *end = p;
        return true;
    }
    return false;
}

static ns_bool ns_update_manifest_has_assignment(ns_str src, const char *key) {
    i32 key_len = (i32)strlen(key);
    for (i32 i = 0; i < src.len;) {
        i32 line_start = i;
        while (i < src.len && src.data[i] != '\n') i++;
        i32 line_end = i;
        if (i < src.len) i++;

        i32 p = line_start;
        while (p < line_end && (src.data[p] == ' ' || src.data[p] == '\t' || src.data[p] == '\r')) p++;
        if (line_end - p < key_len || strncmp(src.data + p, key, key_len) != 0) continue;
        p += key_len;
        while (p < line_end && (src.data[p] == ' ' || src.data[p] == '\t')) p++;
        if (p < line_end && src.data[p] == '=') return true;
    }
    return false;
}

// Whether a line assigns `key`, and where its value starts.
static ns_bool ns_update_line_key(ns_str line, const char *key) {
    return ns_manifest_line_assign(line, key) >= 0;
}

// ns.mod/v2 names a table's run mode with `target` (eval | exec | emu | wasm)
// and a native build's machine with `target_os` / `target_arch`. Rewrite the
// v1 spellings - `link = true|false`, `platform = "<triple>"`, a triple or
// "wasm" in `target` - of the top level and of every [[targets]] table in
// place, leaving every other line as it is.
static ns_str ns_update_manifest_modes(ns_str src, ns_bool *changed) {
    typedef struct { i32 start, end; } ns_span;
    ns_span *lines = ns_null;
    for (i32 i = 0; i < src.len;) {
        i32 start = i;
        while (i < src.len && src.data[i] != '\n') i++;
        ns_array_push(lines, ((ns_span){start, i}));
        if (i < src.len) i++;
    }
    i32 nlines = (i32)ns_array_length(lines);
    ns_bool *drop = calloc((szt)nlines + 1, sizeof(ns_bool));
    ns_str *replace = calloc((szt)nlines + 1, sizeof(ns_str));

    i32 section_start = 0;
    ns_bool section_modes = true; // the top level and [[targets]] tables carry modes
    for (i32 li = 0; li <= nlines; ++li) {
        ns_bool header = false;
        if (li < nlines) {
            ns_str line = ns_str_range(src.data + lines[li].start, lines[li].end - lines[li].start);
            i32 t = 0;
            while (t < line.len && (line.data[t] == ' ' || line.data[t] == '\t')) t++;
            header = t < line.len && line.data[t] == '[';
        }
        if (li < nlines && !header) continue;

        // Close the section [section_start, li).
        if (section_modes) {
            i32 first = -1, os_line = -1, arch_line = -1;
            ns_str raw_target = ns_str_null, raw_platform = ns_str_null;
            ns_bool has_link = false, link = false;
            for (i32 k = section_start; k < li; ++k) {
                ns_str line = ns_str_range(src.data + lines[k].start, lines[k].end - lines[k].start);
                ns_str v;
                if ((v = ns_manifest_line_str(line, "target")).data != ns_null) {
                    raw_target = v;
                    if (first < 0) first = k;
                    drop[k] = true;
                } else if ((v = ns_manifest_line_str(line, "platform")).data != ns_null) {
                    raw_platform = v;
                    if (first < 0) first = k;
                    drop[k] = true;
                } else if (ns_manifest_line_bool(line, "link", &link)) {
                    has_link = true;
                    if (first < 0) first = k;
                    drop[k] = true;
                } else if (ns_update_line_key(line, "target_os")) {
                    os_line = k;
                } else if (ns_update_line_key(line, "target_arch")) {
                    arch_line = k;
                }
            }
            ns_run_mode mode = NS_RUN_EVAL;
            ns_asm_target triple = {0};
            ns_bool have_triple = false, rewrite = false;
            ns_str raw = raw_target.len > 0 ? raw_target : raw_platform;
            if (raw.len > 0 && ns_run_mode_parse(raw, &mode)) {
                rewrite = raw_platform.len > 0 || has_link; // already v2 unless mixed with v1 keys
            } else if (raw.len > 0 && ns_build_parse_triple(raw, &triple)) {
                // A machine with `link = false` was run interpreted and built
                // for that machine: eval plus target_os / target_arch.
                mode = has_link && !link ? NS_RUN_EVAL : NS_RUN_EXEC;
                have_triple = true;
                rewrite = true;
            } else if (raw.len == 0 && has_link) {
                mode = link ? NS_RUN_EXEC : NS_RUN_EVAL;
                rewrite = true;
            }
            if (!rewrite) {
                for (i32 k = section_start; k < li; ++k) drop[k] = false;
            } else {
                ns_str line = ns_str_range(src.data + lines[first].start, lines[first].end - lines[first].start);
                i32 indent = 0;
                while (indent < line.len && (line.data[indent] == ' ' || line.data[indent] == '\t')) indent++;
                ns_str out = ns_str_null;
                ns_str_append_len(&out, line.data, indent);
                ns_str_append_cstr(&out, "target = \"");
                ns_str_append_cstr(&out, ns_run_mode_name(mode));
                ns_str_append_cstr(&out, "\"");
                if (have_triple && os_line < 0) {
                    ns_str_append_cstr(&out, "\n");
                    ns_str_append_len(&out, line.data, indent);
                    ns_str_append_cstr(&out, "target_os = \"");
                    ns_str_append(&out, ns_os_str(triple.os));
                    ns_str_append_cstr(&out, "\"");
                }
                if (have_triple && arch_line < 0) {
                    ns_str_append_cstr(&out, "\n");
                    ns_str_append_len(&out, line.data, indent);
                    ns_str_append_cstr(&out, "target_arch = \"");
                    ns_str_append(&out, ns_arch_str(triple.arch));
                    ns_str_append_cstr(&out, "\"");
                }
                replace[first] = out;
                drop[first] = false;
                *changed = true;
            }
            ns_str_free(raw_target);
            ns_str_free(raw_platform);
        }
        if (li < nlines) {
            ns_str line = ns_str_range(src.data + lines[li].start, lines[li].end - lines[li].start);
            section_modes = ns_manifest_table_is(line, "targets") || ns_manifest_table_is(line, "target");
            section_start = li + 1;
        }
    }

    ns_str out = ns_str_null;
    for (i32 li = 0; li < nlines; ++li) {
        ns_bool last = li == nlines - 1 && lines[li].end == src.len;
        if (drop[li]) continue;
        if (replace[li].data != ns_null) ns_str_append(&out, replace[li]);
        else ns_str_append_len(&out, src.data + lines[li].start, lines[li].end - lines[li].start);
        if (!last) ns_str_append_cstr(&out, "\n");
    }
    for (i32 li = 0; li < nlines; ++li) ns_str_free(replace[li]);
    free(replace);
    free(drop);
    ns_array_free(lines);
    return out;
}

static ns_str ns_update_manifest_schema(ns_str src, ns_bool *changed);

static ns_str ns_update_manifest_text(ns_str src, ns_bool *changed) {
    ns_bool modes_changed = false;
    ns_str modes = ns_update_manifest_modes(src, &modes_changed);
    if (modes_changed) src = modes;
    ns_str migrated = ns_update_manifest_schema(src, changed);
    if (modes_changed) {
        *changed = true;
        if (migrated.data == ns_null) return modes;
    }
    return migrated;
}

static ns_str ns_update_manifest_schema(ns_str src, ns_bool *changed) {
    ns_str schema = ns_manifest_value(src, "schema");
    *changed = false;
    if (schema.data == ns_null) {
        if (ns_update_manifest_has_assignment(src, "schema")) {
            ns_exit(1, "update", "cannot parse schema; use schema = \"" NS_MANIFEST_SCHEMA_CURRENT "\".\n");
        }
        ns_str out = ns_str_null;
        ns_str_append_cstr(&out, "schema = \"" NS_MANIFEST_SCHEMA_CURRENT "\"\n");
        ns_str_append(&out, src);
        *changed = true;
        return out;
    }
    if (ns_str_equals(schema, ns_str_cstr(NS_MANIFEST_SCHEMA_CURRENT))) {
        ns_str_free(schema);
        return ns_str_null;
    }
    if (!ns_str_equals(schema, ns_str_cstr(NS_MANIFEST_SCHEMA_LEGACY)) &&
        !ns_str_equals(schema, ns_str_cstr(NS_MANIFEST_SCHEMA_V1))) {
        ns_exit(1, "update", "unsupported manifest schema `%.*s`; this ns supports " NS_MANIFEST_SCHEMA_CURRENT ".\n",
                schema.len, schema.data);
    }

    i32 start = 0;
    i32 end = 0;
    if (!ns_update_manifest_value_span(src, "schema", &start, &end)) {
        ns_exit(1, "update", "cannot parse the schema assignment in ns.mod.\n");
    }
    ns_str out = ns_str_null;
    ns_str_append_len(&out, src.data, start);
    ns_str_append_cstr(&out, NS_MANIFEST_SCHEMA_CURRENT);
    ns_str_append_len(&out, src.data + end, src.len - end);
    ns_str_free(schema);
    *changed = true;
    return out;
}

static ns_str ns_update_gitignore_text(ns_str current, ns_bool *changed) {
    ns_str out = ns_str_null;
    if (current.data != ns_null) ns_str_append(&out, current);
    *changed = false;
    for (i32 i = 0; i < (i32)(sizeof(ns_scaffold_gitignore_rules) / sizeof(ns_scaffold_gitignore_rules[0])); i++) {
        const char *rule = ns_scaffold_gitignore_rules[i];
        ns_bool present = current.data != ns_null && ns_update_line_equals(current, rule);
        if (!present && strcmp(rule, NS_PROJECT_OUTPUT_DIR "/") == 0 && current.data != ns_null) {
            present = ns_update_line_equals(current, NS_PROJECT_OUTPUT_DIR);
        }
        if (present) continue;
        if (out.len > 0 && out.data[out.len - 1] != '\n') ns_str_append_cstr(&out, "\n");
        ns_str_append_cstr(&out, rule);
        ns_str_append_cstr(&out, "\n");
        *changed = true;
    }
    return out;
}

static void ns_update_replace(ns_str root, const char *filename, ns_str current, ns_str replacement) {
    ns_str path = ns_path_join(root, ns_str_cstr((char*)filename));
    if (current.data != ns_null) ns_update_backup(root, filename, current);
    ns_update_write_text(path, replacement);
    ns_info("update", "%s %.*s\n", current.data == ns_null ? "created" : "updated", path.len, path.data);
    ns_str_free(path);
}

void ns_exec_update(ns_str path) {
    ns_str start = path.len == 0 ? ns_getcwd() : path;
    ns_str found_root = ns_str_null;
    if (!ns_find_project_root(start, &found_root)) {
        ns_exit(1, "update", "no ns.mod found at or above %.*s.\n", start.len, start.data);
    }
    ns_str root = ns_project_absolute_path(found_root);
    ns_str_free(found_root);
    ns_str manifest_path = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_str manifest = ns_os_read_file(manifest_path);
    if (manifest.data == ns_null) ns_exit(1, "update", "cannot read %.*s.\n", manifest_path.len, manifest_path.data);

    i32 changed_count = 0;
    ns_bool changed = false;
    ns_str migrated = ns_update_manifest_text(manifest, &changed);
    if (changed) {
        ns_update_replace(root, "ns.mod", manifest, migrated);
        changed_count++;
    }

    ns_str agents_path = ns_path_join(root, ns_str_cstr("AGENTS.md"));
    ns_str agents = ns_os_read_file(agents_path);
    ns_str canonical_agents = ns_scaffold_agents_text();
    if (agents.data == ns_null || !ns_str_equals(agents, canonical_agents)) {
        ns_update_replace(root, "AGENTS.md", agents, canonical_agents);
        changed_count++;
    }

    ns_str ignore_path = ns_path_join(root, ns_str_cstr(".gitignore"));
    ns_str ignore = ns_os_read_file(ignore_path);
    ns_str merged_ignore = ns_update_gitignore_text(ignore, &changed);
    if (changed) {
        ns_update_replace(root, ".gitignore", ignore, merged_ignore);
        changed_count++;
    }

    i32 dep_changed = 0;
    ns_str managed_dir = ns_str_null;
    if (ns_project_generate_for_root(root, true, &dep_changed, &managed_dir) && dep_changed > 0) {
        ns_info("update", "refreshed %d ns dependency file%s in %.*s\n",
                dep_changed, dep_changed == 1 ? "" : "s", managed_dir.len, managed_dir.data);
        changed_count++;
    }
    ns_str_free(managed_dir);

    if (changed_count == 0) {
        ns_info("update", "%.*s is already up to date (" NS_MANIFEST_SCHEMA_CURRENT ").\n", root.len, root.data);
    } else {
        ns_info("update", "updated %.*s (" NS_MANIFEST_SCHEMA_CURRENT "); changed %d item%s.\n",
                root.len, root.data, changed_count, changed_count == 1 ? "" : "s");
    }

    ns_str_free(merged_ignore);
    ns_str_free(ignore);
    ns_str_free(ignore_path);
    ns_str_free(canonical_agents);
    ns_str_free(agents);
    ns_str_free(agents_path);
    ns_str_free(migrated);
    ns_str_free(manifest);
    ns_str_free(manifest_path);
    ns_str_free(root);
}

static const char *ns_upgrade_platform(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return "darwin-arm64";
#elif defined(__APPLE__) && defined(__x86_64__)
    int translated = 0;
    size_t size = sizeof(translated);
    if (sysctlbyname("sysctl.proc_translated", &translated, &size, NULL, 0) == 0 && translated == 1) {
        return "darwin-arm64";
    }
    return ns_null;
#elif defined(__linux__) && defined(__x86_64__)
    return "linux-x86_64";
#elif defined(_WIN32)
    return "windows-x86_64";
#else
    return ns_null;
#endif
}

static ns_str ns_upgrade_resolve_root(void) {
    const char *override = getenv("NS_UPGRADE_ROOT");
    if (override && override[0]) {
        return ns_project_absolute_path(ns_str_cstr((char *)override));
    }
    ns_str exe = ns_project_current_executable();
    if (exe.data != ns_null && exe.len > 0) {
        ns_str bin = ns_path_dirname_safe(exe);
        ns_str root = ns_path_parent(bin);
        ns_str std_ref = ns_path_join(root, ns_str_cstr("ref/std.ns"));
        ns_bool installed = ns_file_exists(std_ref);
        ns_str_free(std_ref);
        ns_str_free(bin);
        ns_str_free(exe);
        if (installed) return root;
        ns_str_free(root);
    }
    const char *ns_home = getenv("NS_HOME");
    if (ns_home && ns_home[0]) {
        ns_str abs_home = ns_project_absolute_path(ns_str_cstr((char *)ns_home));
        ns_str root = ns_path_join(abs_home, ns_str_cstr(".ns"));
        ns_str_free(abs_home);
        return root;
    }
#if defined(_WIN32)
    const char *home = getenv("USERPROFILE");
    if (!home || !home[0]) home = getenv("HOME");
    if (home && home[0]) {
        return ns_path_join(ns_str_cstr((char *)home), ns_str_cstr(".ns"));
    }
#else
    ns_str home = ns_path_home();
    if (home.data != ns_null && home.len > 0) {
        return ns_path_join(home, ns_str_cstr(".ns"));
    }
#endif
    ns_exit(1, "upgrade", "cannot determine install directory; set NS_UPGRADE_ROOT or HOME.\n");
    return ns_str_null;
}

static ns_bool ns_upgrade_valid_version(const char *v) {
    if (!v || !v[0] || v[0] == '.') return false;
    if (strstr(v, "..") != ns_null) return false;
    size_t len = strlen(v);
    if (len > 128) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)v[i];
        ns_bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '+' || c == '-';
        if (!ok) return false;
    }
    return true;
}

static void ns_upgrade_trim_copy(const char *src, i32 len, char *out, size_t cap) {
    if (!src || len <= 0 || cap == 0) {
        if (cap > 0) out[0] = '\0';
        return;
    }
    i32 start = 0;
    while (start < len && (src[start] == ' ' || src[start] == '\t' || src[start] == '\r' || src[start] == '\n')) start++;
    i32 end = len;
    while (end > start && (src[end - 1] == ' ' || src[end - 1] == '\t' || src[end - 1] == '\r' || src[end - 1] == '\n')) end--;
    size_t n = (size_t)(end - start);
    if (n >= cap) n = cap - 1;
    if (n > 0) memcpy(out, src + start, n);
    out[n] = '\0';
}

static ns_bool ns_upgrade_read_version_file(ns_str root, char *out, size_t cap) {
    out[0] = '\0';
    ns_str path = ns_path_join(root, ns_str_cstr("VERSION"));
    ns_str text = ns_os_read_file(path);
    ns_str_free(path);
    if (text.data == ns_null || text.len <= 0) {
        ns_str_free(text);
        return false;
    }
    ns_upgrade_trim_copy(text.data, text.len, out, cap);
    ns_str_free(text);
    return out[0] != '\0';
}

static ns_bool ns_upgrade_running_under_root(ns_str root) {
    ns_str exe = ns_project_current_executable();
    if (exe.data == ns_null || exe.len == 0) return false;
    ns_str bin = ns_path_dirname_safe(exe);
    ns_str exe_root = ns_path_parent(bin);
    ns_bool same = ns_str_equals(exe_root, root);
    ns_str_free(exe_root);
    ns_str_free(bin);
    ns_str_free(exe);
    return same;
}

static ns_bool ns_upgrade_verify_sha256(const char *archive_path, const char *sha_path) {
    ns_str sha_text = ns_os_read_file(ns_str_cstr((char *)sha_path));
    if (sha_text.data == ns_null || sha_text.len <= 0) {
        ns_str_free(sha_text);
        return false;
    }
    char expected[128];
    size_t ei = 0;
    for (i32 i = 0; i < sha_text.len; i++) {
        char c = sha_text.data[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (ei > 0) break;
            continue;
        }
        if (ei + 1 >= sizeof(expected)) break;
        expected[ei++] = c;
    }
    expected[ei] = '\0';
    ns_str_free(sha_text);
    if (ei != 32 * 2) return false;

    FILE *f = fopen(archive_path, "rb");
    if (!f) return false;
    ns_sha256_core_ctx ctx;
    ns_sha256_core_init(&ctx);
    u8 buf[65536];
    szt n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        ns_sha256_core_update(&ctx, buf, n);
    }
    ns_bool io_err = ferror(f) != 0;
    fclose(f);
    if (io_err) return false;

    u8 digest[32];
    char actual[32 * 2 + 1];
    ns_sha256_core_final(&ctx, digest);
    ns_sha256_core_hex(digest, actual);

    for (size_t i = 0; i < 32 * 2; i++) {
        char a = expected[i];
        char b = actual[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

static ns_bool ns_upgrade_interactive(void) {
    const char *term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) return false;
#if defined(_WIN32)
    DWORD mode;
    return GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) != 0;
#else
    return isatty(STDERR_FILENO);
#endif
}

// fputs leaves UTF-8 for the console code page to decode, and a Chinese
// Windows console is GBK, so ━ and ─ split into the wrong characters.
// WriteConsoleW sends UTF-16. ASCII color sequences still work with VT on.
static void ns_upgrade_write(const char *text) {
#if defined(_WIN32)
    HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(handle, &mode)) {
        (void)mode;
        fflush(stderr);
        wchar_t wide[48];
        int count = MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, (int)(sizeof(wide) / sizeof(wide[0])));
        DWORD written = 0;
        if (count > 1 &&
            WriteConsoleW(handle, wide, (DWORD)(count - 1), &written, NULL) &&
            written == (DWORD)(count - 1)) {
            return;
        }
    }
#endif
    fputs(text, stderr);
}

static void ns_upgrade_bar(i32 filled) {
    ns_bool color = getenv("NO_COLOR") == NULL;
#if defined(_WIN32)
    DWORD mode;
    color = color && GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) && (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#endif
    ns_upgrade_write(color ? "  \033[1;36m" : "  [");
    for (i32 i = 0; i < 12; i++) {
        if (color && i == filled) ns_upgrade_write("\033[0;2;37m");
        ns_upgrade_write(color ? (i < filled ? "━" : "─") : (i < filled ? "=" : "-"));
    }
    ns_upgrade_write(color ? "\033[0m" : "]");
}

static void ns_upgrade_step(i32 step, const char *label) {
    if (!ns_upgrade_interactive()) {
        ns_info("upgrade", "%s\n", label);
        return;
    }
    fflush(stdout);
    ns_upgrade_bar(step * 2);
    fprintf(stderr, "  %d/6  %s\n", step, label);
    fflush(stderr);
}

typedef struct {
    const char *dest;
    const char *headers;
    i64 bytes;
    double last, speed;
} ns_upgrade_meter;

static double ns_upgrade_seconds(void) {
#if defined(_WIN32)
    return GetTickCount64() / 1000.0;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec * 1e-9;
#endif
}

// curl appends a response for each redirect and retry. Only use the last
// successful response's length, never the size of a redirect or error page.
static i64 ns_upgrade_length(const char *headers) {
    FILE *file = headers ? fopen(headers, "rb") : NULL;
    if (!file) return 0;
    char line[1024];
    i64 length = 0;
    ns_bool ok = false;
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, "HTTP/", 5) == 0) {
            char *status = strchr(line, ' ');
            ok = status && atoi(status) == 200;
            length = 0;
        } else if (ok) {
            if (line[0] == '\r' || line[0] == '\n') ok = false;
            const char *key = "content-length:";
            size_t i = 0;
            while (key[i] && tolower((unsigned char)line[i]) == key[i]) i++;
            if (!key[i]) length = strtoll(line + i, NULL, 10);
        }
    }
    fclose(file);
    return length;
}

static void ns_upgrade_size(char *buf, size_t cap, double bytes) {
    const char *units[] = {"B", "KiB", "MiB", "GiB"};
    i32 unit = 0;
    while (bytes >= 1024 && unit < 3) {
        bytes /= 1024;
        unit++;
    }
    snprintf(buf, cap, "%.1f %s", bytes, units[unit]);
}

// Sample the archive while the existing downloader handles TLS and retries.
static void ns_upgrade_refresh(ns_upgrade_meter *m, ns_bool complete) {
    double now = ns_upgrade_seconds();
    i64 bytes = ns_os_file_size(ns_str_cstr(m->dest));
    if (bytes < 0) bytes = 0;
    double dt = now - m->last;
    if (bytes < m->bytes) m->speed = 0;
    else if (m->last && dt > 0) {
        double rate = (bytes - m->bytes) / dt;
        double weight = m->speed > 0 ? dt / (1.5 + dt) : 1;
        m->speed += weight * (rate - m->speed);
    }
    m->last = now;
    m->bytes = bytes;
    i64 total = ns_upgrade_length(m->headers);
    double fraction = complete ? 1 : total > 0 ? (double)bytes / total : 0;
    if (!complete && fraction > 0.999) fraction = 0.999;
    char progress[32], speed[32], eta[32] = "--:--";
    if (complete || total > 0) snprintf(progress, sizeof(progress), "%5.1f%%", fraction * 100);
    else ns_upgrade_size(progress, sizeof(progress), bytes);
    ns_upgrade_size(speed, sizeof(speed), m->speed);
    if (complete) strcpy(eta, "00:00");
    else if (total > bytes && m->speed >= 1) {
        double remaining = (total - bytes) / m->speed;
        if (remaining < 360000) {
            i32 seconds = (i32)remaining + 1;
            if (seconds >= 3600) snprintf(eta, sizeof(eta), "%02d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
            else snprintf(eta, sizeof(eta), "%02d:%02d", seconds / 60, seconds % 60);
        }
    }
    fputc('\r', stderr);
    ns_upgrade_bar((i32)(fraction * 12));
    fprintf(stderr, "  %10s  %10s/s  ETA %-8s", progress, speed, eta);
    fflush(stderr);
}

#if defined(_WIN32)
static ns_bool ns_win_append_char(char *out, size_t cap, size_t *len, char c) {
    if (*len + 1 >= cap) return false;
    out[(*len)++] = c;
    out[*len] = '\0';
    return true;
}

static ns_bool ns_win_append_str(char *out, size_t cap, size_t *len, const char *s) {
    for (; *s; s++) {
        if (!ns_win_append_char(out, cap, len, *s)) return false;
    }
    return true;
}

static ns_bool ns_win_append_arg(char *out, size_t cap, size_t *len, const char *arg) {
    if (!ns_win_append_char(out, cap, len, '"')) return false;
    size_t bs = 0;
    for (const char *p = arg; *p; p++) {
        if (*p == '\\') {
            bs++;
        } else if (*p == '"') {
            for (size_t i = 0; i < bs * 2 + 1; i++) {
                if (!ns_win_append_char(out, cap, len, '\\')) return false;
            }
            if (!ns_win_append_char(out, cap, len, '"')) return false;
            bs = 0;
        } else {
            for (size_t i = 0; i < bs; i++) {
                if (!ns_win_append_char(out, cap, len, '\\')) return false;
            }
            if (!ns_win_append_char(out, cap, len, *p)) return false;
            bs = 0;
        }
    }
    for (size_t i = 0; i < bs * 2; i++) {
        if (!ns_win_append_char(out, cap, len, '\\')) return false;
    }
    return ns_win_append_char(out, cap, len, '"');
}

// Run an already resolved program without cmd.exe interpreting paths or
// expanding environment variables. Preserve redirected test and tool output.
static i32 ns_win_run_program(const wchar_t *exe, char *const args[]) {
    char line[32768];
    size_t len = 0;
    for (int i = 0; args[i]; ++i) {
        if (i && !ns_win_append_char(line, sizeof(line), &len, ' ')) return 1;
        if (!ns_win_append_arg(line, sizeof(line), &len, args[i])) return 1;
    }
    wchar_t command[32768];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, -1, command, 32768)) return 1;
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    fflush(NULL);
    if (!CreateProcessW(exe, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) return 1;
    CloseHandle(pi.hThread);
    DWORD status = 1;
    if (WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &status);
    CloseHandle(pi.hProcess);
    return status == 0 ? 0 : 1;
}

static i32 ns_upgrade_win_run(char *cmdline, ns_bool quiet, ns_upgrade_meter *meter) {
    fflush(NULL);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    HANDLE nul = INVALID_HANDLE_VALUE;
    if (quiet) {
        SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
        nul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (nul != INVALID_HANDLE_VALUE) {
            si.dwFlags |= STARTF_USESTDHANDLES;
            si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
            si.hStdOutput = nul;
            si.hStdError = nul;
        }
    }
    BOOL created = CreateProcessA(NULL, cmdline, NULL, NULL, quiet && nul != INVALID_HANDLE_VALUE, 0, NULL, NULL, &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!created) return -1;
    while (WaitForSingleObject(pi.hProcess, meter ? 200 : INFINITE) == WAIT_TIMEOUT)
        ns_upgrade_refresh(meter, false);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (i32)code;
}

static ns_bool ns_upgrade_fetch(const char *url, const char *dest, ns_upgrade_meter *meter) {
    char cmd[32768] = {0};
    size_t len = 0;
    if (ns_win_append_str(cmd, sizeof(cmd), &len, "curl.exe -fsSL --ssl-no-revoke --retry 3 ") &&
        (!meter || (ns_win_append_str(cmd, sizeof(cmd), &len, "-D ") &&
                    ns_win_append_arg(cmd, sizeof(cmd), &len, meter->headers) &&
                    ns_win_append_str(cmd, sizeof(cmd), &len, " "))) &&
        ns_win_append_arg(cmd, sizeof(cmd), &len, url) &&
        ns_win_append_str(cmd, sizeof(cmd), &len, " -o ") &&
        ns_win_append_arg(cmd, sizeof(cmd), &len, dest)) {
        if (ns_upgrade_win_run(cmd, true, meter) == 0) return true;
    }
    if (meter) meter->headers = NULL;
    _putenv_s("NS_UPGRADE_URL", url);
    _putenv_s("NS_UPGRADE_OUT", dest);
    char ps[4096];
    snprintf(ps, sizeof(ps),
             "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "
             "\"$ProgressPreference = 'SilentlyContinue'; "
             "[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12; "
             "Invoke-WebRequest -UseBasicParsing $env:NS_UPGRADE_URL -OutFile $env:NS_UPGRADE_OUT\"");
    return ns_upgrade_win_run(ps, false, meter) == 0;
}

static ns_bool ns_upgrade_extract_zip(const char *archive, const char *stage) {
    _putenv_s("NS_UPGRADE_ZIP", archive);
    _putenv_s("NS_UPGRADE_STAGE", stage);
    char ps[4096];
    snprintf(ps, sizeof(ps),
             "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "
             "\"Add-Type -AssemblyName System.IO.Compression.FileSystem; "
             "[IO.Compression.ZipFile]::ExtractToDirectory($env:NS_UPGRADE_ZIP, $env:NS_UPGRADE_STAGE)\"");
    return ns_upgrade_win_run(ps, false, NULL) == 0;
}

static void ns_upgrade_win_sweep_trash(ns_str root) {
    ns_str pattern = ns_path_join(root, ns_str_cstr(".upgrade-trash-*"));
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern.data, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            ns_str old_dir = ns_path_join(root, ns_str_cstr(fd.cFileName));
            ns_remove_tree(old_dir);
            ns_str_free(old_dir);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    ns_str_free(pattern);
}

static ns_bool ns_upgrade_win_install_dir(ns_str root, ns_str stage, const char *name) {
    ns_str src = ns_path_join(stage, ns_str_cstr((char *)name));
    if (!ns_is_dir(src)) {
        ns_str_free(src);
        return true;
    }
    ns_str dst = ns_path_join(root, ns_str_cstr((char *)name));
    ns_remove_tree(dst);
    BOOL ok = MoveFileExA(src.data, dst.data, MOVEFILE_REPLACE_EXISTING);
    ns_str_free(src);
    ns_str_free(dst);
    return ok != 0;
}

static ns_bool ns_upgrade_win_install_bin(ns_str root, ns_str stage, ns_str trash) {
    ns_str src_bin = ns_path_join(stage, ns_str_cstr("bin"));
    ns_str dst_bin = ns_path_join(root, ns_str_cstr("bin"));
    ns_mkdir_p(dst_bin);

    // Drop any stale entries in dst_bin that are not part of the new release.
    ns_str dst_pattern = ns_path_join(dst_bin, ns_str_cstr("*"));
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(dst_pattern.data, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            ns_str candidate = ns_path_join(src_bin, ns_str_cstr(fd.cFileName));
            ns_bool kept = ns_file_exists(candidate) || ns_is_dir(candidate);
            ns_str_free(candidate);
            if (kept) continue;
            ns_str stale = ns_path_join(dst_bin, ns_str_cstr(fd.cFileName));
            ns_remove_tree(stale);
            if (ns_file_exists(stale) || ns_is_dir(stale)) {
                ns_mkdir_p(trash);
                ns_str trashed = ns_path_join(trash, ns_str_cstr(fd.cFileName));
                MoveFileExA(stale.data, trashed.data, MOVEFILE_REPLACE_EXISTING);
                ns_str_free(trashed);
            }
            ns_str_free(stale);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    ns_str_free(dst_pattern);

    ns_str src_pattern = ns_path_join(src_bin, ns_str_cstr("*"));
    h = FindFirstFileA(src_pattern.data, &fd);
    ns_bool ok = true;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            ns_str src_item = ns_path_join(src_bin, ns_str_cstr(fd.cFileName));
            ns_str dst_item = ns_path_join(dst_bin, ns_str_cstr(fd.cFileName));
            if (ns_file_exists(dst_item) || ns_is_dir(dst_item)) {
                ns_remove_tree(dst_item);
                if (ns_file_exists(dst_item) || ns_is_dir(dst_item)) {
                    ns_mkdir_p(trash);
                    ns_str trashed = ns_path_join(trash, ns_str_cstr(fd.cFileName));
                    if (!MoveFileExA(dst_item.data, trashed.data, MOVEFILE_REPLACE_EXISTING)) {
                        ok = false;
                    }
                    ns_str_free(trashed);
                }
            }
            if (ok && !MoveFileExA(src_item.data, dst_item.data, MOVEFILE_REPLACE_EXISTING)) {
                ok = false;
            }
            ns_str_free(src_item);
            ns_str_free(dst_item);
        } while (ok && FindNextFileA(h, &fd));
        FindClose(h);
    }
    ns_str_free(src_pattern);
    ns_str_free(src_bin);
    ns_str_free(dst_bin);
    return ok;
}
#else
static i32 ns_upgrade_exec(const char *const *argv, ns_bool quiet, ns_upgrade_meter *meter);

// `tar --zstd` covers current macOS and GNU tar. A tar that only auto-detects,
// then `zstd -dc | tar`, covers the rest. A failed attempt is wiped so the
// next one starts from an empty stage.
static ns_bool ns_upgrade_reset_dir(const char *path) {
    ns_str dir = ns_str_cstr((char *)path);
    ns_remove_tree(dir);
    ns_mkdir_p(dir);
    return ns_is_dir(dir);
}

static ns_bool ns_upgrade_extract_zstd_pipe(const char *archive, const char *stage) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    pid_t zpid = fork();
    if (zpid < 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    if (zpid == 0) {
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        close(fds[0]);
        close(fds[1]);
        execlp("zstd", "zstd", "-dc", archive, (char *)0);
        _exit(127);
    }
    pid_t tpid = fork();
    if (tpid < 0) {
        close(fds[0]);
        close(fds[1]);
        kill(zpid, SIGTERM);
        waitpid(zpid, NULL, 0);
        return false;
    }
    if (tpid == 0) {
        if (dup2(fds[0], STDIN_FILENO) < 0) _exit(127);
        close(fds[0]);
        close(fds[1]);
        execlp("tar", "tar", "-xf", "-", "-C", stage, (char *)0);
        _exit(127);
    }
    close(fds[0]);
    close(fds[1]);
    int zstatus = 1, tstatus = 1;
    if (waitpid(zpid, &zstatus, 0) < 0) zstatus = 1;
    if (waitpid(tpid, &tstatus, 0) < 0) tstatus = 1;
    return WIFEXITED(zstatus) && WEXITSTATUS(zstatus) == 0 &&
           WIFEXITED(tstatus) && WEXITSTATUS(tstatus) == 0;
}

static ns_bool ns_upgrade_extract_tar_zst(const char *archive, const char *stage) {
    const char *flagged[] = {"tar", "--zstd", "-xf", archive, "-C", stage, NULL};
    if (ns_upgrade_exec(flagged, true, NULL) == 0) return true;
    if (!ns_upgrade_reset_dir(stage)) return false;
    const char *plain[] = {"tar", "-xf", archive, "-C", stage, NULL};
    if (ns_upgrade_exec(plain, true, NULL) == 0) return true;
    if (!ns_upgrade_reset_dir(stage)) return false;
    return ns_upgrade_extract_zstd_pipe(archive, stage);
}

static i32 ns_upgrade_exec(const char *const *argv, ns_bool quiet, ns_upgrade_meter *meter) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (quiet) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    int status = 0;
    for (;;) {
        pid_t result = waitpid(pid, &status, meter ? WNOHANG : 0);
        if (result == pid) break;
        if (result < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ns_upgrade_refresh(meter, false);
        nanosleep(&(struct timespec){0, 200000000}, NULL);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static ns_bool ns_upgrade_fetch(const char *url, const char *dest, ns_upgrade_meter *meter) {
    const char *curl[] = {"curl", "-fsSL", "--retry", "3", "-o", dest, url,
                          meter ? "-D" : NULL, meter ? meter->headers : NULL, NULL};
    i32 rc = ns_upgrade_exec(curl, false, meter);
    if (rc != 127) return rc == 0;
    const char *wget[] = {"wget", "-q", "-O", dest, url, NULL};
    return ns_upgrade_exec(wget, false, meter) == 0;
}

static ns_bool ns_upgrade_path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}
#endif

static void ns_upgrade_write_version_file(ns_str root, const char *version) {
    ns_str ver_path = ns_path_join(root, ns_str_cstr("VERSION"));
    ns_str tmp_path = ns_path_join(root, ns_str_cstr("VERSION.tmp"));
    FILE *f = fopen(tmp_path.data, "wb");
    if (f) {
        size_t vlen = strlen(version);
        ns_bool wrote = fwrite(version, 1, vlen, f) == vlen && fwrite("\n", 1, 1, f) == 1;
        if (fclose(f) == 0 && wrote) {
#if defined(_WIN32)
            MoveFileExA(tmp_path.data, ver_path.data, MOVEFILE_REPLACE_EXISTING);
#else
            if (rename(tmp_path.data, ver_path.data) != 0) {
                remove(tmp_path.data);
            }
#endif
        } else {
            remove(tmp_path.data);
        }
    }
    ns_str_free(tmp_path);
    ns_str_free(ver_path);
}

// Copy a tool archive onto a core stage. Modes come from the archive, so an
// executable or .app binary stays executable. A symlink stays a symlink: the
// Darwin tool archive points bundle assets at the one copy in share/nscode.
static void ns_upgrade_overlay(ns_str src, ns_str dst) {
#if defined(_WIN32)
    ns_copy_tree(src, dst);
#else
    if (!ns_is_dir(src)) return;
    ns_mkdir_p(dst);
    DIR *dir = opendir(src.data);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != ns_null) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        ns_str from = ns_path_join(src, ns_str_cstr(entry->d_name));
        ns_str to = ns_path_join(dst, ns_str_cstr(entry->d_name));
        struct stat from_st;
        if (lstat(from.data, &from_st) != 0) {
            ns_str_free(from);
            ns_str_free(to);
            continue;
        }
        if (S_ISLNK(from_st.st_mode)) {
            char target[4096];
            ssize_t n = readlink(from.data, target, sizeof(target) - 1);
            struct stat to_st;
            if (n > 0 && n < (ssize_t)sizeof(target) - 1) {
                target[n] = '\0';
                if (lstat(to.data, &to_st) == 0) {
                    if (S_ISDIR(to_st.st_mode) && !S_ISLNK(to_st.st_mode)) ns_remove_tree(to);
                    else unlink(to.data);
                }
                if (symlink(target, to.data) != 0) ns_copy_file_contents(from, to);
            }
        } else if (S_ISDIR(from_st.st_mode)) {
            ns_upgrade_overlay(from, to);
        } else {
            ns_copy_file_contents(from, to);
            chmod(to.data, from_st.st_mode & 0777);
        }
        ns_str_free(from);
        ns_str_free(to);
    }
    closedir(dir);
#endif
}

static void ns_upgrade_give_up(ns_str installed_bin, ns_str core_archive, ns_str core_sha,
                               ns_str tool_archive, ns_str tool_sha, ns_str work, ns_str root,
                               const char *message) {
    ns_str_free(installed_bin);
    ns_str_free(core_archive);
    ns_str_free(core_sha);
    ns_str_free(tool_archive);
    ns_str_free(tool_sha);
    ns_remove_tree(work);
    ns_str_free(work);
    ns_str_free(root);
    ns_exit(1, "upgrade", "%s", message);
}

static ns_bool ns_upgrade_download(const char *url, const char *dest, ns_bool show_progress) {
    if (!show_progress || !ns_upgrade_interactive()) return ns_upgrade_fetch(url, dest, NULL);
    ns_str headers = ns_str_concat(ns_str_cstr(dest), ns_str_cstr(".headers"));
    ns_upgrade_meter meter = {.dest = dest, .headers = headers.data};
    ns_upgrade_refresh(&meter, false);
    ns_bool ok = ns_upgrade_fetch(url, dest, &meter);
    if (ok) ns_upgrade_refresh(&meter, true);
    fputc('\n', stderr);
    ns_str_free(headers);
    return ok;
}

static ns_bool ns_upgrade_extract_tar_gz(const char *archive, const char *stage) {
#if defined(_WIN32)
    char cmd[32768] = {0};
    size_t len = 0;
    if (!ns_win_append_str(cmd, sizeof(cmd), &len, "tar.exe -xzf ") ||
        !ns_win_append_arg(cmd, sizeof(cmd), &len, archive) ||
        !ns_win_append_str(cmd, sizeof(cmd), &len, " -C ") ||
        !ns_win_append_arg(cmd, sizeof(cmd), &len, stage)) {
        return false;
    }
    return ns_upgrade_win_run(cmd, true, NULL) == 0;
#else
    const char *args[] = {"tar", "-xzf", archive, "-C", stage, NULL};
    return ns_upgrade_exec(args, true, NULL) == 0;
#endif
}

static void ns_upgrade_collect_manifest_rec(ns_str base, ns_str rel, ns_str *out) {
    ns_str cur = rel.len > 0 ? ns_path_join(base, rel) : ns_str_concat(base, ns_str_cstr(""));
#if defined(_WIN32)
    ns_str pat = ns_path_join(cur, ns_str_cstr("*"));
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat.data, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            ns_str child_rel = rel.len > 0 ? ns_path_join(rel, ns_str_cstr(fd.cFileName))
                                           : ns_str_concat(ns_str_cstr(fd.cFileName), ns_str_cstr(""));
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                ns_upgrade_collect_manifest_rec(base, child_rel, out);
            } else {
                for (i32 i = 0; i < child_rel.len; ++i) {
                    if (child_rel.data[i] == '\\') child_rel.data[i] = '/';
                }
                ns_str_append(out, child_rel);
                ns_str_append_cstr(out, "\n");
            }
            ns_str_free(child_rel);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    ns_str_free(pat);
#else
    DIR *dir = opendir(cur.data);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != ns_null) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            ns_str child_rel = rel.len > 0 ? ns_path_join(rel, ns_str_cstr(entry->d_name))
                                           : ns_str_concat(ns_str_cstr(entry->d_name), ns_str_cstr(""));
            ns_str full = ns_path_join(base, child_rel);
            struct stat st;
            if (lstat(full.data, &st) == 0) {
                if (S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
                    ns_upgrade_collect_manifest_rec(base, child_rel, out);
                } else {
                    ns_str_append(out, child_rel);
                    ns_str_append_cstr(out, "\n");
                }
            }
            ns_str_free(full);
            ns_str_free(child_rel);
        }
        closedir(dir);
    }
#endif
    ns_str_free(cur);
}

static ns_bool ns_upgrade_parse_asset_ref(const char *text, char *hash_out, size_t hash_cap,
                                          char *name_out, size_t name_cap) {
    char buf[512];
    ns_upgrade_trim_copy(text, (i32)strlen(text), buf, sizeof(buf));
    char *p = buf;
    while (*p == ' ' || *p == '\t') p++;
    char *h = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    size_t hlen = (size_t)(p - h);
    if (hlen != 64 || hlen + 1 > hash_cap) return false;
    while (*p == ' ' || *p == '\t') p++;
    char *n = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    size_t nlen = (size_t)(p - n);
    if (nlen == 0 || nlen + 1 > name_cap) return false;
    for (size_t i = 0; i < nlen; ++i) {
        if (n[i] == '/' || n[i] == '\\') return false;
        if (i + 1 < nlen && n[i] == '.' && n[i + 1] == '.') return false;
    }
    memcpy(hash_out, h, hlen);
    hash_out[hlen] = '\0';
    memcpy(name_out, n, nlen);
    name_out[nlen] = '\0';
    return true;
}

static void ns_upgrade_ensure_parent(ns_str path) {
    i32 sep = path.len - 1;
    while (sep > 0 && path.data[sep] != '/' && path.data[sep] != '\\') sep--;
    if (sep > 0) {
        ns_str dir = ns_str_null;
        ns_str_append_len(&dir, path.data, sep);
        ns_mkdir_p(dir);
        ns_str_free(dir);
    }
}

static ns_bool ns_upgrade_can_reuse_asset(ns_str root, const char *hash_file, const char *manifest_file,
                                          const char *expected_ref, ns_str *manifest_out) {
    ns_str hp = ns_path_join(root, ns_str_cstr((char *)hash_file));
    ns_str saved = ns_os_read_file(hp);
    ns_str_free(hp);
    char saved_trim[512] = "";
    char expect_trim[512] = "";
    if (saved.data != ns_null) {
        ns_upgrade_trim_copy(saved.data, saved.len, saved_trim, sizeof(saved_trim));
        ns_str_free(saved);
    }
    ns_upgrade_trim_copy(expected_ref, (i32)strlen(expected_ref), expect_trim, sizeof(expect_trim));
    if (saved_trim[0] == '\0' || strcmp(saved_trim, expect_trim) != 0) return false;
    ns_str mp = ns_path_join(root, ns_str_cstr((char *)manifest_file));
    ns_str manifest = ns_os_read_file(mp);
    ns_str_free(mp);
    if (manifest.data == ns_null || manifest.len == 0) {
        ns_str_free(manifest);
        return false;
    }
    ns_bool any = false;
    ns_bool ok = true;
    i32 pos = 0;
    while (pos < manifest.len && ok) {
        i32 end = pos;
        while (end < manifest.len && manifest.data[end] != '\n' && manifest.data[end] != '\r') end++;
        if (end > pos) {
            ns_str rel = ns_str_null;
            ns_str_append_len(&rel, manifest.data + pos, end - pos);
            ns_str full = ns_path_join(root, rel);
            any = true;
#if defined(_WIN32)
            if (GetFileAttributesA(full.data) == INVALID_FILE_ATTRIBUTES) ok = false;
#else
            if (!ns_upgrade_path_exists(full.data)) ok = false;
#endif
            ns_str_free(full);
            ns_str_free(rel);
        }
        pos = end + 1;
    }
    if (!any || !ok) {
        ns_str_free(manifest);
        return false;
    }
    *manifest_out = manifest;
    return true;
}

static ns_bool ns_upgrade_apply_asset(const char *base, const char *version, ns_str root, ns_str work,
                                      ns_str stage, const char *kind, const char *hash_file,
                                      const char *manifest_file) {
    char ref_url[1536];
    char ref_name[128];
    snprintf(ref_url, sizeof(ref_url), "%s/%s/ns-%s.ref", base, version, kind);
    snprintf(ref_name, sizeof(ref_name), "ns-%s.ref", kind);
    ns_str ref_path = ns_path_join(work, ns_str_cstr(ref_name));
    if (!ns_upgrade_download(ref_url, ref_path.data, false)) {
        ns_str_free(ref_path);
        return true; // Older release without split assets.
    }
    ns_str ref_data = ns_os_read_file(ref_path);
    ns_str_free(ref_path);
    if (ref_data.data == ns_null || ref_data.len == 0) {
        ns_str_free(ref_data);
        return true;
    }
    char ref_text[512] = "";
    ns_upgrade_trim_copy(ref_data.data, ref_data.len, ref_text, sizeof(ref_text));
    ns_str_free(ref_data);

    char expected_hash[80];
    char archive_name[160];
    if (!ns_upgrade_parse_asset_ref(ref_text, expected_hash, sizeof(expected_hash),
                                    archive_name, sizeof(archive_name))) {
        return false;
    }

    ns_str manifest = ns_str_null;
    if (ns_upgrade_can_reuse_asset(root, hash_file, manifest_file, ref_text, &manifest)) {
        ns_info("upgrade", "reusing cached %s\n", archive_name);
        i32 pos = 0;
        while (pos < manifest.len) {
            i32 end = pos;
            while (end < manifest.len && manifest.data[end] != '\n' && manifest.data[end] != '\r') end++;
            if (end > pos) {
                ns_str rel = ns_str_null;
                ns_str_append_len(&rel, manifest.data + pos, end - pos);
                ns_str src = ns_path_join(root, rel);
                ns_str dst = ns_path_join(stage, rel);
                ns_upgrade_ensure_parent(dst);
                ns_copy_file_contents(src, dst);
#ifndef _WIN32
                struct stat st;
                if (lstat(src.data, &st) == 0 && !S_ISLNK(st.st_mode)) chmod(dst.data, st.st_mode & 0777);
#endif
                ns_str_free(dst);
                ns_str_free(src);
                ns_str_free(rel);
            }
            pos = end + 1;
        }
        ns_str hf = ns_path_join(stage, ns_str_cstr((char *)hash_file));
        ns_str mf = ns_path_join(stage, ns_str_cstr((char *)manifest_file));
        ns_str ht = ns_str_cstr(ref_text);
        ns_str ht_nl = ns_str_concat(ht, ns_str_cstr("\n"));
        ns_write_text_file(hf, ht_nl);
        ns_write_text_file(mf, manifest);
        ns_str_free(ht_nl);
        ns_str_free(hf);
        ns_str_free(mf);
        ns_str_free(manifest);
        return true;
    }

    char asset_url[1536];
    snprintf(asset_url, sizeof(asset_url), "%s/assets/%s", base, archive_name);
    ns_str archive_path = ns_path_join(work, ns_str_cstr(archive_name));
    char label[256];
    snprintf(label, sizeof(label), "Downloading %s", archive_name);
    ns_upgrade_step(2, label);
    if (!ns_upgrade_download(asset_url, archive_path.data, true)) {
        ns_str_free(archive_path);
        return false;
    }
    char sha_file[200];
    snprintf(sha_file, sizeof(sha_file), "%s.sha256", archive_name);
    ns_str sha_path = ns_path_join(work, ns_str_cstr(sha_file));
    ns_str ht = ns_str_cstr(ref_text);
    ns_str ht_nl = ns_str_concat(ht, ns_str_cstr("\n"));
    ns_write_text_file(sha_path, ht_nl);
    ns_bool verified = ns_upgrade_verify_sha256(archive_path.data, sha_path.data);
    ns_str_free(sha_path);
    if (!verified) {
        ns_str_free(ht_nl);
        ns_str_free(archive_path);
        return false;
    }

    ns_str dest = ns_path_join(work, ns_str_cstr((char *)kind));
    ns_remove_tree(dest);
    ns_mkdir_p(dest);
    ns_bool ok = ns_upgrade_extract_tar_gz(archive_path.data, dest.data);
    ns_str_free(archive_path);
    if (!ok) {
        ns_str_free(ht_nl);
        ns_remove_tree(dest);
        ns_str_free(dest);
        return false;
    }
    ns_str built_manifest = ns_str_null;
    ns_upgrade_collect_manifest_rec(dest, ns_str_null, &built_manifest);
    ns_upgrade_overlay(dest, stage);
    ns_remove_tree(dest);
    ns_str_free(dest);

    ns_str hf = ns_path_join(stage, ns_str_cstr((char *)hash_file));
    ns_str mf = ns_path_join(stage, ns_str_cstr((char *)manifest_file));
    ns_write_text_file(hf, ht_nl);
    ns_write_text_file(mf, built_manifest);
    ns_str_free(ht_nl);
    ns_str_free(built_manifest);
    ns_str_free(hf);
    ns_str_free(mf);
    return true;
}

static void ns_upgrade_preserve_baked_fonts(ns_str root, ns_str stage) {
    ns_str dst = ns_path_join(root, ns_str_cstr("ref/assets/cjk_sc.nsfont"));
    ns_str stamp = ns_path_join(root, ns_str_cstr("ref/assets/cjk_sc.nsfont.sha256"));
    if (ns_file_exists(dst) && ns_file_exists(stamp)) {
        ns_str out_dir = ns_path_join(stage, ns_str_cstr("ref/assets"));
        ns_mkdir_p(out_dir);
        ns_str out_dst = ns_path_join(out_dir, ns_str_cstr("cjk_sc.nsfont"));
        ns_str out_stamp = ns_path_join(out_dir, ns_str_cstr("cjk_sc.nsfont.sha256"));
        ns_copy_file_contents(dst, out_dst);
        ns_copy_file_contents(stamp, out_stamp);
        ns_str_free(out_dst);
        ns_str_free(out_stamp);
        ns_str_free(out_dir);
    }
    ns_str_free(dst);
    ns_str_free(stamp);
}

static void ns_upgrade_install_state_file(ns_str root, ns_str stage, const char *name, ns_bool remove_if_missing) {
    ns_str src = ns_path_join(stage, ns_str_cstr((char *)name));
    ns_str dst = ns_path_join(root, ns_str_cstr((char *)name));
    if (!ns_file_exists(src)) {
        if (remove_if_missing) remove(dst.data);
        ns_str_free(dst);
        ns_str_free(src);
        return;
    }
    ns_copy_file_contents(src, dst);
    ns_str_free(dst);
    ns_str_free(src);
}

static void ns_upgrade_run_post_install(ns_str root, ns_str installed_bin) {
    const char *skip = getenv("NS_SKIP_POST_INSTALL");
    if (skip && strcmp(skip, "1") == 0) return;
    ns_str script = ns_path_join(root, ns_str_cstr("share/post_install.ns"));
    if (!ns_file_exists(script)) {
        ns_str_free(script);
        return;
    }
#if defined(_WIN32)
    char cmd[32768] = {0};
    size_t len = 0;
    if (!ns_win_append_arg(cmd, sizeof(cmd), &len, installed_bin.data) ||
        !ns_win_append_str(cmd, sizeof(cmd), &len, " run --cpu ") ||
        !ns_win_append_arg(cmd, sizeof(cmd), &len, script.data) ||
        !ns_win_append_str(cmd, sizeof(cmd), &len, " ") ||
        !ns_win_append_arg(cmd, sizeof(cmd), &len, root.data)) {
        ns_str_free(script);
        return;
    }
    ns_upgrade_win_run(cmd, false, NULL);
#else
    const char *argv[] = {installed_bin.data, "run", "--cpu", script.data, root.data, NULL};
    ns_upgrade_exec(argv, false, NULL);
#endif
    ns_str_free(script);
}

static ns_bool ns_upgrade_has_tools(ns_str root) {
    static const char *const tool_bins[] = {
        "bin/ns_lens.app",
        "bin/ns_lens",
        "bin/ns_lens.exe",
        "bin/ns_vision.app",
        "bin/ns_vision",
        "bin/ns_vision.exe",
        "bin/ns_cook",
        "bin/ns_cook.exe",
    };
    for (size_t i = 0; i < sizeof(tool_bins) / sizeof(tool_bins[0]); i++) {
        ns_str path = ns_path_join(root, ns_str_cstr((char *)tool_bins[i]));
        ns_bool found = ns_is_dir(path) || ns_file_exists(path);
        ns_str_free(path);
        if (found) return true;
    }
    return false;
}

static void ns_exec_upgrade(ns_str requested_version, ns_bool force, ns_bool core_only) {
    const char *platform = ns_upgrade_platform();
    if (!platform) {
        ns_exit(1, "upgrade",
                "prebuilt releases cover macOS arm64, Linux x86_64 and Windows x86_64; "
                "build from source with `make NS_DEBUG=0 install`.\n");
    }

    ns_str root = ns_upgrade_resolve_root();
    const char *base_env = getenv("NS_RELEASE_URL");
    char base[1024];
    snprintf(base, sizeof(base), "%s", (base_env && base_env[0]) ? base_env : "https://liamlangli.com/ns");
    size_t blen = strlen(base);
    while (blen > 1 && base[blen - 1] == '/') base[--blen] = '\0';

    char current_version[256];
    if (!ns_upgrade_read_version_file(root, current_version, sizeof(current_version)) &&
        ns_upgrade_running_under_root(root)) {
        snprintf(current_version, sizeof(current_version), "%s", ns_version_string());
    }

    ns_mkdir_p(root);
    char work_name[64];
#if defined(_WIN32)
    snprintf(work_name, sizeof(work_name), ".upgrade-%lu", (unsigned long)_getpid());
#else
    snprintf(work_name, sizeof(work_name), ".upgrade-%ld", (long)getpid());
#endif
    ns_str work = ns_path_join(root, ns_str_cstr(work_name));
    ns_remove_tree(work);
    ns_mkdir_p(work);

    ns_upgrade_step(1, "Checking version");
    char target_version[256];
    target_version[0] = '\0';
    if (requested_version.data != ns_null && requested_version.len > 0) {
        ns_upgrade_trim_copy(requested_version.data, requested_version.len, target_version, sizeof(target_version));
    } else {
        const char *env_ver = getenv("NS_VERSION");
        if (env_ver && env_ver[0]) {
            ns_upgrade_trim_copy(env_ver, (i32)strlen(env_ver), target_version, sizeof(target_version));
        }
    }

    if (target_version[0] == '\0') {
        char latest_url[1280];
        snprintf(latest_url, sizeof(latest_url), "%s/latest", base);
        ns_str latest_file = ns_path_join(work, ns_str_cstr("latest"));
        if (!ns_upgrade_download(latest_url, latest_file.data, false)) {
            ns_str_free(latest_file);
            ns_remove_tree(work);
            ns_str_free(work);
            ns_str_free(root);
            ns_exit(1, "upgrade", "cannot reach %s.\n", latest_url);
        }
        ns_str latest_text = ns_os_read_file(latest_file);
        ns_str_free(latest_file);
        if (latest_text.data != ns_null) {
            ns_upgrade_trim_copy(latest_text.data, latest_text.len, target_version, sizeof(target_version));
            ns_str_free(latest_text);
        }
        if (target_version[0] == '\0') {
            ns_remove_tree(work);
            ns_str_free(work);
            ns_str_free(root);
            ns_exit(1, "upgrade", "no release version published at %s.\n", latest_url);
        }
    }

    if (!ns_upgrade_valid_version(target_version)) {
        ns_remove_tree(work);
        ns_str_free(work);
        ns_str_free(root);
        ns_exit(1, "upgrade", "invalid release version `%s`.\n", target_version);
    }

#if defined(_WIN32)
    ns_str installed_bin = ns_path_join(root, ns_str_cstr("bin\\ns.exe"));
#else
    ns_str installed_bin = ns_path_join(root, ns_str_cstr("bin/ns"));
#endif
    ns_bool full = !core_only;
    ns_bool want_assets = full;
    ns_bool want_rt = full;
    ns_bool have_tools = ns_upgrade_has_tools(root);
    ns_str asset_hash = ns_path_join(root, ns_str_cstr("ASSET_HASH"));
    ns_bool have_assets = ns_file_exists(asset_hash);
    ns_str_free(asset_hash);
    ns_str rt_hash = ns_path_join(root, ns_str_cstr("RT_HASH"));
    ns_bool have_rt = ns_file_exists(rt_hash);
    ns_str_free(rt_hash);
    // A full upgrade on a core-only install still has to fetch apps, assets and ns-rt.
    if (!force && current_version[0] != '\0' && strcmp(current_version, target_version) == 0 &&
        ns_file_exists(installed_bin) && (!full || (have_tools && have_assets && have_rt))) {
        ns_str_free(installed_bin);
        ns_remove_tree(work);
        ns_str_free(work);
        ns_info("upgrade", "already up to date (%s)\n", target_version);
        ns_str_free(root);
        return;
    }

#if defined(_WIN32)
    const char *ext = "zip";
#else
    const char *ext = "tar.zst";
#endif
    char archive_name[128];
    char tool_name[128];
    snprintf(archive_name, sizeof(archive_name), "ns-core-%s.%s", platform, ext);
    snprintf(tool_name, sizeof(tool_name), "ns-tool-%s.%s", platform, ext);
    char archive_url[1536];
    char sha_url[1536];
    snprintf(archive_url, sizeof(archive_url), "%s/%s/%s", base, target_version, archive_name);
    snprintf(sha_url, sizeof(sha_url), "%s/%s/%s.sha256", base, target_version, archive_name);

    ns_str archive_path = ns_path_join(work, ns_str_cstr(archive_name));
    char sha_name[160];
    snprintf(sha_name, sizeof(sha_name), "%s.sha256", archive_name);
    ns_str sha_path = ns_path_join(work, ns_str_cstr(sha_name));
    ns_str tool_archive_path = ns_str_null;
    ns_str tool_sha_path = ns_str_null;

    char download_label[384];
    snprintf(download_label, sizeof(download_label), "Downloading %s for %s", target_version, platform);
    ns_upgrade_step(2, download_label);
    if (!ns_upgrade_download(archive_url, archive_path.data, true)) {
        char err[1600];
        snprintf(err, sizeof(err), "failed to download %s.\n", archive_url);
        ns_upgrade_give_up(installed_bin, archive_path, sha_path, tool_archive_path, tool_sha_path, work, root, err);
    }
    if (full) {
        char tool_url[1536];
        snprintf(tool_url, sizeof(tool_url), "%s/%s/%s", base, target_version, tool_name);
        char tool_sha_name[160];
        snprintf(tool_sha_name, sizeof(tool_sha_name), "%s.sha256", tool_name);
        tool_archive_path = ns_path_join(work, ns_str_cstr(tool_name));
        tool_sha_path = ns_path_join(work, ns_str_cstr(tool_sha_name));
        snprintf(download_label, sizeof(download_label), "Downloading tools %s for %s", target_version, platform);
        ns_upgrade_step(2, download_label);
        if (!ns_upgrade_download(tool_url, tool_archive_path.data, true)) {
            char err[1600];
            snprintf(err, sizeof(err), "failed to download %s.\n", tool_url);
            ns_upgrade_give_up(installed_bin, archive_path, sha_path, tool_archive_path, tool_sha_path, work, root, err);
        }
    }
    ns_upgrade_step(3, "Verifying SHA-256");
    if (!ns_upgrade_download(sha_url, sha_path.data, false)) {
        char err[1600];
        snprintf(err, sizeof(err), "missing checksum %s.\n", sha_url);
        ns_upgrade_give_up(installed_bin, archive_path, sha_path, tool_archive_path, tool_sha_path, work, root, err);
    }
    if (!ns_upgrade_verify_sha256(archive_path.data, sha_path.data)) {
        char err[256];
        snprintf(err, sizeof(err), "checksum mismatch for %s.\n", archive_name);
        ns_upgrade_give_up(installed_bin, archive_path, sha_path, tool_archive_path, tool_sha_path, work, root, err);
    }
    if (full) {
        char tool_sha_url[1536];
        snprintf(tool_sha_url, sizeof(tool_sha_url), "%s/%s/%s.sha256", base, target_version, tool_name);
        if (!ns_upgrade_download(tool_sha_url, tool_sha_path.data, false)) {
            char err[1600];
            snprintf(err, sizeof(err), "missing checksum %s.\n", tool_sha_url);
            ns_upgrade_give_up(installed_bin, archive_path, sha_path, tool_archive_path, tool_sha_path, work, root, err);
        }
        if (!ns_upgrade_verify_sha256(tool_archive_path.data, tool_sha_path.data)) {
            char err[256];
            snprintf(err, sizeof(err), "checksum mismatch for %s.\n", tool_name);
            ns_upgrade_give_up(installed_bin, archive_path, sha_path, tool_archive_path, tool_sha_path, work, root, err);
        }
    }

    ns_str stage = ns_path_join(work, ns_str_cstr("stage"));
    ns_mkdir_p(stage);
    ns_upgrade_step(4, "Unpacking SDK");
#if defined(_WIN32)
    ns_bool extracted = ns_upgrade_extract_zip(archive_path.data, stage.data);
    ns_str stage_bin = ns_path_join(stage, ns_str_cstr("bin\\ns.exe"));
    ns_bool core_ok = extracted && ns_file_exists(stage_bin);
#else
    ns_bool extracted = ns_upgrade_extract_tar_zst(archive_path.data, stage.data);
    ns_str stage_bin = ns_path_join(stage, ns_str_cstr("bin/ns"));
    ns_bool core_ok = extracted && ns_file_exists(stage_bin) && access(stage_bin.data, X_OK) == 0;
#endif
    ns_str_free(stage_bin);
    ns_bool tool_ok = true;
    if (core_ok && full) {
        ns_str tool_stage = ns_path_join(work, ns_str_cstr("tool"));
        ns_mkdir_p(tool_stage);
#if defined(_WIN32)
        tool_ok = ns_upgrade_extract_zip(tool_archive_path.data, tool_stage.data);
#else
        tool_ok = ns_upgrade_extract_tar_zst(tool_archive_path.data, tool_stage.data);
#endif
        if (tool_ok) ns_upgrade_overlay(tool_stage, stage);
        ns_remove_tree(tool_stage);
        ns_str_free(tool_stage);
    }
    ns_str_free(archive_path);
    ns_str_free(sha_path);
    ns_str_free(tool_archive_path);
    ns_str_free(tool_sha_path);

    if (!core_ok || !tool_ok) {
        ns_str_free(stage);
        char err[256];
        snprintf(err, sizeof(err), core_ok ? "archive %s is invalid.\n" : "archive %s is invalid or missing bin/ns.\n",
                 core_ok ? tool_name : archive_name);
        ns_upgrade_give_up(installed_bin, ns_str_null, ns_str_null, ns_str_null, ns_str_null, work, root, err);
    }

    if (want_assets) {
        if (!ns_upgrade_apply_asset(base, target_version, root, work, stage, "asset", "ASSET_HASH", "ASSET_MANIFEST")) {
            ns_str_free(stage);
            ns_upgrade_give_up(installed_bin, ns_str_null, ns_str_null, ns_str_null, ns_str_null, work, root,
                               "failed to download or verify ns-asset archive.\n");
        }
        ns_upgrade_preserve_baked_fonts(root, stage);
    }
    if (want_rt) {
        if (!ns_upgrade_apply_asset(base, target_version, root, work, stage, "rt", "RT_HASH", "RT_MANIFEST")) {
            ns_str_free(stage);
            ns_upgrade_give_up(installed_bin, ns_str_null, ns_str_null, ns_str_null, ns_str_null, work, root,
                               "failed to download or verify ns-rt archive.\n");
        }
    }

    ns_upgrade_step(5, "Installing SDK");
#if defined(_WIN32)
    ns_upgrade_win_sweep_trash(root);
    char trash_name[64];
    snprintf(trash_name, sizeof(trash_name), ".upgrade-trash-%lu", (unsigned long)_getpid());
    ns_str trash = ns_path_join(root, ns_str_cstr(trash_name));
    ns_bool swapped = ns_upgrade_win_install_dir(root, stage, "lib") &&
                      ns_upgrade_win_install_dir(root, stage, "ref") &&
                      ns_upgrade_win_install_dir(root, stage, "share") &&
                      ns_upgrade_win_install_bin(root, stage, trash);
    if (!swapped) {
        ns_str_free(installed_bin);
        ns_str_free(trash);
        ns_str_free(stage);
        ns_remove_tree(work);
        ns_str_free(work);
        ns_str_free(root);
        ns_exit(1, "upgrade", "failed to replace installed SDK under %s.\n", root.data);
    }
    ns_upgrade_install_state_file(root, stage, "ASSET_HASH", !want_assets);
    ns_upgrade_install_state_file(root, stage, "ASSET_MANIFEST", !want_assets);
    ns_upgrade_install_state_file(root, stage, "RT_HASH", !want_rt);
    ns_upgrade_install_state_file(root, stage, "RT_MANIFEST", !want_rt);
    ns_upgrade_install_state_file(root, stage, "TOOL_ASSET_HASH", true);
    ns_upgrade_install_state_file(root, stage, "TOOL_ASSET_MANIFEST", true);
    ns_upgrade_write_version_file(root, target_version);
    ns_str_free(stage);
    ns_remove_tree(work);
    ns_remove_tree(trash);
    if (ns_is_dir(trash)) {
        char cleanup_cmd[4096];
        size_t clen = 0;
        cleanup_cmd[0] = '\0';
        if (ns_win_append_str(cleanup_cmd, sizeof(cleanup_cmd), &clen, "cmd.exe /c ping -n 2 127.0.0.1 >nul & rmdir /s /q ") &&
            ns_win_append_arg(cleanup_cmd, sizeof(cleanup_cmd), &clen, trash.data)) {
            STARTUPINFOA csi;
            PROCESS_INFORMATION cpi;
            ZeroMemory(&csi, sizeof(csi));
            ZeroMemory(&cpi, sizeof(cpi));
            csi.cb = sizeof(csi);
            if (CreateProcessA(NULL, cleanup_cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &csi, &cpi)) {
                CloseHandle(cpi.hThread);
                CloseHandle(cpi.hProcess);
            }
        }
    }
    ns_str_free(trash);

    ns_upgrade_step(6, "Checking installation");
    ns_str win_crt = ns_path_join(root, ns_str_cstr("lib\\win64\\ns_win_crt.lib"));
    ns_str old_tools = ns_path_join(root, ns_str_cstr("share\\llvm"));
    if (ns_file_exists(win_crt) && GetFileAttributesA(old_tools.data) != INVALID_FILE_ATTRIBUTES)
        ns_exit(1, "upgrade", "obsolete share/llvm remains after SDK replacement.\n");
    ns_str_free(win_crt);
    ns_str_free(old_tools);
    char ver_cmd[4096];
    size_t vlen = 0;
    ver_cmd[0] = '\0';
    ns_bool verified = ns_win_append_arg(ver_cmd, sizeof(ver_cmd), &vlen, installed_bin.data) &&
                       ns_win_append_str(ver_cmd, sizeof(ver_cmd), &vlen, " --version") &&
                       ns_upgrade_win_run(ver_cmd, true, NULL) == 0;
#else
    const char *dirs[4] = {"bin", "lib", "ref", "share"};
    ns_bool moved_new[4] = {false, false, false, false};
    ns_bool had_backup[4] = {false, false, false, false};
    ns_str backup = ns_path_join(work, ns_str_cstr("backup"));
    ns_mkdir_p(backup);

    ns_bool swap_ok = true;
    for (i32 i = 0; i < 4; i++) {
        ns_str src = ns_path_join(stage, ns_str_cstr((char *)dirs[i]));
        if (!ns_upgrade_path_exists(src.data)) {
            ns_str_free(src);
            continue;
        }
        ns_str dst = ns_path_join(root, ns_str_cstr((char *)dirs[i]));
        ns_str bak = ns_path_join(backup, ns_str_cstr((char *)dirs[i]));
        if (ns_upgrade_path_exists(dst.data)) {
            if (rename(dst.data, bak.data) != 0) {
                ns_str_free(bak);
                ns_str_free(dst);
                ns_str_free(src);
                swap_ok = false;
                break;
            }
            had_backup[i] = true;
        }
        if (rename(src.data, dst.data) != 0) {
            ns_str_free(bak);
            ns_str_free(dst);
            ns_str_free(src);
            swap_ok = false;
            break;
        }
        moved_new[i] = true;
        ns_str_free(bak);
        ns_str_free(dst);
        ns_str_free(src);
    }

    if (!swap_ok) {
        for (i32 i = 3; i >= 0; i--) {
            ns_str dst = ns_path_join(root, ns_str_cstr((char *)dirs[i]));
            ns_str bak = ns_path_join(backup, ns_str_cstr((char *)dirs[i]));
            if (moved_new[i] && ns_upgrade_path_exists(dst.data)) {
                ns_remove_tree(dst);
            }
            if (had_backup[i] && ns_upgrade_path_exists(bak.data)) {
                if (rename(bak.data, dst.data) != 0) {
                    ns_warn("upgrade", "failed to restore %s during rollback.\n", dst.data);
                }
            }
            ns_str_free(bak);
            ns_str_free(dst);
        }
        ns_str_free(installed_bin);
        ns_str_free(backup);
        ns_str_free(stage);
        ns_remove_tree(work);
        ns_str_free(work);
        ns_str_free(root);
        ns_exit(1, "upgrade", "failed to replace installed SDK.\n");
    }

    ns_upgrade_install_state_file(root, stage, "ASSET_HASH", !want_assets);
    ns_upgrade_install_state_file(root, stage, "ASSET_MANIFEST", !want_assets);
    ns_upgrade_install_state_file(root, stage, "RT_HASH", !want_rt);
    ns_upgrade_install_state_file(root, stage, "RT_MANIFEST", !want_rt);
    ns_upgrade_install_state_file(root, stage, "TOOL_ASSET_HASH", true);
    ns_upgrade_install_state_file(root, stage, "TOOL_ASSET_MANIFEST", true);
    ns_upgrade_write_version_file(root, target_version);
    ns_str_free(backup);
    ns_str_free(stage);
    ns_remove_tree(work);

    ns_upgrade_step(6, "Checking installation");
    const char *ver_argv[] = {installed_bin.data, "--version", NULL};
    ns_bool verified = ns_upgrade_exec(ver_argv, true, NULL) == 0;
#endif
    if (verified && want_assets) {
#if defined(_WIN32)
        ns_str compiler = ns_path_join(root, ns_str_cstr("bin\\nsc.exe"));
#else
        ns_str compiler = ns_path_join(root, ns_str_cstr("bin/nsc"));
#endif
        ns_upgrade_run_post_install(root, ns_file_exists(compiler) ? compiler : installed_bin);
        ns_str_free(compiler);
    }
    ns_str_free(installed_bin);
    ns_str_free(work);

    if (!verified) {
        ns_str_free(root);
        ns_exit(1, "upgrade", "installed ns failed verification.\n");
    }

    if (current_version[0] != '\0' && strcmp(current_version, target_version) != 0) {
        ns_info("upgrade", "upgraded %s -> %s (%s)\n", current_version, target_version, root.data);
    } else {
        ns_info("upgrade", "installed %s (%s)\n", target_version, root.data);
    }
    ns_str_free(root);
}

#ifdef NS_INCREMENTAL_DARWIN
// Keep development records next to the output. Never place them inside the
// signed bundle or pass our compiler cache directory on to child builds.
static ns_bool ns_run_app_cache(ns_build_input *in, ns_str output) {
    if (getenv("NS_NCPU_SKIP") || getenv("NS_DEBUG_SESSION") || getenv("NS_SHADER_BUNDLE") ||
        getenv("NS_RUNTIME_ROOT") || getenv("NS_DEV_STAGE")) return false;
    ns_build_ensure_output_dir(output);
    ns_str parent = ns_path_dirname_safe(output);
    char base[PATH_MAX], dir[PATH_MAX];
    char *resolved = realpath(parent.data, base);
    ns_str_free(parent);
    if (!resolved) return false;
    int n = snprintf(dir, sizeof(dir), "%s/.ns-run", base);
    if (n <= 0 || n >= PATH_MAX - 96 || (mkdir(dir, 0700) && errno != EEXIST)) return false;
    if (!getenv("NS_METAL_LIBRARY_DIR")) {
        char metal[PATH_MAX];
        snprintf(metal, sizeof(metal), "%s/metal", dir);
        ns_setenv("NS_METAL_LIBRARY_DIR", metal);
    }
    if (getenv("NS_INCREMENTAL_DIR")) return false;

    // The frontend keys include linked SDK declarations. Also separate
    // incompatible compiler builds, runtime objects and target options.
    ns_str exe = ns_project_current_executable();
    ns_str rt = ns_native_rt_object_path();
    char *roots[] = {exe.data, rt.data};
    char digests[2 * 64 + 1];
    int hits, hashed;
    ns_bool ok = exe.len && rt.len && ns_build_input_digests(dir, roots, 2, digests, &hits, &hashed);
    ns_str_free(exe);
    ns_str_free(rt);
    if (!ok) return false;
    ns_str config = ns_build_config(in, NS_BUILD_APP, output);
    ns_inc_hash h = ns_inc_begin();
    ns_inc_bytes(&h, digests, 128);
    ns_inc_string(&h, config);
    ns_array_free(config.data);
    ns_inc_digest key = ns_inc_end(h);
    dir[n] = '/';
    ns_sha256_core_hex(key.bytes, dir + n + 1);
    if (mkdir(dir, 0700) && errno != EEXIST) return false;
    return setenv("NS_INCREMENTAL_DIR", dir, 1) == 0;
}
#endif

// Build a directly runnable native artifact, then return its executable path.
static ns_str ns_linked_run_executable(ns_str filename, ns_str target_name) {
    ns_build_input in = ns_build_input_resolve(filename, target_name);
    ns_build_kind kind = ns_build_resolve_kind(&in, NS_BUILD_AUTO);
    if (kind == NS_BUILD_LIB) {
        ns_exit(1, "run", "cannot run linked library target `%.*s`.\n",
                in.name.len, in.name.data);
    }

    ns_asm_target target;
    ns_asm_get_current_target(&target);
    if (kind == NS_BUILD_APP && target.os == NS_OS_LINUX) kind = NS_BUILD_EXE;

    const char *debug = getenv("NS_DEBUG_SESSION");
    if (debug && debug[0]) {
        ns_str output = ns_path_join(ns_str_cstr(debug), ns_str_cstr("program"));
        ns_exec_build_target(filename, output, NS_BUILD_EXE, true, target_name);
        return output;
    }
    ns_str output = ns_build_default_output(&in, kind);
#ifdef NS_INCREMENTAL_DARWIN
    ns_bool local_cache = kind == NS_BUILD_APP && ns_run_app_cache(&in, output);
#endif
    ns_exec_build_target(filename, ns_str_null, (u8)kind, false, target_name);
#ifdef NS_INCREMENTAL_DARWIN
    if (local_cache) unsetenv("NS_INCREMENTAL_DIR");
#endif

#if defined(NS_DARWIN)
    if (kind == NS_BUILD_APP) {
        ns_str macos = ns_path_join(output, ns_str_cstr("Contents/MacOS"));
        ns_str executable = ns_path_join(macos, in.name);
        ns_str_free(macos);
        ns_str_free(output);
        return executable;
    }
#endif
    return output;
}

// Launch a linked run synchronously so `ns run` keeps the program's console,
// environment, working directory and exit status.
static void ns_exec_linked(ns_str executable) {
    if (!ns_file_exists(executable)) {
        ns_exit(1, "run", "linked executable was not produced at %.*s.\n",
                executable.len, executable.data);
    }
    fflush(NULL);
#if defined(_WIN32)
    STARTUPINFOA startup = {0};
    PROCESS_INFORMATION process = {0};
    startup.cb = sizeof(startup);
    if (!CreateProcessA(executable.data, NULL, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &process)) {
        ns_exit(1, "run", "failed to launch linked executable %.*s.\n",
                executable.len, executable.data);
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD status = 1;
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    exit((i32)status);
#else
    if (getenv("NS_DEBUG_SESSION")) {
        execl(executable.data, executable.data, (char *)0);
        ns_exit(1, "run", "failed to launch debug executable.\n");
    }
    pid_t pid = fork();
    if (pid < 0) {
        ns_exit(1, "run", "failed to launch linked executable %.*s.\n",
                executable.len, executable.data);
    }
    if (pid == 0) {
        execl(executable.data, executable.data, (char *)0);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        ns_exit(1, "run", "failed while waiting for linked executable %.*s.\n",
                executable.len, executable.data);
    }
    if (WIFEXITED(status)) exit(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) exit(128 + WTERMSIG(status));
    exit(1);
#endif
}

// `ns run [file.ns | target]`. A bare word naming a `[[targets]]` table of the
// nearest project runs that target; otherwise the argument is a path, and no
// argument at all runs the default target of the current directory.
static ns_bool ns_cli_cpu = false; // `ns run --cpu`

void ns_exec_run(ns_str argument, i32 port, ns_bool port_set, ns_bool honor_link) {
    ns_str filename = argument;
    ns_str scope = ns_str_null;
    ns_str target_name = ns_str_null;
    ns_bool project = false;

    if (ns_target_arg_select(argument, &scope, &target_name)) {
        filename = ns_manifest_select(scope, target_name).entry_file;
        project = true;
    } else if (argument.len > 0 && !ns_file_exists(argument) && !ns_is_dir(argument)) {
        // A bare word that is neither a path nor a declared target is most
        // likely a typo, so report the targets the project does declare.
        ns_str root = ns_str_null;
        if (!ns_str_has_suffix(argument, ".ns") && ns_find_project_root(ns_getcwd(), &root)) {
            ns_manifest_select(root, argument); // exits with the declared targets
        }
    }

    // No file argument: prefer cwd/ns.mod, then fall back to cwd/main.ns.
    ns_bool implicit = !project && filename.len == 0;
    if (implicit) filename = ns_default_run_entry();
    if (!project && ns_is_dir(filename)) filename = ns_manifest_entry_file_for_root(ns_project_root(filename));

    ns_str source = ns_os_read_file(filename);
    if (source.data == ns_null || source.len == 0)
        ns_exit(1, "ns", "empty file or folder %.*s.\n", filename.len, filename.data);

    if (ns_require_native && (ns_cli_cpu || !honor_link || ns_cpu_image_is((const u8 *)source.data, (szt)source.len)))
        ns_exit(1, "run", "--require-native requires a project exec target.\n");
    // A compiled ns_cpu image runs on its interpreter as it is.
    if (ns_cpu_image_is((const u8 *)source.data, (szt)source.len)) {
        if (ns_profile.enabled && ns_find_project_root(filename, &scope)) ns_profile_set_output_scope(scope);
        ns_cpu_run_image((const u8 *)source.data, (szt)source.len);
        return;
    }

    if (project) {
        // The selected target already fixed the project scope.
    } else if (implicit) {
        ns_str cwd = ns_getcwd();
        ns_str local_manifest = ns_path_join(cwd, ns_str_cstr("ns.mod"));
        project = ns_file_exists(local_manifest);
        if (project) scope = cwd;
        ns_str_free(local_manifest);
        if (!project) ns_str_free(cwd);
    } else {
        project = ns_find_project_root(filename, &scope);
    }

    // `ns profile` and `ns run --profile` report into the .bin/ of the project
    // they ran; a loose file keeps the default .bin/ beside the working directory.
    if (project) ns_profile_set_output_scope(scope);

    if (!project) {
        if (ns_require_native) ns_exit(1, "run", "--require-native needs a project exec target.\n");
        if (ns_cli_cpu) {
            ns_exec_cpu_source(source, filename, ns_null);
            return;
        }
        ns_return_value ret_v = ns_eval(&vm, source, filename);
        if (ns_return_is_error(ret_v)) ns_return_assert(ret_v);
        return;
    }

    // An explicit path to a declared entry runs under that target's settings.
    if (target_name.len == 0) target_name = ns_manifest_target_for_entry(scope, filename);
    ns_manifest_selection selection = ns_manifest_select(scope, target_name);
    if (ns_require_native && (selection.mode != NS_RUN_EXEC || !selection.link ||
        ns_build_platform_is_foreign(selection.platform) || !ns_build_host_links_executable()))
        ns_exit(1, "run", "--require-native needs a linkable host exec target.\n");
    if (getenv("NS_DEBUG_SESSION") && selection.mode == NS_RUN_WASM)
        ns_exit(1, "debug", "browser targets do not yet support Lens breakpoints.\n");
    ns_str target = selection.platform;
    ns_asm_target parsed_triple;
    if (target.len > 0 && !ns_str_equals(target, ns_str_cstr("wasm")) &&
        !ns_build_parse_triple(target, &parsed_triple)) {
        ns_exit(1, "run", "unsupported project target `%.*s`; expected `wasm`, `x86_64-linux-gnu`, or omit target for a native run.\n",
                target.len, target.data);
    }
    if (ns_str_equals(target, ns_str_cstr("wasm"))) {
#if defined(_WIN32)
        setvbuf(stdout, ns_null, _IONBF, 0);
#else
        setvbuf(stdout, ns_null, _IOLBF, 0);
#endif
        f64 build_start_ms = ns_profile_now_ms();
        ns_exec_build_target(scope, ns_str_null, NS_BUILD_AUTO, false, target_name);
        i32 initial_ms = (i32)(ns_profile_now_ms() - build_start_ms);
        if (initial_ms < 0) initial_ms = 0;
        // Serve the bundle of the target that was just built, which is its own
        // directory below .bin/ whenever the manifest declares targets.
        ns_str output_root = ns_build_output_root(scope, selection.target_name);
        ns_str executable = ns_project_current_executable();
        char port_text[16];
        char name_text[256];
        char target_text[256];
        char build_ms_text[32];
        snprintf(port_text, sizeof(port_text), "%d", port_set ? port : NS_WASM_DEFAULT_PORT);
        if (selection.name.data != ns_null && selection.name.len > 0) {
            snprintf(name_text, sizeof(name_text), "%.*s", selection.name.len, selection.name.data);
        } else {
            name_text[0] = '\0';
        }
        if (selection.target_name.data != ns_null && selection.target_name.len > 0) {
            snprintf(target_text, sizeof(target_text), "%.*s", selection.target_name.len, selection.target_name.data);
        } else {
            target_text[0] = '\0';
        }
        snprintf(build_ms_text, sizeof(build_ms_text), "%d", initial_ms);
        ns_setenv("NS_WASM_ROOT", scope.data);
        ns_setenv("NS_WASM_BIN", output_root.data);
        ns_setenv("NS_WASM_PORT", port_text);
        ns_setenv("NS_WASM_NAME", name_text);
        ns_setenv("NS_WASM_TARGET", target_text);
        ns_setenv("NS_WASM_BUILD_MS", build_ms_text);
        ns_setenv("NS_EXECUTABLE", executable.data);
        // Keep NS_EXECUTABLE pointing at the runtime even when the
        // watcher uses nsc to rebuild a Web target.
        const char *driver = ns_web_nsc ? getenv("NS_NSC_LAUNCHER") : NULL;
        ns_setenv("NS_WASM_BUILDER", driver && *driver ? driver : executable.data);
        ns_return_value served = ns_eval(&vm,
            ns_str_cstr("use wasm_dev\nfn main() { wasm_dev_serve() }\n"),
            ns_str_cstr("<wasm-dev-server>"));
        if (ns_return_is_error(served)) ns_return_assert(served);
        return;
    }

    ns_str icon = selection.icon;
#if defined(NS_DARWIN)
    if (selection.macos_icon.data) icon = selection.macos_icon;
#endif
    if (icon.data != ns_null) {
#if defined(_WIN32)
        _putenv_s("NS_APP_ICON", icon.data);
#else
        setenv("NS_APP_ICON", icon.data, 1);
#endif
    }
    // `target = "emu"` runs the program on the ns_cpu interpreter.
    if (selection.mode == NS_RUN_EMU) ns_cli_cpu = true;
    // An exec target built for another machine cannot launch here, so `ns run`
    // interprets it on the host; `ns build` still produces that machine's code.
    ns_bool foreign = target.len > 0 && !ns_str_equals(target, ns_str_cstr("wasm")) &&
                      ns_build_platform_is_foreign(target);
    if (honor_link && selection.link && !ns_cli_cpu && !foreign) {
        // A host that cannot link the runtime into an executable interprets the
        // target instead, the same way `ns build` packages a launcher for one.
        if (ns_build_host_links_executable()) {
            ns_str executable = ns_linked_run_executable(filename, target_name);
            if (ns_require_native) ns_info("run", "native executable %.*s\n", executable.len, executable.data);
            ns_exec_linked(executable);
            return;
        }
        ns_warn("run", "native executable linking is not yet supported on this host; running the target interpreted.\n");
    }
    ns_line_loc *map = ns_null;
    ns_str merged = ns_project_link_all(scope, source, filename, false, &map, ns_null);

    if (ns_cli_cpu) {
        ns_exec_cpu_source(merged, filename, map);
        return;
    }
    ns_return_value ret_v = ns_eval_with_map(&vm, merged, filename, map);
    if (ns_return_is_error(ret_v)) ns_return_assert(ret_v);
}

// Run a single test entry in a fresh VM; returns the entry's i32 exit status
// (0 == all assertions passed).
static i32 ns_run_test_file(ns_str filename) {
    ns_vm tvm = {0};
    ns_configure_vm_runtime_paths(&tvm);
    ns_str source = ns_os_read_file(filename);
    if (source.data == ns_null || source.len == 0) {
        ns_warn("test", "skip empty/unreadable file %.*s.\n", filename.len, filename.data);
        return 1;
    }

    if (ns_cpu_image_is((const u8 *)source.data, (szt)source.len))
        return ns_cpu_run_image((const u8 *)source.data, (szt)source.len);

    ns_str scope = ns_project_root(filename);
    ns_line_loc *map = ns_null;
    ns_str merged = ns_project_link_all(scope, source, filename, true, &map, ns_null);

    // Tests run the way the project's default target does: an emu project
    // tests on the ns_cpu interpreter.
    ns_bool cpu = ns_cli_cpu;
    if (!cpu) {
        ns_str manifest = ns_path_join(scope, ns_str_cstr("ns.mod"));
        if (ns_file_exists(manifest)) cpu = ns_manifest_select(scope, ns_str_null).mode == NS_RUN_EMU;
        ns_str_free(manifest);
    }
    if (cpu) return ns_cpu_test_source(merged, filename, map);
    ns_return_value ret_v = ns_eval_with_map(&tvm, merged, filename, map);
    if (ns_return_is_error(ret_v)) {
        ns_warn("test", "%.*s errored.\n", filename.len, filename.data);
        return 1;
    }
    // A main without a number result (`fn main()`) passes by finishing.
    if (!ns_type_is_number(ret_v.r.t)) return 0;
    return ns_eval_number_i32(&tvm, ret_v.r);
}

static ns_bool ns_is_dir(ns_str path) {
#if defined(_WIN32)
    wchar_t wide[4096];
    DWORD attr = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data, -1, wide, 4096) > 0
        ? GetFileAttributesW(wide) : GetFileAttributesA(path.data);
    if (attr == INVALID_FILE_ATTRIBUTES) return false;
    return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    if (stat(path.data, &st) != 0) return false;
    return (st.st_mode & S_IFDIR) != 0;
#endif
}

static ns_bool ns_is_test_name(const char *name) {
    size_t n = strlen(name);
    const char *suffix = "_test.ns";
    size_t s = strlen(suffix);
    return n > s && strcmp(name + (n - s), suffix) == 0;
}

static int ns_cstr_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

// Run the discovered entries in directory order, one at a time.
static void ns_exec_test_entries(ns_str dir, char **names, i32 count) {
    i32 passed = 0, failed = 0;
    for (i32 i = 0; i < count; i++) {
        ns_str file = ns_path_join(dir, ns_str_cstr(names[i]));
        printf("== %s ==\n", names[i]);
#if defined(_WIN32)
        // DLLs retain native window and input state across VM resets. Give
        // each test a process, as the parallel runner does on other hosts.
        wchar_t exe[32768];
        DWORD length = GetModuleFileNameW(NULL, exe, 32768);
        char *args[] = {"ns.exe", "test", ns_cli_cpu ? "--cpu" : file.data,
                        ns_cli_cpu ? file.data : NULL, NULL};
        i32 code = length && length < 32768 ? ns_win_run_program(exe, args) : 1;
#else
        i32 code = ns_run_test_file(file);
#endif
        if (code == 0) { passed++; } else { failed++; }
        printf("-- %s: %s --\n", names[i], code == 0 ? "PASS" : "FAIL");
        free(names[i]);
    }
    ns_array_free(names);

    printf("\nsuites: %d passed, %d failed\n", passed, failed);
    if (failed != 0) exit(1);
}

#if !defined(_WIN32)
// Every entry is a fresh VM over read-only project inputs, so independent
// entries can run at once. `NS_TEST_JOBS` overrides the host's logical CPU
// count, and `NS_TEST_JOBS=1` keeps the serial runner for debugging.
static i32 ns_test_worker_count(i32 count) {
    const char *requested = getenv("NS_TEST_JOBS");
    i32 workers = 0;
    if (requested != ns_null && requested[0] != '\0') {
        workers = atoi(requested);
    } else {
        long online = sysconf(_SC_NPROCESSORS_ONLN);
        workers = online > 0 ? (i32)online : 1;
    }
    if (workers < 1) workers = 1;
    if (workers > count) workers = count;
    return workers;
}

typedef struct ns_test_job_t {
    pid_t pid;
    i32 index;
} ns_test_job;

// Fork one entry with stdout and stderr on `capture`. Only the parent returns.
static pid_t ns_test_spawn(ns_str file, int capture) {
#if defined(NS_DARWIN)
    // A forked process cannot safely initialize Cocoa or Metal before exec.
    ns_str exe = ns_build_darwin_current_executable();
    if (!exe.data) return -1;
    char *args[] = {exe.data, "test", ns_cli_cpu ? "--cpu" : file.data,
                    ns_cli_cpu ? file.data : NULL, NULL};
#endif
    fflush(ns_null);
    pid_t pid = fork();
    if (pid != 0) {
#if defined(NS_DARWIN)
        ns_str_free(exe);
#endif
        return pid;
    }
    if (dup2(capture, STDOUT_FILENO) < 0 || dup2(capture, STDERR_FILENO) < 0) _exit(1);
#if defined(NS_DARWIN)
    execv(exe.data, args);
    _exit(127);
#else
    i32 code = ns_run_test_file(file);
    fflush(ns_null);
    _exit(code == 0 ? 0 : 1);
#endif
}

// Run one entry in this process while still writing to its capture file, for
// when the host refuses to fork. Restores the ordinary output afterwards.
static i32 ns_test_run_captured(ns_str file, int capture) {
    fflush(ns_null);
    int out = dup(STDOUT_FILENO);
    int err = dup(STDERR_FILENO);
    if (dup2(capture, STDOUT_FILENO) < 0 || dup2(capture, STDERR_FILENO) < 0) {
        if (out >= 0) close(out);
        if (err >= 0) close(err);
        return ns_run_test_file(file);
    }
    i32 code = ns_run_test_file(file);
    fflush(ns_null);
    if (out >= 0) {
        dup2(out, STDOUT_FILENO);
        close(out);
    }
    if (err >= 0) {
        dup2(err, STDERR_FILENO);
        close(err);
    }
    return code;
}

// Run entries concurrently and replay their captured output in directory
// order, so a parallel run reads like the serial one. A fresh process also
// gives each entry a fresh VM and ns_rt heap.
static void ns_exec_test_dir_parallel(ns_str dir, char **names, i32 count, i32 workers) {
    ns_test_job *jobs = (ns_test_job *)calloc((szt)workers, sizeof(ns_test_job));
    FILE **captures = (FILE **)calloc((szt)count, sizeof(FILE *));
    i32 *codes = (i32 *)calloc((szt)count, sizeof(i32));
    ns_bool *retried = (ns_bool *)calloc((szt)count, sizeof(ns_bool));
    if (jobs == ns_null || captures == ns_null || codes == ns_null) {
        free(jobs);
        free(captures);
        free(codes);
        free(retried);
        ns_exec_test_entries(dir, names, count);
        return;
    }
    for (i32 i = 0; i < count; i++) {
        codes[i] = 1;
        captures[i] = tmpfile();
        if (captures[i] == ns_null) {
            for (i32 j = 0; j < i; j++) fclose(captures[j]);
            free(jobs);
            free(captures);
            free(codes);
            free(retried);
            ns_exec_test_entries(dir, names, count);
            return;
        }
    }

    i32 next = 0, active = 0;
    while (next < count || active > 0) {
        while (next < count && active < workers) {
            ns_str file = ns_path_join(dir, ns_str_cstr(names[next]));
            pid_t pid = ns_test_spawn(file, fileno(captures[next]));
            if (pid > 0) {
                jobs[active].pid = pid;
                jobs[active].index = next;
                active++;
            } else {
                // Resource pressure should not fail a valid run; finish this
                // entry in the parent and keep the remaining ones parallel.
                codes[next] = ns_test_run_captured(file, fileno(captures[next]));
            }
            ns_str_free(file);
            next++;
        }

        if (active > 0) {
            i32 status = 0;
            pid_t done;
            do {
                done = wait(&status);
            } while (done < 0 && errno == EINTR);
            if (done < 0) {
                for (i32 i = 0; i < active; i++) codes[jobs[i].index] = 1;
                active = 0;
                continue;
            }
            for (i32 i = 0; i < active; i++) {
                if (jobs[i].pid != done) continue;
                codes[jobs[i].index] = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
                jobs[i] = jobs[active - 1];
                active--;
                break;
            }
        }
    }

    // Native GPU entries talk to a host compiler service; several at once can
    // make that service refuse the first connection. A failed entry gets one
    // serial retry, so a real assertion failure fails again while transient
    // contention does not fail the suite. The retry runs in its own process
    // because a failing entry may exit after reporting the error.
    if (retried != ns_null) {
        for (i32 i = 0; i < count; i++) {
            if (codes[i] == 0) continue;
            // GPU-service entries are retried by name. Any other failure is
            // retried only when its log shows the Metal compiler dropped the
            // connection, so a normal assertion failure stays a failure.
            ns_bool gpu_named = strstr(names[i], "gpu") != ns_null ||
                                strstr(names[i], "shader") != ns_null;
            ns_bool compiler_lost = false;
            if (!gpu_named && captures[i] != ns_null) {
                rewind(captures[i]);
                char scan[4096];
                szt keep = 0;
                szt n;
                while ((n = fread(scan + keep, 1, sizeof(scan) - keep - 1, captures[i])) > 0) {
                    szt total = keep + n;
                    scan[total] = '\0';
                    if (strstr(scan, "MTLCompilerService") != ns_null) {
                        compiler_lost = true;
                        break;
                    }
                    keep = total < 32 ? total : 32;
                    memmove(scan, scan + total - keep, keep);
                }
            }
            if (!gpu_named && !compiler_lost) continue;
            FILE *retry = tmpfile();
            if (retry == ns_null) continue;
            ns_str file = ns_path_join(dir, ns_str_cstr(names[i]));
            pid_t pid = ns_test_spawn(file, fileno(retry));
            ns_str_free(file);
            if (pid <= 0) {
                fclose(retry);
                continue;
            }
            i32 status = 0;
            pid_t done;
            do {
                done = waitpid(pid, &status, 0);
            } while (done < 0 && errno == EINTR);
            codes[i] = (done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
            fclose(captures[i]);
            captures[i] = retry;
            retried[i] = true;
        }
    }

    i32 passed = 0, failed = 0;
    for (i32 i = 0; i < count; i++) {
        printf("== %s ==\n", names[i]);
        if (retried != ns_null && retried[i]) printf("[rerun serially after a failed parallel attempt]\n");
        rewind(captures[i]);
        char buffer[16384];
        szt n;
        while ((n = fread(buffer, 1, sizeof(buffer), captures[i])) > 0) fwrite(buffer, 1, n, stdout);
        fclose(captures[i]);
        if (codes[i] == 0) { passed++; } else { failed++; }
        printf("-- %s: %s --\n", names[i], codes[i] == 0 ? "PASS" : "FAIL");
        free(names[i]);
    }
    free(jobs);
    free(captures);
    free(codes);
    free(retried);
    ns_array_free(names);

    printf("\nsuites: %d passed, %d failed\n", passed, failed);
    if (failed != 0) exit(1);
}
#endif

// Discover and run every `*_test.ns` file directly under `dir`.
static void ns_exec_test_dir(ns_str dir) {
    char **names = ns_null;
#if defined(_WIN32)
    ns_str pattern = ns_path_join(dir, ns_str_cstr("*_test.ns"));
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern.data, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (ns_is_test_name(fd.cFileName)) ns_array_push(names, strdup(fd.cFileName));
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR *d = opendir(dir.data);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != ns_null) {
            if (ns_is_test_name(e->d_name)) ns_array_push(names, strdup(e->d_name));
        }
        closedir(d);
    }
#endif

    i32 count = (i32)ns_array_length(names);
    if (count == 0) {
        ns_exit(1, "test", "no *_test.ns files under %.*s.\n", dir.len, dir.data);
    }
    qsort(names, count, sizeof(char *), ns_cstr_cmp);

#if !defined(_WIN32)
    i32 workers = ns_test_worker_count(count);
    if (workers > 1) {
        ns_exec_test_dir_parallel(dir, names, count, workers);
        return;
    }
#endif
    ns_exec_test_entries(dir, names, count);
}

// Resolve a project directory to the conventional test directory beside its
// ns.mod. An omitted path starts at cwd and may find a manifest in a parent;
// an explicit project directory must contain ns.mod itself so arbitrary test
// directories keep their existing meaning.
static ns_str ns_project_test_dir(ns_str path) {
    ns_str root = path;
    if (root.len == 0) root = ns_project_root(ns_getcwd());

    ns_str manifest = ns_path_join(root, ns_str_cstr("ns.mod"));
    ns_bool is_project = ns_file_exists(manifest);
    ns_str_free(manifest);
    if (!is_project) return ns_str_null;

    return ns_path_join(root, ns_str_cstr("test"));
}

void ns_exec_test(ns_str path) {
    ns_str test_dir = ns_project_test_dir(path);
    if (test_dir.data != ns_null) {
        if (!ns_is_dir(test_dir)) {
            // An explicit project path is a request to run its suite; a missing
            // directory is a failure, not a silent success (bare `ns test`
            // still tolerates a project without tests).
            if (path.len > 0) ns_exit(1, "test", "no test directory at %.*s.\n", test_dir.len, test_dir.data);
            ns_warn("test", "no test directory at %.*s\n", test_dir.len, test_dir.data);
            return;
        }
        ns_exec_test_dir(test_dir);
        return;
    }
    if (ns_is_dir(path)) {
        ns_exec_test_dir(path);
        return;
    }
    i32 code = ns_run_test_file(path);
    if (code != 0) exit(1);
}

// ---------------------------------------------------------------------------
// `ns lint [path]` / `ns lint_fix [path]`
// ---------------------------------------------------------------------------
// Rules come from the `[lint]` table of the nearest ns.mod, so a project owns
// its own style. A file argument lints that file; a directory - or no argument,
// meaning the current directory - lints every `.ns` source below it, honoring
// the manifest's `exclude`. Test sources are ordinary sources here.

static void ns_exec_lint(ns_str path, ns_bool fix) {
    const char *tag = fix ? "lint_fix" : "lint";
    ns_str target = path.len > 0 ? path : ns_getcwd();
    ns_bool directory = ns_is_dir(target);
    if (!directory && !ns_file_exists(target)) ns_exit(1, tag, "cannot read %.*s.\n", target.len, target.data);

    ns_str root = ns_str_null;
    ns_bool has_root = ns_find_project_root(target, &root);
    ns_lint_config cfg;
    ns_lint_config_default(&cfg);
    ns_str *excludes = ns_null;
    if (has_root) {
        ns_str manifest_path = ns_path_join(root, ns_str_cstr("ns.mod"));
        ns_str manifest = ns_os_read_file(manifest_path);
        ns_lint_config_from_manifest(&cfg, manifest);
        excludes = ns_manifest_values(manifest, "exclude");
        ns_str_free(manifest);
        ns_str_free(manifest_path);
    }

    ns_project_source *sources = ns_null;
    if (!directory) {
        ns_array_push(sources, ((ns_project_source){.path = target, .relative = ns_str_null}));
    } else {
        // Linting a project root follows the manifest's source directory; any
        // other directory is scanned as given.
        ns_str scan = target;
        ns_str relative = ns_str_cstr("");
        if (has_root && ns_str_equals(root, target)) {
            scan = ns_project_source_dir(root);
            ns_str source_value = ns_build_manifest_value(root, "source");
            if (source_value.data != ns_null && !ns_str_equals(source_value, ns_str_cstr("."))) relative = source_value;
        }
        ns_project_sources_scan(scan, relative, ns_str_cstr(""), excludes, &sources);
        qsort(sources, ns_array_length(sources), sizeof(ns_project_source), ns_project_source_cmp);
    }

    if (ns_array_length(sources) == 0) {
        ns_warn(tag, "no .ns sources under %.*s\n", target.len, target.data);
        ns_array_free(sources);
        return;
    }

    ns_lint_result result = {0};
    i32 rewritten = 0;
    for (i32 i = 0, count = (i32)ns_array_length(sources); i < count; i++) {
        ns_str file = sources[i].path;
        ns_str source = ns_os_read_file(file);
        if (source.data == ns_null) {
            ns_warn(tag, "cannot read %.*s\n", file.len, file.data);
            continue;
        }
        i32 first = (i32)ns_array_length(result.diagnostics);
        if (fix) {
            ns_str fixed = ns_lint_fix(&cfg, source, file, &result);
            if (fixed.data != ns_null) {
                ns_write_text_file(file, fixed);
                ns_array_free(fixed.data);
                rewritten++;
            }
        } else {
            ns_lint_source(&cfg, source, file, &result);
        }
        for (i32 d = first, n = (i32)ns_array_length(result.diagnostics); d < n; d++) {
            ns_lint_diagnostic_print(&result.diagnostics[d]);
        }
        ns_str_free(source);
    }

    i32 errors = 0, warnings = 0;
    for (i32 d = 0, n = (i32)ns_array_length(result.diagnostics); d < n; d++) {
        ns_lint_diagnostic *diagnostic = &result.diagnostics[d];
        if (diagnostic->fixed && fix) continue;
        if (diagnostic->severity == NS_LINT_ERROR) errors++;
        else warnings++;
    }

    if (fix) {
        ns_info(tag, "%d fixes in %d files; %d errors, %d warnings left in %d files.\n", result.fixed, rewritten, errors, warnings, result.files);
    } else if (errors == 0 && warnings == 0) {
        ns_info(tag, "%d files clean.\n", result.files);
    } else {
        ns_info(tag, "%d errors, %d warnings in %d files (%d fixable, run `ns lint_fix`).\n", errors, warnings, result.files, result.fixable);
    }

    ns_lint_result_free(&result);
    if (directory) {
        for (i32 i = 0, count = (i32)ns_array_length(sources); i < count; i++) {
            ns_str_free(sources[i].path);
            ns_str_free(sources[i].relative);
        }
    }
    for (i32 i = 0, count = (i32)ns_array_length(excludes); i < count; i++) ns_str_free(excludes[i]);
    ns_array_free(excludes);
    ns_array_free(sources);
    if (errors > 0) exit(1);
}

void ns_exec_eval(ns_str filename) {
    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) ns_exit(1, "ns", "empty file or folder %.*s.\n", filename.len, filename.data);
    ns_return_value ret_v = ns_eval(&vm, source, filename);
    if (ns_return_is_error(ret_v)) ns_return_assert(ret_v);
    ns_str ret = ns_fmt_value(&vm, ret_v.r);
    printf("%.*s\n", ret.len, ret.data);
    ns_str_free(ret);
}

// ---------------------------------------------------------------------------
// `ns --shader <target> file.ns [-o out] [--entry name] [--shader-bin]`
// ---------------------------------------------------------------------------

// A missing optional tool (-1) is distinct from a compiler diagnostic (1).
// Pass each filename as one argument on every host. In particular, POSIX
// single quotes are literal characters to Windows command-line parsers.
static i32 ns_shader_run_tool(char *const args[]) {
#if defined(_WIN32)
    wchar_t paths[32768], tool[64], exe[32768];
    DWORD size = GetEnvironmentVariableW(L"PATH", paths, 32768);
    if (!size || size >= 32768 || !MultiByteToWideChar(CP_UTF8, 0, args[0], -1, tool, 64)) return -1;
    size = SearchPathW(paths, tool, L".exe", 32768, exe, NULL);
    if (!size || size >= 32768) return -1;
    return ns_win_run_program(exe, args);
#else
    extern char **environ;
    pid_t pid;
    int result = posix_spawnp(&pid, args[0], NULL, NULL, args, environ);
    if (result) return result == ENOENT ? -1 : 1;
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return 1;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1;
#endif
}

// --shader-bin is best effort. Keep the generated source on tool failures.
static void ns_shader_compile_binary(ns_shader_target target, ns_str src_path, ns_str entry_name, ns_shader_stage stage) {
    ns_str out = ns_str_null;
    const char *tool;
    i32 result;
    switch (target) {
    case NS_SHADER_MSL: {
#if defined(NS_DARWIN)
        tool = "xcrun";
        ns_str air = ns_str_concat(src_path, ns_str_cstr(".air"));
        out = ns_str_concat(src_path, ns_str_cstr(".metallib"));
        char *compile[] = {"xcrun", "-sdk", "macosx", "metal", "-c", src_path.data, "-o", air.data, NULL};
        char *link[] = {"xcrun", "-sdk", "macosx", "metallib", air.data, "-o", out.data, NULL};
        result = ns_shader_run_tool(compile);
        if (!result) result = ns_shader_run_tool(link);
        ns_str_free(air);
        break;
#else
        ns_warn("shader", "metallib compilation needs the Apple toolchain; wrote source only.\n");
        return;
#endif
    }
    case NS_SHADER_GLSL_ES:
        ns_warn("shader", "WebGL2 compiles GLSL ES at runtime. Wrote source only.\n");
        return;
    case NS_SHADER_SPIRV:
        ns_warn("shader", "SPIR-V target already emits encoded SPIR-V words; wrote output only.\n");
        return;
    case NS_SHADER_GLSL_VULKAN: {
        tool = "glslc / glslangValidator";
        out = ns_str_concat(src_path, ns_str_cstr(".spv"));
        char *kind = stage == NS_SHADER_STAGE_VERTEX ? "-fshader-stage=vertex" :
                     stage == NS_SHADER_STAGE_COMPUTE ? "-fshader-stage=compute" : "-fshader-stage=fragment";
        char *glslc[] = {"glslc", kind, src_path.data, "-o", out.data, NULL};
        result = ns_shader_run_tool(glslc);
        if (result < 0) {
            char *validator[] = {"glslangValidator", "-V", src_path.data, "-o", out.data, NULL};
            result = ns_shader_run_tool(validator);
        }
        break;
    }
    case NS_SHADER_HLSL: {
        tool = "dxc";
        char *profile = stage == NS_SHADER_STAGE_VERTEX ? "vs_6_0" : stage == NS_SHADER_STAGE_COMPUTE ? "cs_6_0" : "ps_6_0";
        ns_str entry = ns_str_slice(entry_name, 0, entry_name.len);
        ns_str base = ns_str_concat(src_path, ns_str_cstr("."));
        ns_str suffix = ns_str_concat(entry, ns_str_cstr(".dxil"));
        out = ns_str_concat(base, suffix);
        char *dxc[] = {"dxc", "-O3", "-T", profile, "-E", entry.data, src_path.data, "-Fo", out.data, NULL};
        result = ns_shader_run_tool(dxc);
        ns_str_free(suffix);
        ns_str_free(base);
        ns_str_free(entry);
        break;
    }
    default: return;
    }
    if (result < 0) ns_warn("shader", "%s not found; wrote source only.\n", tool);
    else if (result != 0) ns_warn("shader", "%s compile failed for %.*s.\n", tool, src_path.len, src_path.data);
    else ns_info("shader", "binary %.*s\n", out.len, out.data);
    ns_str_free(out);
}

static void ns_shader_emit_output(ns_str output, ns_str suffix, ns_str src, ns_bool bin, ns_shader_target target, ns_str entry_name, ns_shader_stage stage) {
    if (output.len == 0) {
        printf("%.*s", src.len, src.data);
        if (bin) ns_warn("shader", "--shader-bin needs -o <path>; printed source only.\n");
        return;
    }
    ns_str path = suffix.len > 0 ? ns_str_concat(output, suffix) : output;
    ns_build_ensure_output_dir(path);
    ns_write_text_file(path, src);
    ns_info("shader", "wrote %.*s\n", path.len, path.data);
    if (bin) ns_shader_compile_binary(target, path, entry_name, stage);
}

void ns_exec_shader(ns_str filename, ns_str target_s, ns_str entry, ns_str output, ns_bool bin) {
    if (filename.len == 0) ns_exit(1, "shader", "no input file.\n");
    ns_shader_target target = ns_shader_target_from_str(target_s);
    if (target == NS_SHADER_TARGET_UNKNOWN) {
        ns_exit(1, "shader", "unknown target %.*s (expected msl | glsl | gles | hlsl | wgsl | spirv).\n", target_s.len, target_s.data);
    }

    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) ns_exit(1, "shader", "empty file or folder %.*s.\n", filename.len, filename.data);
    if (ns_str_ends_with(filename, ns_str_cstr(".wgsl"))) {
        ns_wgsl_options opts = {.entry_point = entry, .ns_abi = true};
        ns_return_str src = ns_wgsl_transpile(source, target, opts);
        if (ns_return_is_error(src)) ns_return_assert(src);
        ns_shader_stage stage = NS_SHADER_STAGE_COMPUTE;
        ns_str entry_name = ns_shader_entry_name(target, entry);
        ns_shader_emit_output(output, ns_str_null, src.r, bin, target, entry_name, stage);
        ns_array_free(src.r.data);
        return;
    }
    ns_return_bool ret = ns_ast_parse(&ctx, source, filename);
    if (ns_return_is_error(ret)) ns_return_assert(ret);
    ret = ns_vm_parse(&vm, &ctx); // runs `use` imports so simd structs resolve
    if (ns_return_is_error(ret)) ns_return_assert(ret);

    // entries: --entry name, otherwise every main-TU vs_*/fs_*/ps_*/cs_* fn
    ns_shader_entry_desc *entries = ns_null;
    for (i32 i = 0, l = (i32)ns_array_length(vm.symbols); i < l; ++i) {
        ns_symbol *s = &vm.symbols[i];
        if (s->type != NS_SYMBOL_FN || s->fn.fn.t.ref || s->fn.body == 0) continue;
        if (!(s->lib.len == 0 || ns_str_equals(s->lib, ns_str_cstr("main")))) continue;
        if (entry.len > 0) {
            if (!ns_str_equals(s->name, entry)) continue;
        } else if (!(ns_str_starts_with(s->name, ns_str_cstr("vs_")) || ns_str_starts_with(s->name, ns_str_cstr("fs_")) ||
                     ns_str_starts_with(s->name, ns_str_cstr("ps_")) || ns_str_starts_with(s->name, ns_str_cstr("cs_")))) {
            continue;
        }
        ns_shader_stage stage = ns_shader_stage_infer(&vm, &ctx, i);
        if (stage == NS_SHADER_STAGE_AUTO) {
            ns_exit(1, "shader", "cannot infer the stage of %.*s; name it vs_*/fs_*/cs_* or adjust its signature.\n", s->name.len, s->name.data);
        }
        ns_array_push(entries, ((ns_shader_entry_desc){.fn_index = i, .stage = stage}));
    }
    if (ns_array_length(entries) == 0) {
        if (entry.len > 0) ns_exit(1, "shader", "entry fn %.*s not found.\n", entry.len, entry.data);
        ns_exit(1, "shader", "no shader entry fns found (name them vs_*/fs_*/ps_*/cs_* or pass --entry).\n");
    }

    if (target == NS_SHADER_GLSL_VULKAN || target == NS_SHADER_GLSL_ES || target == NS_SHADER_SPIRV) {
        // GLSL and SPIR-V emit one source per stage.
        for (i32 i = 0, l = (i32)ns_array_length(entries); i < l; ++i) {
            ns_symbol *s = &vm.symbols[entries[i].fn_index];
            ns_return_str src = ns_shader_transpile_program(&vm, &ctx, &entries[i], 1, target);
            if (ns_return_is_error(src)) ns_return_assert(src);
            ns_str suffix = entries[i].stage == NS_SHADER_STAGE_VERTEX ? ns_str_cstr(".vert")
                            : entries[i].stage == NS_SHADER_STAGE_COMPUTE ? ns_str_cstr(".comp")
                                                                         : ns_str_cstr(".frag");
            if (output.len == 0 && l > 1) printf("// ---- %.*s ----\n", s->name.len, s->name.data);
            ns_shader_emit_output(output, suffix, src.r, bin, target, ns_shader_entry_name(target, s->name), entries[i].stage);
            ns_array_free(src.r.data);
        }
    } else {
        ns_return_str src = ns_shader_transpile_program(&vm, &ctx, entries, (i32)ns_array_length(entries), target);
        if (ns_return_is_error(src)) ns_return_assert(src);
        ns_shader_emit_output(output, ns_str_null, src.r, bin && target == NS_SHADER_MSL, target, ns_str_null, NS_SHADER_STAGE_AUTO);
        if (bin && target == NS_SHADER_HLSL) {
            if (output.len == 0) {
                ns_warn("shader", "--shader-bin needs -o <path>; printed source only.\n");
            } else {
                // dxc compiles per entry point
                for (i32 i = 0, l = (i32)ns_array_length(entries); i < l; ++i) {
                    ns_symbol *s = &vm.symbols[entries[i].fn_index];
                    ns_shader_compile_binary(target, output, ns_shader_entry_name(target, s->name), entries[i].stage);
                }
            }
        }
        ns_array_free(src.r.data);
    }
    ns_array_free(entries);
}

void ns_exec_repl() {
    ns_repl(&vm);
}

static void ns_setenv(const char *name, const char *value) {
#if defined(_WIN32)
    wchar_t key[64], text[32768];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, key, 64) && MultiByteToWideChar(CP_UTF8, 0, value, -1, text, 32768))
        _wputenv_s(key, text);
#else
    setenv(name, value, 1);
#endif
}

// `os` has no argv, so `ns run` / `ns profile` publish program arguments as
// NS_ARGC plus NS_ARG0, NS_ARG1, ... which a script reads through `os_env`.
static void ns_publish_program_args(i32 argc, i8 **argv) {
    // A nested run (e.g. from nsc) can inherit a longer argument vector.
    // Do not expose the caller's remaining arguments to the guest.
    for (i32 i = argc; ; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "NS_ARG%d", i);
        if (!getenv(name)) break;
#if defined(_WIN32)
        _putenv_s(name, "");
#else
        unsetenv(name);
#endif
    }
    char count_buf[16];
    snprintf(count_buf, sizeof(count_buf), "%d", argc);
    ns_setenv("NS_ARGC", count_buf);
    for (i32 i = 0; i < argc; i++) {
        char name[32];
        snprintf(name, sizeof(name), "NS_ARG%d", i);
        ns_setenv(name, argv && argv[i] ? argv[i] : "");
    }
}

// ---------------------------------------------------------------------------
// `ns <word> [args...]`: installed nscode apps
// ---------------------------------------------------------------------------

// The first words parse_options reads as commands. Any other first word that
// names no file is looked up as an installed app before it fails as a script.
static const char *ns_command_words[] = {
    "run", "test", "check", "build", "clean", "project", "init", "create", "update",
    "upgrade", "profile", "lint", "lint_fix", "lint-fix", "cook",
};

#if !defined(_WIN32)
#define NS_APP_PATH_MAX 4096

// What `ns <word>` opens: a compiled app (a Darwin bundle, whose program is
// `exe`, or an executable file) or, without one, an app's source project.
typedef struct ns_app_hit {
    char exe[NS_APP_PATH_MAX];
    char bundle_path[NS_APP_PATH_MAX];
    ns_bool bundle;
    ns_bool source;
} ns_app_hit;

static ns_bool ns_app_executable_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

#if defined(NS_DARWIN)
// The program of a Darwin bundle: Contents/MacOS/<name>, else the first
// executable there (an app's program is named after its manifest).
static ns_bool ns_app_bundle_executable(const char *bundle, const char *name, char *out) {
    char macos[NS_APP_PATH_MAX];
    snprintf(macos, sizeof(macos), "%s/Contents/MacOS", bundle);
    snprintf(out, NS_APP_PATH_MAX, "%s/%s", macos, name);
    if (ns_app_executable_file(out)) return true;
    DIR *dir = opendir(macos);
    if (!dir) return false;
    ns_bool found = false;
    struct dirent *entry;
    while (!found && (entry = readdir(dir)) != ns_null) {
        if (entry->d_name[0] == '.') continue;
        snprintf(out, NS_APP_PATH_MAX, "%s/%s", macos, entry->d_name);
        found = ns_app_executable_file(out);
    }
    closedir(dir);
    return found;
}
#endif

// Look for ns_<word>, then <word>: compiled beside this ns (where `make` and
// `make install` put every nscode app), then as a source project under the
// install share directory or the checkout's nscode directory.
static ns_bool ns_app_find(const char *word, ns_app_hit *hit) {
    ns_str self = ns_project_current_executable();
    if (self.data == ns_null) return false;
    ns_str bin = ns_path_dirname_safe(self);
    ns_str root = ns_path_parent(bin);
    char names[2][NS_APP_PATH_MAX];
    snprintf(names[0], sizeof(names[0]), "ns_%s", word);
    snprintf(names[1], sizeof(names[1]), "%s", word);
    char path[NS_APP_PATH_MAX];
    ns_bool found = false;
    memset(hit, 0, sizeof(*hit));
    for (i32 i = 0; i < 2 && !found; i++) {
#if defined(NS_DARWIN)
        snprintf(path, sizeof(path), "%.*s/%s.app", bin.len, bin.data, names[i]);
        if (ns_is_dir(ns_str_cstr(path)) && ns_app_bundle_executable(path, names[i], hit->exe)) {
            snprintf(hit->bundle_path, sizeof(hit->bundle_path), "%s", path);
            hit->bundle = true;
            found = true;
            break;
        }
#endif
        // A path too long for the buffer names nothing that can be found.
        if (snprintf(path, sizeof(path), "%.*s/%s", bin.len, bin.data, names[i]) >= (i32)sizeof(path)) continue;
        // `ns ns` must not start this executable again.
        if (ns_app_executable_file(path) && strcmp(path, self.data) != 0) {
            snprintf(hit->exe, sizeof(hit->exe), "%s", path);
            found = true;
        }
    }
#if defined(NS_DARWIN)
    if (!found) {
        const char *env_apps = getenv("NS_APP_INSTALL_DIR");
        ns_str home = ns_path_home();
        ns_str user_apps = home.data != ns_null ? ns_path_join(home, ns_str_cstr("Applications")) : ns_str_null;
        ns_str app_dirs[3];
        i32 app_dir_count = 0;
        if (env_apps != ns_null && env_apps[0] != '\0') {
            app_dirs[app_dir_count++] = ns_str_cstr((char *)env_apps);
        }
        app_dirs[app_dir_count++] = ns_str_cstr("/Applications");
        if (user_apps.data != ns_null) {
            app_dirs[app_dir_count++] = user_apps;
        }
        for (i32 d = 0; d < app_dir_count && !found; d++) {
            for (i32 i = 0; i < 2 && !found; i++) {
                if (snprintf(path, sizeof(path), "%.*s/%s.app", app_dirs[d].len, app_dirs[d].data, names[i]) >= (i32)sizeof(path)) continue;
                if (ns_is_dir(ns_str_cstr(path)) && ns_app_bundle_executable(path, names[i], hit->exe)) {
                    snprintf(hit->bundle_path, sizeof(hit->bundle_path), "%s", path);
                    hit->bundle = true;
                    found = true;
                }
            }
        }
        ns_str_free(user_apps);
        ns_str_free(home);
    }
#endif
    const char *sources[2] = {"share/nscode", "nscode"};
    for (i32 i = 0; i < 2 && !found; i++) {
        for (i32 j = 0; j < 2 && !found; j++) {
            if (snprintf(path, sizeof(path), "%.*s/%s/%s/ns.mod", root.len, root.data, sources[j], names[i]) >= (i32)sizeof(path)) continue;
            if (ns_file_exists(ns_str_cstr(path)) &&
                snprintf(hit->exe, sizeof(hit->exe), "%.*s/%s/%s", root.len, root.data, sources[j], names[i]) < (i32)sizeof(hit->exe)) {
                hit->source = true;
                found = true;
            }
        }
    }
    ns_str_free(root);
    ns_str_free(bin);
    ns_str_free(self);
    return found;
}

// Open `argv[0]` as an installed app with the rest of argv as its arguments,
// or return -1 when no app has that name. An app bundle enters its own
// resource directory, so an argument naming an existing path travels
// absolute. The arguments are also published as NS_ARGC / NS_ARG0... for an
// ns program, which reads them through os_env.
static i32 ns_exec_installed_app(i32 argc, i8 **argv) {
    const char *word = argv[0];
    if (!word || !word[0] || word[0] == '-' || strchr(word, '/') != ns_null) return -1;
    for (size_t i = 0; i < sizeof(ns_command_words) / sizeof(ns_command_words[0]); i++) {
        if (strcmp(word, ns_command_words[i]) == 0) return -1;
    }
    struct stat st;
    if (stat(word, &st) == 0) return -1;
    ns_app_hit hit;
    if (!ns_app_find(word, &hit)) return -1;

    i32 count = argc - 1;
    i8 **args = (i8 **)calloc((size_t)argc + 1, sizeof(i8 *));
    if (!args) return -1;
    args[0] = hit.exe;
    for (i32 i = 0; i < count; i++) {
        char resolved[NS_APP_PATH_MAX];
        const char *arg = argv[i + 1];
        args[i + 1] = arg[0] != '-' && realpath(arg, resolved) ? strdup(resolved) : strdup(arg);
    }
    ns_publish_program_args(count, args + 1);
    // An inherited NS_ARGn past the count would read as an argument.
    for (i32 i = count; i < 64; i++) {
        char name[32];
        snprintf(name, sizeof(name), "NS_ARG%d", i);
        unsetenv(name);
    }
    i32 code = 0;
    if (hit.source) {
        ns_info("app", "running %s\n", hit.exe);
        ns_configure_vm_runtime_paths(&vm);
        ns_exec_run(ns_str_cstr(hit.exe), 0, false, true);
    } else if (hit.bundle) {
        // A windowed app detaches so `ns` returns at once.
        ns_info("app", "opening %s\n", hit.exe);
#if defined(NS_DARWIN)
        char plist_path[NS_APP_PATH_MAX + 32];
        snprintf(plist_path, sizeof(plist_path), "%s/Contents/Info.plist", hit.bundle_path);
        if (hit.bundle_path[0] && ns_file_exists(ns_str_cstr(plist_path))) {
            // Launch real macOS .app bundles through LaunchServices so macOS
            // TCC attributes Accessibility / Screen Recording permissions to the
            // bundle itself rather than the caller's terminal.
            i32 env_count = 1 + count;
            size_t open_cap = (size_t)(3 + env_count * 2 + (count > 0 ? 1 + count : 0) + 1);
            i8 **open_argv = (i8 **)calloc(open_cap, sizeof(i8 *));
            i8 **env_strs = (i8 **)calloc((size_t)env_count, sizeof(i8 *));
            if (!open_argv || !env_strs) {
                free(open_argv);
                free(env_strs);
                code = 1;
            } else {
                i32 idx = 0;
                open_argv[idx++] = (i8 *)"/usr/bin/open";
                open_argv[idx++] = (i8 *)"-n";
                open_argv[idx++] = hit.bundle_path;

                char argc_buf[64];
                snprintf(argc_buf, sizeof(argc_buf), "NS_ARGC=%d", count);
                env_strs[0] = strdup(argc_buf);
                open_argv[idx++] = (i8 *)"--env";
                open_argv[idx++] = env_strs[0];
                for (i32 i = 0; i < count; i++) {
                    size_t len = strlen(args[i + 1]) + 32;
                    env_strs[1 + i] = (i8 *)malloc(len);
                    snprintf(env_strs[1 + i], len, "NS_ARG%d=%s", i, args[i + 1]);
                    open_argv[idx++] = (i8 *)"--env";
                    open_argv[idx++] = env_strs[1 + i];
                }
                if (count > 0) {
                    open_argv[idx++] = (i8 *)"--args";
                    for (i32 i = 0; i < count; i++) {
                        open_argv[idx++] = args[i + 1];
                    }
                }
                open_argv[idx] = ns_null;

                pid_t pid = fork();
                if (pid == 0) {
                    execv("/usr/bin/open", (char *const *)open_argv);
                    _exit(127);
                }
                int status = 0;
                if (pid < 0 || waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                    ns_warn("app", "failed to launch %s\n", hit.bundle_path);
                    code = 1;
                }
                for (i32 i = 0; i < env_count; i++) free(env_strs[i]);
                free(env_strs);
                free(open_argv);
            }
        } else {
#endif
        pid_t pid = fork();
        if (pid == 0) {
            if (fork() > 0) _exit(0);
            setsid();
            execv(hit.exe, (char *const *)args);
            _exit(127);
        }
        int status = 0;
        if (pid < 0 || waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            ns_warn("app", "failed to launch %s\n", hit.exe);
            code = 1;
        }
#if defined(NS_DARWIN)
        }
#endif
    } else {
        // A command-line app takes this process, its terminal and exit code.
        fflush(stdout);
        execv(hit.exe, (char *const *)args);
        ns_warn("app", "failed to run %s: %s\n", hit.exe, strerror(errno));
        code = 127;
    }
    for (i32 i = 1; i <= count; i++) free(args[i]);
    free(args);
    return code;
}
#else
static void ns_win_cmd_append(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t ncap = *cap ? *cap : 256;
        while (ncap < *len + n + 1) ncap *= 2;
        char *grown = (char *)realloc(*buf, ncap);
        if (!grown) return;
        *buf = grown;
        *cap = ncap;
    }
    if (n > 0) memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
}

static void ns_win_cmd_quote(char **buf, size_t *len, size_t *cap, const char *arg) {
    size_t alen = arg ? strlen(arg) : 0;
    ns_bool need_quote = (alen == 0);
    for (size_t i = 0; i < alen; i++) {
        if (arg[i] == ' ' || arg[i] == '\t' || arg[i] == '"') { need_quote = true; break; }
    }
    if (!need_quote) {
        ns_win_cmd_append(buf, len, cap, arg, alen);
        return;
    }
    ns_win_cmd_append(buf, len, cap, "\"", 1);
    for (size_t i = 0; i < alen; i++) {
        size_t bs = 0;
        while (i < alen && arg[i] == '\\') { bs++; i++; }
        if (i == alen) {
            for (size_t k = 0; k < bs * 2; k++) ns_win_cmd_append(buf, len, cap, "\\", 1);
            break;
        } else if (arg[i] == '"') {
            for (size_t k = 0; k < bs * 2 + 1; k++) ns_win_cmd_append(buf, len, cap, "\\", 1);
            ns_win_cmd_append(buf, len, cap, "\"", 1);
        } else {
            for (size_t k = 0; k < bs; k++) ns_win_cmd_append(buf, len, cap, "\\", 1);
            ns_win_cmd_append(buf, len, cap, &arg[i], 1);
        }
    }
    ns_win_cmd_append(buf, len, cap, "\"", 1);
}

static i32 ns_exec_installed_app(i32 argc, i8 **argv) {
    const char *word = argv[0];
    if (!word || !word[0] || word[0] == '-' || strchr(word, '/') != ns_null || strchr(word, '\\') != ns_null) {
        return -1;
    }
    for (size_t i = 0; i < sizeof(ns_command_words) / sizeof(ns_command_words[0]); i++) {
        if (strcmp(word, ns_command_words[i]) == 0) return -1;
    }
    wchar_t file[4096];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, word, -1, file, 4096) &&
        GetFileAttributesW(file) != INVALID_FILE_ATTRIBUTES) return -1;

    ns_str self = ns_project_current_executable();
    if (self.data == ns_null) return -1;
    ns_str bin = ns_path_dirname_safe(self);
    ns_str root = ns_path_parent(bin);

    char names[2][512];
    snprintf(names[0], sizeof(names[0]), "ns_%s", word);
    snprintf(names[1], sizeof(names[1]), "%s", word);

    char exe[4096] = {0};
    char share_dir[4096] = {0};
    ns_bool is_exe = false;
    ns_bool is_cmd = false;
    ns_bool is_source = false;

    for (i32 i = 0; i < 2 && !is_exe && !is_cmd; i++) {
        char candidate[4096];
        snprintf(candidate, sizeof(candidate), "%.*s\\%s.exe", bin.len, bin.data, names[i]);
        if (_stricmp(candidate, self.data) != 0 && ns_file_exists(ns_str_cstr(candidate))) {
            snprintf(exe, sizeof(exe), "%s", candidate);
            snprintf(share_dir, sizeof(share_dir), "%.*s\\share\\nscode\\%s", root.len, root.data, names[i]);
            is_exe = true;
            break;
        }
        snprintf(candidate, sizeof(candidate), "%.*s\\%s.cmd", bin.len, bin.data, names[i]);
        if (ns_file_exists(ns_str_cstr(candidate))) {
            snprintf(exe, sizeof(exe), "%s", candidate);
            is_cmd = true;
            break;
        }
    }

    if (!is_exe && !is_cmd) {
        const char *sources[2] = {"share\\nscode", "nscode"};
        for (i32 i = 0; i < 2 && !is_source; i++) {
            for (i32 j = 0; j < 2 && !is_source; j++) {
                char mod[4096];
                snprintf(mod, sizeof(mod), "%.*s\\%s\\%s\\ns.mod", root.len, root.data, sources[j], names[i]);
                if (ns_file_exists(ns_str_cstr(mod))) {
                    snprintf(exe, sizeof(exe), "%.*s\\%s\\%s", root.len, root.data, sources[j], names[i]);
                    is_source = true;
                }
            }
        }
    }

    ns_str_free(root);
    ns_str_free(bin);
    ns_str_free(self);

    if (!is_exe && !is_cmd && !is_source) return -1;

    i32 count = argc - 1;
    char **resolved = (char **)calloc((size_t)(count > 0 ? count : 1), sizeof(char *));
    if (!resolved) return 1;
    for (i32 i = 0; i < count; i++) {
        const char *arg = argv[i + 1];
        wchar_t full[4096];
        char utf8[4096];
        // Match the POSIX launcher. Only existing paths are made absolute,
        // and an empty argument stays empty even on a drive root.
        if (arg && *arg && *arg != '-' &&
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, arg, -1, file, 4096)) {
            DWORD n = GetFullPathNameW(file, 4096, full, NULL);
            if (n && n < 4096 && GetFileAttributesW(full) != INVALID_FILE_ATTRIBUTES &&
                WideCharToMultiByte(CP_UTF8, 0, full, -1, utf8, sizeof(utf8), NULL, NULL)) arg = utf8;
        }
        resolved[i] = _strdup(arg ? arg : "");
        if (!resolved[i]) {
            while (i > 0) free(resolved[--i]);
            free(resolved);
            return 1;
        }
    }

    ns_publish_program_args(count, resolved);
    for (i32 i = count; i < 64; i++) {
        char envname[32];
        snprintf(envname, sizeof(envname), "NS_ARG%d", i);
        SetEnvironmentVariableA(envname, NULL);
    }

    i32 code = 0;
    if (is_source) {
        ns_info("app", "running %s\n", exe);
        ns_configure_vm_runtime_paths(&vm);
        ns_exec_run(ns_str_cstr(exe), 0, false, true);
    } else {
        char *cmdline = NULL;
        size_t clen = 0, ccap = 0;
        if (is_cmd) {
            ns_win_cmd_quote(&cmdline, &clen, &ccap, "cmd.exe");
            ns_win_cmd_append(&cmdline, &clen, &ccap, " /c ", 4);
        }
        ns_win_cmd_quote(&cmdline, &clen, &ccap, exe);
        for (i32 i = 0; i < count; i++) {
            ns_win_cmd_append(&cmdline, &clen, &ccap, " ", 1);
            ns_win_cmd_quote(&cmdline, &clen, &ccap, resolved[i]);
        }

        // Launch resource-heavy apps (like ns_vision) inside their share directory
        // so relative assets/ lookups succeed; keep caller cwd for editors (ns_lens).
        const char *cwd = NULL;
        if (is_exe && share_dir[0]) {
            char assets_dir[4096];
            snprintf(assets_dir, sizeof(assets_dir), "%s\\assets", share_dir);
            if (ns_is_dir(ns_str_cstr(assets_dir))) cwd = share_dir;
        }

        wchar_t command[32768], working_dir[4096];
        STARTUPINFOW si = {0};
        PROCESS_INFORMATION pi = {0};
        si.cb = sizeof(si);
        if (!cmdline || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, cmdline, -1, command, 32768) ||
            (cwd && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, cwd, -1, working_dir, 4096)) ||
            !CreateProcessW(NULL, command, NULL, NULL, TRUE, 0, NULL, cwd ? working_dir : NULL, &si, &pi)) {
            ns_warn("app", "failed to launch %s\n", exe);
            code = 1;
        } else {
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD exit_code = 0;
            if (GetExitCodeProcess(pi.hProcess, &exit_code)) code = (i32)exit_code;
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        free(cmdline);
    }

    for (i32 i = 0; i < count; i++) free(resolved[i]);
    free(resolved);
    return code;
}
#endif

static ns_str ns_frame_msl(ns_str name, ns_shader_stage stage) {
    i32 fn = -1;
    for (i32 i = 0; i < (i32)ns_array_length(vm.symbols); i++) {
        ns_symbol *s = &vm.symbols[i];
        if (s->type != NS_SYMBOL_FN || s->fn.fn.t.ref || !s->fn.body || !ns_str_equals(name, s->name)) continue;
        fn = i;
        if (!s->lib.len || ns_str_equals(s->lib, ns_str_cstr("main"))) break;
    }
    if (fn < 0) ns_exit(1, "shader", "missing Frame entry %.*s\n", name.len, name.data);
    // An SDK shader's AST indices and line map belong to its own module.
    ns_ast_ctx *unit = vm.symbols[fn].fn.ctx;
    ns_return_str msl = ns_shader_transpile(&vm, unit ? unit : &ctx, fn, NS_SHADER_MSL, stage);
    if (ns_return_is_error(msl)) ns_return_assert(msl);
    return msl.r;
}

// nsc selects the source set and the shader stages. Only Frame captures
// need ns_shader's source locations and Metal instrumentation. Parse the
// original files together once, without compiling or running the host app.
static i32 ns_nsc_frame(i32 argc, i8 **argv) {
    // --nsc-frame <output> <stage digit><name> ... -- <sources> ... <entry>
    i32 split = 3;
    while (split < argc && strcmp(argv[split], "--")) split++;
    i32 count = split - 3;
    i32 first = split + 1;
    if (count <= 0 || first >= argc || !ns_shader_mesh_enabled()) return 1;
    ns_configure_vm_runtime_paths(&vm);
    ns_linker lk = {.project_all = true};
    for (i32 i = first; i < argc; i++) {
        ns_array_push(lk.local_names, ns_project_module_name(ns_str_cstr(argv[i])));
    }
    for (i32 i = first; i < argc; i++) {
        ns_str path = ns_str_cstr(argv[i]);
        ns_str text = ns_os_read_file(path);
        if (!text.data) ns_exit(1, "shader", "cannot read %s\n", argv[i]);
        ns_link_source(&lk, text, path);
        ns_str_free(text);
    }
    ns_str source = ns_link_finish(&lk, &ctx.line_map, ns_null);
    ns_return_bool ret = ns_ast_parse(&ctx, source, ns_str_cstr(argv[argc - 1]));
    if (ns_return_is_error(ret)) ns_return_assert(ret);
    ret = ns_vm_parse(&vm, &ctx);
    if (ns_return_is_error(ret)) ns_return_assert(ret);

    // NSSHDR v2, one contiguous source slice per instrumented entry.
    u32 pool = 24 + 36 * count;
    u32 *header = ns_malloc(pool);
    memcpy(header, "NSSHDR\0\2", 8);
    header[2] = header[3] = count;
    header[4] = pool;
    ns_str *texts = ns_malloc(count * sizeof(ns_str));
    u32 pos = 0;
    for (i32 i = 0; i < count; i++) {
        i8 *spec = argv[3 + i];
        if (*spec < '1' || *spec > '3') return 1;
        ns_shader_stage stage = (ns_shader_stage)(*spec - '0');
        ns_str name = ns_str_cstr(spec + 1);
        texts[i] = ns_frame_msl(name, stage);
        if ((u64)pool + pos + name.len + texts[i].len > INT32_MAX) return 1;
        u32 *entry = header + 6 + 7 * i;
        entry[0] = NS_SHADER_MSL;
        entry[1] = stage;
        entry[2] = pos;
        entry[3] = name.len;
        entry[4] = i;
        entry[5] = 1;
        entry[6] = texts[i].len;
        pos += name.len;
        u32 *slice = header + 6 + count * 7 + i * 2;
        slice[0] = pos;
        slice[1] = texts[i].len;
        pos += texts[i].len;
    }
    header[5] = pool + pos;
    FILE *file = ns_os_fopen(argv[2], "wb");
    if (!file) return 1;
    ns_bool ok = fwrite(header, 1, pool, file) == pool;
    for (i32 i = 0; i < count && ok; i++) {
        u32 len = header[6 + 7 * i + 3];
        ok = fwrite(argv[3 + i] + 1, 1, len, file) == len &&
             fwrite(texts[i].data, 1, texts[i].len, file) == (size_t)texts[i].len;
    }
    for (i32 i = 0; i < count; i++) ns_array_free(texts[i].data);
    ns_free(texts);
    ns_free(header);
    return fclose(file) == 0 && ok ? 0 : 1;
}

static i32 ns_cli_main(i32 argc, i8 **argv) {
    if (argc > 1 && !strcmp(argv[1], "--nsc-frame")) return ns_nsc_frame(argc, argv);
#ifdef NS_INCREMENTAL_DARWIN
    if (argc >= 4 && !strcmp(argv[1], "--input-digests")) {
        int hits, hashed;
        char *hex = ns_malloc((size_t)(argc - 3) * 64 + 1);
        ns_bool ok = ns_build_input_digests(argv[2], argv + 3, argc - 3, hex, &hits, &hashed);
        if (ok) printf("%s\ninput digests hits=%d hashed=%d\n", hex, hits, hashed);
        ns_free(hex);
        return ok ? 0 : 1;
    }
#endif
    if (argc == 2 && strcmp(argv[1], "--nsc-help") == 0) {
        ns_help(true);
        return 0;
    }
    if (argc >= 5 && strcmp(argv[1], "--nsc-host") == 0 && strcmp(argv[4], "--cpu") == 0) {
        // Hybrid nsc builds pass these paths directly to the child on
        // Windows. A dash denotes an absent file in the argv protocol.
        ns_setenv("NS_SHADER_BUNDLE", strcmp(argv[2], "-") ? argv[2] : "");
        ns_setenv("NS_NCPU_SKIP", strcmp(argv[3], "-") ? argv[3] : "");
        argc -= 3;
        argv += 3;
    }
    if (argc >= 4 && strcmp(argv[1], "--nsc-web") == 0) {
        // The project compiler has already linked and checked the Web
        // target and compiled its WGSL. Share Wasm emission and serving.
        ns_setenv("NS_SHADER_BUNDLE", argv[2]);
        ns_web_nsc = true;
        argc -= 2;
        argv += 2;
    }
    if (argc > 1 && strcmp(argv[1], "cook") == 0) {
        ns_configure_vm_runtime_paths(&vm);
        return ns_cook_command(argc - 2, (const char **)(argv + 2));
    }
    if (argc > 1) {
        i32 code = ns_exec_installed_app(argc - 1, argv + 1);
        if (code >= 0) return code;
    }
    ns_compile_option_t option = parse_options(argc, argv);

    if (ns_require_native && !option.run) ns_exit(1, "usage", "--require-native is for ns run only.\n");
    if (option.show_help) {
        ns_help(false); return 0;
    }

    if (option.show_version) {
        ns_version(); return 0;
    }

    if (option.positional_count > 1) {
        ns_exit(1, "usage", "too many input paths; expected at most one. See `ns --help`.\n");
    }

    if (option.run || option.profile_cmd || option.test) {
        ns_publish_program_args(option.program_argc, option.program_argv);
    }

    if (option.profile) {
        ns_profile_begin(argc, argv);
    }

    if (option.debug_session.len > 0) {
        if (!option.run) ns_exit(1, "usage", "--debug-session requires ns run.\n");
        ns_setenv("NS_DEBUG_SESSION", option.debug_session.data);
    }
    ns_setenv("NS_LENS_NS", ns_project_current_executable().data);
    ns_configure_vm_runtime_paths(&vm);

    if (option.profile_cmd) {
        ns_exec_run(option.filename, option.port, option.port_set, false);
    } else if (option.run) {
        ns_cli_cpu = option.cpu;
        ns_exec_run(option.filename, option.port, option.port_set, true);
    } else if (option.test) {
        ns_cli_cpu = option.cpu;
        ns_exec_test(option.filename);
    } else if (option.check) {
        ns_exec_check(option.filename, option.build_target, option.check_json);
    } else if (option.build) {
        if (option.build_target.len > 0) {
            ns_cli_build_target = option.build_target;
            ns_cli_build_target_set = true;
        }
        f64 build_start = ns_build_profile_begin("build");
        if (option.cpu) option.build_kind = NS_BUILD_CPU;
        ns_exec_build(option.filename, option.output, option.build_kind, option.force);
        ns_build_profile_end("build", build_start);
    } else if (option.clean) {
        ns_exec_clean(option.filename);
    } else if (option.project) {
        ns_exec_project(option.filename);
    } else if (option.init) {
        ns_exec_init(option.filename);
    } else if (option.create) {
        ns_exec_create(option.filename);
    } else if (option.update) {
        ns_exec_update(option.filename);
    } else if (option.upgrade) {
        if (option.positional_count > 0) {
            ns_exit(1, "usage", "upgrade takes no path; use --version or --force.\n");
        }
        ns_exec_upgrade(option.upgrade_version, option.force, option.upgrade_core);
    } else if (option.lint) {
        ns_exec_lint(option.filename, option.lint_fix);
    } else if (option.tokenize_only) {
        ns_exec_tokenize(option.filename);
    } else if (option.ast_only) {
        ns_exec_ast(option.filename);
        ns_mem_status();
    } else if (option.shader_only) {
        ns_exec_shader(option.filename, option.shader_target, option.entry, option.output, option.shader_bin);
    } else if (option.ssa_only) {
        ns_exec_ssa(option.filename);
    } else if (option.aarch_only) {
        ns_exec_aarch(option.filename);
    } else if (option.amd64_only) {
        ns_exec_amd64(option.filename);
    } else if (option.macho_obj_only) {
        ns_exec_macho_object(option.filename, option.output, option.embed_main, option.strtab, option.macho_platform);
    } else if (option.elf_obj_only) {
        ns_exec_elf_object(option.filename, option.output, option.strtab);
    } else if (option.wasm_only) {
        ns_exec_wasm(option.filename, option.output);
    } else if (option.pe_only) {
        ns_exec_pe(option.filename, option.output);
    } else if (option.cpu_dis) {
        ns_exec_cpu_dis(option.filename);
    } else if (option.cpu) {
        ns_exec_cpu(option.filename, option.output);
    } else if (option.symbol_only) {
        ns_exec_symbol(option.filename);
    } else {
        if (option.filename.len == 0) {
            ns_version();
            ns_exec_repl();
        } else {
            ns_exec_eval(option.filename);
        }
    }
    if (option.profile) ns_profile_emit(ns_profile_start_ms, argc, argv);
    return 0;
}

#if defined(_WIN32) && defined(_MSC_VER)
// The CRT's narrow argv has already replaced characters outside the
// process code page. Keep absolute NSCPU image paths and user args UTF-8.
int wmain(int argc, wchar_t **wide) {
    i8 **argv = calloc((size_t)argc + 1, sizeof(*argv));
    if (!argv) return 1;
    int result = 1;
    for (int i = 0; i < argc; ++i) {
        int len = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, NULL, 0, NULL, NULL);
        if (!len || !(argv[i] = malloc((size_t)len))) goto done;
        if (!WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, argv[i], len, NULL, NULL)) goto done;
    }
    result = ns_cli_main(argc, argv);
done:
    for (int i = 0; i < argc; ++i) free(argv[i]);
    free(argv);
    return result;
}
#else
i32 main(i32 argc, i8 **argv) {
    return ns_cli_main(argc, argv);
}
#endif
