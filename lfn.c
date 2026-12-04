/* lfn.c - long file names (VFAT) for FAT32.386; included by fat32.c.

   On the disk a long name is kept, 13 characters at a time, in entries of attribute 0Fh
   before its short entry: the last piece first (ordinal | 40h), every piece carrying the
   short name's checksum. lnext reads them back and checks order and checksum; pieces that
   do not belong to the entry after them are ignored. lplace writes them. The short alias
   comes from lshort. the name itself when it is a valid upper-case 8.3 name; its
   upper-case form when only the case differs; otherwise a basis and "~n".

   The API. IFSMGR 3.11 gives a file system driver 8.3 paths only, and MS-DOS 7.1 has no
   long-name functions of its own (under Windows 95 its IFSMGR has them). For the drives
   FAT32.386 serves, the V86 INT 21h hook answers the 71xxh functions: paths are resolved
   here, by long or short names; whatever opens a file or changes the current directory
   goes on to IFSMGR as the 8.3 function with the short path (in a buffer below 1 MB, one
   per VM), so handles, sharing and the CDS stay IFSMGR's. Entries with long names are
   made here, then opened by their alias. Protected-mode callers (Windows programs): WfW
   does not translate the pointers of 71xxh calls, so FAT32.386 takes over the PM INT 21h
   vector and has V86MMGR translate them (lfn_pm_script, fsdent.asm thk_pm21).
   [FAT32] LFN=0: off. */

static int lfnon;               /* the API is answered */
static u32 lvla;                /* the per-VM buffer below 1 MB (V86 linear), 0 = none */
static u32 lfnsem;              /* one long-name call at a time (the static buffers below) */
extern u32 __cdecl vmm_global_v86(u32 size, u32 flags);
extern u32 __cdecl vmm_hook_pm_21(void);
struct cdvol;
static struct cdvol *cdvol_of(int drive);        /* a CD/DVD drive of cdfs.c (included later) */

/* ---- OEM <-> Unicode: code page 437 or 850 (INT 21h 6601h at Device_Init) ---- */
static const u16 cp437[128] = {
    0x00C7,0x00FC,0x00E9,0x00E2,0x00E4,0x00E0,0x00E5,0x00E7,0x00EA,0x00EB,0x00E8,0x00EF,0x00EE,0x00EC,0x00C4,0x00C5,
    0x00C9,0x00E6,0x00C6,0x00F4,0x00F6,0x00F2,0x00FB,0x00F9,0x00FF,0x00D6,0x00DC,0x00A2,0x00A3,0x00A5,0x20A7,0x0192,
    0x00E1,0x00ED,0x00F3,0x00FA,0x00F1,0x00D1,0x00AA,0x00BA,0x00BF,0x2310,0x00AC,0x00BD,0x00BC,0x00A1,0x00AB,0x00BB,
    0x2591,0x2592,0x2593,0x2502,0x2524,0x2561,0x2562,0x2556,0x2555,0x2563,0x2551,0x2557,0x255D,0x255C,0x255B,0x2510,
    0x2514,0x2534,0x252C,0x251C,0x2500,0x253C,0x255E,0x255F,0x255A,0x2554,0x2569,0x2566,0x2560,0x2550,0x256C,0x2567,
    0x2568,0x2564,0x2565,0x2559,0x2558,0x2552,0x2553,0x256B,0x256A,0x2518,0x250C,0x2588,0x2584,0x258C,0x2590,0x2580,
    0x03B1,0x00DF,0x0393,0x03C0,0x03A3,0x03C3,0x00B5,0x03C4,0x03A6,0x0398,0x03A9,0x03B4,0x221E,0x03C6,0x03B5,0x2229,
    0x2261,0x00B1,0x2265,0x2264,0x2320,0x2321,0x00F7,0x2248,0x00B0,0x2219,0x00B7,0x221A,0x207F,0x00B2,0x25A0,0x00A0 };
static const u16 cp850[128] = {
    0x00C7,0x00FC,0x00E9,0x00E2,0x00E4,0x00E0,0x00E5,0x00E7,0x00EA,0x00EB,0x00E8,0x00EF,0x00EE,0x00EC,0x00C4,0x00C5,
    0x00C9,0x00E6,0x00C6,0x00F4,0x00F6,0x00F2,0x00FB,0x00F9,0x00FF,0x00D6,0x00DC,0x00F8,0x00A3,0x00D8,0x00D7,0x0192,
    0x00E1,0x00ED,0x00F3,0x00FA,0x00F1,0x00D1,0x00AA,0x00BA,0x00BF,0x00AE,0x00AC,0x00BD,0x00BC,0x00A1,0x00AB,0x00BB,
    0x2591,0x2592,0x2593,0x2502,0x2524,0x00C1,0x00C2,0x00C0,0x00A9,0x2563,0x2551,0x2557,0x255D,0x00A2,0x00A5,0x2510,
    0x2514,0x2534,0x252C,0x251C,0x2500,0x253C,0x00E3,0x00C3,0x255A,0x2554,0x2569,0x2566,0x2560,0x2550,0x256C,0x00A4,
    0x00F0,0x00D0,0x00CA,0x00CB,0x00C8,0x0131,0x00CD,0x00CE,0x00CF,0x2518,0x250C,0x2588,0x2584,0x00A6,0x00CC,0x2580,
    0x00D3,0x00DF,0x00D4,0x00D2,0x00F5,0x00D5,0x00B5,0x00FE,0x00DE,0x00DA,0x00DB,0x00D9,0x00FD,0x00DD,0x00AF,0x00B4,
    0x00AD,0x00B1,0x2017,0x00BE,0x00B6,0x00A7,0x00F7,0x00B8,0x00B0,0x00A8,0x00B7,0x00B9,0x00B3,0x00B2,0x25A0,0x00A0 };
static const u16 *cphi = cp437;

static u16 oem2u(u8 c) { return c < 0x80 ? c : cphi[c - 0x80]; }
static int u2oem(u16 u)                 /* -1: not in the code page */
{
    int i;
    if (u < 0x80) return u;
    for (i = 0; i < 128; i++) if (cphi[i] == u) return 0x80 + i;
    return -1;
}
static u16 uupc(u16 u)
{
    if (u >= 'a' && u <= 'z') return (u16)(u - 32);
    if (u >= 0xE0 && u <= 0xFE && u != 0xF7) return (u16)(u - 32);
    if (u >= 0x3B1 && u <= 0x3C9 && u != 0x3C2) return (u16)(u - 32);
    return u;
}
static u8 oemupc(u8 c) { int x = u2oem(uupc(oem2u(c))); return (u8)(x < 0 ? c : x); }

/* ---- names ---- */
#define LMAX 255
struct lname { int n; u16 c[LMAX + 1]; };

static int same11(const u8 *a, const u8 *b) { int i; for (i = 0; i < 11; i++) if (a[i] != b[i]) return 0; return 1; }
static int same11_8(const u8 *a, const u8 *b) { int i; for (i = 0; i < 8; i++) if (a[i] != b[i]) return 0; return 1; }

static u8 lsum(const u8 *n)
{
    u8 s = 0;
    int i;
    for (i = 0; i < 11; i++) s = (u8)(((s & 1) << 7) + (s >> 1) + n[i]);
    return s;
}

static int lfrom(const char *s, int n, struct lname *ln)   /* OEM -> name; -1 too long */
{
    int i;
    if (n > LMAX) return -1;
    for (i = 0; i < n; i++) ln->c[i] = oem2u((u8)s[i]);
    ln->n = n;
    return 0;
}

/* name -> OEM (NUL-terminated, max bytes); characters not in the code page become '_';
   returns 1 if any did */
static int lto(const struct lname *ln, char *out, int max)
{
    int i, lossy = 0;
    for (i = 0; i < ln->n && i < max - 1; i++) {
        int x = u2oem(ln->c[i]);
        if (x < 0) { x = '_'; lossy = 1; }
        out[i] = (char)x;
    }
    out[i] = 0;
    return lossy;
}

static int leq(const struct lname *a, const struct lname *b)
{
    int i;
    if (a->n != b->n) return 0;
    for (i = 0; i < a->n; i++) if (uupc(a->c[i]) != uupc(b->c[i])) return 0;
    return 1;
}

/* the name of a short entry ("NAME.EXT"), NT's lower-case flags (ntres 08h/10h) applied */
static void lshortname(const struct dent *d, struct lname *ln)
{
    char s[13];
    int i;
    dotname(d->name, s);
    for (i = 0; s[i]; i++) ln->c[i] = oem2u((u8)s[i]);
    ln->n = i;
    if (d->ntres & 0x18) {
        int dot = 0;
        for (i = 0; i < ln->n; i++) {
            u16 c = ln->c[i];
            if (c == '.') { dot = 1; continue; }
            if (c >= 'A' && c <= 'Z' && (d->ntres & (dot ? 0x10 : 0x08))) ln->c[i] = (u16)(c + 32);
        }
    }
}

/* Win32 wildcards ('*' any run, '?' one character), case-insensitive; "*.*" is all */
static int lwild(const u16 *p, int pn, const u16 *s, int sn)
{
    while (pn) {
        if (*p == '*') {
            int k;
            p++; pn--;
            if (!pn) return 1;
            for (k = 0; k <= sn; k++) if (lwild(p, pn, s + k, sn - k)) return 1;
            return 0;
        }
        if (!sn) return pn == 2 && p[0] == '.' && p[1] == '*' ? 1 : 0;   /* "name.*" matches "name" */
        if (*p != '?' && uupc(*p) != uupc(*s)) return 0;
        p++; pn--; s++; sn--;
    }
    return !sn;
}
/* a search pattern against an entry: its long name or its short one (Win32 wildcards),
   or, as MS-DOS matches, its 11-byte short name against the pattern made an FCB name
   ("????????.???" and "*.*" from DOS programs: '?' also matches no character there) */
static int lmatch(const struct lname *pat, const struct lname *ln, const struct lname *sn, const u8 *name11)
{
    char o[LMAX + 1];
    u8 fcb[11];
    if (pat->n == 3 && pat->c[0] == '*' && pat->c[1] == '.' && pat->c[2] == '*') return 1;
    if (lwild(pat->c, pat->n, ln->c, ln->n) || lwild(pat->c, pat->n, sn->c, sn->n)) return 1;
    if (!lto(pat, o, sizeof(o))) {
        int i;
        for (i = 0; o[i]; i++) o[i] = (char)oemupc((u8)o[i]);
        if (!fcbname(o, i, fcb) && match(fcb, name11)) return 1;
    }
    return 0;
}
static int lhaswild(const struct lname *ln) { int i; for (i = 0; i < ln->n; i++) if (ln->c[i] == '*' || ln->c[i] == '?') return 1; return 0; }

/* a long name's characters: not < 20h nor \ / : * ? " < > | (the wildcards are checked
   by the callers that allow them) */
static int lvalid(const struct lname *ln)
{
    int i;
    if (!ln->n) return 0;
    for (i = 0; i < ln->n; i++) {
        u16 c = ln->c[i];
        if (c < 0x20 || c == '\\' || c == '/' || c == ':' || c == '"' || c == '<' || c == '>' || c == '|') return 0;
    }
    return 1;
}

/* ---- directories with long names ---- */
static struct lname lcur;               /* lnext: the long name of the entry returned */

/* from entry *i on, the next file or directory entry, its long name in ln (its short
   name if it has none); *i = its index, *first = the index of its first long-name entry
   (= *i without). NULL at the end, or on a read error (fserr). */
static struct dent *lnext(struct diter *it, u32 *i, u32 *first, struct lname *ln)
{
    static u16 buf[20 * 13];
    struct dent *d;
    u32 k, start = 0;
    int total = 0, next = 0;
    u8 chk = 0;
    for (k = *i; (d = dget(it, k, 0)) != 0; k++) {
        u8 *e = (u8 *)d;
        if (!e[0]) return 0;
        if (e[0] == 0xE5) { total = 0; continue; }
        if (e[11] == A_LFN) {
            int ord = e[0] & 0x3F, j;
            static const u8 at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
            if (e[0] & 0x40) {
                if (ord < 1 || ord > 20) { total = 0; continue; }
                total = ord; next = ord; chk = e[13]; start = k;
            } else if (!total || ord != next || e[13] != chk) { total = 0; continue; }
            for (j = 0; j < 13; j++) buf[(ord - 1) * 13 + j] = (u16)(e[at[j]] | e[at[j] + 1] << 8);
            next--;
            continue;
        }
        if (d->attr & A_VOL) { total = 0; continue; }
        *i = k;
        if (total && !next && lsum(d->name) == chk) {
            int n = 0;
            while (n < total * 13 && n < LMAX && buf[n]) { ln->c[n] = buf[n]; n++; }
            ln->n = n;
            *first = start;
            if (n) return d;
        }
        *first = k;
        lshortname(d, ln);
        return d;
    }
    return 0;
}

/* the long name of an entry found by dfind (f->lfn..f->idx), into ln; 1 if it has one */
static int lnameof(struct vol *v, const struct found *f, struct lname *ln)
{
    struct diter it;
    u32 k = f->lfn, first;
    dinit(&it, v, f->dir);
    if (!lnext(&it, &k, &first, ln) || k != f->idx) return 0;
    return first < k;
}

/* a long or short name (case-insensitive) in directory dir: f as dfind fills it, the
   entry's long name in lcur; 0 found, E_NOFILE, E_GENERAL */
static int lfind(struct vol *v, u32 dir, const struct lname *nm, struct found *f)
{
    struct diter it;
    struct dent *d;
    struct lname sn;
    u32 k = 0, first;
    dinit(&it, v, dir);
    f->exists = 0; f->bad = 0; f->dir = dir;
    for (; (d = lnext(&it, &k, &first, &lcur)) != 0; k++) {
        lshortname(d, &sn);
        if (leq(nm, &lcur) || leq(nm, &sn)) {
            f->exists = 1; f->idx = k; f->lfn = first; f->d = *d;
            mcpy(f->name, d->name, 11);
            return 0;
        }
    }
    return fserr ? E_GENERAL : E_NOFILE;
}

/* need free entries in a row in dir: their first index (the directory grows at its end
   when written); E_ACCESS when a FAT16 root or a 65536-entry directory has no room */
static int lfree(struct vol *v, u32 dir, u32 need, u32 *idx)
{
    struct diter it;
    struct dent *d;
    u32 k, run = 0, at = 0;
    dinit(&it, v, dir);
    for (k = 0; (d = dget(&it, k, 0)) != 0; k++) {
        if (!d->name[0]) { if (!run) at = k; run = need; break; }
        if (d->name[0] == 0xE5) { if (!run++) at = k; if (run >= need) break; }
        else run = 0;
    }
    if (fserr) return E_GENERAL;
    if (run < need && !run) at = k;                         /* past the last cluster: grow */
    if (!dir && at + need > v->rootsecs * 16) return E_ACCESS;
    if (at + need > MAXDENT) return E_ACCESS;
    *idx = at;
    return 0;
}

/* write long name ln (NULL: none) and the short entry *src (name set) into dir */
static int lplace(struct vol *v, u32 dir, const struct lname *ln, const struct dent *src, struct found *f)
{
    static const u8 at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    struct diter it;
    struct dent *d;
    u32 n = ln ? (u32)(ln->n + 12) / 13 : 0, start, k;
    u8 chk = lsum(src->name);
    int r;
    if ((r = lfree(v, dir, n + 1, &start)) != 0) return r;
    dinit(&it, v, dir);
    for (k = 0; k < n; k++) {
        u32 ord = n - k, j;
        u8 *e;
        if (!(d = dget(&it, start + k, 1))) return fserr ? E_GENERAL : E_FULL;
        e = (u8 *)d;
        mset(e, 0, 32);
        e[0] = (u8)(ord | (k == 0 ? 0x40 : 0));
        e[11] = A_LFN;
        e[13] = chk;
        for (j = 0; j < 13; j++) {
            u32 pos = (ord - 1) * 13 + j;
            u16 c = (u16)(pos < (u32)ln->n ? ln->c[pos] : pos == (u32)ln->n ? 0 : 0xFFFF);
            e[at[j]] = (u8)c; e[at[j] + 1] = (u8)(c >> 8);
        }
        dmark(&it);
    }
    if (!(d = dget(&it, start + n, 1))) return fserr ? E_GENERAL : E_FULL;
    *d = *src;
    dmark(&it);
    f->dir = dir; f->lfn = start; f->idx = start + n; f->d = *src; f->exists = 1; f->bad = 0;
    mcpy(f->name, src->name, 11);
    return 0;
}

static int sbad(u8 c) { return c <= ' ' || badch(c) || c == '*' || c == '?' || c == '.'; }

/* the short name for long name ln in dir, into sn (11 bytes): 0 = ln is that name (no
   long-name entries), 1 = an alias (long-name entries needed), or an error */
static int lshort(struct vol *v, u32 dir, const struct lname *ln, u8 *sn)
{
    char o[LMAX + 1], base[9], ext[4];
    int lossy = lto(ln, o, sizeof(o)), i, n = ln->n, dot = -1, nb = 0, ne = 0, lower = 0, plain;
    u32 tail;
    struct found f;
    for (i = 0; i < n; i++) if (o[i] == '.') dot = i;
    /* a valid 8.3 name as it is (upper case): no long name */
    plain = !lossy && n && o[0] != '.' && (dot < 0 ? n <= 8 : dot >= 1 && dot <= 8 && n - dot - 1 <= 3);
    for (i = 0; plain && i < n; i++) {
        u8 c = (u8)o[i];
        if (i == dot) continue;
        if (sbad(c)) plain = 0;
        else if (oemupc(c) != c) lower = 1;
    }
    if (plain) {
        for (i = 0; i < n; i++) o[i] = (char)oemupc((u8)o[i]);
        if (fcbname(o, n, sn)) return E_ACCESS;
        if (!lower) return 0;
        if (dfind(v, dir, sn, &f, A_VOL) == E_NOFILE) return 1;     /* its upper-case form */
        if (fserr) return E_GENERAL;
    }
    /* basis: upper case, no spaces nor dots but the last, other bad characters '_' */
    for (i = 0; i < n; i++) {
        u8 c = (u8)o[i];
        if (c == ' ' || (c == '.' && i != dot)) continue;
        if (i == dot) continue;
        c = sbad(c) || (lossy && u2oem(ln->c[i]) < 0) ? (u8)'_' : oemupc(c);
        if (dot >= 0 && i > dot) { if (ne < 3) ext[ne++] = (char)c; }
        else if (nb < 8) base[nb++] = (char)c;
    }
    if (!nb) base[nb++] = '_';
    for (tail = 1; tail < 1000000UL; tail++) {
        char t[8];
        int tl = 0, k;
        u32 x = tail;
        char digits[7];
        int nd = 0;
        while (x) { digits[nd++] = (char)('0' + x % 10); x /= 10; }
        t[tl++] = '~';
        while (nd) t[tl++] = digits[--nd];
        mset(sn, ' ', 11);
        k = nb + tl > 8 ? 8 - tl : nb;
        mcpy(sn, base, (u32)k);
        mcpy(sn + k, t, (u32)tl);
        mcpy(sn + 8, ext, (u32)ne);
        if (dfind(v, dir, sn, &f, A_VOL) == E_NOFILE) return 1;
        if (fserr) return E_GENERAL;
    }
    return E_ACCESS;
}

/* a new entry named ln in dir from *d (all but the name); f: where */
static int lcreate(struct vol *v, u32 dir, const struct lname *ln, struct dent *d, struct found *f)
{
    int r = lshort(v, dir, ln, d->name);
    if (r < 0 || r > 1) return r;
    return lplace(v, dir, r ? ln : 0, d, f);
}

/* ---- tunneling: the long name and creation
   time of an entry deleted or renamed away through an 8.3 call are kept for 15 seconds;
   a file made in the same directory under the same short name within that time gets
   them back. 16-bit programs save a document by renaming or deleting it and writing it
   anew under its alias: without this every save loses the long name. ---- */
#define NTUN 8
#define TUNMS 15000UL
extern u32 __cdecl vmm_ms(void);
struct tun { struct vol *v; u32 dir, when; u8 name[11]; u16 cdate, ctime; u8 ctms; struct lname ln; };
static struct tun tunt[NTUN];

static void tun_put(struct vol *v, const struct found *f)
{
    struct diter it;
    struct dent *d;
    u32 k = f->lfn, first, i, best = 0;
    static struct lname ln;
    dinit(&it, v, f->dir);
    if (!(d = lnext(&it, &k, &first, &ln)) || k != f->idx || first == k) return;   /* no long name */
    for (i = 0; i < NTUN; i++) {
        if (tunt[i].v == v && tunt[i].dir == f->dir && same11(tunt[i].name, d->name)) { best = i; break; }
        if (!tunt[i].v || tunt[i].when < tunt[best].when) best = i;
    }
    tunt[best].v = v; tunt[best].dir = f->dir; tunt[best].when = vmm_ms();
    mcpy(tunt[best].name, d->name, 11);
    tunt[best].cdate = d->cdate; tunt[best].ctime = d->ctime; tunt[best].ctms = d->ctms;
    tunt[best].ln = ln;
}

/* a new entry *d (named) at f (dfind's free slot): with a tunneled long name if one is
   waiting for this short name, else plainly (dwrite) */
static int tun_create(struct vol *v, struct found *f, struct dent *d)
{
    u32 i, now = vmm_ms();
    struct found g;
    if (!(d->attr & A_VOL))
        for (i = 0; i < NTUN; i++) {
            struct tun *t = &tunt[i];
            if (t->v != v || t->dir != f->dir || !same11(t->name, d->name)) continue;
            t->v = 0;
            if (now - t->when > TUNMS) break;
            if (lfind(v, f->dir, &t->ln, &g) != E_NOFILE) break;   /* the long name is in use again */
            d->cdate = t->cdate; d->ctime = t->ctime; d->ctms = t->ctms;
            return lplace(v, f->dir, &t->ln, d, f);
        }
    return dwrite(v, f, d);
}

/* ---- paths ---- */
#define LPMAX 260
struct lpath {
    struct vol *v;
    u32 dir;                    /* the directory holding the last component */
    struct found f;             /* the last component (f.exists; 2 = the root) */
    struct lname name;          /* the last component as given (wildcards possible) */
    struct lname lname;         /* its name on the disk, when it exists */
    char sp[LPMAX + 16];        /* "X:\SHORT\PATH" of the last component (of its directory if absent) */
    char lp[LPMAX + 16];        /* the same in long names */
    int spd, lpd;               /* lengths of sp, lp up to the last component's directory */
};
static struct lpath lpa, lpb;

static struct vol *lvol(int drive)
{
    struct vol *v;
    if (drive < 0 || drive >= 26) return 0;
    for (v = vols; v; v = v->next) if (v->drive == drive) return v;
    return 0;
}

static int lapp(char *s, int len, const char *add)     /* "\add" after s[len]; new length or -1 */
{
    int k = 0;
    if (len + 1 >= LPMAX) return -1;
    s[len++] = '\\';
    while (add[k]) { if (len >= LPMAX) return -1; s[len++] = add[k++]; }
    s[len] = 0;
    return len;
}

/* resolve the absolute path full ("\A\B\C", components long or short) on drive: p
   filled; 0, E_NOPATH, E_NOFILE (bad last name), E_GENERAL. Under fsdsem. */
static int lwalk(int drive, const char *full, struct lpath *p, int wild)
{
    struct vol *v = lvol(drive);
    u32 dirs[64];
    int sl[64], ll[64], depth = 0, slen = 2, llen = 2;
    const char *s = full, *q;
    u32 dir;
    char nm[LMAX + 2];
    p->v = v;
    p->sp[0] = p->lp[0] = (char)('A' + drive); p->sp[1] = p->lp[1] = ':'; p->sp[2] = p->lp[2] = 0;
    if (v->fl && vready(v)) return ioerr ? ioerr : E_NOTREADY;
    dir = rootdir(v);
    p->f.exists = 2; p->f.d.attr = A_DIR; setclus(&p->f.d, dir); p->dir = dir; p->name.n = 0;
    for (;;) {
        int n, last, r;
        while (*s == '\\' || *s == '/') s++;
        if (!*s) break;
        for (q = s; *q && *q != '\\' && *q != '/'; q++) ;
        n = (int)(q - s);
        while (*q == '\\' || *q == '/') q++;
        last = !*q;
        if (n == 1 && s[0] == '.') { s += n; continue; }
        if (n == 2 && s[0] == '.' && s[1] == '.') {
            if (depth) { depth--; dir = dirs[depth]; slen = sl[depth]; llen = ll[depth]; p->sp[slen] = 0; p->lp[llen] = 0; }
            p->f.exists = 2; setclus(&p->f.d, dir); p->dir = dir;
            s += n;
            continue;
        }
        while (n && (s[n - 1] == ' ' || s[n - 1] == '.')) n--;    /* trailing dots and spaces go */
        if (!n || n > LMAX) return last ? E_NOFILE : E_NOPATH;
        if (lfrom(s, n, &p->name)) return E_NOPATH;
        if (!lvalid(&p->name)) return last ? E_NOFILE : E_NOPATH;
        p->dir = dir;
        p->spd = slen; p->lpd = llen;
        if (lhaswild(&p->name)) {
            if (!last || !wild) return last ? E_NOFILE : E_NOPATH;
            p->f.exists = 0; p->f.dir = dir;
            return 0;
        }
        r = lfind(v, dir, &p->name, &p->f);
        if (r == E_GENERAL) return r;
        if (!r) {
            char sh[13];
            p->lname = lcur;
            dotname(p->f.d.name, sh);
            lto(&lcur, nm, sizeof(nm));
            if ((slen = lapp(p->sp, slen, sh)) < 0 || (llen = lapp(p->lp, llen, nm)) < 0) return E_NOPATH;
        }
        if (last) return 0;
        if (r || !(p->f.d.attr & A_DIR) || depth >= 64) return E_NOPATH;
        dirs[depth] = dir; sl[depth] = p->spd; ll[depth] = p->lpd; depth++;
        dir = dclus(v, &p->f.d);
        if (!dir) dir = rootdir(v);
        s = q;
    }
    /* the root, or a path ending in "." / ".." */
    p->dir = dir; p->spd = slen; p->lpd = llen;
    if (!depth && p->f.exists == 2) { p->sp[2] = '\\'; p->sp[3] = 0; p->lp[2] = '\\'; p->lp[3] = 0; }
    return 0;
}

/* ---- the V86 side ---- */
static u8 *lbuf(u32 vm) { return (u8 *)(*(u32 *)(vm + 4) + lvla); }

/* INT 21h in the VM (through IFSMGR), with path (if any) in the per-VM buffer at DS:DX
   (or DS:SI, si set); *r in and out; the DOS error (0 = none) */
static int lcall(u32 vm, u32 *client, struct v86regs *r, const char *path, int si)
{
    if (path) {
        u8 *b = lbuf(vm);
        int k = 0;
        while (path[k] && k < 0x1FF) { b[k] = (u8)path[k]; k++; }
        b[k] = 0;
        r->ds = lvla >> 4;
        if (si) r->esi = lvla & 15; else r->edx = lvla & 15;
    }
    v86_int(vm, client, 0x21, r);
    return (r->flags & 1) ? (int)(r->eax & 0xFFFF) : 0;
}

/* a client path (DS:reg) -> absolute "\..." in out and the drive; -1 = not ours */
static int lprep(u32 vm, u32 *client, const u8 *in, char *out, int *drive)
{
    struct v86regs r;
    int d, k = 0, n;
    const u8 *s = in;
    if (in[0] == '\\' && in[1] == '\\') return -1;                 /* UNC */
    if (in[0] && in[1] == ':') { d = upc(in[0]) - 'A'; s = in + 2; }
    else { mset(&r, 0, sizeof(r)); r.eax = 0x1900; v86_int(vm, client, 0x21, &r); d = (int)(r.eax & 0xFF); }
    if (!lvol(d) && !cdvol_of(d)) return -1;
    *drive = d;
    if (*s != '\\' && *s != '/') {                                  /* relative: the current directory */
        u8 *b = lbuf(vm);
        mset(&r, 0, sizeof(r)); r.eax = 0x4700; r.edx = (u32)d + 1; r.ds = lvla >> 4; r.esi = lvla & 15;
        b[0] = 0;
        v86_int(vm, client, 0x21, &r);
        if (r.flags & 1) return -1;
        out[k++] = '\\';
        for (n = 0; b[n] && k < LPMAX; n++) out[k++] = (char)b[n];
        if (n && k < LPMAX) out[k++] = '\\';
    }
    for (n = 0; s[n] && k < 2 * LPMAX; n++) out[k++] = (char)s[n];
    if (s[n]) return -2;                                            /* too long */
    out[k] = 0;
    return 0;
}

/* is the last component of full a character device of MS-DOS (NUL, CON, PRN, ... and those
   drivers installed)? Its 8-character name (blank-padded) into dev. MS-DOS opens a device
   whatever the directory or extension ("> nul" in a directory of ours): such a name is
   never made an entry. The chain starts at the NUL device header, List of Lists + 22h. */
static int ldevice(u32 vm, u32 *client, const char *full, char *dev)
{
    struct v86regs r;
    u32 hi = *(u32 *)(vm + 4), p, n;
    const char *s = full, *q;
    int k;
    for (q = full; *q; q++) if (*q == '\\' || *q == '/') s = q + 1;
    mset(dev, ' ', 8);
    for (k = 0; s[k] && s[k] != '.' && k < 9; k++) { if (k == 8) return 0; dev[k] = (char)oemupc((u8)s[k]); }
    if (!k) return 0;
    mset(&r, 0, sizeof(r)); r.eax = 0x5200; v86_int(vm, client, 0x21, &r);
    if (r.flags & 1) return 0;
    p = (r.es << 16) | ((r.ebx + 0x22) & 0xFFFF);
    for (n = 0; n < 64 && (p & 0xFFFF) != 0xFFFF; n++) {
        const u8 *h = (const u8 *)(hi + (p >> 16) * 16 + (p & 0xFFFF));
        if ((*(const u16 *)(h + 4) & 0x8000) && same11_8(h + 10, (const u8 *)dev)) return 1;
        p = *(const u32 *)h;
    }
    return 0;
}

static void lbegin(void) { vmm_sem_wait(fsdsem); st.requests++; ioerr = 0; flbad = 0; fserr = 0; freed = 0; }

/* ---- FILETIME (100 ns since 1601) <-> MS-DOS date and time, 32-bit arithmetic ---- */
static void mul32(u32 a, u32 b, u32 *hi, u32 *lo)              /* hi:lo = a * b */
{
    u32 al = a & 0xFFFF, ah = a >> 16, bl = b & 0xFFFF, bh = b >> 16;
    u32 ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh, mid, l;
    mid = (ll >> 16) + (lh & 0xFFFF) + (hl & 0xFFFF);
    l = (ll & 0xFFFF) | (mid << 16);
    *hi = hh + (lh >> 16) + (hl >> 16) + (mid >> 16);
    *lo = l;
}
static void add64(u32 *hi, u32 *lo, u32 xh, u32 xl) { u32 l = *lo + xl; *hi += xh + (l < *lo); *lo = l; }
static u32 div64(u32 *hi, u32 *lo, u32 d)                       /* hi:lo /= d (< 2^24); remainder */
{
    u32 r = 0, qh = 0, ql = 0;
    int i;
    for (i = 3; i >= 0; i--) { r = (r << 8) | ((*hi >> (i * 8)) & 0xFF); qh |= (r / d) << (i * 8); r %= d; }
    for (i = 3; i >= 0; i--) { r = (r << 8) | ((*lo >> (i * 8)) & 0xFF); ql |= (r / d) << (i * 8); r %= d; }
    *hi = qh; *lo = ql;
    return r;
}
static u32 days_from(u32 y, u32 m, u32 d)                       /* days since 1601-01-01 */
{
    static const u16 cum[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    u32 yy = y - 1601;
    u32 days = yy * 365 + yy / 4 - yy / 100 + yy / 400 + cum[(m - 1) % 12] + d - 1;
    if (m > 2 && (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0))) days++;
    return days;
}
static void dos2ft(u16 date, u16 time, u8 ms10, u8 *ft)
{
    u32 y = 1980 + (date >> 9), m = (date >> 5) & 15, d = date & 31, hi, lo, h2, l2;
    if (!m) m = 1;
    if (!d) d = 1;
    mul32(days_from(y, m, d), 86400UL, &hi, &lo);
    add64(&hi, &lo, 0, (u32)(time >> 11) * 3600 + ((time >> 5) & 63) * 60 + (time & 31) * 2);
    mul32(lo, 10000000UL, &h2, &l2);
    h2 += hi * 10000000UL;
    add64(&h2, &l2, 0, (u32)ms10 * 100000UL);
    *(u32 *)ft = l2; *(u32 *)(ft + 4) = h2;
}
static void ft2dos(const u8 *ft, u16 *date, u16 *time, u8 *ms10)
{
    u32 hi = *(const u32 *)(ft + 4), lo = *(const u32 *)ft, r, days, secs, y, m;
    r = div64(&hi, &lo, 100000UL);                               /* in 10 ms units */
    (void)r;
    *ms10 = (u8)div64(&hi, &lo, 100);                            /* hi:lo = seconds */
    secs = div64(&hi, &lo, 86400UL);
    days = lo;
    for (y = 1601; ; y++) { u32 n = days_from(y + 1, 1, 1) - days_from(y, 1, 1); if (days < n) break; days -= n; }
    for (m = 12; m > 1 && days_from(y, m, 1) - days_from(y, 1, 1) > days; m--) ;
    days -= days_from(y, m, 1) - days_from(y, 1, 1);
    if (y < 1980) { y = 1980; m = 1; days = 0; secs = 0; }
    *date = (u16)((y - 1980) << 9 | m << 5 | (days + 1));
    *time = (u16)((secs / 3600) << 11 | ((secs / 60) % 60) << 5 | (secs % 60) / 2);
    *ms10 = (u8)(*ms10 + (secs & 1) * 100);
}

/* ---- searches (714Eh/714Fh/71A1h): a handle per search, per VM ---- */
#define NLS 32
struct lsrch { u32 vm, use; struct vol *v; struct diter it; u32 next; u8 cl, ch; struct lname pat;
                void *cv; u32 clba, csize, coff; };   /* cv: a CD search (cdfs.c) */
/* the CD drives (cdfs.c, included after this file) */
static int cd_lfn(u32 vm, u32 *client, u8 sub, int drive, struct cdvol *v, const char *full, u8 *esdi);
static int cd_lsnext(struct lsrch *s, u8 *fd, int dosfmt, int *lossy);
static int cd_pwd(int drive, struct cdvol *v, const char *full, u8 *out);
static struct lsrch lsr[NLS];
static u32 lsuse;
#define LSH(i) ((u32)(i) + 0x4C01)

/* WIN32_FIND_DATA at fd (318 bytes); times as FILETIME, or MS-DOS (dosfmt) */
static int lfill(u8 *fd, const struct dent *d, const struct lname *ln, int dosfmt)
{
    char sh[13];
    struct lname sn;
    int lossy, k;
    mset(fd, 0, 0x13E);
    *(u32 *)fd = d->attr;
    if (dosfmt) {
        *(u32 *)(fd + 4) = d->ctime | (u32)d->cdate << 16;
        *(u32 *)(fd + 0x0C) = (u32)d->adate << 16;
        *(u32 *)(fd + 0x14) = d->time | (u32)d->date << 16;
    } else {
        dos2ft(d->cdate, d->ctime, d->ctms, fd + 4);
        dos2ft(d->adate, 0, 0, fd + 0x0C);
        dos2ft(d->date, d->time, 0, fd + 0x14);
    }
    *(u32 *)(fd + 0x20) = (d->attr & A_DIR) ? 0 : d->size;
    lossy = lto(ln, (char *)fd + 0x2C, 260);
    lshortname(d, &sn);
    dotname(d->name, sh);
    for (k = 0; k < ln->n && k < sn.n && ln->c[k] == sn.c[k]; k++) ;
    if (k != ln->n || k != sn.n || lossy) mcpy(fd + 0x130, sh, 13);
    return lossy;
}

static int lsnext(u32 vm, struct lsrch *s, u8 *fd, int dosfmt, int *lossy)
{
    struct dent *d;
    struct lname sn;
    u32 first;
    (void)vm;
    for (; (d = lnext(&s->it, &s->next, &first, &lcur)) != 0; s->next++) {
        u8 a = d->attr;
        if ((a & (A_HID | A_SYS | A_DIR)) & ~s->cl) continue;
        if ((a & s->ch) != s->ch) continue;
        lshortname(d, &sn);
        if (!lmatch(&s->pat, &lcur, &sn, d->name)) continue;
        *lossy = lfill(fd, d, &lcur, dosfmt);
        s->next++;
        return 0;
    }
    return fserr ? E_GENERAL : E_NOMORE;
}

/* ---- the calls ---- */
static void lret(u32 *client, int err)                          /* CF and AX for an error */
{
    if (err) { client[7] = (client[7] & 0xFFFF0000UL) | (u32)err; client[11] |= 1; }
    else client[11] &= ~1UL;
}

/* MS-DOS's extended error (INT 21h 59h) for an error answered here: COMMAND.COM asks for
   it after a failed call (COPY gave up on "file not found" without it; DOSLFN sets it the
   same way). INT 21h 5D0Ah with a parameter list: AX = the error, the caller's PSP. */
static void lseterr(u32 vm, u32 *client, int err)
{
    struct v86regs r;
    u16 *dpl = (u16 *)(lbuf(vm) + 0x1C0);
    int k;
    mset(&r, 0, sizeof(r)); r.eax = 0x6200; v86_int(vm, client, 0x21, &r);
    for (k = 0; k < 11; k++) dpl[k] = 0;
    dpl[0] = (u16)err;
    dpl[10] = (u16)r.ebx;
    mset(&r, 0, sizeof(r)); r.eax = 0x5D0A; r.ds = lvla >> 4; r.edx = (lvla & 15) + 0x1C0;
    v86_int(vm, client, 0x21, &r);
}
#define CAX(c) ((c)[7] & 0xFFFF)
#define CBX(c) ((c)[4] & 0xFFFF)
#define CCX(c) ((c)[6] & 0xFFFF)
#define CDX(c) ((c)[5] & 0xFFFF)
#define CSI(c) ((c)[1] & 0xFFFF)
#define CDI(c) ((c)[0] & 0xFFFF)
#define SETW(c, i, x) ((c)[i] = ((c)[i] & 0xFFFF0000UL) | ((u32)(x) & 0xFFFF))

static char lfull[2 * LPMAX + 8], lfull2[2 * LPMAX + 8];

/* 0 = answered, 1 = pass on (not one of our drives, not one we answer) */
static u32 lfn_int21(u32 vm, u32 *client)
{
    u32 hi = *(u32 *)(vm + 4), ax = CAX(client);
    u32 ds = *(u16 *)((u8 *)client + 0x3C), es = *(u16 *)((u8 *)client + 0x38);
    u8 *dsdx = (u8 *)(hi + ds * 16 + CDX(client)), *dssi = (u8 *)(hi + ds * 16 + CSI(client));
    u8 *esdi = (u8 *)(hi + es * 16 + CDI(client));
    struct v86regs r;
    int drive, err = 0, k;
    u8 sub = (u8)ax;
    if (!lfnon || !lvla) return 1;

    if (sub == 0xA7) {                                          /* time conversion (no drive) */
        u8 bl = (u8)CBX(client);
        if (bl == 0) {
            u16 dt, tm; u8 ms;
            ft2dos(dssi, &dt, &tm, &ms);
            SETW(client, 6, tm); SETW(client, 5, dt);
            client[4] = (client[4] & 0xFFFF00FFUL) | (u32)ms << 8;
        } else if (bl == 1) dos2ft((u16)CDX(client), (u16)CCX(client), (u8)(CBX(client) >> 8), esdi);
        else { lret(client, 1); return 0; }
        lret(client, 0);
        return 0;
    }
    if (sub == 0xA8) {                                          /* a short name for a long one */
        struct lname ln;
        u8 sn[11];
        char o[LMAX + 1];
        int n, lossy, dot = -1, nb = 0, ne = 0, i;
        for (n = 0; dssi[n] && n < LMAX; n++) ;
        lfrom((const char *)dssi, n, &ln);
        lossy = lto(&ln, o, sizeof(o));
        for (i = 0; i < n; i++) if (o[i] == '.') dot = i;
        mset(sn, ' ', 11);
        for (i = 0; i < n; i++) {
            u8 c = (u8)o[i];
            if (c == ' ' || c == '.') continue;
            c = sbad(c) || (lossy && u2oem(ln.c[i]) < 0) ? (u8)'_' : oemupc(c);
            if (dot >= 0 && i > dot) { if (ne < 3) sn[8 + ne++] = c; }
            else if (nb < 8) sn[nb++] = c;
        }
        if ((u8)(CDX(client) >> 8) == 0) mcpy(esdi, sn, 11);
        else dotname(sn, (char *)esdi);
        lret(client, 0);
        return 0;
    }

    vmm_sem_wait(lfnsem);
    switch (sub) {
    case 0xA0: {                                                /* volume information */
        static const char fsn[] = "FAT", cdn[] = "CDFS";
        int room = (int)CCX(client);
        drive = dsdx[1] == ':' ? upc(dsdx[0]) - 'A' : -1;
        if (!lvol(drive) && !cdvol_of(drive)) { vmm_sem_signal(lfnsem); return 1; }
        for (k = 0; k < 5 && k < room; k++) esdi[k] = (u8)(cdvol_of(drive) ? cdn[k] : k < 4 ? fsn[k] : 0);
        SETW(client, 4, 0x4006);                               /* case kept, Unicode on disk, LFN API */
        SETW(client, 6, 255); SETW(client, 5, LPMAX);
        break;
    }
    case 0x39: case 0x3A: case 0x3B: case 0x41: case 0x43: case 0x56: case 0x60: case 0x6C: case 0x4E: {
        const u8 *path = sub == 0x60 || sub == 0x6C ? dssi : dsdx;
        int wild = sub == 0x4E || sub == 0x60 || (sub == 0x41 && CSI(client) == 1);   /* 7160h: a pattern too */
        int pr = lprep(vm, client, path, lfull, &drive);
        if (pr == -1) { vmm_sem_signal(lfnsem); return 1; }
        if (pr) { err = E_NOPATH; break; }
        {
            char dev[9];
            if (ldevice(vm, client, lfull, dev)) {             /* a device: MS-DOS's own, by its name */
                for (k = 8; k > 0 && dev[k - 1] == ' '; k--) ;
                dev[k] = 0;
                mset(&r, 0, sizeof(r));
                if (sub == 0x6C) {
                    r.eax = 0x6C00; r.ebx = CBX(client) & 0x60FF; r.ecx = CCX(client); r.edx = CDX(client);
                    if (!(err = lcall(vm, client, &r, dev, 1))) { SETW(client, 7, r.eax); SETW(client, 6, r.ecx); }
                } else if (sub == 0x43 && (u8)CBX(client) <= 1) {
                    r.eax = 0x4300 | (u8)CBX(client); r.ecx = CCX(client);
                    if (!(err = lcall(vm, client, &r, dev, 0)) && !(u8)CBX(client)) SETW(client, 6, r.ecx);
                } else if (sub == 0x60) {
                    esdi[0] = (u8)('A' + drive); esdi[1] = ':'; esdi[2] = '/';
                    for (k = 0; dev[k]; k++) esdi[3 + k] = (u8)dev[k];
                    esdi[3 + k] = 0;
                } else err = sub == 0x4E ? E_NOFILE : E_ACCESS;
                break;
            }
        }
        if (cdvol_of(drive)) { err = cd_lfn(vm, client, sub, drive, cdvol_of(drive), lfull, esdi); break; }   /* a CD drive */
        lbegin();
        err = lwalk(drive, lfull, &lpa, wild);
        if (err) { leave_core(0); break; }

        if (sub == 0x39) {                                      /* MKDIR */
            struct dent d;
            u32 c;
            if (lpa.f.exists) { leave_core(0); err = E_ACCESS; break; }
            if ((err = dnewdir(lpa.v, lpa.dir, &d)) == 0) {
                c = dclus(lpa.v, &d);
                if ((err = lcreate(lpa.v, lpa.dir, &lpa.name, &d, &lpa.f)) != 0) chain_free(lpa.v, c);
            }
            err = leave_core(err);
            break;
        }
        if (sub == 0x6C) {                                      /* extended open / create */
            u32 act = CDX(client), took;
            int made = 0;
            if (lpa.f.exists == 2 || (lpa.f.exists && (lpa.f.d.attr & (A_DIR | A_VOL)))) { leave_core(0); err = E_ACCESS; break; }
            if (!lpa.f.exists) {
                struct dent d;
                u8 sn[11];
                int need;
                if (!(act & 0x10)) { leave_core(0); err = E_NOFILE; break; }
                need = lshort(lpa.v, lpa.dir, &lpa.name, sn);
                if (need < 0 || need > 1) { err = leave_core(need); break; }
                if (need) {                                     /* the entry with its long name, made here */
                    char sh[13];
                    mset(&d, 0, sizeof(d));
                    mcpy(d.name, sn, 11);
                    d.attr = (u8)((CCX(client) & 0x27) | A_ARC);
                    stamp(&d);
                    d.cdate = d.date; d.ctime = d.time;
                    err = lplace(lpa.v, lpa.dir, &lpa.name, &d, &lpa.f);
                    if ((err = leave_core(err)) != 0) break;
                    dotname(sn, sh);
                    lapp(lpa.sp, lpa.spd, sh);
                    made = 1;
                } else {
                    char sh[13];
                    leave_core(0);
                    dotname(sn, sh);
                    lapp(lpa.sp, lpa.spd, sh);
                }
            } else leave_core(0);
            mset(&r, 0, sizeof(r));
            r.eax = 0x6C00; r.ebx = CBX(client) & 0x60FF; r.ecx = CCX(client); r.edx = made ? 0x01 : act;   /* the bits 6C00h knows (not 716Ch's alias hint, no-compress, ...) */
            err = lcall(vm, client, &r, lpa.sp, 1);
            if (err && made) {                                  /* not opened: the new entry goes again */
                lbegin();
                dremove(lpa.v, &lpa.f);
                leave_core(0);
            }
            if (!err) {
                took = made ? 2 : r.ecx & 0xFFFF;
                SETW(client, 7, r.eax); SETW(client, 6, took);
            }
            break;
        }
        if (sub == 0x56) {                                      /* RENAME (and move) */
            int d2;
            struct found nf;
            struct dent d;
            leave_core(0);
            pr = lprep(vm, client, esdi, lfull2, &d2);
            if (pr == -1 || d2 != drive) { err = 0x11; break; } /* not the same device */
            if (pr) { err = E_NOPATH; break; }
            lbegin();
            if ((err = lwalk(drive, lfull, &lpa, 0)) != 0 || (err = lwalk(d2, lfull2, &lpb, 0)) != 0) { err = leave_core(err); break; }
            if (!lpa.f.exists || lpa.f.exists == 2) { err = leave_core(E_NOFILE); break; }
            if (lpb.f.exists && !(lpb.dir == lpa.dir && lpb.f.idx == lpa.f.idx)) { err = leave_core(E_ACCESS); break; }
            if (lpb.f.exists == 2 || file_open_at(lpa.v, lpa.f.dir, lpa.f.idx)) { err = leave_core(E_ACCESS); break; }
            if ((lpa.f.d.attr & A_DIR) && lpb.dir != lpa.dir && dir_within(lpa.v, lpb.dir, dclus(lpa.v, &lpa.f.d))) { err = leave_core(E_ACCESS); break; }
            d = lpa.f.d;
            dremove(lpa.v, &lpa.f);                             /* old entries first: a name differing in case only */
            err = lcreate(lpa.v, lpb.dir, &lpb.name, &d, &nf);
            if (err) {                                          /* put the old name back */
                struct found back;
                d = lpa.f.d;
                lplace(lpa.v, lpa.dir, lpa.f.lfn < lpa.f.idx ? &lpa.lname : 0, &d, &back);
            } else if ((d.attr & A_DIR) && lpb.dir != lpa.dir) {
                struct diter it;
                struct dent *e;
                dinit(&it, lpa.v, dclus(lpa.v, &d));
                e = dget(&it, 1, 0);
                if (e && e->name[0] == '.' && e->name[1] == '.') { setclus(e, lpb.dir == rootdir(lpa.v) ? 0 : lpb.dir); dmark(&it); }
            }
            err = leave_core(err);
            break;
        }
        if (sub == 0x60) {                                      /* TRUENAME: 0 full, 1 short, 2 long */
            u8 cl = (u8)CCX(client);
            char *src = cl == 1 ? lpa.sp : lpa.lp;
            leave_core(0);
            if (cl > 2) { err = E_INVFN; break; }
            if (!lpa.f.exists) {                                /* absent, or a pattern: its directory + the name as given */
                char o[LMAX + 2];
                if (cl == 1 && !lhaswild(&lpa.name)) { err = E_NOFILE; break; }
                lto(&lpa.name, o, sizeof(o));
                if (cl == 1) for (k = 0; o[k]; k++) o[k] = (char)oemupc((u8)o[k]);
                lapp(src, cl == 1 ? lpa.spd : lpa.lpd, o);
            }
            for (k = 0; src[k] && k < LPMAX; k++) esdi[k] = (u8)src[k];
            esdi[k] = 0;
            break;
        }
        if (sub == 0x4E) {                                      /* FINDFIRST */
            struct lsrch *s;
            int best = 0, lossy = 0, i;
            leave_core(0);
            if (lpa.f.exists == 2 && !lpa.name.n) { err = E_NOFILE; break; }
            for (i = 0; i < NLS; i++) if (!lsr[i].v && !lsr[i].cv) { best = i; break; } else if (lsr[i].use < lsr[best].use) best = i;
            s = &lsr[best];
            s->vm = vm; s->use = ++lsuse; s->v = lpa.v; s->cv = 0; s->next = 0;
            s->cl = (u8)CCX(client); s->ch = (u8)(CCX(client) >> 8);
            s->pat = lpa.name;
            dinit(&s->it, lpa.v, lpa.dir);
            lbegin();
            err = lsnext(vm, s, esdi, CSI(client) == 1, &lossy);
            err = leave_core(err);
            if (err) { s->v = 0; if (err == E_NOMORE) err = E_NOFILE; break; }
            SETW(client, 7, LSH(best)); SETW(client, 6, lossy);
            break;
        }
        /* the rest: the 8.3 function on the short path */
        leave_core(0);
        if (lpa.f.exists == 2 && sub != 0x3B && sub != 0x43) { err = E_ACCESS; break; }
        if (sub == 0x41 && wild) {                              /* DELETE with wildcards: each match */
            int any = 0;
            u32 next = 0;
            for (;;) {
                struct dent *d;
                struct diter it;
                struct lname sn;
                u32 first;
                char sh[13], path[LPMAX + 16];
                lbegin();
                dinit(&it, lpa.v, lpa.dir);
                for (; (d = lnext(&it, &next, &first, &lcur)) != 0; next++) {
                    u8 a = d->attr, cl = (u8)CCX(client), ch = (u8)(CCX(client) >> 8);
                    if ((a & A_DIR) || ((a & (A_HID | A_SYS | A_RO)) & ~cl) || (a & ch) != ch) continue;
                    lshortname(d, &sn);
                    if (lmatch(&lpa.name, &lcur, &sn, d->name)) break;
                }
                if (d) dotname(d->name, sh);
                leave_core(0);
                if (!d) break;
                next++;
                for (k = 0; k <= lpa.spd; k++) path[k] = lpa.sp[k];
                lapp(path, lpa.spd, sh);
                mset(&r, 0, sizeof(r)); r.eax = 0x4100;
                if (!lcall(vm, client, &r, path, 0)) any = 1;
            }
            err = any ? 0 : E_NOFILE;
            break;
        }
        if (!lpa.f.exists && lpa.f.exists != 2) { err = sub == 0x3A || sub == 0x3B ? E_NOPATH : E_NOFILE; break; }
        mset(&r, 0, sizeof(r));
        if (sub == 0x43) {
            u8 bl = (u8)CBX(client);
            if (bl <= 1) {
                r.eax = 0x4300 | bl; r.ecx = CCX(client);
                if (!(err = lcall(vm, client, &r, lpa.sp, 0)) && !bl) SETW(client, 6, r.ecx);
                break;
            }
            if (lpa.f.exists == 2) { err = E_ACCESS; break; }
            lbegin();
            {
                struct dent d = lpa.f.d;
                struct file *fl = file_find(lpa.v, lpa.f.dir, lpa.f.idx);
                int set = 0;
                if (fl) d = fl->d;
                switch (bl) {
                case 2: SETW(client, 7, d.size); SETW(client, 5, d.size >> 16); break;
                case 3: d.date = (u16)CDI(client); d.time = (u16)CCX(client); set = 1; break;
                case 4: SETW(client, 6, d.time); SETW(client, 0, d.date); break;
                case 5: d.adate = (u16)CDI(client); set = 1; break;
                case 6: SETW(client, 0, d.adate); break;
                case 7: d.cdate = (u16)CDI(client); d.ctime = (u16)CCX(client); d.ctms = (u8)CSI(client); set = 1; break;
                case 8: SETW(client, 6, d.ctime); SETW(client, 0, d.cdate); SETW(client, 1, d.ctms); break;
                default: err = E_INVFN;
                }
                if (set) {
                    if (fl) fl->d = d;
                    err = dupdate(lpa.v, lpa.f.dir, lpa.f.idx, &d);
                }
            }
            err = leave_core(err);
            break;
        }
        r.eax = (u32)sub << 8;                                  /* 3Ah, 3Bh, 41h */
        err = lcall(vm, client, &r, lpa.sp, 0);
        break;
    }
    case 0x47: {                                                /* current directory, long */
        u8 dl = (u8)CDX(client);
        u8 *b = lbuf(vm);
        drive = dl ? dl - 1 : -1;
        if (drive < 0) { mset(&r, 0, sizeof(r)); r.eax = 0x1900; v86_int(vm, client, 0x21, &r); drive = (int)(r.eax & 0xFF); }
        if (!lvol(drive) && !cdvol_of(drive)) { vmm_sem_signal(lfnsem); return 1; }
        mset(&r, 0, sizeof(r)); r.eax = 0x4700; r.edx = (u32)drive + 1; r.ds = lvla >> 4; r.esi = lvla & 15;
        b[0] = 0;
        v86_int(vm, client, 0x21, &r);
        if (r.flags & 1) { err = (int)(r.eax & 0xFFFF); break; }
        lfull[0] = '\\';
        for (k = 0; b[k] && k < LPMAX; k++) lfull[k + 1] = (char)b[k];
        lfull[k + 1] = 0;
        if (cdvol_of(drive)) { err = cd_pwd(drive, cdvol_of(drive), lfull, dssi); break; }
        lbegin();
        err = lwalk(drive, lfull, &lpa, 0);
        leave_core(0);
        if (err) break;
        for (k = 0; lpa.lp[3 + k] && k < LPMAX; k++) dssi[k] = (u8)lpa.lp[3 + k];
        dssi[k] = 0;
        break;
    }
    case 0x4F: case 0xA1: {                                     /* FINDNEXT, FINDCLOSE */
        u32 h = CBX(client) - 0x4C01;
        struct lsrch *s = h < NLS ? &lsr[h] : 0;
        int lossy = 0;
        if (!s || (!s->v && !s->cv) || s->vm != vm) { vmm_sem_signal(lfnsem); return 1; }
        if (sub == 0xA1) { s->v = 0; s->cv = 0; break; }
        s->use = ++lsuse;
        if (s->cv) {                                            /* a CD search */
            vmm_sem_wait(fsdsem);
            err = cd_lsnext(s, esdi, CSI(client) == 1, &lossy);
            vmm_sem_signal(fsdsem);
            if (!err) SETW(client, 6, lossy);
            break;
        }
        lbegin();
        err = lsnext(vm, s, esdi, CSI(client) == 1, &lossy);
        err = leave_core(err);
        if (!err) SETW(client, 6, lossy);
        break;
    }
    default:
        vmm_sem_signal(lfnsem);
        return 1;
    }
    vmm_sem_signal(lfnsem);
    if (err) lseterr(vm, client, err);
    lret(client, err);
    if (dbg) {                                                  /* [FAT32] Debug=1: every call answered */
        const u8 *pp = sub == 0x60 || sub == 0x6C || sub == 0x47 ? dssi : dsdx;
        static char ps[64];
        for (k = 0; k < 63 && pp[k] >= ' '; k++) ps[k] = (char)pp[k];
        ps[k] = 0;
        logf("fat32: 71%x bx %x [", sub, CBX(client), 0);
        logf("%s] -> %x\r\n", (u32)(sub == 0x4F || sub == 0xA1 || sub == 0xA0 ? "" : ps), (u32)err, 0);
    }
    return 0;
}

/* ---- protected-mode callers: V86MMGR translation scripts (fsdent.asm thk_pm21) ----
   An entry: 0 = execute INT n; 1 = a buffer of a fixed length (copied there and back);
   2 = a buffer whose length is in a client register; 4 = an ASCIIZ string (there). A
   pointer is named by its client segment and offset registers: segment * 100h + offset
   (Client_DS 3Ch, Client_ES 38h, Client_DX 14h, Client_SI 04h, Client_DI 00h, Client_CX
   18h). As DOSLFN's LFNXLAT.386, but 71A7h copies back its result (BL=1) and 71A8h's
   buffer is exactly 11 or 13 bytes. */
#define XEXEC 0x00, 0x21
#define XDSDX 0x04, 0x14, 0x3C
#define XDSSI 0x04, 0x04, 0x3C
#define XESDI 0x04, 0x00, 0x38
#define XFIX(len, seg, off) 0x01, (len) & 0xFF, (len) >> 8, (off), (seg)
static const u8 xp_dsdx[] = { XDSDX, XEXEC };                            /* 39h 3Ah 3Bh 41h 43h */
static const u8 xp_pwd[] = { XFIX(260, 0x3C, 0x04), XEXEC };              /* 47h: DS:SI out (MAX_PATH) */
static const u8 xp_ffirst[] = { XDSDX, XFIX(318, 0x38, 0x00), XEXEC };    /* 4Eh: WIN32_FIND_DATA */
static const u8 xp_fnext[] = { XFIX(318, 0x38, 0x00), XEXEC };            /* 4Fh */
static const u8 xp_move[] = { XESDI, XDSDX, XEXEC };                      /* 56h */
static const u8 xp_name[] = { XDSSI, XFIX(261, 0x38, 0x00), XEXEC };      /* 60h */
static const u8 xp_creat[] = { XDSSI, XEXEC };                            /* 6Ch */
static const u8 xp_volinfo[] = { XDSDX, 0x02, 0x18, 0x00, 0x38, XEXEC };  /* A0h: ES:DI, CX bytes */
static const u8 xp_hinfo[] = { XFIX(0x34, 0x3C, 0x14), XEXEC };           /* A6h */
static const u8 xp_ft2dos[] = { XFIX(8, 0x3C, 0x04), XEXEC };             /* A7h BL=0 */
static const u8 xp_dos2ft[] = { XFIX(8, 0x38, 0x00), XEXEC };             /* A7h BL=1 */
static const u8 xp_gen11[] = { XDSSI, XFIX(11, 0x38, 0x00), XEXEC };      /* A8h DH=0 */
static const u8 xp_gen13[] = { XDSSI, XFIX(13, 0x38, 0x00), XEXEC };      /* A8h DH=1 */
static const u8 xp_none[] = { XEXEC };                                    /* A1h, others */

const u8 *__cdecl lfn_pm_script(u32 ax, u32 *client)
{
    switch ((u8)ax) {
    case 0x39: case 0x3A: case 0x3B: case 0x41: case 0x43: return xp_dsdx;
    case 0x47: return xp_pwd;
    case 0x4E: return xp_ffirst;
    case 0x4F: return xp_fnext;
    case 0x56: return xp_move;
    case 0x60: return xp_name;
    case 0x6C: return xp_creat;
    case 0xA0: return xp_volinfo;
    case 0xA6: return xp_hinfo;
    case 0xA7: return (u8)CBX(client) == 1 ? xp_dos2ft : xp_ft2dos;
    case 0xA8: return (u8)(CDX(client) >> 8) ? xp_gen13 : xp_gen11;
    }
    return xp_none;
}

/* after the translation: V86MMGR puts back the pointer registers it translated, so a
   result returned in one of them is lost: 71A0h's maximum path length in DX (DS:DX is
   the root name) */
void __cdecl lfn_pm_after(u32 ax, u32 *client)
{
    if ((u8)ax == 0xA0 && !(client[11] & 1) && (CBX(client) & 0x4000)) SETW(client, 5, LPMAX);
}

/* Device_Init: the code page, the per-VM buffer, [FAT32] LFN= */
static void lfn_init(u32 vm, u32 *client)
{
    struct v86regs r;
    const char *s = vmm_profile_string("FAT32", "LFN");
    mset(lsr, 0, sizeof(lsr)); mset(tunt, 0, sizeof(tunt)); lsuse = 0; lvla = 0; lfnon = 0;
    if (s && (*s == '0' || upc(*s) == 'N' || upc(*s) == 'F')) return;
    mset(&r, 0, sizeof(r)); r.eax = 0x6601; v86_int(vm, client, 0x21, &r);
    cphi = !(r.flags & 1) && (r.ebx & 0xFFFF) == 850 ? cp850 : cp437;
    lfnsem = vmm_sem_create();
    if (!lfnsem) return;
    vmm_sem_signal(lfnsem);
    lvla = vmm_global_v86(0x200, 0x304);        /* paragraph aligned, per VM, zeroed */
    lfnon = lvla != 0;
    if (lfnon && vmm_hook_pm_21()) logf("fat32: no PM INT 21h hook: long names for DOS programs only\r\n", 0, 0, 0);
    logf("fat32: long file names: code page %x, buffer %x\r\n", (u32)(cphi == cp850 ? 850 : 437), lvla, 0);
}
