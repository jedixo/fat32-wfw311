# FAT32.386 — FAT32 file system driver for Windows for Workgroups 3.11

Windows for Workgroups 3.11 introduced "32-bit file access", but its file system driver (VFAT.386) only knows FAT12/FAT16. IFSMGR, the file system manager, only takes drives it watched MS-DOS read with CHS INT 13h calls. So a FAT32 drive (MS-DOS 7.1) and any LBA partition always stay on 16-bit MS-DOS file access.

FAT32.386 is a new file system driver (VxD) for WfW 3.11's IFSMGR. It gives these drives to Windows' 32-bit file system:
- FAT32 drives;
- FAT16 drives on LBA partitions, which VFAT can never take.

WfW 3.11's own Control Panel shows the result: swap file "Permanent", "Disk Access: Using 32-bit Disk Access", "File Access: Drive C: 32-Bit".

## What you need

- **Windows for Workgroups 3.11 on MS-DOS 7.1:** IFSMGR.386 loaded (it is in a normal WfW 3.11 SYSTEM.INI), and `32BitDiskAccess=on`.
- **32-bit disk access for the disk.** FAT32.386 does all disk I/O through Windows' BlockDev layer, so a FastDisk driver must serve the drive:
  - [WINDISK](https://github.com/ages2001/WINDISK) for AHCI and NVMe, and IDE with `/FASTIDE`;
  - WfW's own WDCTRL, for IDE disks up to 504 MB;
  - any other FastDisk driver.

  Drives without one stay with MS-DOS.
- **A permanent swap file on the boot drive.** IFSMGR does not mount a drive while MS-DOS has a file open on it, and a temporary swap file always is open. FAT32.386 can make the permanent swap file itself; see below.

## Installing

1. Copy `bin\FAT32.386` and `bin\FAT32.CPL` to `C:\WINDOWS\SYSTEM`.
2. In `SYSTEM.INI`:

   ```ini
   [386Enh]
   device=fat32.386
   32BitDiskAccess=on

   [FAT32]
   SwapDrive=C        ; make a permanent swap file on C: (once)
   SwapSizeK=20480    ; its size in KB
   ```

3. Start Windows twice:
   - first start: FAT32.386 makes `C:\386SPART.PAR` and `SPART.PAR`, in one contiguous run of free clusters below cylinder 1024;
   - second start: Windows pages into it through 32-bit disk access, and C: is on 32-bit file access.

Do not use WfW's `[386Enh] PermSwapDOSDrive=` / `PermSwapSizeK=` for this. Those keys make Control Panel try to build a swap file itself when Windows exits; that fails on FAT32 and undoes FAT32.386's.

The Control Panel applet **32-bit File System** (FAT32.CPL) shows:
- each drive: type, size, free space, cluster size, BIOS drive, and whether FAT32.386 serves it, or why not;
- the swap file;
- the driver's counters.

### Other SYSTEM.INI settings

| `[FAT32]` key | Meaning |
|---|---|
| `Drives=CD` | Only these drives. Default: every FAT32 drive, and every FAT16 drive IFSMGR did not map for VFAT itself. |
| `CD=0` | Leave the CD/DVD drives with MSCDEX (see below). |
| `UDF=1` | On discs with both ISO 9660 and UDF, read UDF. |
| `LFN=0` | No long-name API (71xxh) for MS-DOS programs. |
| `Debug=1` | Log to I/O port E9h (QEMU's `-debugcon`). |
| `Pause=1` | Debugging aid: spin at the end of Device_Init until the logged address is cleared, so a debugger can look at the other VxDs' init code. |

### "File Access: 32-Bit" in WfW's own Control Panel

The Virtual Memory dialog lists the drives VFAT.386 reports. It uses VFAT's PM API: device 486h, AX=3, ES:BX → count, 0, drive numbers.
- FAT32.386 answers the same call on its own device ID, 3F32h.
- For the dialog to ask it, CPWIN386.CPL needs a one-word patch: in segment 1 at offset 4AC1h, `push 486h` becomes `push 3F32h` (file offset 16581h in WfW 3.11's CPWIN386.CPL).
- Without the patch everything works; that line just says 16-Bit.

## CD and DVD drives

Under WfW 3.11, every CD access normally runs MSCDEX and a real-mode CD driver in V86 mode. FAT32.386 can read ISO 9660 discs in 32-bit code instead:
- **Needs** WINDISK's `WINCD.SYS` as the DOS CD driver (`MSCDEX /D:WINCD001`), and a WINDISK.386 that offers the CD lookup service (service 6). WINDISK announces it through `WINF_INFO` (caps bit 0). WINDISK 1.2 does not have it yet: the change is proposed upstream. Without it, FAT32.386 leaves the CD drives with MSCDEX.
- **How:** at Device_Init FAT32.386 asks MSCDEX for its drive letters, gives each WINCD001 drive a stand-in BlockDev device and an entry in IFSMGR's table, and IFSMGR then mounts the letter through FAT32.386. Sectors are read through WINDISK.386, with a 16-sector cache.
- **Disc changes** are seen through WINDISK's change count. Right after a swap, FAT32.386 waits up to 3 seconds for the drive rather than fail with "not ready".
- **ISO 9660 and UDF** (1.02 to 2.60). On a disc with both, ISO 9660 is read, as MSCDEX would; `[FAT32] UDF=1` reads UDF instead:
  - **Joliet** discs are read through their Unicode directory tree, so long names come through.
  - **Multisession** CD-Rs: the last session's volume is read (READ TOC through WINDISK's packet command).
  - **Files in several extents** (over 4 GB on DVDs) are one entry.
  - **UDF partitions:** physical; sparable (CD-RW/DVD-RW packet writing, through the sparing table); virtual (CD-R/DVD-R written incrementally, through the VAT); and metadata (UDF 2.50+ Blu-ray).
  - **Long names** from Joliet, UDF and ISO 9660 level 2 reach DOS and Windows programs through the long-name API, read only.
  - **Speed:** small reads of a CD file read ahead 32 KB (a DOS program reading 512 bytes at a time no longer costs a drive command per request), and names are looked up from where the last one in that directory was found.
  - **UDF extended allocation descriptors** are read too.
  - **Audio CDs** show their tracks as `TRACK01.WAV`… (44.1 kHz 16-bit stereo, read digitally with READ CD), so `COPY E:\TRACK01.WAV C:\` rips a track. Playing through MCI is unchanged (WINDISK's WINCD.SYS answers MSCDEX's audio requests). Tested against an emulated drive only: QEMU's CD drive has no audio.
- **Read only; the 8.3 calls see 8.3 names.** ISO's `;1` and a trailing dot are dropped. A name that does not fit 8.3 gets a stable alias: its first three letters, `~` and four hex digits of a hash of the whole name (`Long File Name.text` → `LON~8674.TEX`).
- At Windows' exit the letter's CDS entry is put back, so MSCDEX has the drive again in MS-DOS.
- `[FAT32] CD=0` turns it off.

## Floppy drives

With [FLOPPY.386](https://github.com/jedixo/floppy-wfw311), which drives the floppy controller in 32-bit code, FAT32.386 also serves A: and B: (FAT12):
- **How:** FLOPPY.386 registers each drive with BlockDev and puts a media-change function after the descriptor. FAT32.386 maps the floppy letters with stand-in devices, as for CDs, and IFSMGR mounts them through FAT32.386.
- **Disk changes:** the disk is looked at once per request. After a change the volume is read again, and files opened on the old disk fail with "invalid disk change". No disk gives "not ready"; a write-protected disk gives "write protect".

## MS-DOS disk functions

IFSMGR 3.11 refuses some MS-DOS calls for any drive an FSD serves, without asking the FSD. FAT32.386 hooks V86 INT 21h, 25h and 26h ahead of IFSMGR for its drives, so FORMAT, DISKCOPY, LABEL and DIR's serial number work:
- **Generic IOCTL** (440Dh, categories 08h/48h) and **get/set media ID** (6900h/6901h): passed to the drive's MS-DOS block device driver, as MS-DOS does. 4411h ("is this supported?") is answered.
- **Absolute disk read/write** (INT 25h/26h, 7305h): through BlockDev.
- **Extended free space** (7303h): answered from the volume. Before this, MS-DOS answered it with nothing, and FORMAT printed "0 bytes total disk space".
- **FORMAT on USB letters**: MS-DOS has no driver behind a USB.386 slot's letter, so FORMAT used to fail. FAT32.386 now provides what FORMAT needs:
  - It answers the generic IOCTL (440Dh) as IO.SYS does for a partition: device parameters from the stick's boot sector and real size, track calls, media ID and the access flag.
  - Each USB letter gets a drive parameter block in global V86 memory, linked from its CDS.
  - TRUENAME of `E:\` and `E:CON` returns `E:\` and `E:/CON`. FORMAT checks both; without them it reported "Cannot format an ASSIGNed or SUBSTed drive".
  - Tested with `FORMAT E: /Q /U` on a 300 MB stick; the result checked clean on the host.
- **Volume labels** through extended FCBs (16h/13h with attribute 08h).

## Long file names

Long names (VFAT, as Windows 95 and later write them) are read, created and kept:
- **On the disk:** a long name sits in entries of attribute 0Fh before its short entry, each carrying the short name's checksum. Pieces that do not belong to the entry after them are ignored. New names get Windows 95's short aliases: the name itself if it is a valid upper-case 8.3 name, its upper-case form if only the case differs (`readme.txt` → `README.TXT`), else a basis and `~n` (`A File With A Long Name.txt` → `AFILEW~1.TXT`).
- **For MS-DOS programs in DOS boxes:** IFSMGR 3.11 gives a file system driver 8.3 paths only, and MS-DOS 7.1 has no long-name functions of its own. FAT32.386 answers the long-name API (INT 21h 71xxh) for its drives: 7139h/713Ah/713Bh MD/RD/CD, 7141h delete (with wildcards), 7143h attributes and times, 7147h current directory, 714Eh/714Fh/71A1h searches, 7156h rename and move, 7160h short/long/full path, 716Ch open/create, 71A0h volume information, 71A7h/71A8h time and short-name conversion. MS-DOS 7.1's COMMAND.COM then shows and takes long names (`DIR`, `MD "Long Name"`, `COPY`, `REN`, `CD`), as do XCOPY and other LFN-aware DOS programs.
  - Paths are resolved by FAT32.386, by long or short names. Opening a file or changing directory then goes on to IFSMGR as the 8.3 call with the short path, so handles, sharing and the current directory stay IFSMGR's. A new long-named entry is made by FAT32.386, then opened through its alias. DOS device names (`> nul`) go to MS-DOS.
  - **Windows programs** (and DPMI programs) get the same API: WfW passes a protected-mode INT 21h it does not know to V86 mode without translating its pointers, so FAT32.386 takes over the protected-mode INT 21h vector (as DOSLFN's LFNXLAT.386 does) and has V86MMGR copy each 71xxh call's strings and buffers below 1 MB. Windows 3.x programs that look for the API (Calmira, or Win32s with W32SX) can then use long names. `test/lfnwin` (LFNWIN.EXE) calls every function from a Windows program.
- **Kept when files move:** an 8.3 rename that moves a file to another directory under the same short name keeps its long name.
- **Tunneling** (as Windows NT does it): the long name and creation time of a file deleted or renamed away through an 8.3 call are kept for 15 seconds. A file made in the same directory under the same short name within that time gets them back. 16-bit programs save a document by renaming or deleting it and writing it again under its alias; without tunneling every save would lose the long name.
- Code pages 437 and 850 (the active one, from INT 21h 6601h) for the conversion between the disk's Unicode and MS-DOS's characters.
- `[FAT32] LFN=0` turns the API off.

## Reliability and speed (2026-12)

- **A sector that does not read is an error**, never "end of directory" or "end of chain". RD of a directory with an unreadable sector fails rather than freeing its files; a chain is never extended over a FAT link that only failed to read; the request reports the error.
- **DEL with wildcards** leaves open files. A directory cannot be moved into itself.
- **Searches** keep their position in the DTA, so any number can be under way: XCOPY /S, DIR /S and DELTREE over deep trees (before, a table of 64 searches made an outer search lose its place; an XCOPY /S of 264 names copied 162). CD searches use a table that never continues a search in another directory.
- **Limits enforced:** writes stop below 4 GB; absolute disk I/O past the volume is refused (it would reach the next partition); clusters the FAT cannot describe are not used; volumes are refused when the FATs are not mirrored, the FAT32 version is not 0.0, or the boot sector is otherwise not valid; at most 65536 entries in a directory.
- **Clean-shutdown flag** in FAT[1]: cleared before the first change, set again at Windows' exit once everything is written, so SCANDISK and other systems see a volume Windows did not leave cleanly.
- **Cache:** a sector that fails to write stays dirty (retried); the FAT goes out first when clusters were allocated, the directory first when they were freed.
- **Gaps read as zeros:** a write past a file's end, or a larger size, writes zeros over the part skipped, so what lay in those clusters (a deleted file's data) is never read back.
- **Speed:** each open file keeps a map of its cluster runs (up to 24), so seeking back and forth in a large file needs no walk along the FAT; the sector cache holds 256 sectors (128 KB), found through a hash; a write's clusters are allocated together and written in one transfer (a 4 MB file in 64 KB writes: 515 disk commands, before 8645); small reads read ahead 16 KB within the file (512-byte reads of 256 KB: 21 commands, before 517); free clusters are searched a FAT sector at a time; a growing file's clusters are looked for after its last one.

## How it works

The full notes are in `README.TXT`. In short:
- **The interface:** IFSMGR 3.11 (IFS interface version 16h) is an earlier revision of the Windows 95 design. It uses:
  - an ioreq per call, with the Windows 95 field layout;
  - a volume function table, version 314h, with 13 functions;
  - a handle table (read, write, then seek/close/commit/locks/times);
  - plain ANSI paths;
  - DOS-DTA style searches.

  This was learned by disassembling VFAT.386.
- **Drive mapping:** FAT32.386 initialises after IFSMGR. It reads IO.SYS's drive data tables (INT 2Fh 0803h), checks each boot sector through BlockDev, and fills in IFSMGR's per-drive table, which IFSMGR never fills for FAT32. It then registers with `IFSMgr_RegisterMount`.
  - IFSMGR's table addresses are found from the dynamically linked `IFSMgr_Get_Version` call, and checked against IFSMGR's own code that references them. Any other IFSMGR build is left alone.
- **Disk I/O:** through `BlockDev_Send_Command`. FAT, directory and FSInfo sectors are cached and written back at the end of every request.
- **Handing back to MS-DOS:** at Windows' exit, SMARTDRV is reset, MS-DOS's buffers are flushed, and the drives' DPBs are marked for rebuilding. MS-DOS then sees a consistent disk.

## Limits

- **Names:** long names through the 71xxh API (see above), for MS-DOS and Windows programs that use it; programs that use only the 8.3 calls see 8.3 names. A rename within a directory through an 8.3 call drops the long name (it is tunneled for 15 seconds).
- **Sharing:** file sharing modes and byte-range locks go through WfW's VSHARE.386 (as with VFAT). `test/shrt.c` gives the same results as MS-DOS with SHARE. Conflicts reach MS-DOS programs as error 05h, which is IFSMGR's translation and the same with VFAT. Renaming or deleting an open file is refused.
- **Free space:** INT 21h 36h reports free space scaled to 16-bit counts, as MS-DOS 7.1 does for FAT32 (at most 2 GB).
- **FORMAT's summary:** in an MS-DOS window under Windows it prints "0 bytes total disk space", because it reads MS-DOS's drive parameter block, which does not see the new disk. The disk itself is right.
- **Testing:** in QEMU (PIIX3 IDE and ICH9 AHCI with WINDISK):
  - FAT32 and FAT16 boot drives and a FAT32 second drive;
  - XCOPY of 837 files, DELTREE, and copy-and-compare of 92 DLLs under Windows and in MS-DOS afterwards;
  - MS-DOS CHKDSK clean.

  - 2026-12: XCOPY /S of a 90-directory tree identical to its source, DELTREE, long names through COMMAND.COM;
  - `test/host`: the file system code run on the host against FAT32, FAT16 and ISO 9660 images in memory, with injected read errors and its own CHKDSK after every test (`sh test/host/build.sh`, then `test/host/fattest.exe`).

  Not yet on real hardware. Keep backups.

## Building

You need Open Watcom v2 (`WATCOM_DIR`, default `C:\WATCOM`), NASM 2.16 (`NASM_DIR` or PATH) and Python 3, under Git Bash on Windows.

```sh
sh build.sh        # FAT32.386
sh cpl/build.sh    # cpl/fat32.cpl
```

`fixle.py` marks the linked LE file for the Windows 3.1 VMM loader: data pages on 512-byte boundaries, preload, export flags.

## License

MIT, see `LICENSE`.
