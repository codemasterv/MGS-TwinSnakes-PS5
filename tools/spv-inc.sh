#!/bin/bash
# spv-inc.sh <shader> <out.inc>: compile GLSL to SPIR-V as a C initializer,
# the format glslc -mfmt=c writes, with glslangValidator (for machines
# without glslc).
set -e
stage=vert; case "$1" in *.frag) stage=frag;; esac
tmp=$(mktemp)
glslangValidator -V -S $stage -x -o "$tmp" "$1" >/dev/null
{ echo "{"; grep -v '^\s*//' "$tmp"; echo "}"; } > "$2"
rm -f "$tmp"
