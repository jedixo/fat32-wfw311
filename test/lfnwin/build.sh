#!/bin/sh
# builds LFNWIN.EXE (long-name API from a Windows program) - Open Watcom, 16-bit Windows
W=${WATCOM_DIR:-/c/Users/jake/tools/watcom}
export WATCOM=$(cygpath -w $W)
export PATH="$W/binnt64:$W/binnt:$PATH"
export INCLUDE="$WATCOM\\h;$WATCOM\\h\\win"
cd "$(dirname "$0")"
wcl -q -bt=windows -ml -zW -s -ox -l=windows -fe=lfnwin.exe lfnwin.c || exit 1
rm -f *.obj
ls -l lfnwin.exe
