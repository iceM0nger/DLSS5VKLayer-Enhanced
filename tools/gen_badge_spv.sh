#!/usr/bin/env bash
# Regenerate layer_linux/src/badge/Badge_Shader_Vk.h from badge.comp.
# Uses glslc (shaderc) or glslangValidator, whichever is installed.
set -euo pipefail
cd "$(dirname "$0")/.."

src="layer_linux/src/badge/badge.comp"
dst="layer_linux/src/badge/Badge_Shader_Vk.h"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT

if command -v glslc >/dev/null; then
    glslc -fshader-stage=compute --target-env=vulkan1.1 -O "$src" -o "$out/badge.spv"
elif command -v glslangValidator >/dev/null; then
    glslangValidator -V "$src" -o "$out/badge.spv" >/dev/null
elif command -v glslang >/dev/null; then
    glslang -V "$src" -o "$out/badge.spv" >/dev/null
else
    echo "need glslc or glslangValidator" >&2
    exit 1
fi
if command -v spirv-val >/dev/null; then spirv-val "$out/badge.spv"; fi

{
    echo "#pragma once"
    echo "// Generated from badge.comp by tools/gen_badge_spv.sh; do not edit."
    echo "inline static const unsigned char badge_spv[] = {"
    od -An -tu1 -v "$out/badge.spv" | tr -s ' ' '\n' | grep -v '^$' | \
        awk '{printf "0x%02x, ", $0; if (++n % 12 == 0) printf "\n"} END {if (n % 12) printf "\n"}' | \
        sed 's/^/    /; s/, *$/,/'
    echo "};"
} > "$dst"
echo "wrote $dst ($(wc -c < "$out/badge.spv") bytes of SPIR-V)"
