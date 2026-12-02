#!/usr/bin/env bash
# Link the PS5 title (PPSA42069) and package its folder.
#
#   tools/ps5/link-ps5.sh HOST_BUILD MODULE_BUILD SDL3_PREFIX PS5_VULKAN_DIR SDK
#
# HOST_BUILD:   the host configured with the payload SDK's prospero.cmake
#               (ninja twin-snakes compiles everything; its own link fails,
#               which is expected - this script is the link)
# MODULE_BUILD: game/module configured the same way, with DOL_GENERATED and
#               REL_GENERATED pointing at YOUR disc's DolRecomp output
#               (x86-64-v3 objects serve the PS5 as they are)
# The recipe is PS5_VulkanTemplate's tools/link-title.sh (MIT, Mihawk): RADV
# linked in through PS5_Vulkan's tools/radv-link.sh, a fake SELF from its
# native tool. The result is for the owner's own console: it contains code
# compiled from the game.
set -euo pipefail
host=$(realpath "$1") module=$(realpath "$2") sdl=$(realpath "$3") vulkan=$(realpath "$4") sdk=$(realpath "$5")
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
archive=$vulkan/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a
export PS5_CLANG=${PS5_CLANG:-$(command -v clang-18 || command -v clang)}
tool=$vulkan/build/host/ps5-native-tool
native=$vulkan/tooling/native
param=$here/sce_sys/param.json
out=$host/ps5link
mkdir -p "$out/obj" "$out/stubs"
cc() { PS5_PAYLOAD_SDK="$sdk" sh "$vulkan/tooling/prospero-clang18" "$@"; }

mapfile -t hostobjs < <(find "$host/host/CMakeFiles/twin-snakes.dir" -name '*.o' | sort)
runtime=$host/runtime/libmgs_runtime.a
mapfile -t modobjs < <(find "$module/CMakeFiles/mgs_module.dir" "$module/CMakeFiles/mgs_dispatch.dir" -name '*.o' | sort)
echo "==> ${#hostobjs[@]} host objects, ${#modobjs[@]} module objects + the generated code"

cc -std=c++20 -O2 -fno-exceptions -fno-rtti -c "$native/app_crt.cpp" -o "$out/obj/app_crt.o"
stub() {
    local library=$1 source=$2
    cc -std=c11 -O2 -fPIC -c "$vulkan/$source" -o "$out/obj/${library}_stub.o"
    "$sdk/bin/prospero-lld" --shared -soname "${library}.prx" -o "$out/stubs/${library}.so" "$out/obj/${library}_stub.o"
}
stub libSceAgc vendor/ps5/sdk/stubs/agc_canary_link_stub.c
stub libSceAgcDriver vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c

# shellcheck source=/dev/null
source "$vulkan/tools/radv-link.sh"
radv_link_recipe "$vulkan" "$sdk" "$archive" || exit 2
if grep -q " T ps5_localeconv$" <<<"$("$sdk/bin/llvm-nm" --defined-only "$sdk/target/lib/libps5platform.a" 2>/dev/null)" &&
        [[ " ${radv_link_flags[*]} " != *" --defsym=localeconv=ps5_localeconv "* ]]; then
    printf '{\n    local:\n        localeconv;\n};\n' > "$out/localeconv-local.map"
    radv_link_flags+=(--defsym=localeconv=ps5_localeconv --version-script "$out/localeconv-local.map")
fi
# ps5_main.c defines setsid and vfork for SDL's process code (no module
# exports them to a title); kept local so the program exports nothing.
printf '{\n    local:\n        setsid;\n        vfork;\n};\n' > "$out/ps5-local.map"
radv_link_flags+=(--version-script "$out/ps5-local.map")
# --whole-archive on the generated code: its functions are reached only
# through the dispatch tables. --wrap on the FPU checks: dispatch.c's.
"$sdk/bin/prospero-lld" "${radv_linker_script[@]}" --eh-frame-hdr --no-dynamic-linker "${radv_link_flags[@]}" \
    --wrap=ppc_fp_available --wrap=ppc_fp_raise_unavailable \
    --version-script "$native/app-symbols.map" --exclude-libs=ALL \
    -e _start -o "$out/llvm-pie.elf" \
    "$out/obj/app_crt.o" "${hostobjs[@]}" "$runtime" \
    "${modobjs[@]}" \
    --whole-archive "$module/libmgs_dol_code.a" "$module/libmgs_rel_code.a" --no-whole-archive \
    "$module/libmgs_fltused.a" \
    "$sdl/lib/libSDL3.a" \
    "$out/stubs/libSceAgc.so" "$out/stubs/libSceAgcDriver.so" \
    "${radv_link_inputs[@]}" \
    --as-needed "$sdk"/target/lib/*.so

null_imports=$(comm -23 \
    <("$sdk/bin/llvm-nm" -D --undefined-only "$out/llvm-pie.elf" | awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }' | sort -u) \
    <(for library in "$sdk"/target/lib/*.so "$out/stubs/libSceAgc.so" "$out/stubs/libSceAgcDriver.so"; do
        case ${library##*/} in libkernel_sys.so | libScePosixForWebKit.so) continue ;; esac
        "$sdk/bin/llvm-nm" -D --defined-only "$library" 2>/dev/null | awk '{ print $NF }'
    done | sort -u))
if [[ -n $null_imports ]]; then
    echo "link-ps5.sh: imports no loaded module exports (null at run time): ${null_imports//$'\n'/ }" >&2
    exit 1
fi
"$tool" link --in "$out/llvm-pie.elf" --out "$out/eboot.elf" \
    --stub-dir "$sdk/target/lib" --stub "$out/stubs/libSceAgc.so" \
    --stub "$out/stubs/libSceAgcDriver.so" --module-sdk 0x02000009 \
    --companion-sdk 0x08050001 --file-name eboot.elf
rm -f "$out/llvm-pie.elf"

title_id=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["titleId"])' "$param")
app=$host/dist/$title_id
rm -rf "$app"; mkdir -p "$app/sce_sys" "$app/sce_module" "$app/twin-snakes"
"$tool" self --sign --in "$out/eboot.elf" --out "$app/eboot.bin" --magic 0x1D3D154F
rm -f "$out/eboot.elf"
"$tool" self --inspect --file "$app/eboot.bin" > /dev/null
cp "$param" "$app/sce_sys/param.json"
# sce_sys/local/ (not in git) holds the player's own art and sound and wins:
# icon0.png, pic0.dds (dash background), pic1.dds (launch), snd0.at9.
for asset in icon0.png pic0.dds pic1.dds pic1.png snd0.at9 keystone license.dat license.info; do
    if [[ -f $here/sce_sys/local/$asset ]]; then cp "$here/sce_sys/local/$asset" "$app/sce_sys/$asset"
    elif [[ -f $here/sce_sys/$asset ]]; then cp "$here/sce_sys/$asset" "$app/sce_sys/$asset"; fi
done
# Shipped as an example so copying a new build over an old one keeps your env.txt.
[[ -f $here/env.txt ]] && cp "$here/env.txt" "$app/twin-snakes/env.example.txt"
(cd "$vulkan/runtime" && sha256sum --check --strict --quiet libc.prx.sha256)
cp "$vulkan/runtime/libc.prx" "$app/sce_module/libc.prx"
printf '==> %s: %s (eboot.bin %s bytes)\n' "$title_id" "$app" "$(stat -c %s "$app/eboot.bin")"
