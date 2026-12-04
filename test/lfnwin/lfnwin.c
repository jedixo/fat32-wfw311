/* lfnwin.c - LFNWIN.EXE: the long-name API (INT 21h 71xxh) called from a Windows program
   (protected mode), as FAT32.386 translates it (fsdent.asm thk_pm21, lfn.c lfn_pm_script).
   Every call and its result goes to C:\LFNWIN.TXT; the program then ends. Open Watcom,
   16-bit Windows, large model: build.sh. */
#include <windows.h>
#include <dos.h>
#include <stdio.h>
#include <string.h>

static FILE *out;
static char fd[318];                    /* WIN32_FIND_DATA */
static char buf[300];

/* INT 21h with DS:DX/DS:SI -> s, ES:DI -> d; the error (CF) or 0 */
static int call(unsigned ax, unsigned bx, unsigned cx, unsigned dx, unsigned si, const char far *s, char far *d, union REGS *o)
{
    union REGS r;
    struct SREGS sr;
    segread(&sr);
    memset(&r, 0, sizeof(r));
    r.x.ax = ax; r.x.bx = bx; r.x.cx = cx; r.x.dx = dx; r.x.si = si;
    if (s) { sr.ds = FP_SEG(s); if (si == 0xFFFF) r.x.si = FP_OFF(s); else r.x.dx = FP_OFF(s); }
    if (si == 0xFFFF && !s) r.x.si = 0;
    if (d) { sr.es = FP_SEG(d); r.x.di = FP_OFF(d); }
    intdosx(&r, &r, &sr);
    if (o) *o = r;
    return r.x.cflag ? r.x.ax : 0;
}
#define SI_PTR 0xFFFF                   /* the string at DS:SI (si argument) */

static void list(const char *pat)
{
    union REGS o;
    unsigned h;
    int e = call(0x714E, 0, 0x16, 0, 1, pat, fd, &o);
    fprintf(out, "714E %s -> %d\n", pat, e);
    if (e) return;
    h = o.x.ax;
    do fprintf(out, "   %s | %s | %lu bytes\n", fd + 0x2C, fd + 0x130, *(unsigned long *)(fd + 0x20));
    while (!call(0x714F, h, 0, 0, 1, 0, fd, 0));
    fprintf(out, "71A1 -> %d\n", call(0x71A1, h, 0, 0, 0, 0, 0, 0));
}

int PASCAL WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    union REGS o;
    int e;
    unsigned h;
    static const char txt[] = "Written by a Windows program through the long-name API.\r\n";
    (void)hi; (void)hp; (void)cmd; (void)show;
    out = fopen("C:\\LFNWIN.TXT", "w");
    if (!out) return 1;
    buf[0] = 0;
    e = call(0x71A0, 0, sizeof(buf), 0, 0, "C:\\", buf, &o);
    fprintf(out, "71A0 C:\\ -> %d, flags %04X, max name %u, path %u, file system %s\n", e, o.x.bx, o.x.cx, o.x.dx, buf);
    fprintf(out, "7139 -> %d\n", call(0x7139, 0, 0, 0, 0, "C:\\Win Long Directory", 0, 0));
    e = call(0x716C, 2, 0, 0x12, SI_PTR, "C:\\Win Long Directory\\Made by a Windows program.txt", 0, &o);
    fprintf(out, "716C create -> %d, action %u\n", e, o.x.cx);
    if (!e) {
        union REGS r;
        struct SREGS sr;
        h = o.x.ax;
        segread(&sr);
        r.x.ax = 0x4000; r.x.bx = h; r.x.cx = sizeof(txt) - 1; r.x.dx = FP_OFF((const char far *)txt); sr.ds = FP_SEG((const char far *)txt);
        intdosx(&r, &r, &sr);
        fprintf(out, "4000 write -> %u bytes\n", r.x.ax);
        r.x.ax = 0x3E00; r.x.bx = h; intdos(&r, &r);
    }
    list("C:\\Win Long Directory\\*");
    e = call(0x7160, 0, 1, 0, SI_PTR, "C:\\Win Long Directory\\Made by a Windows program.txt", buf, 0);
    fprintf(out, "7160 short -> %d: %s\n", e, buf);
    e = call(0x7160, 0, 2, 0, SI_PTR, "c:\\WINLON~1\\MADEBY~1.TXT", buf, 0);
    fprintf(out, "7160 long -> %d: %s\n", e, buf);
    fprintf(out, "7156 -> %d\n", call(0x7156, 0, 0, 0, 0, "C:\\Win Long Directory\\Made by a Windows program.txt", "C:\\Win Long Directory\\Renamed by Windows.txt", 0));
    fprintf(out, "713B -> %d\n", call(0x713B, 0, 0, 0, 0, "C:\\Win Long Directory", 0, 0));
    memset(buf, 0, sizeof(buf));
    e = call(0x7147, 0, 0, 3, SI_PTR, buf, 0, 0);
    fprintf(out, "7147 -> %d: %s\n", e, buf);
    call(0x713B, 0, 0, 0, 0, "C:\\", 0, 0);
    e = call(0x71A7, 1, 0x6000, 0x5A21, 0, 0, buf, 0);   /* 2025-01-01 12:00 -> FILETIME */
    fprintf(out, "71A7 BL=1 -> %d: %08lX%08lX\n", e, *(unsigned long *)(buf + 4), *(unsigned long *)buf);
    e = call(0x71A7, 0, 0, 0, SI_PTR, buf, 0, &o);
    fprintf(out, "71A7 BL=0 -> %d: date %04X time %04X\n", e, o.x.dx, o.x.cx);
    memset(buf, 0, sizeof(buf));
    e = call(0x71A8, 0, 0, 0x0100, SI_PTR, "Some Long Name.txt", buf, 0);
    fprintf(out, "71A8 -> %d: %s\n", e, buf);
    list("C:\\Win Long Directory\\*.*");
    fprintf(out, "done\n");
    fclose(out);
    return 0;
}
