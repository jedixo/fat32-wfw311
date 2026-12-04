#!/bin/sh
# builds FAT32.CPL (Control Panel applet "32-bit File System") - Open Watcom, 16-bit Windows
W=${WATCOM_DIR:-/c/Users/jake/tools/watcom}
export WATCOM=$(cygpath -w $W)
export PATH="$W/binnt64:$W/binnt:$PATH"
export INCLUDE="$WATCOM\\h;$WATCOM\\h\\win"
cd "$(dirname "$0")"
python mkicon.py || exit 1
wcc -q -bt=windows -ml -zu -zW -s -ox -wx -we fat32cpl.c || exit 1
wrc -q -bt=windows -r fat32cpl.rc -fo=fat32cpl.res || exit 1
cat > fat32cpl.lnk <<EOF
system windows_dll
name fat32.cpl
file fat32cpl.obj
option quiet, modname=FAT32CPL, description '32-bit File System (FAT32.386 status)'
option resource=fat32cpl.res
segment type code preload fixed
EOF
wlink @fat32cpl.lnk || exit 1
ls -l fat32.cpl
