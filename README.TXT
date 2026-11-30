FAT32.386 - FAT32 file system driver for Windows for Workgroups 3.11
=====================================================================

32-bit file access for FAT32 drives, and for FAT16 drives that WfW's own VFAT.386
cannot take (LBA partitions: IFSMGR never maps them). A VxD for IFSMGR 3.11, in C (Open Watcom v2) and NASM.

How it fits into WfW 3.11
- IFSMGR asks each registered file system driver (FSD) to mount the DOS drives it
  knows to lie on a 32-bit disk access (BlockDev) drive. It learns that by watching
  MS-DOS read each boot sector with a CHS INT 13h call at its Device_Init. That never
  happens for FAT32 (INT 21h 32h fails) nor for LBA partitions.
- FAT32.386 initialises after IFSMGR (init order A0011100h). At its Device_Init it
  walks IO.SYS's drive data tables (INT 2Fh 0803h), checks each drive's boot sector
  through BlockDev, and fills in IFSMGR's per-drive table (BIOS drive, start sector,
  flags) for the drives it serves. It then registers its mount entry
  (IFSMgr_RegisterMount, interface 16h); IFSMGR tries the newest FSD first.
- IFSMGR's tables are found from the patched call of IFSMgr_Get_Version and checked
  against IFSMGR's own code referencing them; another IFSMGR build is left alone.
- Requests follow VFAT.386's interface (Windows 95 ioreq layout, volume table version
  314h with 13 functions, handle table with read/write + 7 functions).
- Disk I/O goes through BlockDev_Send_Command, so any 32-bit disk driver works
  (WINDISK /FASTIDE, WDCTRL, ...). FAT, directory and FSInfo sectors are cached and
  written back at the end of every request; file data goes through a 64 KB buffer.
- At Windows' exit MS-DOS is told to re-read the drives: SMARTDRV reset, INT 21h 0Dh,
  and the drives' DPBs marked for rebuilding (free count, buffers).

Permanent swap file
- IFSMGR does not mount a drive while MS-DOS has a file open on it, and a temporary
  swap file is always open: the boot drive needs a permanent swap file.
- WfW's PAGEFILE pages into a permanent swap file through BlockDev, described by
  SPART.PAR in the Windows directory (format: see swap_setup in fat32.c).
- With [FAT32] SwapDrive=X and SwapSizeK=N for a drive FAT32.386 serves (not WfW's
  [386Enh] PermSwapDOSDrive=: with it Control Panel tries to make a swap file itself
  when Windows exits, fails on FAT32 and undoes ours),
  and no SPART.PAR for that drive yet, FAT32.386 makes X:\386SPART.PAR through MS-DOS
  at its Device_Init, takes its longest contiguous run of clusters in whole tracks
  below cylinder 1024, and writes SPART.PAR. PAGEFILE opens the swap file earlier in
  the same start (PageFile_Init_File at PAGESWAP's Device_Init), so it is used from
  the next start of Windows.

Status: FAT32.CPL (cpl\, Control Panel "32-bit File System")
- FAT32.386 has device ID 3F32h and a PM/V86 API (INT 2Fh AX=1684h BX=3F32h):
  AX=0 version (0100h), AX=1 copies the status block (struct fstat in fat32.c, 26
  drive entries) to ES:DI, CX bytes at most; AX = bytes copied.
- The applet lists each hard disk drive with its FAT type, size, free space, cluster
  size, BIOS drive and access (32-bit by FAT32.386, or why not), the permanent swap
  file, and the counters (requests, KB read/written, cache hit rate, disk errors).
- cpl\build.sh (Open Watcom 16-bit) -> fat32.cpl; mkicon.py draws its icon.

SYSTEM.INI
  [386Enh] device=fat32.386 (with IFSMGR, and 32BitDiskAccess=on)
  [FAT32]  Drives=CD   only these drives (default: every FAT32 drive, and every FAT16
                       drive IFSMGR did not map for VFAT itself)
           Debug=1     log to the debug port E9h (QEMU -debugcon)
           Pause=1     (debugging) spin at the end of Device_Init until the logged
                       address is cleared

Limits (this version)
- 8.3 names only. Long-name entries are removed with their file (delete, rename).
- File sharing and record locks through VSHARE.386 (as VFAT.386 uses it) when it is
  loaded: test\shrt.c gives the same results as MS-DOS with SHARE (deny modes,
  locks across processes). Conflicts reach MS-DOS programs as error 05h, as with
  VFAT (IFSMGR's translation). Unlike VFAT, a child process's exit (with the
  parent's inherited handle) drops only the child's locks. POSTSET removes
  SHARE.EXE from CONFIG.SYS (kept as CONFIG.SHR).
- INT 21h 36h free space is scaled to 16-bit counts as MS-DOS 7.1 does (max 2 GB).
- The WfW Control Panel's "File Access: 16-Bit" line asks VFAT, not IFSMGR.

Tested (QEMU, WINDISK /FASTIDE): 300 MB FAT32 D: and 2 GB FAT16 C:, both mounted;
dir/type/copy/md/ren/del/fc of 92 DLLs under Windows; MS-DOS CHKDSK and FC after
leaving Windows: no errors, no differences; permanent swap file on the FAT32 drive
("Using 32-bit Disk Access").

Build: build.sh (Open Watcom v2 in WATCOM_DIR, default C:\WATCOM; NASM 2.16 in NASM_DIR or on PATH) -> FAT32.386.
fixle.py marks the LE file for the Windows 3.1 VMM loader.
