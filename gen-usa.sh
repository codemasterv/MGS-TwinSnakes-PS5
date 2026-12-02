#!/bin/bash
# Generate native objects for GGSEA4 (USA) with DolRecomp's LLVM backend.
set -euo pipefail
cd "$(dirname "$0")"
D=discs/GGSEA4/disc1; B=build/usa; mkdir -p $B
DR=extern/DolRecomp/build/dolrecomp
python3 tools/rel-dol-entries.py $D/files/shared/mgso.rel -o $B/rel-dol-entries.txt
grep -o "{0x[0-9A-Fa-f]*u" runtime/os/patch_table_usa.c | tr -d '{u' > $B/guarded-entries.txt
grep -o "^0x[0-9A-Fa-f]*" config/guarded-rel-usa.txt >> $B/guarded-entries.txt
export DOLRECOMP_ENTER_DATA_REFS=1 DOLRECOMP_EXTRA_ENTRIES=$PWD/$B/rel-dol-entries.txt
export DOLRECOMP_GUARDED_ENTRIES=$PWD/$B/guarded-entries.txt
export DOLRECOMP_MEM2_BASE=0x3E000000 DOLRECOMP_EE_EXIT_WHEN_PENDING=1 DOLRECOMP_FP_NATIVE=1 DOLRECOMP_PURE_EXTERNAL=1
export DOLRECOMP_LLVM_OPT_LEVEL=2 DOLRECOMP_NO_THINLTO=1 DOLRECOMP_LLVM_CACHE=off DOLRECOMP_LLVM_RESUME=1
J=-j$(nproc)
if [ "${1:-all}" != rel ]; then
  $DR --gamecube --cpu gekko --backend llvm --native-abi off --targets x86-64-v3 $J $D/sys/main.dol $B/dol-llvm
  python3 tools/dol-ranges.py $B/dol-llvm/generated/generated.h > $B/dol-ranges.txt
fi
[ "${1:-all}" = dol ] && exit 0
DOLRECOMP_EXTERNAL_RANGES=$PWD/$B/dol-ranges.txt \
  $DR --gamecube --cpu gekko --backend llvm --native-abi off --targets x86-64-v3 $J \
    --rel-base 0x7F008000 --rel-bss 0x8054A180 $D/files/shared/mgso.rel $B/rel-llvm
