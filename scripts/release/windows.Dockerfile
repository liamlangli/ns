# Windows x86_64 release builder using real MSVC (via mstorsjo/msvc-wine).
# Zero MinGW, zero LLVM, zero MSYS2 runtime libraries.
FROM docker.io/library/ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends \
        git curl ca-certificates xz-utils unzip zip python3 msitools procps \
        wine64 wine \
    && rm -rf /var/lib/apt/lists/*
ENV WINEDEBUG=-all
RUN mkdir -p /tmp/msvc-tmp && chmod 1777 /tmp/msvc-tmp && \
    $(command -v wine64 || command -v wine) wineboot --init && \
    while pgrep wineserver >/dev/null 2>&1; do sleep 1; done
ENV TMP='Z:\tmp\msvc-tmp' TEMP='Z:\tmp\msvc-tmp'
ARG MSVC_WINE_COMMIT=38ecd7f1e1d8a0d247e68e1c35499ae089b4fe02
RUN mkdir -p /opt/msvc-wine && \
    curl -fsSL "https://github.com/mstorsjo/msvc-wine/archive/${MSVC_WINE_COMMIT}.tar.gz" \
        | tar -xz --strip-components=1 -C /opt/msvc-wine && \
    cd /opt/msvc-wine && \
    PYTHONUNBUFFERED=1 python3 ./vsdownload.py --accept-license --dest /opt/msvc \
        --major 17 --architecture x64 --host-arch x64 \
        --with-asan no --with-atl no --with-dia no --with-msbuild no --with-devcmd no
RUN cd /opt/msvc-wine && ./install.sh /opt/msvc && rm -rf /opt/msvc-wine && \
    while pgrep wineserver >/dev/null 2>&1; do sleep 1; done
ENV MSVC_ROOT=/opt/msvc
ENV PATH=/opt/msvc/bin/x64:$PATH
# Lens needs a display for keyboard events and a Windows Git for its
# local repository tests. Neither dependency goes into the SDK.
RUN apt-get update && apt-get install -y --no-install-recommends xvfb xauth \
    && rm -rf /var/lib/apt/lists/*
RUN curl -fsSL --retry 3 -o /tmp/mingit.zip \
        https://github.com/git-for-windows/git/releases/download/v2.56.1.windows.2/MinGit-2.56.1.2-busybox-64-bit.zip \
    && echo "5384d777e7254568dc79a137e7d04e2b6070076af399d574bff06c3f3ffa53f0  /tmp/mingit.zip" | sha256sum -c - \
    && unzip -q /tmp/mingit.zip -d /opt/mingit \
    && cp /opt/mingit/ucrt64/bin/busybox.exe /opt/mingit/usr/bin/sh.exe \
    && rm /tmp/mingit.zip
WORKDIR /work
