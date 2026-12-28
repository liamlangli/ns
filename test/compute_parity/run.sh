#!/bin/sh
set -eu

ns=$1
cd "$(dirname "$0")"
"$ns" check vector_cpu
"$ns" run vector_cpu
"$ns" check reduction_cpu
"$ns" run reduction_cpu
if [ "$(uname -s)" = Darwin ] || [ -n "${NS_VULKAN_TESTS:-}" ]; then
    "$ns" check vector_metal
    "$ns" run vector_metal
fi
"$ns" check vector_web
"$ns" build vector_web
if [ -n "${NS_WEBGPU_CHROME:-}" ]; then
    node webgpu.mjs "$NS_WEBGPU_CHROME" bin/vector_web
else
    echo 'SKIP: set NS_WEBGPU_CHROME to a Chrome/Chromium executable for GPU readback.'
fi
