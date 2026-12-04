#!/bin/bash
# build.sh: FAT32.386 (Open Watcom v2 + NASM, Git Bash on Windows)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
WAT=${WATCOM_DIR:-/c/Users/jake/tools/watcom}
export WATCOM=$(cygpath -w "$WAT")
export PATH=$WAT/binnt64:$WAT/binnt:${NASM_DIR:-/c/Users/jake/tools/nasm/nasm-2.16.03}:$PATH
O=${OBJ:-$HERE/obj}
mkdir -p "$O"
cd "$HERE"
wcc386 -q -bt=windows -mf -s -zl -ox -wx -zp4 -ei -nt=_LTEXT -nc=CODE -fo="$(cygpath -w "$O")/fat32.obj" fat32.c
nasm -f obj -o "$O/fsdent.obj" fsdent.asm
OW=$(cygpath -w "$O")
cat > "$O/fat32.lnk" <<LNK
format windows vxd
name $OW\FAT32.386
option nodefaultlibs, quiet, offset=0, map=$OW\fat32.map
option description 'FAT32 file system driver for Windows for Workgroups 3.11'
segment _LTEXT preload nondiscardable
segment _LDATA preload nondiscardable
export FAT32_DDB.1
file $OW\fsdent.obj
file $OW\fat32.obj
LNK
wlink @"$OW\fat32.lnk"
python "$HERE/fixle.py" "$O/FAT32.386"
cp "$O/FAT32.386" "$HERE/FAT32.386"
echo built FAT32.386
