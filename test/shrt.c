/* shrt.c - SHRT.EXE: MS-DOS file sharing and record locking test.
   usage: SHRT X:\FILE.TST OUT.TXT    (the child mode is internal)
   Writes one line per check: what it did, the expected result, the result, OK/BAD.
   Run under Windows (FAT32.386 + VSHARE.386) and in plain MS-DOS with SHARE to compare. */
#include <dos.h>
#include <stdio.h>
#include <string.h>
#include <process.h>

static FILE *out;
static int bad;

static int dosopen(const char *name, unsigned mode, unsigned *err)
{
    union REGS r;
    struct SREGS s;
    segread(&s);
    r.x.ax = 0x3D00 | (mode & 0xFF);
    r.x.dx = (unsigned)name;
    intdosx(&r, &r, &s);
    *err = r.x.cflag ? r.x.ax : 0;
    return r.x.cflag ? -1 : r.x.ax;
}

static void dosclose(int h)
{
    union REGS r;
    r.x.ax = 0x3E00;
    r.x.bx = h;
    intdos(&r, &r);
}

static unsigned dosread(int h, void *buf, unsigned n, unsigned *got)
{
    union REGS r;
    struct SREGS s;
    segread(&s);
    r.x.ax = 0x3F00;
    r.x.bx = h;
    r.x.cx = n;
    r.x.dx = (unsigned)buf;
    intdosx(&r, &r, &s);
    *got = r.x.cflag ? 0 : r.x.ax;
    return r.x.cflag ? r.x.ax : 0;
}

static unsigned doslock(int h, int unlock, unsigned long off, unsigned long len)
{
    union REGS r;
    r.x.ax = unlock ? 0x5C01 : 0x5C00;
    r.x.bx = h;
    r.x.cx = (unsigned)(off >> 16);
    r.x.dx = (unsigned)off;
    r.x.si = (unsigned)(len >> 16);
    r.x.di = (unsigned)len;
    intdos(&r, &r);
    return r.x.cflag ? r.x.ax : 0;
}

static void check(const char *what, unsigned expect, unsigned got)
{
    int ok = (expect == 0) == (got == 0);
    if (!ok) bad++;
    fprintf(out, "%-52s expect %s got %02Xh  %s\n", what, expect ? "error" : "ok   ", got, ok ? "OK" : "BAD");
}

int main(int argc, char **argv)
{
    unsigned e, got;
    int h1, h2;
    char buf[64];
    if (argc > 2 && !strcmp(argv[1], "/CHILD")) {
        /* child: read the first bytes the parent has locked: lock violation (21h) expected */
        h1 = dosopen(argv[2], 0x40, &e);
        if (h1 < 0) return 0x80 | e;
        e = dosread(h1, buf, 16, &got);
        dosclose(h1);
        return e;
    }
    if (argc < 3) { puts("usage: SHRT X:\\FILE.TST OUT.TXT"); return 1; }
    out = fopen(argv[2], "w");
    if (!out) return 1;
    {   /* the test file: 4 KB */
        FILE *f = fopen(argv[1], "wb");
        int i;
        if (!f) { fprintf(out, "cannot create %s\n", argv[1]); return 1; }
        for (i = 0; i < 4096; i++) fputc(i & 0xFF, f);
        fclose(f);
    }
    /* sharing modes */
    h1 = dosopen(argv[1], 0x12, &e);                 /* read/write, deny all */
    check("open rw deny-all", 0, e);
    h2 = dosopen(argv[1], 0x40, &e);                 /* read, deny none */
    check("second open while deny-all is open", 1, e);
    if (h2 >= 0) dosclose(h2);
    dosclose(h1);
    h2 = dosopen(argv[1], 0x40, &e);
    check("second open after the deny-all handle closed", 0, e);
    if (h2 >= 0) dosclose(h2);
    h1 = dosopen(argv[1], 0x20, &e);                 /* read, deny write */
    check("open read deny-write", 0, e);
    h2 = dosopen(argv[1], 0x41, &e);                 /* write, deny none */
    check("open for writing while deny-write is open", 1, e);
    if (h2 >= 0) dosclose(h2);
    h2 = dosopen(argv[1], 0x40, &e);                 /* read, deny none */
    check("open for reading while deny-write is open", 0, e);   /* allowed (MS-DOS + SHARE) */
    if (h2 >= 0) dosclose(h2);
    h2 = dosopen(argv[1], 0x20, &e);                 /* read, deny write */
    check("second read deny-write", 0, e);
    if (h2 >= 0) dosclose(h2);
    dosclose(h1);
    /* record locks */
    h1 = dosopen(argv[1], 0x42, &e);                 /* read/write, deny none */
    check("open rw deny-none for locking", 0, e);
    check("lock bytes 0-99", 0, doslock(h1, 0, 0, 100));
    check("lock bytes 50-149 again (overlap)", 1, doslock(h1, 0, 50, 100));
    check("read bytes 0-15 through the owner", 0, dosread(h1, buf, 16, &got));
    e = spawnl(P_WAIT, argv[0], argv[0], "/CHILD", argv[1], NULL);
    check("another process reads bytes 0-15 (locked)", 1, e);
    check("unlock bytes 0-99", 0, doslock(h1, 1, 0, 100));
    check("unlock bytes 0-99 again", 1, doslock(h1, 1, 0, 100));
    e = spawnl(P_WAIT, argv[0], argv[0], "/CHILD", argv[1], NULL);
    check("another process reads bytes 0-15 (unlocked)", 0, e);
    check("lock bytes 200-299, then close without unlock", 0, doslock(h1, 0, 200, 100));
    dosclose(h1);
    h1 = dosopen(argv[1], 0x42, &e);
    check("lock bytes 200-299 again after the close", 0, doslock(h1, 0, 200, 100));
    doslock(h1, 1, 200, 100);
    dosclose(h1);
    fprintf(out, "%s\n", bad ? "SOME BAD" : "ALL OK");
    fclose(out);
    return bad;
}
