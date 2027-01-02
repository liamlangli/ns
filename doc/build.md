# Build

## macOS and Linux

On macOS, Xcode Command Line Tools (`clang` and the Apple frameworks) are
required.

On Linux, use an installed NS SDK to prepare the build dependencies. Set
`NS_BOOTSTRAP` to its executable when it is outside PATH. A source-only
bootstrap needs GCC, Make, libffi and readline development headers first.

```sh
make deps
```

This runs `scripts/install_linux_deps.ns`, which installs `build-essential`,
`libreadline-dev`, `libffi-dev`, `libpng-dev`,
`libjpeg-dev`, and the Wayland/Vulkan headers needed by the `view` and
`gpu` modules. With passwordless `sudo` it uses `apt-get`; otherwise it extracts
the `-dev` packages into `~/.local/ns-deps` (override with `NS_LINUX_DEPS`).

Optional third-party sources can be fetched with:

```sh
make zlib
```

Common `make` targets and options:

```sh
make                     # build ns, feature modules, and (on macOS) apps
make install             # install SDK into ~/.ns (override NS_HOME); on macOS,
                         # .app bundles go into /Applications (override NS_APP_INSTALL_DIR)
make NS_DEBUG=0          # release build (-Os)
make V=1                 # echo full compiler and linker commands
make test                # run the test suite
make check-ns-scripts    # check workflow entry points for Shell and Python scripts
make check-no-node       # run just the repository-wide Node.js/npm dependency check
make clean               # remove bin/ except bin/ns_lens
make xc                  # macOS/iOS XCFramework
make ios_static          # iOS static libraries
make cross-linux         # Linux x86_64 feature modules for cross-compilation
```

The Wasm tests use the SDK to start headless Chrome or Chromium in a
temporary profile. Set `CHROME` to its executable if needed. To include
device readback tests, run `make test NS_WEBGPU_CHROME="$CHROME"`.
The native toolchain and ordinary Wasm builds work without a browser.

## Windows (MSVC)

Use a Visual Studio x64 Native Tools or Developer PowerShell session
and an installed bootstrap SDK separate from the checkout and destination.
The NS driver downloads zlib if needed. For example, run

```powershell
$env:NS_HOME = 'C:\ns-output'
C:\bootstrap\bin\nsc.exe run --cpu scripts\build_windows_msvc.ns
```

No MinGW, LLVM, or MSYS2 toolchain or runtime DLL is required. The installer
writes the SDK to `%USERPROFILE%\.ns`. Add `%USERPROFILE%\.ns\bin` to your
Windows PATH to run `ns` and `nsc` from PowerShell or CMD. Override
`NS_HOME` to change the parent directory. The `nsc.exe` launcher runs the
native compiler `.nsc.exe` next to it. Keep that file alongside the launcher.

Run `nsc` to open the shared interactive REPL. Use `nsc lens` to launch
Lens when the SDK tools are installed. For desktop targets, `nsc build`
produces standalone NSCPU images and `nsc run` executes them with `ns.exe`.
For a Web target, `nsc build` packages a browser bundle and `nsc run` starts
the development server at `http://localhost:9001/`. Use `nsc run --port 0`
to select an available port.

On Windows, `ns build` for an `eval` application produces a `.cmd` launcher
that uses the installed compiler and project source. Windows x64 `exec` targets
emit AMD64 COFF objects and link them in-process against `ns_native_rt.o`,
`lib/win64/ns_win_crt.lib`, and the inbox Windows import manifest
`lib/win64/imports.txt` — with no external compiler or linker required. Run
`ns run --require-native [target]` to reject interpreter fallback. Raw `--pe`
supports standalone code only. For a wasm target use a separate output
directory and a `.wasm` filename.

## Repository workflows

Make bootstraps `nsc` with `ns` and the feature modules. Run `make nsc` before
invoking repository tools directly. Use `bin/nsc run --cpu` for scripts and
`bin/nsc test --cpu` for project suites. Use `bin/nsc build --manifest`
to package native executables and app bundles through the SDK host. Use
`bin/nsc build` for Web projects and standalone NSCPU images.

Tests of the host CLI, interpreter and native backends still invoke `ns`
directly. For example, `bin/nsc run --cpu test/ns_run_test.ns "$PWD/bin/ns"`
runs the CLI suite against `ns`. The compute parity suite compares NSCPU
workgroup execution with the AST interpreter. The release host compiles portable drivers with `nsc build`
before the Linux and Windows containers execute their images with `ns`.
`make bin/ns_cook bin/ns_os` builds the native launchers from
[scripts/ns_launcher.ns](../scripts/ns_launcher.ns).

For remote Linux builds set `NS_LINUX_HOST`. The remote NS executable
defaults to `.ns/bin/nsc` relative to the remote home. Override it with
`NS_REMOTE_NS`. Use `NS_LINUX_GCC` on the remote host for a system GCC,
or run `nsc run --cpu scripts/bootstrap_linux_gcc.ns` on a pacman host to
extract a private toolchain. Use `make cross-linux` to sync and build modules.

## Releases

[The NS release driver](../scripts/release.ns) runs the local and container
builds, checks each archive, and publishes the version marker last.
The first-install entry points only fetch, verify and extract the core SDK.
The verified SDK runs `share/install.ns` to install the files, handle rollback
and update PATH. Set `NS_NO_MODIFY_PATH=1` to keep the existing PATH.
Deploy the matching core archives before publishing the new entry points
on their own. The SDK includes the installer starting with this migration.


`make publish` builds all three releases locally on an arm64 Mac using Apple's
`container` tool (`scripts/release/`): macOS on the Mac itself, Linux and
Windows (MSVC under Wine) in amd64
containers. It uploads the `ns-core` (including `ns` and `nsc`) and `ns-tool` archives, their `.sha256`
checksums, the installers, and the install page to `liamlangli.com/ns`, then
runs `make install` locally (skipped for `--dry-run` and `--installers`).

After a successful SDK upload, each rebuilt platform keeps its incremental
compiler cache and drops the temporary SDK copies and image build context.
For Linux and Windows, `latest` points to the builder used for that platform.
Older generated tags are removed unless a container still references them.
Custom builder names are left alone. The release driver reclaims unused
BuildKit cache and trims its virtual disk only when the builder history
contains completed NS builds exclusively. Local release archives are kept.

Failed builds, dry runs and installer-only uploads skip this cleanup.
Set `NS_PRUNE_BUILD_CACHE=0` to keep local build caches and images for
diagnostics. `NS_PRUNE_RELEASES` controls old releases on the server separately.

The Windows release and Vision benchmark share [the image builder](../lib/release_builder.ns).
It builds the Linux NS host first. [msvc_setup.ns](../scripts/release/msvc_setup.ns)
fetches the pinned x64 compiler, SDK and MinGit packages and verifies SHA-256
on the host and again inside the image before extraction. The build uses
Microsoft's Visual Studio Build Tools and Windows SDK under their respective
licenses. The NS driver launches the Microsoft tools directly through Wine.

To update [msvc.lock](../scripts/release/msvc.lock), take the payload URLs
and SHA-256 values from the Visual Studio release catalog. Include the
English compiler resources, both desktop and store CRT libraries and all
external cabinets listed by `msiinfo export <file.msi> Media`. Match the
toolset and SDK directory versions in `msvc_setup.ns`, then run
`make publish RELEASE_ARGS="windows-x86_64 --dry-run"`. A manifest or setup
change gets a new image tag. Existing package downloads are rechecked.

The Windows build runs native SDK tests and the Lens suite under Wine.
The builder uses [the NS Xvfb runner](../lib/xvfb.ns) for keyboard events
and MinGit for local repository tests. Each run has a private authorization
cookie. Xvfb chooses a free display and reports readiness via `-displayfd`.
The runner sets `DISPLAY` and `XAUTHORITY` only for the child command and
stops and reaps the server before reporting failures.

Ubuntu's Xorg 21.1 starts the keyboard compiler through a hardcoded shell
path. During image provisioning, NS redirects that single path in an
image-local copy of Xvfb to [a dedicated NS helper](../scripts/release/xkb_compile.ns)
that invokes `xkbcomp` directly. The original X server stays intact.
When updating Xorg, verify the helper path and argument format with
`bin/ns run --cpu bin/xvfb_test.nsc bin/xvfb_test.nsc` inside the Windows builder.

Packaging fails if the terminal, Git or debugger checks skip their
work. The release also checks HLSL from the staged `ns.exe` and `nsc.exe`
with both Windows SDK compilers at `/O3`. See [Windows shader compilation](../nsc/README.md#windows-shader-compilation).

```sh
make publish                                         # build, upload all three platforms, and install locally
make publish RELEASE_ARGS=--dry-run                  # package into bin/release without uploading
make publish RELEASE_ARGS="linux-x86_64 --dry-run"   # single platform (darwin-arm64, linux-x86_64, windows-x86_64)
make publish RELEASE_ARGS=--installers               # upload only installers and the install page
```
