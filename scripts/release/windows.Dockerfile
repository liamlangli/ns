# scripts/release.ns stages the Linux NS host and verified packages in the
# build context. Bind the inputs only during provisioning, outside image layers.
FROM docker.io/library/ubuntu:24.04 AS runtime
RUN ["apt-get", "update"]
RUN ["apt-get", "install", "-y", "--no-install-recommends", "git", "curl", "ca-certificates", "xz-utils", "unzip", "zip", "msitools", "procps", "wine64", "xvfb", "libreadline8t64", "libffi8"]
ENV WINEDEBUG=-all MSVC_ROOT=/opt/msvc
ENV WINELOADER=/usr/lib/wine/wine64 WINESERVER=/usr/lib/wine/wineserver64
ENV PATH=/ns:/usr/lib/wine:$PATH
FROM runtime AS builder
RUN --mount=type=bind,source=.,target=/bootstrap ["/bootstrap/bin/ns", "run", "--cpu", "/bootstrap/msvc_setup.nsc", "/bootstrap"]
WORKDIR /work
