# Windows x86_64 release cross builder for scripts/release.sh.
# llvm-mingw compiles against the MSYS2 ucrt64 libraries unpacked at /ucrt64,
# the path the Makefile links from; wine runs the built ns.exe when make needs
# it (the nscode apps `make install` builds).
# Build context is the repository root so this image can compile a Linux ns
# and fetch MSYS2 packages with scripts/release/msys2_fetch.ns.
FROM docker.io/library/debian:bookworm
RUN dpkg --add-architecture i386 && apt-get update && apt-get install -y --no-install-recommends \
        make git curl ca-certificates xz-utils zstd unzip wine wine64 \
        build-essential clang lld pkg-config \
        libreadline-dev libffi-dev libsqlite3-dev libssl-dev \
        libpng-dev libjpeg62-turbo-dev \
    && rm -rf /var/lib/apt/lists/*
ARG LLVM_MINGW=llvm-mingw-20241217-ucrt-ubuntu-20.04-x86_64
RUN curl -fsSL https://github.com/mstorsjo/llvm-mingw/releases/download/20241217/$LLVM_MINGW.tar.xz \
        | tar -xJ -C /opt && mv /opt/$LLVM_MINGW /opt/llvm-mingw
# The Makefile calls plain clang and ar; make them the Windows cross tools.
RUN mkdir -p /opt/xbin && \
    ln -s /opt/llvm-mingw/bin/x86_64-w64-mingw32-clang /opt/xbin/clang && \
    ln -s /opt/llvm-mingw/bin/x86_64-w64-mingw32-clang /opt/xbin/cc && \
    ln -s /opt/llvm-mingw/bin/llvm-ar /opt/xbin/ar && \
    ln -s /opt/llvm-mingw/bin/llvm-ranlib /opt/xbin/ranlib
ENV PATH=/opt/xbin:/opt/llvm-mingw/bin:$PATH
COPY Makefile /ns-src/Makefile
COPY AGENTS.md /ns-src/AGENTS.md
COPY src /ns-src/src
COPY include /ns-src/include
COPY lib /ns-src/lib
COPY scripts /ns-src/scripts
COPY tools /ns-src/tools
COPY third_party /ns-src/third_party
COPY test /ns-src/test
COPY sample /ns-src/sample
RUN make -C /ns-src -j"$(nproc)" bin/ns bin/os.so bin/compress.so
COPY scripts/release/msys2_fetch.ns /opt/msys2_fetch.ns
RUN /ns-src/bin/ns run /opt/msys2_fetch.ns / libffi readline dlfcn openssl sqlite3 && \
    grep -E "OPENSSL_VERSION_MAJOR[[:space:]]+4" /ucrt64/include/openssl/opensslv.h
# MSYS2 clang searches /ucrt64 by default; llvm-mingw needs to be told.
ENV CPATH=/ucrt64/include LIBRARY_PATH=/ucrt64/lib
ENV WINEDEBUG=-all WINEPATH=Z:\\ucrt64\\bin
RUN wineboot --init >/dev/null 2>&1 || true
WORKDIR /work
