# Build

## macOS and Linux

On macOS, Xcode Command Line Tools (`clang` and the Apple frameworks) are
required.

On Linux, install the build and feature module dependencies with:

```sh
make deps
```

This runs `scripts/install_linux_deps.sh`, which installs `build-essential`,
`libreadline-dev`, `libffi-dev`, `libpng-dev`,
`libjpeg-dev`, `libwebp-dev`, and the Wayland/Vulkan/shaderc headers needed by the `view` and
`gpu` modules. With passwordless `sudo` it uses `apt-get`; otherwise it extracts
the `-dev` packages into `~/.local/ns-deps` (override with `NS_LINUX_DEPS`).

Optional third-party sources can be fetched with:

```sh
sh scripts/download_zlib.sh    # or: make zlib
```

Common `make` targets and options:

```sh
make                     # build ns, feature modules, and (on macOS) apps
make install             # install SDK into ~/.ns (override NS_HOME); on macOS,
                         # .app bundles go into /Applications (override NS_APP_INSTALL_DIR)
make NS_DEBUG=0          # release build (-Os)
make V=1                 # echo full compiler and linker commands
make test                # run the test suite
make clean               # remove bin/ except bin/ns_lens
make xc                  # macOS/iOS XCFramework
make ios_static          # iOS static libraries
make cross-linux         # Linux x86_64 feature modules for cross-compilation
```

## Windows (MSVC)

From a Visual Studio x64 Native Tools / Developer PowerShell (with Python 3
available and `third_party/zlib` downloaded via
`scripts/download_zlib.sh`), run:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build_windows_msvc.ps1
```

The first build uses `curl` to download the pinned WebP decoder. For an
offline build, put `libwebp-1.6.0.tar.gz` in `bin/` first. The build checks
the archive's SHA-256 digest and links the decoder into the IO module.
The Windows WebP codec extension is optional.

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

## Releases

`make publish` builds all three releases locally on an arm64 Mac using Apple's
`container` tool (`scripts/release/`): macOS on the Mac itself, Linux and
Windows (MSVC via `msvc-wine` in `scripts/release/windows.Dockerfile`) in amd64
containers. It uploads the `ns-core` (including `ns` and `nsc`) and `ns-tool` archives, their `.sha256`
checksums, the installers, and the install page to `liamlangli.com/ns`.

The Windows build runs native SDK tests and the Lens suite under Wine.
The builder uses Xvfb for keyboard events and MinGit for local repository
tests. Packaging fails if the terminal, Git or debugger checks skip their
work. The release also checks HLSL from the staged `ns.exe` and `nsc.exe`
with both Windows SDK compilers at `/O3`. See [Windows shader compilation](../nsc/README.md#windows-shader-compilation).

```sh
make publish                                         # build and upload all three platforms
make publish RELEASE_ARGS=--dry-run                  # package into bin/release without uploading
make publish RELEASE_ARGS="linux-x86_64 --dry-run"   # single platform (darwin-arm64, linux-x86_64, windows-x86_64)
make publish RELEASE_ARGS=--installers               # upload only installers and the install page
```
