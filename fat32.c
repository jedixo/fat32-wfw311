/* fat32.c - FAT32.386: a FAT32 (and FAT16) file system driver for the IFSMGR of
   Windows for Workgroups 3.11 ("32-bit file access" for FAT32 drives).

   IFSMGR 3.11 (IFS interface version 16h) asks the registered FSDs to mount each DOS
   drive it found on a BlockDev (32-bit disk access) drive. It finds those drives by
   watching MS-DOS read their boot sectors with CHS INT 13h calls, which never happens for
   FAT32 (INT 21h 32h fails) nor for LBA partitions; so at Device_Init this driver fills in
   IFSMGR's per-drive table itself (BIOS drive + start sector, found through IO.SYS's drive
   data tables) for the drives it will serve. The request interface is the one VFAT.386
   uses: an ioreq per call, volume and handle function tables (version 314h).

   Floppy drives (FAT12) are served too when FLOPPY.386 drives the controller: it
   registers them with BlockDev, and its descriptor carries a function telling of disk
   changes (looked at once per request; see vready).

   Long file names: lfn.c (on the disk; the INT 21h 71xxh API for DOS programs). */

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned long u32;

/* ---- services (fsdent.asm) ---- */
extern void *__cdecl vmm_alloc(u32 size);
extern void __cdecl vmm_free(void *p);
extern u32 __cdecl vmm_sem_create(void);
extern void __cdecl vmm_sem_wait(u32 h);
extern void __cdecl vmm_sem_signal(u32 h);
extern const char *__cdecl vmm_profile_string(const char *section, const char *key);
extern void *__cdecl bd_device_list(void);
extern void __cdecl bd_send(void *bdd, void *bcb);
extern u32 __cdecl ifs_get_version(void);
extern u8 ifs_gv_site[];
extern int __cdecl ifs_register_mount(void *proc);
extern u32 __cdecl ifs_dostime(void);
extern u32 __cdecl vmm_hook_v86_21(void);
extern u32 __cdecl vmm_hook_v86_abs(u32 intno);
struct v86regs { u32 eax, ebx, ecx, edx, esi, edi, ds, es, flags; };
extern void __cdecl v86_int(u32 vm, u32 *client, int intno, struct v86regs *r);
extern void __cdecl dbg_out(int c);

static void *mset(void *d, int c, u32 n) { u8 *p = d; while (n--) *p++ = (u8)c; return d; }
static void *mcpy(void *d, const void *s, u32 n) { u8 *p = d; const u8 *q = s; while (n--) *p++ = *q++; return d; }

/* ---- debug log (QEMU debug console, port E9h), [FAT32] Debug=1 ---- */
static int dbg;
static void putsd(const char *s) { while (*s) dbg_out(*s++); }
static void puthex(u32 v, int n) { while (n--) dbg_out("0123456789ABCDEF"[(v >> (n * 4)) & 15]); }
static void logf(const char *f, u32 a, u32 b, u32 c)
{
    u32 args[3];
    int k = 0;
    if (!dbg) return;
    args[0] = a; args[1] = b; args[2] = c;
    for (; *f; f++) {
        if (*f == '%' && f[1] == 'x') { puthex(args[k++ % 3], 8); f++; }
        else if (*f == '%' && f[1] == 's') { putsd((const char *)args[k++ % 3]); f++; }
        else dbg_out(*f);
    }
}

/* ---- ioreq (IFSMGR 3.11 = Windows 95 layout) ---- */
struct ioreq {
    u32 ir_length;              /* 00 count / attributes */
    u8 ir_flags;                /* 04 sub-function */
    u8 ir_user;                 /* 05 mount: drive */
    u16 ir_sfn;                 /* 06 */
    u32 ir_pid;                 /* 08 */
    char *ir_ppath;             /* 0C path "\DIR\NAME.EXT" */
    u32 ir_aux1;                /* 10 function table / second path */
    void *ir_data;              /* 14 buffer */
    u16 ir_options;             /* 18 */
    u16 ir_error;               /* 1A */
    u32 ir_rh;                  /* 1C volume handle */
    u32 ir_fh;                  /* 20 file handle */
    u32 ir_pos;                 /* 24 position / start sector / size */
    u32 ir_aux2;                /* 28 BDD / date-time */
    u32 ir_aux3;                /* 2C */
    u32 ir_pev;                 /* 30 */
};

/* DOS error codes */
#define E_INVFN 1
#define E_NOFILE 2
#define E_NOPATH 3
#define E_ACCESS 5
#define E_NOMEM 8
#define E_NOMORE 0x12
#define E_GENERAL 0x1F
#define E_EXISTS 0x50
#define E_FULL 0x70

/* ---- BlockDev ---- */
struct bdd {                    /* BlockDev_Device_Descriptor */
    u32 next;
    u8 major, minor, type, int13;
    u32 flags, name, maxsec_lo, maxsec_hi, secsize, heads, cyls, spt;
};
struct bcb {                    /* BlockDev_Command_Block + room for the driver */
    u32 next;
    u16 cmd, status;
    u32 flags, cplt, sec_lo, sec_hi, count, buf, rsv_client, rsv_bd, rsv_fd;
    u32 extra[8];
};

static u32 iosem;

/* ---- status for FAT32.CPL (PM API function 1), layout shared with cpl\fat32cpl.c ---- */
#define DS_NONE 0               /* not a hard disk drive of MS-DOS */
#define DS_MOUNTED 1            /* served by FAT32.386 */
#define DS_MAPPED 2             /* handed to IFSMGR, not mounted (yet) */
#define DS_IFSMGR 3             /* IFSMGR mapped it itself (VFAT's) */
#define DS_NOBD 4               /* its BIOS drive has no 32-bit disk access */
#define DS_CYL 5                /* starts beyond cylinder 1023 */
#define DS_FAT16 6              /* FAT16, not listed in [FAT32] Drives= */
#define DS_NOTWANTED 7          /* not listed in [FAT32] Drives= */
#define DS_NOBOOT 8             /* no boot sector found */
struct dstat { u8 state, fat, unit, spcshift; u32 start, total, freec, opens; };
struct fstat {
    u16 ver, size;
    u8 ifsok, swapdrive, swapstate, debug;   /* swapstate: 0 none, 1 kept, 2 made, 3 failed */
    u32 swapkb;
    u32 requests, secread, secwritten, hits, misses, errors;
    struct dstat d[26];
};
static struct fstat st;

/* the request's disk error as an MS-DOS error, for floppies (FLOPPY.386's BlockDev status:
   17h write protected, 18h not ready); flbad: that floppy's cache is no longer trusted */
static int ioerr;
static struct bdd *flbad;
/* fserr: a sector of a FAT volume could not be read or written in this request. Lookups
   then fail rather than take the error for "end of directory / chain" (an rmdir of an
   unreadable directory, a chain extended over a link that only failed to read), and the
   request reports the error (leave). */
static int fserr;
#define E_WRPROT 0x13
#define E_NOTREADY 0x15
#define E_BADCHG 0x22
#define FLPY 0x59504C46UL
/* a removable drive of FLOPPY.386 (int13 0/1) or of the USB driver (60h + slot): descriptors
   with FLPY at +70h and the media function at +74h */
#define ISUSB(b) ((b)->int13 >= 0x60 && (b)->int13 < 0x70)
static int isfloppy(struct bdd *b) { return !(b->flags & 1) && (b->int13 < 2 || ISUSB(b)) && *(u32 *)((u8 *)b + 0x70) == FLPY; }

/* the transfer buffer as a read cache (file_rw): bb's sectors bstart.. (bcount) are in it,
   as last read; any other use of the buffer, or a write over those sectors, ends that */
static u8 *bounce;
static struct bdd *bb;
static void *cbv;               /* or a CD volume's sectors cbstart.. (cbcount) in it (cdfs.c cf_read) */
static u32 cbstart, cbcount;
static u32 bstart, bcount;

static int disk_io(struct bdd *b, u32 lba, u32 n, void *buf, int wr)
{
    struct bcb c;
    if (buf == (void *)bounce || (wr && b == bb && lba < bstart + bcount && lba + n > bstart)) bb = 0;
    if (buf == (void *)bounce) cbv = 0;
    mset(&c, 0, sizeof(c));
    c.cmd = (u16)(wr ? 1 : 0);
    c.flags = 0;
    c.sec_lo = lba;
    c.count = n;
    c.buf = (u32)buf;
    c.rsv_client = iosem;
    bd_send(b, &c);
    vmm_sem_wait(iosem);
    if (wr) st.secwritten += n; else st.secread += n;
    if (c.status >= 0x10) {
        st.errors++;
        fserr = 1;
        logf("fat32: disk %s error %x at %x\r\n", (u32)(wr ? "write" : "read"), c.status, lba);
        if (isfloppy(b)) {
            flbad = b;
            if (!ioerr) ioerr = c.status == 0x18 ? E_NOTREADY : c.status == 0x17 ? E_WRPROT : E_GENERAL;
        }
        return -1;
    }
    return 0;
}

/* ---- volumes ---- */
struct vol {
    struct vol *next;
    struct bdd *bdd;
    u32 start;                  /* partition start (absolute sector) */
    u8 drive, fat32, spc, cshift;
    u8 fat12, fl, ok, err;       /* fl: floppy (FLOPPY.386); ok: its disk is readable, else err */
    u32 gen, epoch, chk;        /* floppy: change count seen, volume generation, request looked at */
    u32 fatstart, fatsz, nfats, rootclus, rootstart, rootsecs, datastart;
    u32 maxclus;                /* highest valid cluster number */
    u32 freecnt, nextfree, fsinfo;
    int fsinfo_dirty;
    u8 label[11];
    u32 totsec;                 /* sectors in the volume (boot sector) */
    u8 wasdirty, marked;        /* FAT[1]'s clean flag was clear at mount; we cleared it */
};
static struct vol *vols;
static u8 drives[26];           /* [FAT32] Drives= (empty: all FAT32 drives) */
static int alldrives = 1;
static struct bdd *mapb[26];     /* drives we handed to IFSMGR: their disk and start */
static struct bdd *flb[26];     /* floppy letters: FLOPPY.386's device */
static u8 flunit[2];            /* letter + 1 of each floppy unit */
static u32 maps[26];

/* ---- sector cache (FAT, directories, FSINFO): write-back until the end of each request ----
   256 sectors, found through a hash of (volume, sector): an entry is in its bucket's chain
   exactly while it is valid (cvalid / cdrop). Replacement: the least recently used. */
#define NCACHE 256
#define NHASH 128
struct cent { struct vol *v; u32 lba; u32 use; u8 valid, dirty, fails; u8 *data; short next; };
static struct cent cache[NCACHE];
static short chash[NHASH];
static u32 cuse;
static u8 *cmem;
static int freed;               /* this request freed clusters (cache_flush's order) */

static int chashof(struct vol *v, u32 lba) { return (int)((lba ^ (lba >> 7) ^ ((u32)v >> 4)) & (NHASH - 1)); }

static void cdrop(struct cent *e)               /* no longer valid: out of its chain */
{
    if (e->valid) {
        short *p = &chash[chashof(e->v, e->lba)], i = (short)(e - cache);
        while (*p >= 0 && *p != i) p = &cache[*p].next;
        if (*p == i) *p = e->next;
    }
    e->valid = 0; e->dirty = 0; e->v = 0;
}

static void cvalid(struct cent *e)              /* valid: into its chain */
{
    int h = chashof(e->v, e->lba);
    e->next = chash[h];
    chash[h] = (short)(e - cache);
    e->valid = 1;
}

static void cache_init(void)
{
    int i;
    mset(cache, 0, sizeof(cache));
    for (i = 0; i < NHASH; i++) chash[i] = -1;
    for (i = 0; i < NCACHE; i++) cache[i].next = -1;
}

/* a dirty sector out to the disk. One that fails stays dirty for the next flush (it is
   made the most recently used, so cget takes other slots meanwhile); after three
   failures it is dropped, and the volume's copy on the disk counts again. */
static int cflush1(struct cent *e)
{
    if (!e->dirty) return 0;
    if (!disk_io(e->v->bdd, e->v->start + e->lba, 1, e->data, 1)) { e->dirty = 0; e->fails = 0; return 0; }
    e->use = ++cuse;
    if (++e->fails >= 3) {
        logf("fat32: sector %x of drive %x dropped after 3 failed writes\r\n", e->lba, e->v->drive, 0);
        e->fails = 0;
        cdrop(e);
    }
    return -1;
}

/* write-back in a safe order for a crash in between: when clusters were allocated, the
   FAT goes first (an entry never points to clusters still free); when they were freed,
   the directory goes first (freed clusters are never still in use by an entry). File
   data is written before either (file_rw writes it directly). */
static int cache_flush(void)
{
    int i, pass, r = 0;
    for (pass = 0; pass < 2; pass++)
        for (i = 0; i < NCACHE; i++) {
            struct cent *e = &cache[i];
            int fatpass;
            if (!e->dirty) continue;
            fatpass = e->lba < e->v->rootstart ? (freed ? 1 : 0) : (freed ? 0 : 1);
            if (fatpass == pass && cflush1(e)) r = -1;
        }
    return r;
}

static void cache_drop(struct vol *v)
{
    int i;
    for (i = 0; i < NCACHE; i++) if (cache[i].valid && cache[i].v == v) { cflush1(&cache[i]); cdrop(&cache[i]); }
}

/* a floppy's sectors after a disk change: dropped, never written */
static void cache_discard(struct vol *v)
{
    int i;
    for (i = 0; i < NCACHE; i++) if (cache[i].valid && cache[i].v == v) cdrop(&cache[i]);
    if (bb == v->bdd) bb = 0;                       /* nor what the transfer buffer holds */
}

static int vready(struct vol *v);

/* relative sector -> cache entry (read unless nofill) */
static struct cent *cget(struct vol *v, u32 lba, int nofill)
{
    int i, k, best = 0;
    struct cent *e;
    if (v->fl && vready(v)) { fserr = 1; return 0; }
    for (i = chash[chashof(v, lba)]; i >= 0; i = cache[i].next)
        if (cache[i].v == v && cache[i].lba == lba) { cache[i].use = ++cuse; st.hits++; return &cache[i]; }
    st.misses++;
    for (k = 0; ; k++) {                    /* a slot whose sector would not write: another one */
        best = 0;
        for (i = 1; i < NCACHE; i++) if (!cache[i].valid || cache[i].use < cache[best].use) { best = i; if (!cache[i].valid) break; }
        if (!cflush1(&cache[best])) break;
        if (k) return 0;
    }
    e = &cache[best];
    cdrop(e);
    e->v = v;
    e->lba = lba;
    if (nofill) mset(e->data, 0, 512);
    else if (disk_io(v->bdd, v->start + lba, 1, e->data, 0)) { e->v = 0; return 0; }
    cvalid(e);
    e->use = ++cuse;
    return e;
}

/* data sectors written directly must not leave stale copies (directories go through the cache) */
static void cache_inval(struct vol *v, u32 lba, u32 n)
{
    int i;
    for (i = 0; i < NCACHE; i++)
        if (cache[i].valid && cache[i].v == v && cache[i].lba >= lba && cache[i].lba < lba + n) cdrop(&cache[i]);
}

/* ---- FAT ---- */
#define EOC 0x0FFFFFFFUL
#define FERR 0xFFFFFFFFUL       /* fat_get: the FAT sector could not be read (iseoc too) */
static int iseoc(struct vol *v, u32 c) { return c < 2 || c > v->maxclus; }
static u32 clus2sec(struct vol *v, u32 c) { return v->datastart + ((c - 2) << v->cshift); }

/* FAT12: 12-bit entries, one in two crossing a sector boundary */
static u32 fat12_get(struct vol *v, u32 c)
{
    u32 off = c + c / 2, w;
    struct cent *e = cget(v, v->fatstart + off / 512, 0);
    if (!e) return FERR;
    w = e->data[off % 512];
    if (off % 512 == 511) {
        if (!(e = cget(v, v->fatstart + off / 512 + 1, 0))) return FERR;
        w |= (u32)e->data[0] << 8;
    } else w |= (u32)e->data[off % 512 + 1] << 8;
    w = c & 1 ? w >> 4 : w & 0xFFF;
    return w >= 0xFF8 ? EOC : w;
}

static int fat12_set(struct vol *v, u32 base, u32 c, u32 x)
{
    u32 off = c + c / 2;
    struct cent *e = cget(v, base + off / 512, 0);
    u8 *p;
    if (!e) return -1;
    p = e->data + off % 512;
    *p = (u8)(c & 1 ? (*p & 0x0F) | (x << 4 & 0xF0) : x & 0xFF);
    e->dirty = 1;
    if (++off % 512 == 0) {
        if (!(e = cget(v, base + off / 512, 0))) return -1;
        p = e->data;
    } else p++;
    *p = (u8)(c & 1 ? x >> 4 : (*p & 0xF0) | (x >> 8 & 0x0F));
    e->dirty = 1;
    return 0;
}

static u32 fat_get(struct vol *v, u32 c)
{
    u32 off = v->fat32 ? c * 4 : c * 2;
    struct cent *e;
    if (v->fat12) return fat12_get(v, c);
    e = cget(v, v->fatstart + off / 512, 0);
    if (!e) return FERR;
    if (v->fat32) return *(u32 *)(e->data + off % 512) & 0x0FFFFFFFUL;
    c = *(u16 *)(e->data + off % 512);
    return c >= 0xFFF8 ? EOC : c;
}

static int fat_set(struct vol *v, u32 c, u32 val)
{
    u32 off = v->fat32 ? c * 4 : c * 2, k;
    if (v->fat12) {
        for (k = 0; k < v->nfats; k++)
            if (fat12_set(v, v->fatstart + k * v->fatsz, c, val >= 0x0FFFFFF8UL ? 0xFFF : val & 0xFFF)) return -1;
        return 0;
    }
    for (k = 0; k < v->nfats; k++) {
        struct cent *e = cget(v, v->fatstart + k * v->fatsz + off / 512, 0);
        if (!e) return -1;
        if (v->fat32) {
            u32 *p = (u32 *)(e->data + off % 512);
            *p = (*p & 0xF0000000UL) | (val & 0x0FFFFFFFUL);
        } else *(u16 *)(e->data + off % 512) = (u16)(val >= 0x0FFFFFF8UL ? 0xFFFF : val);
        e->dirty = 1;
    }
    return 0;
}

static void count_free(struct vol *v)
{
    u32 c = 0, n = 0, per = v->fat32 ? 128 : 256, s, k;
    v->freecnt = 0xFFFFFFFFUL;                  /* unknown, unless the whole FAT reads */
    if (v->fat12) {
        for (c = 2; c <= v->maxclus; c++) {
            u32 x = fat_get(v, c);
            if (x == FERR) return;
            if (!x) n++;
        }
        v->freecnt = n;
        return;
    }
    for (s = 0; s < v->fatsz && c <= v->maxclus; s++) {
        struct cent *e = cget(v, v->fatstart + s, 0);
        if (!e) return;
        for (k = 0; k < per; k++, c++) {
            u32 x = v->fat32 ? ((u32 *)e->data)[k] & 0x0FFFFFFFUL : ((u16 *)e->data)[k];
            if (c >= 2 && c <= v->maxclus && !x) n++;
        }
    }
    v->freecnt = n;
}

/* a free cluster, marked end of chain and linked after prev (0: none); 0 if the disk is
   full or the FAT could not be read. FAT16/FAT32 are scanned a sector at a time from
   the hint (one cache lookup per 128 or 256 entries, not per entry). The hint is the
   cluster after prev when a chain grows (files written at the same time do not 
   interleave), else the volume's next-free hint. */
static u32 clus_alloc(struct vol *v, u32 prev)
{
    u32 c = prev ? prev + 1 : v->nextfree, left = v->maxclus - 1;
    if (c < 2 || c > v->maxclus) c = 2;
    while (left) {
        if (v->fat12) {
            u32 x = fat_get(v, c);
            if (x == FERR) return 0;
            if (!x) goto found;
            left--;
            if (++c > v->maxclus) c = 2;
        } else {
            u32 per = v->fat32 ? 128 : 256, k = c % per;
            struct cent *e = cget(v, v->fatstart + c / per, 0);
            if (!e) return 0;
            for (; k < per && left && c <= v->maxclus; k++, c++, left--)
                if (!(v->fat32 ? ((u32 *)e->data)[k] & 0x0FFFFFFFUL : ((u16 *)e->data)[k])) goto found;
            if (c > v->maxclus) c = 2;
        }
    }
    return 0;
found:
    if (fat_set(v, c, EOC)) return 0;
    if (prev && fat_set(v, prev, c)) { fat_set(v, c, 0); return 0; }   /* not left allocated but unlinked */
    if (!prev || c >= v->nextfree) v->nextfree = c + 1;
    if (v->freecnt != 0xFFFFFFFFUL && v->freecnt) v->freecnt--;
    v->fsinfo_dirty = 1;
    return c;
}

/* free a chain; stops at the end, at a read error (the rest stays allocated: lost, not
   reused while still in use) and after maxclus links (a chain that loops) */
static void chain_free(struct vol *v, u32 c)
{
    u32 k;
    for (k = 0; !iseoc(v, c) && k < v->maxclus; k++) {
        u32 n = fat_get(v, c);
        if (n == FERR || fat_set(v, c, 0)) break;
        if (v->freecnt != 0xFFFFFFFFUL) v->freecnt++;
        v->fsinfo_dirty = 1;
        freed = 1;
        c = n;
    }
}

/* the volume's clean-shutdown flag in FAT entry 1 (FAT16 bit 15, FAT32 bit 27; set =
   clean), in every copy of the FAT: clear while the volume is being changed, set 
   again at Windows' exit. SCANDISK and other systems then see a volume that Windows 
   did not leave cleanly. Not on FAT12 and removable volumes. Returns the flag's value 
   (before a change), -1 on a read error. */
static int fat_clean(struct vol *v, int set)
{
    u32 k;
    int was = -1;
    for (k = 0; k < v->nfats; k++) {
        struct cent *e = cget(v, v->fatstart + k * v->fatsz, 0);
        if (!e) return -1;
        if (v->fat32) {
            u32 *p = (u32 *)(e->data + 4), x = set ? *p | 0x08000000UL : *p & ~0x08000000UL;
            if (was < 0) was = (*p & 0x08000000UL) != 0;
            if (set < 0) return was;
            if (x != *p) { *p = x; e->dirty = 1; }
        } else {
            u16 *p = (u16 *)(e->data + 2), x = (u16)(set ? *p | 0x8000u : *p & ~0x8000u);
            if (was < 0) was = (*p & 0x8000u) != 0;
            if (set < 0) return was;
            if (x != *p) { *p = x; e->dirty = 1; }
        }
    }
    return was;
}

/* the volume is about to change: clear its clean flag first (once) */
static void vmark(struct vol *v)
{
    if (v->marked || v->fl || v->fat12) return;
    v->marked = 1;
    if (!v->wasdirty) fat_clean(v, 0);
}

static void fsinfo_write(struct vol *v)
{
    struct cent *e;
    if (!v->fat32 || !v->fsinfo || !v->fsinfo_dirty) return;
    e = cget(v, v->fsinfo, 0);
    if (e && *(u32 *)e->data == 0x41615252UL && *(u32 *)(e->data + 484) == 0x61417272UL) {
        *(u32 *)(e->data + 488) = v->freecnt;
        *(u32 *)(e->data + 492) = v->nextfree;
        e->dirty = 1;
    }
    v->fsinfo_dirty = 0;
}

/* ---- directories ---- */
struct dent { u8 name[11]; u8 attr, ntres, ctms; u16 ctime, cdate, adate, hiclus, time, date, loclus; u32 size; };
#define A_RO 1
#define A_HID 2
#define A_SYS 4
#define A_VOL 8
#define A_DIR 0x10
#define A_ARC 0x20
#define A_LFN 0x0F

static u32 dclus(struct vol *v, struct dent *d) { return d->loclus | (v->fat32 ? (u32)d->hiclus << 16 : 0); }
static void setclus(struct dent *d, u32 c) { d->loclus = (u16)c; d->hiclus = (u16)(c >> 16); }

/* a directory: start cluster (0 = FAT16 root area; FAT32 root = rootclus) */
struct diter {
    struct vol *v;
    u32 start, clus, cidx;      /* current cluster and its index in the chain */
    u32 idx;                    /* entry index in the directory */
    u32 lba;                    /* sector of the entry last returned */
    u16 off;
};

static void dinit(struct diter *it, struct vol *v, u32 start)
{
    it->v = v;
    it->start = start;
    it->clus = start;
    it->cidx = 0;
    it->idx = 0;
}

/* entry number idx (it->idx set to it); NULL past the end or on a read error (fserr set).
   extend: grow the chain. A directory has at most 65536 entries,
   which also ends the walk of a chain that loops. */
#define MAXDENT 65536UL
static struct dent *dget(struct diter *it, u32 idx, int extend)
{
    struct vol *v = it->v;
    struct cent *e;
    u32 sec;
    it->idx = idx;
    if (idx >= MAXDENT) return 0;
    if (!it->start) {                                       /* FAT16 root */
        if (idx >= v->rootsecs * 16) return 0;
        sec = v->rootstart + idx / 16;
    } else {
        u32 per = 16UL << v->cshift, want = idx / per;
        if (want < it->cidx) { it->clus = it->start; it->cidx = 0; }
        while (it->cidx < want) {
            u32 n = fat_get(v, it->clus);
            if (n == FERR) return 0;                        /* never extended over a link that did not read */
            if (iseoc(v, n)) {
                u32 k;
                if (!extend || !(n = clus_alloc(v, it->clus))) return 0;
                for (k = 0; k < (1UL << v->cshift); k++) {   /* new directory cluster: zeroed */
                    e = cget(v, clus2sec(v, n) + k, 1);
                    if (!e) return 0;
                    e->dirty = 1;
                }
            }
            it->clus = n;
            it->cidx++;
        }
        sec = clus2sec(v, it->clus) + (idx % per) / 16;
    }
    e = cget(v, sec, 0);
    if (!e) return 0;
    it->lba = sec;
    it->off = (u16)((idx % 16) * 32);
    return (struct dent *)(e->data + it->off);
}

static void dmark(struct diter *it)
{
    struct cent *e = cget(it->v, it->lba, 0);
    if (e) e->dirty = 1;
}

/* ---- names ---- */
static u8 upc(u8 c) { return (u8)(c >= 'a' && c <= 'z' ? c - 32 : c); }

/* characters MS-DOS does not allow in a short name (besides the wildcards, handled) */
static int badch(u8 c)
{
    static const char bad[] = "\"+,/:;<=>[\\]|";
    int i;
    if (c < 0x20) return 1;
    for (i = 0; bad[i]; i++) if (c == (u8)bad[i]) return 1;
    return 0;
}

/* one path component -> 11-byte FCB name (wildcards: '*' fills with '?'); -1 bad name */
static int fcbname(const char *s, int n, u8 *out)
{
    int i = 0, k;
    mset(out, ' ', 11);
    if (n == 1 && s[0] == '.') { out[0] = '.'; return 0; }
    if (n == 2 && s[0] == '.' && s[1] == '.') { out[0] = out[1] = '.'; return 0; }
    for (k = 0; k < n && s[k] != '.'; k++) {
        if (s[k] == '*') { while (i < 8) out[i++] = '?'; continue; }
        if (i >= 8 || badch((u8)s[k])) return -1;
        out[i++] = upc(s[k]);
    }
    if (k < n) {
        i = 8;
        for (k++; k < n; k++) {
            if (s[k] == '*') { while (i < 11) out[i++] = '?'; continue; }
            if (s[k] == '.' || i >= 11 || badch((u8)s[k])) return -1;
            out[i++] = upc(s[k]);
        }
    }
    if (out[0] == ' ') return -1;
    if (out[0] == 0xE5) out[0] = 5;
    return 0;
}

static int match(const u8 *pat, const u8 *name)
{
    int i;
    for (i = 0; i < 11; i++) if (pat[i] != '?' && pat[i] != name[i]) return 0;
    return 1;
}

static int haswild(const u8 *n) { int i; for (i = 0; i < 11; i++) if (n[i] == '?') return 1; return 0; }

/* "NAME.EXT" from an FCB name */
static void dotname(const u8 *n, char *out)
{
    int i, k = 0;
    for (i = 0; i < 8 && n[i] != ' '; i++) out[k++] = (char)(i == 0 && n[i] == 5 ? 0xE5 : n[i]);
    if (n[8] != ' ') {
        out[k++] = '.';
        for (i = 8; i < 11 && n[i] != ' '; i++) out[k++] = (char)n[i];
    }
    out[k] = 0;
}

/* ---- path lookup ---- */
struct found {
    u32 dir;                    /* the directory the name is in */
    u32 idx;                    /* entry index, or a free slot when not found */
    u32 lfn;                    /* first long-name entry before it (= idx if none) */
    struct dent d;              /* copy of the entry */
    u8 name[11];                /* last component */
    int exists;
    int bad;                    /* the last component is not a valid short name (not created) */
};

static u32 rootdir(struct vol *v) { return v->fat32 ? v->rootclus : 0; }

/* search directory dir for name (no wildcards unless wild); f->idx = match or first free */
static int dfind(struct vol *v, u32 dir, const u8 *name, struct found *f, int attrmask)
{
    struct diter it;
    struct dent *d;
    u32 i, lfn = 0xFFFFFFFFUL;
    int freeset = 0;
    dinit(&it, v, dir);
    f->exists = 0;
    f->bad = 0;
    f->dir = dir;
    for (i = 0; (d = dget(&it, i, 0)) != 0; i++) {
        if (d->name[0] == 0) { if (!freeset) f->idx = i; return E_NOFILE; }
        if (d->name[0] == 0xE5) { if (!freeset) { f->idx = i; freeset = 1; } lfn = 0xFFFFFFFFUL; continue; }
        if (d->attr == A_LFN) { if (lfn == 0xFFFFFFFFUL) lfn = i; continue; }
        if ((d->attr & A_VOL) && !(attrmask & A_VOL)) { lfn = 0xFFFFFFFFUL; continue; }
        if (match(name, d->name)) {
            f->exists = 1;
            f->idx = i;
            f->lfn = lfn == 0xFFFFFFFFUL ? i : lfn;
            f->d = *d;
            return 0;
        }
        lfn = 0xFFFFFFFFUL;
    }
    if (fserr) return E_GENERAL;                            /* not "absent": a sector did not read */
    if (!freeset) f->idx = i;                               /* past the end: grow */
    return E_NOFILE;
}

/* lookup's result as a request's error, for callers that may go on when the name is
   absent (E_NOFILE): 0 for "found" and "absent", otherwise the error */
static int lkerr(int r) { return r == E_NOFILE ? 0 : r; }

/* resolve path; f describes the last component. Returns 0 found, E_NOFILE (parent ok), E_NOPATH */
static int lookup(struct vol *v, const char *path, struct found *f)
{
    u32 dir = rootdir(v);
    const char *p = path, *q;
    while (*p == '\\') p++;
    f->dir = dir;
    f->exists = 0;
    f->bad = 0;
    if (!*p) { mset(f->name, ' ', 11); f->d.attr = A_DIR; setclus(&f->d, dir); f->exists = 2; return 0; }   /* the root */
    for (;;) {
        int r;
        for (q = p; *q && *q != '\\'; q++) ;
        if (fcbname(p, (int)(q - p), f->name)) { f->bad = 1; return *q ? E_NOPATH : E_NOFILE; }
        r = dfind(v, dir, f->name, f, 0);
        while (*q == '\\') q++;
        if (!*q) return r;
        if (r == E_GENERAL) return r;
        if (r || !(f->d.attr & A_DIR)) return E_NOPATH;
        dir = dclus(v, &f->d);
        if (!dir) dir = rootdir(v);                         /* ".." to the root */
        p = q;
    }
}

/* mark entries lfn..idx deleted */
static void dremove(struct vol *v, struct found *f)
{
    struct diter it;
    struct dent *d;
    u32 i;
    dinit(&it, v, f->dir);
    for (i = f->lfn; i <= f->idx; i++) if ((d = dget(&it, i, 0)) != 0) { d->name[0] = 0xE5; dmark(&it); }
}

/* write a new entry at f->idx (extending the directory) */
static int dwrite(struct vol *v, struct found *f, struct dent *src)
{
    struct diter it;
    struct dent *d;
    if (f->bad) return E_ACCESS;
    if (f->idx >= MAXDENT) return E_ACCESS;                 /* directory full (65536 entries) */
    dinit(&it, v, f->dir);
    d = dget(&it, f->idx, 1);
    if (fserr) return E_GENERAL;
    if (!d) return f->dir ? E_FULL : E_ACCESS;              /* FAT16 root full: access denied (as DOS) */
    *d = *src;
    dmark(&it);
    return 0;
}

static int dupdate(struct vol *v, u32 dir, u32 idx, struct dent *src)
{
    struct diter it;
    struct dent *d;
    dinit(&it, v, dir);
    d = dget(&it, idx, 0);
    if (!d) return E_GENERAL;
    *d = *src;
    dmark(&it);
    return 0;
}

static void stamp(struct dent *d)
{
    u32 t = ifs_dostime();
    d->time = (u16)t;
    d->date = (u16)(t >> 16);
    d->adate = d->date;
}

/* ---- open files ---- */
struct file {
    struct file *next;
    struct vol *v;
    u32 dir, idx;               /* its directory entry */
    struct dent d;
    u32 refs;
    u32 epoch;                  /* the volume's generation at open (floppy disk changes) */
    int dirty;
    u32 lpos, lclus;            /* cluster cache: byte offset (cluster aligned) -> cluster */
    /* extent map: runs of contiguous clusters from the file's
       start, file cluster vcn.. at disk cluster lcn..; mapend = file clusters mapped */
    u32 mapn, mapend;
    struct xrun { u32 vcn, lcn, len; } map[24];
    struct handle *handles;     /* its open handles (for VSHARE's sharing check) */
    u32 locks;                  /* VSHARE's byte-range lock list of the file */
};
struct handle { struct handle *next; struct file *f; u8 mode; u16 pid, smode; u32 pos; };

/* ---- VSHARE.386: sharing modes and byte-range locks, as VFAT.386 uses them ----
   Open: VSHARE_Open(new, enum, ctx) gets a record {pid, -, -, mode, flags} for the new open
   and calls enum(out, ctx) for each existing open of the file (same record, return 1; 0 at
   the end); it answers 0 or a sharing violation. The lock list lives in the file (locks). */
extern u32 __cdecl vs_open(void *rec, void *proc, void *ctx, u32 d, u32 e);
extern u32 __cdecl vs_lock(u32 *head, u32 start, u32 len, u32 pid, u32 h);
extern u32 __cdecl vs_unlock(u32 *head, u32 start, u32 len, u32 pid, u32 h);
extern u32 __cdecl vs_remove(u32 *head, u32 zero, u32 h, u32 d, u32 e);
extern u32 __cdecl vs_check(u32 head, u32 start, u32 len, u32 pid, u32 h);
static int vshare;              /* VSHARE.386 is loaded */
#define E_SHARE 0x20
#define E_LOCK 0x21
struct shrec { u32 pid, file, cur; u16 mode, flags; };

static int __cdecl vs_enum(struct shrec *out, struct handle **cur)
{
    struct handle *h = *cur;
    if (!h) return 0;
    *cur = h->next;
    mset(out, 0, sizeof(*out));
    out->pid = h->pid;
    out->mode = h->smode;
    return 1;
}

/* the mode word VSHARE expects: access + sharing (FCB opens, mode 7Fh: 82h with bit 15) */
static u16 smode(u8 mode)
{
    u8 m = (u8)(mode & 0x7F);
    if (m == 0x7F) m = 0x82;
    return (u16)((m & 0x7F) | ((m & 0x80) << 8));
}
static struct file *files;
/* bounce (declared above disk_io): the 64 KB transfer buffer */
#define BOUNCE 65536UL
#define RAHEAD 16384UL          /* read-ahead for small reads (file_rw) */

static struct file *file_get(struct vol *v, u32 dir, u32 idx, struct dent *d)
{
    struct file *f;
    for (f = files; f; f = f->next) if (f->v == v && f->dir == dir && f->idx == idx && f->epoch == v->epoch) { f->refs++; return f; }
    f = vmm_alloc(sizeof(*f));
    if (!f) return 0;
    f->v = v; f->dir = dir; f->idx = idx; f->d = *d; f->refs = 1; f->epoch = v->epoch;
    f->next = files;
    files = f;
    return f;
}

static void file_put(struct file *f)
{
    struct file **p;
    if (--f->refs) return;
    for (p = &files; *p; p = &(*p)->next) if (*p == f) { *p = f->next; break; }
    vmm_free(f);
}

/* a file of this entry is open (any disk generation: a floppy's old files count too) */
static int file_open_at(struct vol *v, u32 dir, u32 idx)
{
    struct file *f;
    for (f = files; f; f = f->next) if (f->v == v && f->dir == dir && f->idx == idx) return 1;
    return 0;
}

static struct file *file_find(struct vol *v, u32 dir, u32 idx)
{
    struct file *f;
    for (f = files; f; f = f->next) if (f->v == v && f->dir == dir && f->idx == idx && f->epoch == v->epoch) return f;
    return 0;
}

static int file_sync(struct file *f)
{
    int r;
    if (!f->dirty) return 0;
    if (f->epoch != f->v->epoch) { f->dirty = 0; return E_BADCHG; }   /* opened on another disk */
    r = dupdate(f->v, f->dir, f->idx, &f->d);
    if (!r) f->dirty = 0;                               /* else tried again at the next sync */
    return r;
}

#define NMAP 24

/* cluster holding byte offset pos (allocating up to it if alloc); 0 = beyond the chain.
   Inside the extent map without a FAT access (a program seeking back and forth in a
   large file); past it the chain is walked on from the map's end, or from the cluster
   cache, and the map grows while it has room. */
static u32 file_clus(struct file *f, u32 pos, int alloc)
{
    struct vol *v = f->v;
    u32 csize = 512UL << v->cshift, want = pos / csize, c, k, i;
    int rec = 1;
    c = dclus(v, &f->d);
    if (!c) {
        if (!alloc || !(c = clus_alloc(v, 0))) return 0;
        setclus(&f->d, c);
        f->dirty = 1;
        f->mapn = 0;
    }
    if (!f->mapn || f->map[0].lcn != c) { f->map[0].vcn = 0; f->map[0].lcn = c; f->map[0].len = 1; f->mapn = 1; f->mapend = 1; }
    if (want < f->mapend)
        for (i = f->mapn; i--; ) if (f->map[i].vcn <= want) return f->map[i].lcn + (want - f->map[i].vcn);
    i = f->mapn - 1;
    c = f->map[i].lcn + f->map[i].len - 1;
    k = f->mapend - 1;
    if (f->lclus && f->lpos / csize > k && f->lpos / csize <= want) { c = f->lclus; k = f->lpos / csize; rec = 0; }
    for (; k < want; k++) {
        u32 n = fat_get(v, c);
        if (n == FERR) return 0;                            /* never extended over a link that did not read */
        if (iseoc(v, n)) {
            if (!alloc || !(n = clus_alloc(v, c))) return 0;
        }
        if (rec) {
            struct xrun *r = &f->map[f->mapn - 1];
            if (n == c + 1) { r->len++; f->mapend++; }
            else if (f->mapn < NMAP) { r++; r->vcn = k + 1; r->lcn = n; r->len = 1; f->mapn++; f->mapend++; }
            else rec = 0;                                   /* the map is full: the cluster cache goes on */
        }
        c = n;
    }
    f->lclus = c;
    f->lpos = want * csize;
    return c;
}

static u32 run_len(struct vol *v, u32 c, u32 max);

/* contiguous clusters from file cluster want (disk cluster c), at most max: from the
   extent map when it tells, else from the FAT */
static u32 file_run(struct file *f, u32 want, u32 c, u32 max)
{
    u32 i;
    if (want < f->mapend)
        for (i = f->mapn; i--; ) if (f->map[i].vcn <= want) {
            u32 n = f->map[i].vcn + f->map[i].len - want;
            if (n >= max) return max;
            if (i + 1 < f->mapn) return n;                  /* the next run is elsewhere */
            break;                                          /* the last run: it may go on */
        }
    return run_len(f->v, c, max);
}

/* make the chain from c at least n clusters long (a write's clusters allocated together,
   so that they come out contiguous and go to the disk in one transfer); stops early when
   the disk is full: the caller then writes what is there */
static void clus_extend(struct vol *v, u32 c, u32 n)
{
    while (--n) {
        u32 x = fat_get(v, c);
        if (x == FERR) return;
        if (iseoc(v, x) && !(x = clus_alloc(v, c))) return;
        c = x;
    }
}

/* the clusters past the file's size go (after a growth that failed half way, a truncation) */
static void file_trim(struct file *f)
{
    struct vol *v = f->v;
    u32 c = dclus(v, &f->d), n;
    f->lclus = 0;
    if (!c) { f->mapn = 0; return; }
    if (!f->d.size) { chain_free(v, c); setclus(&f->d, 0); f->dirty = 1; f->mapn = 0; return; }
    c = file_clus(f, f->d.size - 1, 0);
    f->lclus = 0;
    f->mapn = 0;                                        /* the chain changes: mapped again as used */
    if (!c) return;
    n = fat_get(v, c);
    if (n == FERR || iseoc(v, n)) return;
    if (!fat_set(v, c, EOC)) chain_free(v, n);
}

/* contiguous run of clusters from c: number of clusters (max) */
static u32 run_len(struct vol *v, u32 c, u32 max)
{
    u32 n = 1;
    while (n < max) {
        u32 x = fat_get(v, c);
        if (x != c + 1) break;
        c = x;
        n++;
    }
    return n;
}

static int file_zero(struct file *f, u32 to);

static int file_rw(struct file *f, u32 pos, u32 len, u8 *buf, int wr, u32 *done)
{
    struct vol *v = f->v;
    u32 csize = 512UL << v->cshift, oldsize = f->d.size;
    int r = 0;
    *done = 0;
    if (v->fl && vready(v)) return ioerr;
    if (f->epoch != v->epoch) return E_BADCHG;
    csize = 512UL << v->cshift;
    if (!wr) {
        if (pos >= f->d.size) return 0;
        if (len > f->d.size - pos) len = f->d.size - pos;
    } else if (len > 0xFFFFFFFFUL - pos) {                  /* a FAT file ends below 4 GB: no wrap to its start */
        len = 0xFFFFFFFFUL - pos;
        if (!len) return E_FULL;
    }
    if (wr && pos > f->d.size && (r = file_zero(f, pos)) != 0) return r;   /* the gap reads as zeros */
    while (len) {
        u32 c = file_clus(f, pos, wr), off = pos % csize, secoff, sec, nsec, nclus, chunk, k, span;
        if (!c) {
            if (!wr) return 0;
            file_trim(f);                                   /* clusters of a growth that failed */
            return E_FULL;
        }
        /* contiguous clusters up to the bounce buffer size (a write's allocated first) */
        span = len < BOUNCE ? len : BOUNCE;
        if (wr) clus_extend(v, c, (off + span + csize - 1) / csize);
        nclus = file_run(f, pos / csize, c, (off + span + csize - 1) / csize);
        sec = clus2sec(v, c) + off / 512;
        secoff = off % 512;
        nsec = ((nclus << v->cshift) - off / 512);
        if (nsec > BOUNCE / 512) nsec = BOUNCE / 512;
        chunk = nsec * 512 - secoff;
        if (chunk > len) chunk = len;
        nsec = (secoff + chunk + 511) / 512;
        if (wr) {
            bb = 0; cbv = 0;                                /* the buffer is the write's now */
            /* partial first/last sectors: read them first */
            if (secoff && disk_io(v->bdd, v->start + sec, 1, bounce, 0)) { r = E_GENERAL; break; }
            if ((secoff + chunk) % 512 && (nsec > 1 || !secoff) &&
                disk_io(v->bdd, v->start + sec + nsec - 1, 1, bounce + (nsec - 1) * 512, 0)) { r = E_GENERAL; break; }
            mcpy(bounce + secoff, buf, chunk);
            if (disk_io(v->bdd, v->start + sec, nsec, bounce, 1)) { r = E_GENERAL; break; }
            cache_inval(v, sec, nsec);
        } else {
            /* from the buffer when the last read brought these sectors in; else read, and
               for small reads on to RAHEAD bytes of the file's contiguous clusters (MS-DOS
               programs reading 512 bytes to a few KB at a time: one disk command per 16 KB,
               not per request) */
            u32 lba = v->start + sec;
            if (!(bb == v->bdd && lba >= bstart && lba + nsec <= bstart + bcount)) {
                u32 rs = nsec;
                if (rs < RAHEAD / 512) {
                    u32 avail = (file_run(f, pos / csize, c, (off + RAHEAD + csize - 1) / csize) << v->cshift) - off / 512;
                    if (avail > rs) rs = avail < RAHEAD / 512 ? avail : RAHEAD / 512;
                }
                if (disk_io(v->bdd, lba, rs, bounce, 0)) return E_GENERAL;
                bb = v->bdd; bstart = lba; bcount = rs;
            }
            mcpy(buf, bounce + (lba - bstart) * 512 + secoff, chunk);
        }
        /* keep the cluster cache at the last cluster touched */
        k = (off + chunk - 1) / csize;
        if (k) {
            u32 cc = c;
            while (k-- && !iseoc(v, cc)) cc = fat_get(v, cc);
            if (iseoc(v, cc)) f->lclus = 0;
            else { f->lclus = cc; f->lpos = (pos / csize + (off + chunk - 1) / csize) * csize; }
        }
        pos += chunk; buf += chunk; len -= chunk; *done += chunk;
        if (wr && pos > f->d.size) { f->d.size = pos; f->dirty = 1; }
    }
    /* a write that grew the file and ended inside clusters allocated for it (clus_extend):
       those past the size go. The cluster cache is at the last cluster written, so this
       does not walk the chain. Also after a disk error part way. */
    if (wr && (f->d.size > oldsize || r)) {
        u32 last = f->d.size ? file_clus(f, f->d.size - 1, 0) : 0;
        if (!f->d.size || (last && !iseoc(v, fat_get(v, last)))) file_trim(f);
    }
    return r;
}

/* the file grows to size to, the new part written with zeros: what lay in its clusters
   before (a deleted file's data) is never read back.
   When the disk fills up, the file is put back to its old size. */
#define ZBUF 16384UL
static u8 *zbuf;                /* zeros (Device_Init, HEAPZEROINIT; never written) */
static int file_zero(struct file *f, u32 to)
{
    u32 old = f->d.size, n, d;
    int r;
    while (f->d.size < to) {
        n = to - f->d.size;
        if (n > ZBUF) n = ZBUF;
        r = file_rw(f, f->d.size, n, zbuf, 1, &d);
        if (r || d != n) {
            f->d.size = old; f->dirty = 1;
            file_trim(f);
            return r ? r : E_FULL;
        }
    }
    return 0;
}

/* set the size (truncate frees clusters, growing writes zeros) */
static int file_setsize(struct file *f, u32 size)
{
    if (size > f->d.size) {
        int r = file_zero(f, size);
        if (r) return fserr ? E_GENERAL : r;
    } else if (size < f->d.size) {
        f->d.size = size;
        file_trim(f);
    }
    f->dirty = 1;
    return 0;
}

/* ---- request plumbing ---- */
static u32 fsdsem;
static void enter(void) { vmm_sem_wait(fsdsem); st.requests++; ioerr = 0; flbad = 0; fserr = 0; freed = 0; }
/* the end of a request (or of a long-name call, lfn.c): changes out to the disk, the
   error decided, the volume semaphore released */
static int leave_core(int err)
{
    struct vol *v;
    int i;
    for (v = vols; v; v = v->next) fsinfo_write(v);
    /* a volume with changes to write: its clean flag cleared before they go out */
    for (i = 0; i < NCACHE; i++) if (cache[i].dirty && cache[i].v) vmark(cache[i].v);
    if (cache_flush() && !err) err = E_GENERAL;
    /* a disk error anywhere in the request fails it: a short read or an empty listing
       would otherwise look like the end of the file or directory */
    if (fserr && (!err || err == E_NOFILE || err == E_NOMORE || err == E_FULL)) err = E_GENERAL;
    if (err && ioerr) err = ioerr;
    /* a floppy that failed (write protected, removed): its cache is dropped, the disk read again */
    if (flbad) for (v = vols; v; v = v->next) if (v->bdd == flbad) { cache_discard(v); v->gen = 0xFFFFFFFFUL; }
    ioerr = 0;
    flbad = 0;
    fserr = 0;
    vmm_sem_signal(fsdsem);
    return err;
}
static int leave(struct ioreq *ir, int err)
{
    err = leave_core(err);
    ir->ir_error = (u16)err;
    return err;
}
static struct vol *VOL(struct ioreq *ir) { return (struct vol *)ir->ir_rh; }
static int vready(struct vol *v);
/* volume functions, after enter(): a floppy's disk is looked at before its geometry is used */
static int vchk(struct ioreq *ir) { struct vol *v = VOL(ir); return v && v->fl ? vready(v) : 0; }

/* ---- handle functions ---- */
static int __cdecl hf_read(struct ioreq *ir)
{
    struct handle *h = (struct handle *)ir->ir_fh;
    u32 done;
    int r;
    enter();
    if (vshare && h->f->locks && ir->ir_length && vs_check(h->f->locks, ir->ir_pos, ir->ir_length, ir->ir_pid, (u32)h)) {
        ir->ir_length = 0;
        return leave(ir, E_LOCK);
    }
    r = file_rw(h->f, ir->ir_pos, ir->ir_length, ir->ir_data, 0, &done);
    ir->ir_length = done;
    ir->ir_pos += done;
    h->pos = ir->ir_pos;
    return leave(ir, r);
}

static int __cdecl hf_write(struct ioreq *ir)
{
    struct handle *h = (struct handle *)ir->ir_fh;
    u32 done = 0;
    int r;
    enter();
    if ((h->mode & 7) == 0) r = E_ACCESS;
    else if (vshare && h->f->locks && ir->ir_length && vs_check(h->f->locks, ir->ir_pos, ir->ir_length, ir->ir_pid, (u32)h)) r = E_LOCK;
    else if (!ir->ir_length) r = file_setsize(h->f, ir->ir_pos);   /* write of 0 bytes: set the size */
    else r = file_rw(h->f, ir->ir_pos, ir->ir_length, ir->ir_data, 1, &done);
    if (r == E_FULL && done) r = 0;                        /* MS-DOS: a short count, no error */
    if (!r || done) { stamp(&h->f->d); h->f->d.attr |= A_ARC; h->f->dirty = 1; }
    ir->ir_length = done;
    ir->ir_pos += done;
    h->pos = ir->ir_pos;
    return leave(ir, r);
}

static int __cdecl hf_seek(struct ioreq *ir)
{
    struct handle *h = (struct handle *)ir->ir_fh;
    enter();
    if (ir->ir_flags == 2) ir->ir_pos += h->f->d.size;
    else if (ir->ir_flags != 0) return leave(ir, E_INVFN);
    h->pos = ir->ir_pos;
    return leave(ir, 0);
}

static int __cdecl hf_close(struct ioreq *ir)
{
    struct handle *h = (struct handle *)ir->ir_fh;
    int r;
    enter();
    r = file_sync(h->f);
    /* a process's close (also a child's copy of an inherited handle) drops that process's
       locks only; the final close all of the handle's */
    if (vshare && ir->ir_flags && h->f->locks) vs_remove(&h->f->locks, ir->ir_flags == 1 ? ir->ir_pid : 0, (u32)h, 0, 0);
    if (ir->ir_flags == 2) {
        struct handle **pp;
        for (pp = &h->f->handles; *pp; pp = &(*pp)->next) if (*pp == h) { *pp = h->next; break; }
        file_put(h->f);
        vmm_free(h);
    }
    return leave(ir, r);
}

static int __cdecl hf_commit(struct ioreq *ir)
{
    struct handle *h = (struct handle *)ir->ir_fh;
    enter();
    return leave(ir, file_sync(h->f));
}

static int __cdecl hf_locks(struct ioreq *ir)
{
    struct handle *h = (struct handle *)ir->ir_fh;
    u32 r;
    if (!vshare) { ir->ir_error = 0; return 0; }
    enter();
    if (ir->ir_flags & 1) r = vs_unlock(&h->f->locks, ir->ir_pos, ir->ir_aux2, ir->ir_pid, (u32)h);
    else r = vs_lock(&h->f->locks, ir->ir_pos, ir->ir_aux2, ir->ir_pid, (u32)h);
    logf("fat32: lock flags %x pos %x len %x", ir->ir_flags, ir->ir_pos, ir->ir_aux2);
    logf(" pid %x h %x -> %x\r\n", ir->ir_pid, (u32)h, r);
    return leave(ir, r ? E_LOCK : 0);
}

static int __cdecl hf_times(struct ioreq *ir)
{
    struct handle *h = (struct handle *)ir->ir_fh;
    enter();
    if (ir->ir_flags == 1) {
        h->f->d.time = (u16)ir->ir_aux2;
        h->f->d.date = (u16)(ir->ir_aux2 >> 16);
        h->f->dirty = 1;
    } else ir->ir_aux2 = h->f->d.time | (u32)h->f->d.date << 16;
    return leave(ir, 0);
}

static int __cdecl fn_unsup(struct ioreq *ir) { ir->ir_error = E_INVFN; return E_INVFN; }
/* volume functions VFAT.386 does not have (query, disconnect, UNC pipe, ioctl16drive,
   disk parameters): 32h "not supported", as VFAT answers; IFSMGR then lets MS-DOS do it
   (IOCTL 440Dh from FORMAT and DISKCOPY, media ID) */
static int __cdecl fn_nosup(struct ioreq *ir) { ir->ir_error = 0x32; return 0x32; }

struct hmisc { u16 ver; u8 rev, size; void *fn[7]; };
static struct hmisc hmisc = { 0x314, 1, 7, { hf_seek, hf_close, hf_commit, hf_locks, hf_times, fn_unsup, fn_unsup } };

/* ---- volume functions ---- */
/* tunneling of long names (lfn.c) */
static void tun_put(struct vol *v, const struct found *f);
static int tun_create(struct vol *v, struct found *f, struct dent *d);

static int __cdecl vf_open(struct ioreq *ir)
{
    struct vol *v = VOL(ir);
    struct found f;
    struct handle *h;
    struct file *fl;
    u8 act = (u8)ir->ir_options, mode = ir->ir_flags;
    int r, created = 0;
    enter();
    if (vchk(ir)) return leave(ir, ioerr);
    if (!act || (act & 0x0F) > 2 || (act & 0xE0)) return leave(ir, E_INVFN);
    r = lookup(v, ir->ir_ppath, &f);
    if (lkerr(r)) return leave(ir, r);
    if (!r) {
        if (f.exists == 2 || (f.d.attr & (A_DIR | A_VOL))) return leave(ir, E_ACCESS);
        if (!(act & 0x0F)) return leave(ir, E_EXISTS);
        if ((mode & 7) && (f.d.attr & A_RO)) return leave(ir, E_ACCESS);
    } else {
        if (!(act & 0x10)) return leave(ir, E_NOFILE);
        if (haswild(f.name)) return leave(ir, E_NOFILE);
        mset(&f.d, 0, sizeof(f.d));
        mcpy(f.d.name, f.name, 11);
        f.d.attr = (u8)(ir->ir_length & A_VOL ? A_VOL : (ir->ir_length & 0x27) | A_ARC);   /* A_VOL: the volume label */
        stamp(&f.d);
        f.d.cdate = f.d.date; f.d.ctime = f.d.time;
        if ((r = tun_create(v, &f, &f.d)) != 0) return leave(ir, r);
        created = 1;
    }
    h = vmm_alloc(sizeof(*h));
    fl = h ? file_get(v, f.dir, f.idx, &f.d) : 0;
    if (!fl) { if (h) vmm_free(h); return leave(ir, E_NOMEM); }
    h->f = fl;
    h->mode = mode;
    h->pid = *(u16 *)((u8 *)ir + 0x0A);
    h->smode = smode(mode);
    if (vshare && fl->handles) {
        struct shrec rec;
        struct handle *cur = fl->handles;
        mset(&rec, 0, sizeof(rec));
        rec.pid = h->pid;
        rec.mode = h->smode;
        if (vs_open(&rec, (void *)vs_enum, &cur, 0, 0)) { file_put(fl); vmm_free(h); return leave(ir, E_SHARE); }
    }
    h->next = fl->handles;
    fl->handles = h;
    if (!created && (act & 0x0F) == 2) {                    /* replace: truncate */
        r = file_setsize(fl, 0);
        fl->d.attr = (u8)((ir->ir_length & 0x27) | A_ARC);
        stamp(&fl->d);
        file_sync(fl);
        if (r) { fl->handles = h->next; file_put(fl); vmm_free(h); return leave(ir, r); }
    }
    ir->ir_fh = (u32)h;
    ((void **)ir->ir_aux1)[0] = hf_read;
    ((void **)ir->ir_aux1)[1] = hf_write;
    ((void **)ir->ir_aux1)[2] = &hmisc;
    ir->ir_pos = fl->d.size;
    ir->ir_aux2 = fl->d.time | (u32)fl->d.date << 16;
    ir->ir_length = fl->d.attr;
    ir->ir_options = (u16)(created ? 2 : (act & 0x0F) == 2 ? 3 : 1);
    return leave(ir, 0);
}

static int __cdecl vf_delete(struct ioreq *ir)
{
    struct vol *v = VOL(ir);
    struct found f;
    struct diter it;
    struct dent *d;
    u32 i, lfn = 0xFFFFFFFFUL;
    int r, any = 0, busy = 0;
    enter();
    if (vchk(ir)) return leave(ir, ioerr);
    r = lookup(v, ir->ir_ppath, &f);
    if (lkerr(r)) return leave(ir, r);
    if (!haswild(f.name)) {
        if (r) return leave(ir, r);
        if (f.d.attr & (A_DIR | A_VOL | A_RO)) return leave(ir, E_ACCESS);
        if (file_open_at(v, f.dir, f.idx)) return leave(ir, E_ACCESS);
        tun_put(v, &f);
        if (dclus(v, &f.d)) chain_free(v, dclus(v, &f.d));
        dremove(v, &f);
        return leave(ir, 0);
    }
    /* wildcards: every matching plain file that is not open (its clusters would be
       reused while handles still write to them); open ones are left, and if nothing was
       deleted the answer is "access denied" */
    dinit(&it, v, f.dir);
    for (i = 0; (d = dget(&it, i, 0)) != 0 && d->name[0]; i++) {
        if (d->name[0] == 0xE5) { lfn = 0xFFFFFFFFUL; continue; }
        if (d->attr == A_LFN) { if (lfn == 0xFFFFFFFFUL) lfn = i; continue; }
        if (!(d->attr & (A_DIR | A_VOL | A_RO | A_HID | A_SYS)) && match(f.name, d->name)) {
            struct found g;
            u32 c = dclus(v, d);
            if (file_open_at(v, f.dir, i)) busy = 1;
            else {
                g.dir = f.dir; g.idx = i; g.lfn = lfn == 0xFFFFFFFFUL ? i : lfn;
                tun_put(v, &g);
                if (c) chain_free(v, c);
                dremove(v, &g);
                any = 1;
            }
        }
        lfn = 0xFFFFFFFFUL;
    }
    return leave(ir, any ? 0 : busy ? E_ACCESS : E_NOFILE);
}

/* a new directory's cluster, zeroed, with its "." and ".." (parent: the directory it
   goes in); d: its entry, but for the name. The cluster is freed again on an error. */
static int dnewdir(struct vol *v, u32 parent, struct dent *d)
{
    struct diter it;
    struct dent *e;
    u32 c, k;
    if (!(c = clus_alloc(v, 0))) return fserr ? E_GENERAL : E_FULL;
    for (k = 0; k < (1UL << v->cshift); k++) {
        struct cent *ce = cget(v, clus2sec(v, c) + k, 1);
        if (!ce) { chain_free(v, c); return E_GENERAL; }
        ce->dirty = 1;
    }
    mset(d, 0, sizeof(*d));
    d->attr = A_DIR;
    stamp(d);
    d->cdate = d->date; d->ctime = d->time;
    dinit(&it, v, c);
    if (!(e = dget(&it, 0, 0))) { chain_free(v, c); return E_GENERAL; }
    *e = *d; mset(e->name, ' ', 11); e->name[0] = '.'; setclus(e, c); dmark(&it);
    if (!(e = dget(&it, 1, 0))) { chain_free(v, c); return E_GENERAL; }
    *e = *d; mset(e->name, ' ', 11); e->name[0] = e->name[1] = '.'; setclus(e, parent == rootdir(v) ? 0 : parent); dmark(&it);
    setclus(d, c);
    return 0;
}

static int __cdecl vf_dir(struct ioreq *ir)
{
    struct vol *v = VOL(ir);
    struct found f;
    int r;
    enter();
    /* a floppy without a readable disk (none, unformatted): a directory check gets "path
       not found", not a critical error, as MS-DOS answers it, and the root exists. IFSMGR checks A:\ when
       Windows starts; any error there (critical or not) ended Windows. */
    if (vchk(ir)) {
        r = ioerr; ioerr = 0;
        if (ir->ir_flags != 2) return leave(ir, r);
        return leave(ir, ir->ir_ppath && ir->ir_ppath[0] == 0x5C && !ir->ir_ppath[1] ? 0 : E_NOPATH);   /* the root is always there */
    }
    r = lookup(v, ir->ir_ppath, &f);
    if (r == E_GENERAL) return leave(ir, r);
    if (ir->ir_flags == 2) {                                /* check */
        if (r || !(f.d.attr & A_DIR)) return leave(ir, E_NOPATH);
        return leave(ir, 0);
    }
    if (ir->ir_flags == 0) {                                /* create */
        struct dent d;
        u32 c;
        if (!r) return leave(ir, E_ACCESS);
        if (r == E_NOPATH || f.bad || haswild(f.name)) return leave(ir, E_NOPATH);
        if ((r = dnewdir(v, f.dir, &d)) != 0) return leave(ir, r);
        c = dclus(v, &d);
        mcpy(d.name, f.name, 11);
        if ((r = tun_create(v, &f, &d)) != 0) { chain_free(v, c); return leave(ir, r); }
        return leave(ir, 0);
    }
    if (ir->ir_flags == 1) {                                /* remove */
        struct diter it;
        struct dent *e;
        u32 i, c;
        if (r || f.exists == 2) return leave(ir, r ? E_NOPATH : E_ACCESS);
        if (!(f.d.attr & A_DIR)) return leave(ir, E_NOPATH);
        c = dclus(v, &f.d);
        if (iseoc(v, c) || c == rootdir(v)) return leave(ir, E_ACCESS);   /* a damaged entry: left to CHKDSK */
        dinit(&it, v, c);
        for (i = 0; (e = dget(&it, i, 0)) != 0 && e->name[0]; i++) {
            if (e->name[0] == 0xE5 || e->name[0] == '.' || e->attr == A_LFN) continue;
            return leave(ir, E_ACCESS);                     /* not empty */
        }
        /* only a directory read to its end is empty: not one that stopped at a bad sector */
        if (fserr) return leave(ir, E_GENERAL);
        chain_free(v, c);
        dremove(v, &f);
        return leave(ir, 0);
    }
    return leave(ir, E_INVFN);
}

static int __cdecl vf_attrib(struct ioreq *ir)
{
    struct vol *v = VOL(ir);
    struct found f;
    int r;
    enter();
    if (vchk(ir)) return leave(ir, ioerr);
    r = lookup(v, ir->ir_ppath, &f);
    if (r) return leave(ir, r);
    if (f.exists == 2) return leave(ir, E_ACCESS);
    if (ir->ir_flags == 0) { ir->ir_length = f.d.attr; return leave(ir, 0); }
    if (ir->ir_flags == 1) {
        u8 a = (u8)ir->ir_length;
        struct file *fl = file_find(v, f.dir, f.idx);
        if (a & (A_VOL | A_DIR | 0xC0)) return leave(ir, E_ACCESS);
        f.d.attr = (u8)((f.d.attr & A_DIR) | a);
        if (fl) { fl->d.attr = f.d.attr; f.d = fl->d; fl->dirty = 0; }
        return leave(ir, dupdate(v, f.dir, f.idx, &f.d));
    }
    return leave(ir, E_INVFN);
}

/* is directory dir (a start cluster) top itself, or inside it? Follows the ".." entries
   up to the root. 1 also when the way up cannot be read or is damaged (refused then). */
static int dir_within(struct vol *v, u32 dir, u32 top)
{
    u32 n;
    if (iseoc(v, top)) return 1;
    for (n = 0; n < 65536UL; n++) {
        struct diter it;
        struct dent *e;
        if (dir == top) return 1;
        if (!dir || dir == rootdir(v)) return 0;
        dinit(&it, v, dir);
        e = dget(&it, 1, 0);
        if (!e || e->name[0] != '.' || e->name[1] != '.' || !(e->attr & A_DIR)) return 1;
        dir = dclus(v, e);
    }
    return 1;
}

#include "lfn.c"

static int __cdecl vf_rename(struct ioreq *ir)
{
    struct vol *v = VOL(ir);
    struct found f, g;
    struct dent d;
    int r;
    enter();
    if (vchk(ir)) return leave(ir, ioerr);
    r = lookup(v, ir->ir_ppath, &f);
    if (r) return leave(ir, r);
    if (f.exists == 2 || haswild(f.name)) return leave(ir, E_ACCESS);
    if (file_find(v, f.dir, f.idx)) return leave(ir, E_ACCESS);      /* open: as MS-DOS with SHARE */
    r = lookup(v, (const char *)ir->ir_aux1, &g);
    if (!r) return leave(ir, E_ACCESS);                     /* target exists */
    if (r == E_GENERAL) return leave(ir, r);
    if (r == E_NOPATH || haswild(g.name)) return leave(ir, E_NOPATH);
    if (g.bad) return leave(ir, E_ACCESS);
    /* a directory moved into itself or below it would leave a loop no path reaches */
    if ((f.d.attr & A_DIR) && g.dir != f.dir && dir_within(v, g.dir, dclus(v, &f.d)))
        return leave(ir, fserr ? E_GENERAL : E_ACCESS);
    d = f.d;
    mcpy(d.name, g.name, 11);
    if (g.dir == f.dir) {
        /* same directory: rewrite in place, the long name kept for tunneling and dropped;
           a long name tunneled for the new short name is taken */
        struct found h = f;
        tun_put(v, &f);
        dremove(v, &f);                                     /* the old entry and its long name */
        h.idx = f.lfn;                                      /* a plain entry goes where they began */
        return leave(ir, tun_create(v, &h, &d));
    }
    /* moved to another directory under the same short name: its long name goes along */
    {
        static struct lname mln;
        struct found h;
        if (same11(f.name, g.name) && lnameof(v, &f, &mln)) r = lplace(v, g.dir, &mln, &d, &h);
        else { tun_put(v, &f); r = tun_create(v, &g, &d); }
        if (r) return leave(ir, r);
    }
    dremove(v, &f);
    if (d.attr & A_DIR) {                                   /* moved directory: fix its ".." */
        struct diter it;
        struct dent *e;
        dinit(&it, v, dclus(v, &d));
        e = dget(&it, 1, 0);
        if (e && e->name[0] == '.' && e->name[1] == '.') { setclus(e, g.dir == rootdir(v) ? 0 : g.dir); dmark(&it); }
    }
    return leave(ir, 0);
}

static int __cdecl vf_flush(struct ioreq *ir)
{
    struct file *f;
    enter();
    if (vchk(ir)) return leave(ir, ioerr);
    for (f = files; f; f = f->next) if (f->v == VOL(ir)) file_sync(f);
    return leave(ir, 0);
}

static int __cdecl vf_diskinfo(struct ioreq *ir)
{
    struct vol *v = VOL(ir);
    u32 tot, fre, spc;
    enter();
    if (v->fl && vready(v)) return leave(ir, ioerr);
    spc = 1UL << v->cshift;
    if (v->freecnt == 0xFFFFFFFFUL || v->freecnt > v->maxclus) count_free(v);
    if (v->freecnt == 0xFFFFFFFFUL) return leave(ir, E_GENERAL);   /* the FAT did not read: not "all free" */
    tot = v->maxclus - 1;
    fre = v->freecnt;
    /* the MS-DOS call returns 16-bit counts: scale like MS-DOS 7.1 does for FAT32 (max 2 GB) */
    while ((tot > 0xFFF6UL || fre > 0xFFF6UL) && spc < 64) { spc <<= 1; tot >>= 1; fre >>= 1; }
    if (tot > 0xFFF6UL) tot = 0xFFF6UL;
    if (fre > tot) fre = tot;
    ir->ir_pos = tot;
    ir->ir_aux2 = fre;
    ir->ir_options = (u16)spc;
    ir->ir_length = 512;
    return leave(ir, 0);
}

/* search: the 21-byte key of the DOS DTA: +0 drive, +1 pattern, +12 attr, +13..+16 ours,
   +21 attr, +22 time, +24 date, +26 size, +30 name.
   Our 4 bytes say where the next entry is, so nothing is kept between calls and any
   number of searches can be under way (a recursive XCOPY /S, DIR /S or DELTREE keeps
   one open per level; a table of contexts handed out in turn sent an outer search into
   another directory once 64 newer ones had started):
   - bit 31 clear: sector (relative to the volume) << 4 | entry in it; the directory's
     chain is followed from that sector's cluster (FAT16 root: the sectors that follow).
     For volumes below 2^27 sectors (64 GB);
   - bit 31 set (larger volumes): a context of the table: 1 | context (6 bits) << 25 |
     generation (8 bits) << 17 | next entry index (17 bits); a context reused since is
     recognised by its generation and ends that search ("no more files"), never
     continues it elsewhere;
   - FFFFFFFFh: no more entries. */
#define NSRCH 64
struct srch { struct vol *v; u32 dir; u8 gen; };
static struct srch srch[NSRCH];
static u32 srchnext;
#define SRCHFLAT(v) ((v)->totsec < 0x08000000UL)

/* does entry d answer the search (pattern se+1, attributes se[12])? */
static int srch_want(const u8 *se, const struct dent *d)
{
    u8 attr = se[12];
    if (d->name[0] == 0xE5 || d->attr == A_LFN) return 0;
    if (attr == A_VOL) { if (!(d->attr & A_VOL)) return 0; }
    else {
        if (d->attr & A_VOL) return 0;
        if ((d->attr & (A_HID | A_SYS | A_DIR)) & ~attr) return 0;
    }
    return match(se + 1, d->name);
}

static void srch_fill(struct ioreq *ir, u8 *se, const struct dent *d)
{
    se[21] = d->attr;
    *(u16 *)(se + 22) = d->time;
    *(u16 *)(se + 24) = d->date;
    *(u32 *)(se + 26) = d->size;
    if (d->attr & A_VOL) {
        int k;
        mcpy(se + 30, d->name, 11);
        for (k = 10; k >= 0 && se[30 + k] == ' '; k--) ;
        se[31 + k] = 0;
    } else dotname(d->name, (char *)se + 30);
    ir->ir_aux2 = d->time | (u32)d->date << 16;
}

/* from sector sec, entry slot: the next matching entry (key: the one after it) */
static int srch_scan(struct ioreq *ir, struct vol *v, u8 *se, u32 sec, u32 slot)
{
    u32 n, spcm = (1UL << v->cshift) - 1;
    if (sec < v->rootstart || sec >= v->totsec || slot > 15) goto end;   /* not a key of ours */
    for (n = 0; n < MAXDENT; n++) {
        struct cent *e = cget(v, sec, 0);
        struct dent d;
        u32 next = 0xFFFFFFFFUL;
        if (!e) return E_GENERAL;
        d = ((struct dent *)e->data)[slot];              /* a copy: fat_get below may reuse the slot */
        if (!d.name[0]) break;
        if (slot < 15) next = sec << 4 | (slot + 1);
        else if (sec < v->datastart) { if (sec + 1 < v->datastart) next = (sec + 1) << 4; }   /* FAT16 root */
        else if ((sec - v->datastart + 1) & spcm) next = (sec + 1) << 4;
        else {                                          /* the cluster's last sector: the next cluster */
            u32 c = fat_get(v, ((sec - v->datastart) >> v->cshift) + 2);
            if (c == FERR) return E_GENERAL;
            if (!iseoc(v, c)) next = clus2sec(v, c) << 4;
        }
        if (srch_want(se, &d)) {
            srch_fill(ir, se, &d);
            *(u32 *)(se + 13) = next;
            return 0;
        }
        if (next == 0xFFFFFFFFUL) break;
        sec = next >> 4;
        slot = next & 15;
    }
end:
    *(u32 *)(se + 13) = 0xFFFFFFFFUL;
    return E_NOMORE;
}

/* the same through a context of the table (volumes of 64 GB and more) */
static int srch_next(struct ioreq *ir, struct srch *s, u8 *se, u32 idx, int ctx)
{
    struct diter it;
    struct dent *d;
    dinit(&it, s->v, s->dir);
    for (; (d = dget(&it, idx, 0)) != 0 && d->name[0]; idx++) {
        if (!srch_want(se, d)) continue;
        *(u32 *)(se + 13) = 0x80000000UL | (u32)ctx << 25 | (u32)s->gen << 17 | (idx + 1);
        srch_fill(ir, se, d);
        return 0;
    }
    if (fserr) return E_GENERAL;
    *(u32 *)(se + 13) = 0xFFFFFFFFUL;
    return E_NOMORE;
}

static int __cdecl vf_search(struct ioreq *ir)
{
    struct vol *v = VOL(ir);
    u8 *se = ir->ir_data;
    enter();
    if (vchk(ir)) return leave(ir, ioerr);
    if (ir->ir_flags == 0) {                                /* first */
        struct found f;
        const char *p = ir->ir_ppath, *last = p, *q;
        u32 dir;
        int ctx, r;
        for (q = p; *q; q++) if (*q == '\\') last = q;
        /* the directory part */
        {
            static char dpath[260];
            u32 n = (u32)(last - p);
            if (n >= sizeof(dpath)) return leave(ir, E_NOPATH);
            mcpy(dpath, p, n);
            dpath[n] = 0;
            r = lookup(v, dpath, &f);
            if (r == E_GENERAL) return leave(ir, r);
            if (r || !(f.d.attr & A_DIR)) return leave(ir, E_NOPATH);
            dir = dclus(v, &f.d);
            if (!dir) dir = rootdir(v);
        }
        if (*last == '\\') last++;
        mset(se, 0, 43);
        if (!*last) mset(se + 1, '?', 11);
        else if (fcbname(last, (int)(q - last), se + 1)) return leave(ir, E_NOFILE);
        se[0] = (u8)(v->drive + 1);
        se[12] = (u8)(ir->ir_length & 0x1E);
        if (SRCHFLAT(v)) {
            if (dir && iseoc(v, dir)) return leave(ir, E_NOPATH);   /* a damaged directory entry */
            r = srch_scan(ir, v, se, dir ? clus2sec(v, dir) : v->rootstart, 0);
        } else {
            ctx = (int)(srchnext++ % NSRCH);
            srch[ctx].v = v;
            srch[ctx].dir = dir;
            srch[ctx].gen++;
            r = srch_next(ir, &srch[ctx], se, 0, ctx);
        }
        return leave(ir, r == E_NOMORE ? E_NOFILE : r);
    } else {
        u32 key = *(u32 *)(se + 13);
        int ctx = (int)(key >> 25 & 63);
        if (key == 0xFFFFFFFFUL) return leave(ir, E_NOMORE);
        if (!(key & 0x80000000UL))
            return leave(ir, SRCHFLAT(v) ? srch_scan(ir, v, se, key >> 4, key & 15) : E_NOMORE);
        if (srch[ctx].v != v || srch[ctx].gen != (u8)(key >> 17)) return leave(ir, E_NOMORE);
        return leave(ir, srch_next(ir, &srch[ctx], se, key & 0x1FFFFUL, ctx));
    }
}

struct vfunc { u16 ver; u8 rev, size; void *fn[13]; };
static struct vfunc vfunc = { 0x314, 1, 13, {
    vf_delete, vf_dir, vf_attrib, vf_flush, vf_diskinfo, vf_open, vf_rename, vf_search,
    fn_nosup, fn_nosup, fn_nosup, fn_nosup, fn_nosup } };

/* ---- mount ---- */
static int wanted(int drive);

/* a volume from its boot sector (not linked into vols); 0 if not ours */
static struct vol *vol_parse(struct bdd *b, u32 start, u8 drive, int *err)
{
    u8 *bs = bounce;
    struct vol *v;
    u32 bps, spc, rsv, nfats, rootents, totsec, fatsz, k;
    *err = E_INVFN;
    if (disk_io(b, start, 1, bs, 0)) { *err = E_GENERAL; return 0; }
    bps = *(u16 *)(bs + 11);
    spc = bs[13];
    rsv = *(u16 *)(bs + 14);
    nfats = bs[16];
    rootents = *(u16 *)(bs + 17);
    totsec = *(u16 *)(bs + 19);
    if (!totsec) totsec = *(u32 *)(bs + 32);
    fatsz = *(u16 *)(bs + 22);
    if (!fatsz) fatsz = *(u32 *)(bs + 36);
    if (bs[510] != 0x55 || bs[511] != 0xAA || bps != 512 || !spc || (spc & (spc - 1)) || !nfats || !fatsz || !rsv)
        return 0;
    /* A jump, a known media byte, some sectors, a root directory unless FAT32, 
       and for FAT32 version 0.0 with the FATs mirrored (a volume with one active
       FAT is one the FAT32 converter left half done) */
    if ((bs[0] != 0xEB && bs[0] != 0xE9 && bs[0] != 0x49) || (bs[21] != 0xF0 && bs[21] < 0xF8) || !totsec)
        return 0;
    if (*(u16 *)(bs + 22) ? !rootents : (*(u16 *)(bs + 42) != 0 || (bs[40] & 0x80))) {
        logf("fat32: drive %x: boot sector refused (FAT32 version %x, flags %x)\r\n", drive, *(u16 *)(bs + 42), *(u16 *)(bs + 40));
        return 0;
    }
    if (fatsz > totsec / nfats || rsv + nfats * fatsz + (rootents * 32 + 511) / 512 + spc > totsec) return 0;   /* no room for data */
    v = vmm_alloc(sizeof(*v));
    if (!v) { *err = E_NOMEM; return 0; }
    v->bdd = b;
    v->start = start;
    v->drive = drive;
    v->spc = (u8)spc;
    for (k = 0; (1UL << k) < spc; k++) ;
    v->cshift = (u8)k;
    v->nfats = nfats;
    v->fatsz = fatsz;
    v->fatstart = rsv;
    v->rootstart = rsv + nfats * fatsz;
    v->rootsecs = (rootents * 32 + 511) / 512;
    v->datastart = v->rootstart + v->rootsecs;
    v->maxclus = (totsec - v->datastart) / spc + 1;
    v->fat32 = (u8)(rootents == 0 && *(u16 *)(bs + 22) == 0);
    v->fl = (u8)(drive < 26 && flb[drive]);
    v->fat12 = (u8)(v->maxclus < 4086UL);
    v->totsec = totsec;
    v->wasdirty = 0;
    v->marked = 0;
    if (v->fat32 != (v->maxclus >= 65526UL) || (v->fat12 && !v->fl) ||
        (!v->fat32 && !v->fl && (v->drive >= 26 || !mapb[v->drive]))) {   /* FAT12 only on floppies, type and size disagree; FAT16 only when we mapped it */
        vmm_free(v);
        return 0;
    }
    /* clusters the FAT cannot describe are not used (after DOS 5 FORMAT's
       FATs one sector short): the highest cluster is the FAT's last entry at most */
    {
        u32 ents = v->fat32 ? fatsz * 128 : v->fat12 ? fatsz * 1024 / 3 : fatsz * 256;
        if (v->maxclus > ents - 1) {
            logf("fat32: drive %x: %x clusters, the FAT holds %x\r\n", drive, v->maxclus - 1, ents - 2);
            v->maxclus = ents - 1;
        }
    }
    v->freecnt = 0xFFFFFFFFUL;
    v->ok = 1;                           /* being looked at: cget must not call vready for it */
    v->chk = st.requests;
    if (v->fat32) {
        v->rootclus = *(u32 *)(bs + 44);
        if (iseoc(v, v->rootclus)) {
            logf("fat32: drive %x: root cluster %x out of range\r\n", drive, v->rootclus, 0);
            vmm_free(v);
            return 0;
        }
        v->fsinfo = *(u16 *)(bs + 48);
        mcpy(v->label, bs + 71, 11);
        if (v->fsinfo && v->fsinfo < rsv) {
            struct cent *e;
            e = cget(v, v->fsinfo, 0);
            if (e && *(u32 *)e->data == 0x41615252UL && *(u32 *)(e->data + 484) == 0x61417272UL) {
                v->freecnt = *(u32 *)(e->data + 488);
                v->nextfree = *(u32 *)(e->data + 492);
            } else v->fsinfo = 0;
        } else v->fsinfo = 0;
    } else mcpy(v->label, bs + 43, 11);
    *err = 0;
    return v;
}


/* the status line of a drive this driver mounted */
static void dstat_set(struct vol *v, u8 unit)
{
    if (v->drive >= 26) return;
    st.d[v->drive].state = DS_MOUNTED;
    st.d[v->drive].fat = (u8)(v->fat32 ? 32 : v->fat12 ? 12 : 16);
    st.d[v->drive].unit = unit;
    st.d[v->drive].spcshift = v->cshift;
    st.d[v->drive].start = v->start;
    st.d[v->drive].total = v->fl && !v->ok ? 0 : v->maxclus - 1;
}

/* a floppy volume, once per request: FLOPPY.386 tells whether a disk is in and how many
   changes it saw; after a change the cache is dropped and the volume read again (open
   files of the old disk then fail with "invalid disk change") */
typedef u32 (__cdecl *flmedia_t)(struct bdd *);
static int vready(struct vol *v)
{
    flmedia_t fn;
    u32 m;
    if (v->chk == st.requests) { if (!v->ok) { if (!ioerr) ioerr = v->err; return -1; } return 0; }
    v->chk = st.requests;
    fn = *(flmedia_t *)((u8 *)v->bdd + 0x74);
    m = fn(v->bdd);
    if (!(m & 0x80000000UL)) {
        if (v->ok || v->gen != 0xFFFFFFFFUL) { cache_discard(v); v->epoch++; }
        v->ok = 0; v->err = E_NOTREADY; v->gen = 0xFFFFFFFFUL;
        dstat_set(v, (u8)v->bdd->int13);
        if (!ioerr) ioerr = E_NOTREADY;
        return -1;
    }
    m &= 0x7FFFFFFFUL;
    if (m != v->gen) {
        struct vol *n, keep = *v;
        int err, fe = fserr;
        cache_discard(v);
        v->gen = m;
        v->epoch++;
        v->ok = 0;
        n = vol_parse(v->bdd, 0, v->drive, &err);
        fserr = fe;                 /* an unreadable disk is reported through v->err / ioerr */
        if (n) {
            keep = *v;
            *v = *n;
            v->next = keep.next; v->gen = keep.gen; v->epoch = keep.epoch; v->chk = keep.chk;
            vmm_free(n);
            v->ok = 1;
            /* a big FAT32 stick's FAT takes long to read: FSInfo's count then */
            if (!v->fat32 || v->freecnt == 0xFFFFFFFFUL || v->fatsz <= 1024) count_free(v);
            logf("fat32: removable %x: FAT%x, %x clusters\r\n", v->drive, v->fat32 ? 0x32 : v->fat12 ? 0x12 : 0x16, v->maxclus - 1);
        } else {
            v->err = (u8)(ioerr ? ioerr : E_GENERAL);
            logf("fat32: floppy %x: no FAT file system (%x)\r\n", v->drive, v->err, 0);
        }
        (void)keep;
        dstat_set(v, (u8)v->bdd->int13);
    }
    if (!v->ok) { if (!ioerr) ioerr = v->err; return -1; }
    return 0;
}

extern u32 __cdecl bd_register(void *bdd);
extern void __cdecl bd_cmd_fail(void);
extern void __cdecl bd_sync_nop(void);

/* IFSMGR 3.11 only mounts letters it believes lie on a BlockDev INT 13h drive: CD and
   floppy letters get a stand-in device (INT 13h number 8Fh down, commands fail) */
#define NSTAND 10
static u8 sbdd[NSTAND][0x80];
static int nstand;
static struct bdd *standin(const char *name)
{
    struct bdd *b;
    if (nstand >= NSTAND) return 0;
    b = (struct bdd *)sbdd[nstand];
    mset(b, 0, sizeof(sbdd[0]));
    b->major = 3; b->minor = 0x0A; b->type = 5;
    b->int13 = (u8)(0x8F - nstand);
    b->flags = 1 | 0x10;
    b->name = (u32)name;
    b->maxsec_lo = 1; b->secsize = 512; b->heads = 1; b->cyls = 1; b->spt = 1;
    *(u32 *)((u8 *)b + 0x28) = (u32)bd_sync_nop;
    *(u32 *)((u8 *)b + 0x2C) = (u32)bd_cmd_fail;
    if (bd_register(b)) return 0;
    nstand++;
    return b;
}

/* a floppy letter of IO.SYS (BIOS unit 0/1) on a FLOPPY.386 drive: the first letter of
   each unit (a single drive's B: is A: again, MS-DOS asks for the disk) */
static void fl_map(int drv, u8 unit, u8 *flags, u8 *i13, u32 *start)
{
    struct bdd *b, *sb;
    if (unit > 1 || flunit[unit] || !wanted(drv) || start[drv] != 0xFFFFFFFFUL) return;
    for (b = bd_device_list(); b; b = (struct bdd *)b->next) if (b->int13 == unit && isfloppy(b)) break;
    if (!b) return;
    if (!(sb = standin("FAT32FD"))) { logf("fat32: floppy %x: BlockDev refused the stand-in\r\n", drv, 0, 0); return; }
    start[drv] = 1UL << 16;
    i13[drv] = sb->int13;
    flags[drv] |= 0x13;
    flb[drv] = b;
    flunit[unit] = (u8)(drv + 1);
    st.d[drv].state = DS_MAPPED;
    st.d[drv].fat = 12;
    st.d[drv].unit = unit;
    logf("fat32: floppy drive %x: FLOPPY.386 unit %x\r\n", drv, unit, 0);
}

#include "cdfs.c"

/* ---- USB disks ----
   The USB driver (USB.386) has a removable BlockDev device per slot; MS-DOS has no drive
   letter for them. Each gets the first free one: its current directory structure is made
   valid as MSCDEX makes a CD drive's (network + physical), so that MS-DOS and the programs
   accept the letter, and IFSMGR sends its calls here. Put back when Windows ends. */
static u8 *ucds[26], ucdssave[26][CDSLEN];
/* a drive parameter block per USB letter (global V86 memory, 40h bytes each, then a
   device header), pointed to by its CDS. MS-DOS never uses it (the letter is a network
   one to the kernel); FORMAT follows the CDS to the DPB and, without one, said "Cannot
   format an ASSIGNed or SUBSTed drive". Its IOCTL calls come here (usb_ioctl). */
#define UDPB 16
static u32 udpb;                    /* linear address, 0 = none */
static void usb_map(u32 vm, u32 *client, u8 *flags, u8 *i13, u32 *start)
{
    struct v86regs r;
    struct bdd *b, *sb;
    u32 hi = *(u32 *)(vm + 4), fp, lol;
    u8 *cds0;
    int drv = 2, last, k;
    const char *s = vmm_profile_string("FAT32", "USB");
    if (s && (*s == '0' || upc(*s) == 'N' || upc(*s) == 'F')) return;
    for (b = bd_device_list(); b; b = (struct bdd *)b->next) if (isfloppy(b) && ISUSB(b)) break;
    if (!b) return;
    mset(&r, 0, sizeof(r)); r.eax = 0x5200; v86_int(vm, client, 0x21, &r);
    lol = hi + r.es * 16 + (r.ebx & 0xFFFF);
    fp = *(u32 *)(lol + 0x16);
    cds0 = (u8 *)(hi + (fp >> 16) * 16 + (fp & 0xFFFF));
    last = *(u8 *)(lol + 0x21);
    if (last > 26) last = 26;
    for (k = 2; k < last; k++) if (*(u16 *)(cds0 + k * CDSLEN + 0x43)) drv = k + 1;    /* after the last letter in use */
    /* slot order: BlockDev's list is the other way round */
    for (k = 0; k < 16; k++) {
        u8 *c;
        for (b = bd_device_list(); b; b = (struct bdd *)b->next) if (isfloppy(b) && b->int13 == 0x60 + k) break;
        if (!b) continue;
        while (drv < last && (*(u16 *)(cds0 + drv * CDSLEN + 0x43) || start[drv] != 0xFFFFFFFFUL || !wanted(drv))) drv++;
        if (drv >= last) { logf("fat32: no drive letter left for USB slot %x\r\n", k, 0, 0); return; }
        if (!(sb = standin("FAT32USB"))) { logf("fat32: USB: BlockDev refused the stand-in\r\n", 0, 0, 0); return; }
        c = cds0 + drv * CDSLEN;
        ucds[drv] = c;
        mcpy(ucdssave[drv], c, CDSLEN);
        mset(c, 0, CDSLEN);
        c[0] = (u8)('A' + drv); c[1] = ':'; c[2] = '\\';
        *(u16 *)(c + 0x43) = 0xC000;
        if (!udpb) {
            udpb = vmm_global_v86(UDPB * 0x40 + 0x20, 0x208);      /* paragraph aligned, zeroed, shared */
            if (udpb) {
                u8 *h = (u8 *)udpb + UDPB * 0x40;                   /* device header: block, generic IOCTL, removable */
                *(u32 *)h = 0xFFFFFFFFUL;
                *(u16 *)(h + 4) = 0x0842;
                h[10] = 1;
                mcpy(h + 11, "USBDISK", 7);
            }
        }
        if (udpb && k < UDPB) {
            u8 *p = (u8 *)udpb + k * 0x40;
            u32 hd = udpb + UDPB * 0x40;
            p[0] = (u8)drv;                 /* drive */
            p[1] = (u8)k;                   /* unit */
            *(u16 *)(p + 2) = 512;          /* bytes per sector */
            p[0x17] = 0xF8;                 /* media */
            *(u32 *)(p + 0x13) = ((hd >> 4) << 16) | (hd & 15);    /* device header (DOS 4+ layout) */
            p[0x18] = 0xFF;                 /* access flag: not accessed yet */
            *(u32 *)(p + 0x19) = 0xFFFFFFFFUL;                     /* next DPB: none */
            *(u32 *)(c + 0x45) = ((((u32)p) >> 4) << 16) | (((u32)p) & 15);
        }
        *(u32 *)(c + 0x49) = 0xFFFFFFFFUL;
        *(u16 *)(c + 0x4D) = 0xFFFF;
        *(u16 *)(c + 0x4F) = 2;
        start[drv] = 1UL << 16;
        i13[drv] = sb->int13;
        flags[drv] |= 0x13;
        flb[drv] = b;
        st.d[drv].state = DS_MAPPED;
        st.d[drv].unit = b->int13;
        logf("fat32: USB slot %x is drive %x\r\n", k, drv, 0);
        drv++;
    }
}

static void usb_exit(void)
{
    int i;
    for (i = 0; i < 26; i++) if (ucds[i]) mcpy(ucds[i], ucdssave[i], CDSLEN);
}

/* the USB drive has a volume? (not mounted or looked at: asks its driver) */
static int usb_empty(int drv)
{
    flmedia_t fn;
    if (drv < 0 || drv >= 26 || !flb[drv] || !ISUSB(flb[drv])) return 0;
    fn = *(flmedia_t *)((u8 *)flb[drv] + 0x74);
    return !(fn(flb[drv]) & 0x80000000UL);
}

static int __cdecl fsd_mount(struct ioreq *ir)
{
    struct vol *v;
    struct bdd *b = (struct bdd *)ir->ir_aux2;
    int err;
    enter();
    if (ir->ir_flags != 0) {                                /* unmount / verify / ... */
        if (ir->ir_flags == 2 && ir->ir_rh && *(u32 *)ir->ir_rh != CDMAGIC) {
            struct vol **p;
            v = VOL(ir);
            if (v->marked && !v->wasdirty) fat_clean(v, 1);
            cache_drop(v);
            if (v->drive < 26) st.d[v->drive].state = DS_MAPPED;
            for (p = &vols; *p; p = &(*p)->next) if (*p == v) { *p = v->next; vmm_free(v); break; }
        }
        return leave(ir, 0);
    }
    logf("fat32: mount drive %x start %x bdd %x\r\n", ir->ir_user, ir->ir_pos, (u32)b);
    if (ir->ir_user < 26 && cdv[ir->ir_user]) return leave(ir, cd_mount(ir));   /* CD drive */
    if (ir->ir_user < 26 && flb[ir->ir_user]) {                                 /* floppy: read at first use */
        if (!(v = vmm_alloc(sizeof(*v)))) return leave(ir, E_NOMEM);
        v->bdd = flb[ir->ir_user];
        v->drive = ir->ir_user;
        v->fl = 1;
        v->fat12 = 1;
        v->gen = 0xFFFFFFFFUL;
        v->err = E_NOTREADY;
        v->freecnt = 0xFFFFFFFFUL;
        v->next = vols;
        vols = v;
        ir->ir_rh = (u32)v;
        ir->ir_aux1 = (u32)&vfunc;
        dstat_set(v, (u8)v->bdd->int13);
        logf("fat32: floppy drive %x mounted\r\n", v->drive, 0, 0);
        return leave(ir, 0);
    }
    if (!wanted(ir->ir_user) || !b) return leave(ir, E_INVFN);
    v = vol_parse(b, ir->ir_pos, ir->ir_user, &err);
    if (!v) return leave(ir, err);
    /* FSInfo's free count is only a hint (MS-DOS updates it lazily): count when the FAT is
       small enough to read quickly (8 MB: 2 million clusters) */
    if (v->fatsz <= 16384UL) {
        u32 old = v->freecnt;
        count_free(v);
        if (v->freecnt == 0xFFFFFFFFUL) v->freecnt = old;  /* the FAT did not read: FSInfo's hint */
        else if (v->fat32 && old != v->freecnt) v->fsinfo_dirty = 1;
    }
    /* a volume not left clean (by Windows 9x, NT, or by us before a crash) stays marked so */
    v->wasdirty = (u8)(fat_clean(v, -1) == 0);
    if (v->wasdirty) logf("fat32: drive %x was not shut down cleanly (FAT[1])\r\n", v->drive, 0, 0);
    fserr = 0;                                              /* mounted: errors show at use */
    v->next = vols;
    vols = v;
    ir->ir_rh = (u32)v;
    ir->ir_aux1 = (u32)&vfunc;
    logf("fat32: drive %x mounted, FAT%x, %x clusters\r\n", v->drive, v->fat32 ? 0x32 : 0x16, v->maxclus - 1);
    dstat_set(v, b->int13);
    return leave(ir, 0);
}

/* ---- PM/V86 API (FAT32.CPL): client AX 0 = version, 1 = status to ES:DI (CX bytes) ---- */
void __cdecl fsd_api(u32 *client, u32 lin, u32 linbx)
{
    u32 *eax = client + 7, *ecx = client + 6, *efl = client + 11, n;
    struct vol *v;
    struct file *f;
    *efl &= ~1UL;
    if ((*eax & 0xFFFF) == 0) { *eax = (*eax & 0xFFFF0000UL) | 0x0100; return; }
    /* VFAT.386's function 3 (the Control Panel's Virtual Memory dialog, CPWIN386.CPL patched
       to ask this driver): ES:BX = { u16 count, u16 0, u8 drives[CX - 4] }, AX = 0 */
    if ((*eax & 0xFFFF) == 3 && linbx != 0xFFFFFFFFUL) {
        u8 *b = (u8 *)linbx;
        u32 max = (*ecx & 0xFFFF) > 4 ? (*ecx & 0xFFFF) - 4 : 0, k = 0;
        for (v = vols; v; v = v->next) if (k < max) b[4 + k++] = v->drive;
        *(u16 *)b = (u16)k;
        *(u16 *)(b + 2) = 0;
        *eax &= 0xFFFF0000UL;
        return;
    }
    if ((*eax & 0xFFFF) != 1 || lin == 0xFFFFFFFFUL) { *efl |= 1; return; }
    for (v = vols; v; v = v->next) if (v->drive < 26) {
        st.d[v->drive].freec = v->freecnt == 0xFFFFFFFFUL ? 0 : v->freecnt;
        st.d[v->drive].opens = 0;
    }
    for (f = files; f; f = f->next) if (f->v->drive < 26) st.d[f->v->drive].opens += f->refs;
    n = *ecx & 0xFFFF;
    if (n > sizeof(st)) n = sizeof(st);
    mcpy((void *)lin, &st, n);
    *eax = (*eax & 0xFFFF0000UL) | n;
}

/* ---- Device_Init: find the FAT32 drives, tell IFSMGR where they are, register ---- */
static int wanted(int drive) { return drive >= 0 && drive < 26 && (alldrives || drives[drive]); }

extern const char *__cdecl vmm_profile_next(const char *prev, const char *key);

/* is IFSMGR.386 among the [386Enh] device= lines? (calling a VxD that is not loaded is
   a fatal error on Windows 3.1) */
static int device_loaded(const char *name)
{
    const char *s;
    for (s = vmm_profile_string(0, "device"); s; s = vmm_profile_next(s, "device")) {
        const char *p = s, *q = 0;
        int k;
        for (; *p; p++) if (*p == '\\' || *p == ':') q = p + 1;
        p = q ? q : s;
        for (k = 0; name[k] && upc(p[k]) == name[k]; k++) ;
        if (!name[k] && (p[k] == '.' || !p[k])) return 1;
    }
    return 0;
}
static int ifsmgr_loaded(void) { return device_loaded("IFSMGR"); }

static int ifs_tables(u8 **flags, u8 **i13, u32 **startp)
{
    u8 *site = ifs_gv_site, *base;
    u32 entry;
    if (!ifsmgr_loaded()) return -3;
    ifs_get_version();
    if (site[0] != 0xFF || site[1] != 0x15) return -1;      /* not dynamically linked as expected */
    entry = **(u32 **)(site + 2);
    base = (u8 *)(entry - 0x2A0);
    /* the WfW 3.11 IFSMGR.386 this was made for: its own references to the tables */
    if (base[0xEFA] != 0xF6 || base[0xEFB] != 0x81 || *(u32 *)(base + 0xEFC) != (u32)(base + 0x9E28) ||
        base[0xF03] != 0x8A || *(u32 *)(base + 0xF05) != (u32)(base + 0x9DF4) ||
        *(u32 *)(base + 0xF47) != (u32)(base + 0x9D8C)) return -2;
    st.ifsok = 1;
    *flags = base + 0x9E28;
    *i13 = base + 0x9DF4;
    *startp = (u32 *)(base + 0x9D8C);
    return 0;
}

/* ---- permanent swap file on a drive this driver serves ----
   WfW's PAGEFILE pages through BlockDev into a permanent swap file described by SPART.PAR
   (Windows directory): +0 version 300h, +4/+8 file offsets of the first/last sector of the
   region, +0Ch the file's path, +8Ch+4/+6 first/last cylinder, +8/+0Ah first/last head,
   +0Ch BIOS drive, +0Eh heads, +10h sectors per track (whole tracks, below cylinder 1024).
   It opens that file at Init_Complete; every Device_Init comes before, so when [386Enh]
   [FAT32] SwapDrive= names a drive of ours (SwapSizeK= its size; not WfW's PermSwapDOSDrive=,
   which makes Control Panel try to set up a swap file itself when Windows exits) and SPART.PAR does not describe a swap file there,
   the file is made here through MS-DOS (created, extended) and its longest contiguous run
   of clusters, read back from the disk, becomes the region. */
extern u32 __cdecl vmm_temp_v86(u32 size);
extern void __cdecl vmm_temp_v86_free(void);
extern const char *__cdecl vmm_config_dir(void);

static int dos21(u32 vm, u32 *client, struct v86regs *r)
{
    v86_int(vm, client, 0x21, r);
    return (r->flags & 1) ? (int)(r->eax & 0xFFFF) : 0;
}

static void dos_rebuild_dpbs(u32 vm, u32 *client, int drive);

static void swap_setup(u32 vm, u32 *client)
{
    static const char swname[] = "?:\\386SPART.PAR";
    const char *s = vmm_profile_string("FAT32", "SwapDrive"), *wd;
    struct v86regs r;
    struct vol *v;
    struct found f;
    u32 sizek = 0, la, seg, csize, c, idx, best = 0, b0 = 0, b1 = 0, bidx = 0, bs0 = 0, limit, heads, spt;
    u8 *p, L;
    int err, k;
    if (!s || upc(*s) < 'A' || upc(*s) > 'Z') return;
    L = (u8)(upc(*s) - 'A');
    if (!mapb[L]) return;
    st.swapdrive = L; st.swapstate = 3;
    s = vmm_profile_string("FAT32", "SwapSizeK");
    for (; s && *s >= '0' && *s <= '9'; s++) sizek = sizek * 10 + (*s - '0');
    if (sizek < 1024) return;
    la = vmm_temp_v86(0x400);
    if (!la) return;
    p = (u8 *)(*(u32 *)(vm + 4) + la);
    seg = la >> 4;
    wd = vmm_config_dir();
    /* SPART.PAR there already for this drive: PAGEFILE checks it itself */
    for (k = 0; wd[k] && k < 200; k++) p[0x200 + k] = wd[k];
    mcpy(p + 0x200 + k, "SPART.PAR", 10);
    mset(&r, 0, sizeof(r)); r.eax = 0x3D00; r.ds = seg; r.edx = (la & 15) + 0x200;
    if (!dos21(vm, client, &r)) {
        u32 h = r.eax & 0xFFFF;
        mset(&r, 0, sizeof(r)); r.eax = 0x3F00; r.ebx = h; r.ecx = 0x10C; r.ds = seg; r.edx = la & 15;
        k = dos21(vm, client, &r) ? 0 : (int)(r.eax & 0xFFFF);
        mset(&r, 0, sizeof(r)); r.eax = 0x3E00; r.ebx = h; dos21(vm, client, &r);
        if (k == 0x10C && *(u32 *)p == 0x300 && upc(p[12]) == 'A' + L) {
            st.swapdrive = L; st.swapstate = 1; st.swapkb = sizek;
            logf("fat32: permanent swap file kept (%s)\r\n", (u32)(p + 12), 0, 0);
            vmm_temp_v86_free();
            return;
        }
    }
    /* the old swap file goes (through MS-DOS), then MS-DOS's buffers out to the disk */
    mcpy(p + 0x300, swname, sizeof(swname));
    p[0x300] = (u8)('A' + L);
    mset(&r, 0, sizeof(r)); r.eax = 0x4301; r.ecx = 0; r.ds = seg; r.edx = (la & 15) + 0x300; dos21(vm, client, &r);
    mset(&r, 0, sizeof(r)); r.eax = 0x4100; r.ds = seg; r.edx = (la & 15) + 0x300; dos21(vm, client, &r);
    mset(&r, 0, sizeof(r)); r.eax = 0x0D00; dos21(vm, client, &r);
    mset(&r, 0, sizeof(r)); r.eax = 0x4A10; r.ebx = 1; v86_int(vm, client, 0x2F, &r);
    /* X:\386SPART.PAR made here, in one contiguous run of free clusters below cylinder 1024
       (MS-DOS would allocate it in pieces on a used disk): the first run of the size asked,
       else the longest one */
    v = vol_parse(mapb[L], maps[L], L, &err);
    if (!v) { vmm_temp_v86_free(); return; }
    heads = v->bdd->heads;
    spt = v->bdd->spt;
    limit = 1024UL * heads * spt;
    csize = 512UL << v->cshift;
    {
        u32 need = (sizek * 1024 + csize - 1) / csize, run = 0, rs = 0, bestlen = 0, bests = 0, n;
        for (c = 2; c <= v->maxclus; c++) {
            if (v->start + clus2sec(v, c) + (1UL << v->cshift) > limit) break;
            if (fat_get(v, c)) { run = 0; continue; }
            if (!run) rs = c;
            if (++run > bestlen) { bestlen = run; bests = rs; }
            if (run >= need) break;
        }
        n = bestlen < need ? bestlen : need;
        if (!heads || !spt || n * csize < 1024UL * 1024) {
            logf("fat32: no contiguous room for a swap file\r\n", 0, 0, 0);
        } else if (fcbname("386SPART.PAR", 12, f.name)) {
        } else {
            u32 s0, s1, t0, t1;
            fserr = 0;
            /* a free slot in the root (it was deleted); a root that did not read: no entry
               (f.exists below frees the run again) */
            if (dfind(v, rootdir(v), f.name, &f, 0) == E_GENERAL) f.exists = 1;
            for (idx = 0; idx < n; idx++) fat_set(v, bests + idx, idx == n - 1 ? EOC : bests + idx + 1);
            if (v->freecnt != 0xFFFFFFFFUL) v->freecnt -= n;
            v->nextfree = bests + n;
            v->fsinfo_dirty = 1;
            mset(&f.d, 0, sizeof(f.d));
            mcpy(f.d.name, f.name, 11);
            f.d.attr = A_HID | A_SYS;
            f.d.size = n * csize;
            setclus(&f.d, bests);
            stamp(&f.d);
            f.d.cdate = f.d.date; f.d.ctime = f.d.time;
            if (f.exists || dwrite(v, &f, &f.d)) {
                logf("fat32: cannot write the swap file's entry\r\n", 0, 0, 0);
                chain_free(v, bests);
            } else {
                s0 = v->start + clus2sec(v, bests);
                s1 = s0 + (n << v->cshift) - 1;
                t0 = (s0 + spt - 1) / spt;
                t1 = (s1 + 1) / spt;
                if (t1 > t0) { best = t1 - t0; b0 = t0; b1 = t1; bidx = 0; bs0 = s0; }
            }
            fsinfo_write(v);
            cache_flush();
        }
    }
    cache_drop(v);
    vmm_free(v);
    /* MS-DOS re-reads the drive: buffers dropped, DPB rebuilt, SMARTDRV's cache reset */
    mset(&r, 0, sizeof(r)); r.eax = 0x0D00; dos21(vm, client, &r);
    dos_rebuild_dpbs(vm, client, L);
    mset(&r, 0, sizeof(r)); r.eax = 0x4A10; r.ebx = 2; v86_int(vm, client, 0x2F, &r);
    if (!best) { logf("fat32: no contiguous run for the swap file\r\n", 0, 0, 0); vmm_temp_v86_free(); return; }
    mset(p, 0, 0x10C);
    *(u32 *)p = 0x300;
    *(u32 *)(p + 4) = bidx * csize + (b0 * spt - bs0) * 512;
    *(u32 *)(p + 8) = bidx * csize + (b1 * spt - 1 - bs0) * 512;
    mcpy(p + 12, p + 0x300, sizeof(swname));
    *(u16 *)(p + 0x8C + 4) = (u16)(b0 / heads);
    *(u16 *)(p + 0x8C + 6) = (u16)((b1 - 1) / heads);
    *(u16 *)(p + 0x8C + 8) = (u16)(b0 % heads);
    *(u16 *)(p + 0x8C + 0xA) = (u16)((b1 - 1) % heads);
    *(u16 *)(p + 0x8C + 0xC) = mapb[L]->int13;
    *(u16 *)(p + 0x8C + 0xE) = (u16)heads;
    *(u16 *)(p + 0x8C + 0x10) = (u16)spt;
    mset(&r, 0, sizeof(r)); r.eax = 0x3C00; r.ecx = 0; r.ds = seg; r.edx = (la & 15) + 0x200;
    if (!dos21(vm, client, &r)) {
        u32 h = r.eax & 0xFFFF;
        mset(&r, 0, sizeof(r)); r.eax = 0x4000; r.ebx = h; r.ecx = 0x10C; r.ds = seg; r.edx = la & 15;
        dos21(vm, client, &r);
        mset(&r, 0, sizeof(r)); r.eax = 0x3E00; r.ebx = h; dos21(vm, client, &r);
        st.swapdrive = L; st.swapstate = 2; st.swapkb = best * spt / 2;
        logf("fat32: permanent swap file made, %x tracks from sector %x\r\n", best, b0 * spt, 0);
    }
    vmm_temp_v86_free();
}

void __cdecl fsd_device_init(u32 vm, u32 *client)
{
    const char *s;
    struct v86regs r;
    u8 *flags, *i13;
    u32 *start, ddt, n = 0;
    int i, e;
    vols = 0; files = 0; cuse = 0; srchnext = 0; alldrives = 1; vshare = 0;
    /* static data is set here, not left to the loader: the Windows 3.1 VMM loader does not
       zero the pages of an object beyond the file's data (most of _BSS), so the next start
       of Windows in the same MS-DOS session finds what the previous one left there */
    mset(cdv, 0, sizeof(cdv)); mset(cdsp, 0, sizeof(cdsp)); mset(cdc, 0, sizeof(cdc)); mset(cds, 0, sizeof(cds)); cduse = 0; cdsnext = 0; cdcmem = 0;
    cache_init(); mset(srch, 0, sizeof(srch)); bb = 0; cbv = 0; mset(drives, 0, sizeof(drives));
    mset(mapb, 0, sizeof(mapb)); mset(maps, 0, sizeof(maps));
    mset(ucds, 0, sizeof(ucds)); mset(flb, 0, sizeof(flb)); mset(flunit, 0, sizeof(flunit)); mset(sbdd, 0, sizeof(sbdd)); nstand = 0; ioerr = 0; flbad = 0; fserr = 0; freed = 0;
    mset(&st, 0, sizeof(st)); st.ver = 1; st.size = sizeof(st); st.swapdrive = 0xFF;
    s = vmm_profile_string("FAT32", "Debug");
    dbg = s && (*s == '1' || *s == 'y' || *s == 'Y' || *s == 'o' || *s == 'O');
    s = vmm_profile_string("FAT32", "Drives");
    if (s && *s) {
        alldrives = 0;
        for (; *s; s++) if (upc(*s) >= 'A' && upc(*s) <= 'Z') drives[upc(*s) - 'A'] = 1;
    }
    st.debug = (u8)dbg;
    logf("fat32: init\r\n", 0, 0, 0);
    iosem = vmm_sem_create();
    fsdsem = vmm_sem_create();
    cmem = vmm_alloc(NCACHE * 512);
    bounce = vmm_alloc(BOUNCE);
    zbuf = vmm_alloc(ZBUF);
    if (!iosem || !fsdsem || !cmem || !bounce || !zbuf) { logf("fat32: no memory\r\n", 0, 0, 0); return; }
    vmm_sem_signal(fsdsem);
    for (i = 0; i < NCACHE; i++) cache[i].data = cmem + i * 512;
    vshare = device_loaded("VSHARE");
    logf("fat32: VSHARE %s\r\n", (u32)(vshare ? "loaded: sharing and locks" : "not loaded"), 0, 0);
    if ((e = ifs_tables(&flags, &i13, &start)) != 0) {
        logf("fat32: IFSMGR not recognised (%x), FAT32 drives stay with MS-DOS\r\n", (u32)e, 0, 0);
        return;
    }
    /* MS-DOS's own buffers and SMARTDRV's write cache out to disk before we take over */
    mset(&r, 0, sizeof(r)); r.eax = 0x0D00; v86_int(vm, client, 0x21, &r);
    mset(&r, 0, sizeof(r)); r.eax = 0x4A10; r.ebx = 1; v86_int(vm, client, 0x2F, &r);
    /* IO.SYS drive data tables: +4 BIOS unit, +5 drive, +6 BPB (hidden sectors at +17h) */
    mset(&r, 0, sizeof(r)); r.eax = 0x0803; v86_int(vm, client, 0x2F, &r);
    if (!r.ds) { logf("fat32: no drive data tables\r\n", 0, 0, 0); return; }
    ddt = r.ds * 16 + (r.edi & 0xFFFF);
    for (; n < 32 && (ddt & 0xFFFF) != 0xFFFF; n++) {
        u8 *t = (u8 *)(*(u32 *)(vm + 4) + ddt);             /* the VM's high linear copy */
        u8 unit = t[4], drv = t[5];
        u32 hidden = *(u32 *)(t + 0x17), nextp = *(u32 *)t;
        struct bdd *b;
        ddt = (nextp >> 16) * 16 + (nextp & 0xFFFF);
        if ((nextp & 0xFFFF) == 0xFFFF) ddt = 0xFFFF;
        if (drv >= 26) continue;
        if (unit < 0x80) { fl_map(drv, unit, flags, i13, start); continue; }
        if (!wanted(drv)) { st.d[drv].state = DS_NOTWANTED; continue; }
        /* the drive's boot sector decides (DDT BPB layouts differ between MS-DOS versions) */
        for (b = bd_device_list(); b; b = (struct bdd *)b->next) if ((b->flags & 1) && b->int13 == unit) break;
        if (!b) { st.d[drv].state = DS_NOBD; logf("fat32: drive %x: BIOS drive %x is not a 32-bit disk access drive\r\n", drv, unit, 0); continue; }
        if (disk_io(b, hidden, 1, bounce, 0)) continue;
        if (bounce[510] != 0x55 || bounce[511] != 0xAA || *(u32 *)(bounce + 0x18 + 4) != hidden) {
            st.d[drv].state = DS_NOBOOT;
            logf("fat32: drive %x: no boot sector at %x\r\n", drv, hidden, 0);
            continue;
        }
        if (start[drv] != 0xFFFFFFFFUL) st.d[drv].state = DS_IFSMGR;   /* VFAT's (CHS FAT16) */   /* FAT16: only when listed */
        if (start[drv] != 0xFFFFFFFFUL) { logf("fat32: drive %x already mapped by IFSMGR\r\n", drv, 0, 0); continue; }
        {
            u32 spt = b->spt, heads = b->heads, sec, head, cyl, t2;
            if (!spt || !heads) continue;
            sec = hidden % spt + 1;
            t2 = hidden / spt;
            head = t2 % heads;
            cyl = t2 / heads;
            if (cyl > 1023) { st.d[drv].state = DS_CYL; logf("fat32: drive %x starts beyond cylinder 1023\r\n", drv, 0, 0); continue; }
            start[drv] = (cyl & 0xFF) << 24 | ((sec | (cyl >> 2 & 0xC0)) << 16) | head << 8;
            i13[drv] = unit;
            flags[drv] |= 0x13;
            mapb[drv] = b;
            st.d[drv].state = DS_MAPPED;
            maps[drv] = hidden;
            logf("fat32: drive %x: BIOS drive %x, sector %x\r\n", drv, unit, hidden);
        }
    }
    swap_setup(vm, client);
    lfn_init(vm, client);
    cdfs_init(vm, client, flags, i13, start);
    usb_map(vm, client, flags, i13, start);
    if (vmm_hook_v86_21() || vmm_hook_v86_abs(0x25) || vmm_hook_v86_abs(0x26))
        logf("fat32: V86 interrupt hook refused\r\n", 0, 0, 0);
    i = ifs_register_mount(fsd_mount);
    logf("fat32: FSD slot %x\r\n", (u32)i, 0, 0);
    /* [FAT32] Pause=N (debugging): spin here so a debugger can see the other VxDs' init code */
    s = vmm_profile_string("FAT32", "Pause");
    if (s && *s == '1') {
        static volatile u32 hold;
        hold = 1;
        logf("fat32: pause, clear %x to go on\r\n", (u32)&hold, 0, 0);
        while (hold) ;
        logf("fat32: pause end\r\n", 0, 0, 0);
    }
}

/* MS-DOS keeps a drive parameter block per drive (DOS 7.1 FAT32: with the free count) and
   rebuilds it from the boot sector, dropping that drive's buffers, when its "accessed" byte
   (+18h) is FFh. Walk the chain from the list of lists (INT 21h 52h: ES:BX, first DPB at +0,
   next at +19h) and mark the drives this driver served. */
static void dos_rebuild_dpbs(u32 vm, u32 *client, int drive)
{
    struct v86regs r;
    u32 hi = *(u32 *)(vm + 4), p, n;
    struct vol *v;
    mset(&r, 0, sizeof(r)); r.eax = 0x5200; v86_int(vm, client, 0x21, &r);
    p = *(u32 *)(hi + r.es * 16 + (r.ebx & 0xFFFF));
    for (n = 0; n < 32 && (p & 0xFFFF) != 0xFFFF; n++) {
        u8 *dpb = (u8 *)(hi + (p >> 16) * 16 + (p & 0xFFFF));
        for (v = vols; v; v = v->next) if (drive < 0 && v->drive == dpb[0]) dpb[0x18] = 0xFF;
        if (drive >= 0 && dpb[0] == drive) { dpb[0x18] = 0xFF; logf("fat32: DPB of drive %x marked\r\n", dpb[0], 0, 0); }
        p = *(u32 *)(dpb + 0x19);
    }
}

/* ---- generic IOCTL (INT 21h 440Dh, categories 08h and 48h) for the drives served here ----
   IFSMGR 3.11 fails them for an FSD's drive without asking the FSD, so FORMAT, DISKCOPY
   and the media ID (DIR's serial number) would not work. They go to the drive's MS-DOS
   block device driver (IO.SYS), as MS-DOS itself passes them: request header (command 13h)
   on the V86 stack, the driver's strategy and interrupt routines called in V86 mode; its
   INT 13h calls reach the disk as usual (floppies: FLOPPY.386, whose change count then
   tells FAT32.386 to read the volume again). Volume locks (4Ah/4Bh, 6Ah/6Bh) succeed as
   in MS-DOS without Windows. INT 21h 6900h/6901h (get/set media ID) go the same way. */
extern void __cdecl v86_devcall(u32 vm, u32 *client, u32 seg, u32 strat, u32 intr, u32 es, u32 bx);

static int ours(int drv)
{
    struct vol *v;
    if (drv < 0 || drv >= 26) return 0;
    if (flb[drv]) return 1;
    for (v = vols; v; v = v->next) if (v->drive == drv) return 1;
    return 0;
}

/* ---- absolute disk read/write (INT 25h/26h; INT 21h 7305h) for the drives served here ----
   IFSMGR 3.11 fails them for an FSD's drives too (FORMAT writes the boot sector so).
   Sectors are relative to the volume; they go through BlockDev like the file system's
   own, through the bounce buffer. After a write the volume's cache is dropped, and a
   floppy (or a volume whose system area was written) is read again at the next request. */
static int absio(int drv, u32 sec, u32 n, u32 lin, int wr)
{
    struct bdd *b = 0;
    struct vol *v;
    u32 start = 0, k, lim = 0;
    int r = 0;
    for (v = vols; v; v = v->next) if (v->drive == drv) break;
    if (drv < 26 && flb[drv]) { b = flb[drv]; lim = b->maxsec_lo; }
    else if (v) { b = v->bdd; start = v->start; lim = v->totsec; }
    if (!b) return -1;
    /* sectors past the volume (a bad sector number) never reach the disk: on a hard disk
       they would be the next partition's. A floppy: the drive's size (FORMAT may change it). */
    if (lim && (n > lim || sec > lim - n)) return 0x0408;  /* sector not found */
    vmm_sem_wait(fsdsem);
    ioerr = 0; flbad = 0; fserr = 0;
    if (cache_flush()) r = -1;
    for (k = 0; !r && k < n; ) {
        u32 c = n - k > BOUNCE / 512 ? BOUNCE / 512 : n - k;
        if (wr) mcpy(bounce, (u8 *)lin + k * 512, c * 512);
        if (disk_io(b, start + sec + k, c, bounce, wr)) { r = -1; break; }
        if (!wr) mcpy((u8 *)lin + k * 512, bounce, c * 512);
        k += c;
    }
    if (wr && v) {
        cache_discard(v);
        v->freecnt = 0xFFFFFFFFUL;
        if (v->fl || sec < v->datastart) v->gen = 0xFFFFFFFFUL;
    }
    if (r) r = ioerr == E_WRPROT ? 0x0300 : ioerr == E_NOTREADY ? 0x8002 : 0x040C;
    ioerr = 0; flbad = 0; fserr = 0;
    vmm_sem_signal(fsdsem);
    return r;
}

u32 __cdecl fsd_int2526(u32 intno, u32 vm, u32 *client)
{
    u32 hi = *(u32 *)(vm + 4), ds = *(u16 *)((u8 *)client + 0x3C), bx = client[4] & 0xFFFF;
    u32 sec, n, buf, sp, ss;
    int drv = (int)(client[7] & 0xFF), r;
    if (!ours(drv)) return 1;
    if ((client[6] & 0xFFFF) == 0xFFFF) {           /* DS:BX: sector (dword), count, buffer */
        u8 *pk = (u8 *)(hi + ds * 16 + bx);
        u32 fp = *(u32 *)(pk + 6);
        sec = *(u32 *)pk;
        n = *(u16 *)(pk + 4);
        buf = hi + (fp >> 16) * 16 + (fp & 0xFFFF);
    } else {
        sec = client[5] & 0xFFFF;
        n = client[6] & 0xFFFF;
        buf = hi + ds * 16 + bx;
    }
    r = absio(drv, sec, n, buf, intno == 0x26);
    if (r < 0) return 1;
    if (r) { client[7] = (client[7] & 0xFFFF0000UL) | (u32)r; client[11] |= 1; }
    else client[11] &= ~1UL;
    /* INT 25h/26h return with the flags still on the stack */
    ss = *(u16 *)((u8 *)client + 0x34);
    sp = (client[12] - 2) & 0xFFFF;
    *(u16 *)(hi + ss * 16 + sp) = (u16)client[11];
    client[12] = (client[12] & 0xFFFF0000UL) | sp;
    return 0;
}

/* the volume label entry of the root directory: create (or rename) / delete */
static int label_op(int drv, const u8 *name, int create)
{
    struct vol *v;
    struct diter it;
    struct dent *d, nd;
    struct found f;
    u32 i;
    int r = 0, done = 0;
    for (v = vols; v && v->drive != drv; v = v->next) ;
    if (!v) return -1;
    vmm_sem_wait(fsdsem);
    st.requests++; ioerr = 0; flbad = 0; fserr = 0;
    if (v->fl && vready(v)) r = -1;
    else {
        vmark(v);
        dinit(&it, v, rootdir(v));
        for (i = 0; (d = dget(&it, i, 0)) != 0 && d->name[0]; i++) {
            if (d->name[0] == 0xE5 || d->attr == A_LFN || !(d->attr & A_VOL)) continue;
            if (create) { mcpy(d->name, name, 11); stamp(d); done = 1; }
            else d->name[0] = 0xE5;
            dmark(&it);
            if (create) break;
        }
        if (create && !done) {
            mset(&nd, 0, sizeof(nd));
            mcpy(nd.name, name, 11);
            nd.attr = A_VOL;
            stamp(&nd);
            if (dfind(v, rootdir(v), nd.name, &f, A_VOL) == 0 || dwrite(v, &f, &nd)) r = -1;
        }
    }
    if (cache_flush() || fserr) r = -1;
    ioerr = 0; flbad = 0; fserr = 0;
    vmm_sem_signal(fsdsem);
    return r;
}

/* ---- generic IOCTL for a USB slot's letter. MS-DOS has no driver (no DPB) behind it, so
   440Dh failed there and FORMAT could not start ("Invalid drive specification" / "Drive
   not ready"). Answered here as IO.SYS answers for a disk partition: device parameters
   from the stick's boot sector and its real size (USB.386: +78h unit, +7Ch the
   partition's first sector), format and verify track (nothing to do on flash), read and
   write track (partition-relative CHS, 255 heads, 63 sectors), media ID and the access
   flag. FORMAT then writes the new file system with INT 26h / 7305h (absio). */
static u8 iobuf[512];

static u32 usb_ioctl(int drv, u8 cat, u8 minor, u8 *pb, u32 hi)
{
    struct bdd *b = flb[drv];
    u32 tot = b->maxsec_lo, hid = *(u32 *)((u8 *)b + 0x7C), lba, n;
    int ok = 0, r, f32;
    u8 *bs = iobuf;
    if (usb_empty(drv)) return 0x15;                          /* not ready */
    if (minor == 0x40 || minor == 0x42 || minor == 0x62 || minor == 0x47) return 0;
    if (minor == 0x67) { pb[1] = 1; return 0; }               /* access allowed */
    if (minor == 0x41 || minor == 0x61) {                     /* write / read track */
        u32 fp = *(u32 *)(pb + 9);
        lba = ((u32)*(u16 *)(pb + 3) * 255 + *(u16 *)(pb + 1)) * 63 + *(u16 *)(pb + 5);
        n = *(u16 *)(pb + 7);
        r = absio(drv, lba, n, hi + (fp >> 16) * 16 + (fp & 0xFFFF), minor == 0x41);
        return r < 0 ? 0x1F : r ? (u32)(r & 0xFF) : 0;
    }
    if (minor != 0x60 && minor != 0x66 && minor != 0x46) return 1;   /* invalid function */
    r = absio(drv, 0, 1, (u32)bs, 0);
    if (r) return r < 0 ? 0x1F : (u32)(r & 0xFF);
    ok = bs[510] == 0x55 && bs[511] == 0xAA && *(u16 *)(bs + 11) == 512 && bs[13] && !(bs[13] & (bs[13] - 1));
    f32 = ok && *(u16 *)(bs + 22) == 0;                       /* FAT32: no 16-bit FAT size */
    if (minor == 0x60) {
        mset(pb + 1, 0, cat == 0x48 ? 6 + 53 : 6 + 31);
        pb[1] = 5;                                            /* hard disk */
        *(u16 *)(pb + 2) = 0;                                 /* removable (as 4408h says) */
        *(u16 *)(pb + 4) = (u16)(tot / (255UL * 63) ? (tot / (255UL * 63) > 0xFFFF ? 0xFFFF : tot / (255UL * 63)) : 1);
        if (ok) mcpy(pb + 7, bs + 11, cat == 0x48 && f32 ? 53 : 25);
        else {
            /* no file system: a default BPB for the volume's size, as IO.SYS makes one for
               an unformatted partition. Cluster sizes and the FAT size from Microsoft's FAT
               specification (fatgen103): FAT16 up to 512 MB, FAT32 above. */
            u32 spc, rsv, root, fsz, t1, t2;
            int big = tot > 1048576UL;
            if (big) spc = tot <= 532480UL ? 1 : tot <= 16777216UL ? 8 : tot <= 33554432UL ? 16 : tot <= 67108864UL ? 32 : 64;
            else spc = tot <= 262144UL ? 2 : tot <= 524288UL ? 4 : 8;
            rsv = big ? 32 : 1;
            root = big ? 0 : 512;
            t1 = tot - rsv - root * 32 / 512;
            t2 = 256 * spc + 2;
            if (big) t2 /= 2;
            fsz = (t1 + t2 - 1) / t2;
            *(u16 *)(pb + 7) = 512; pb[9] = (u8)spc; *(u16 *)(pb + 10) = (u16)rsv; pb[12] = 2;
            *(u16 *)(pb + 13) = (u16)root; pb[17] = 0xF8;
            if (big) {
                if (cat == 0x48) {
                    *(u32 *)(pb + 7 + 25) = fsz;              /* sectors per FAT (32-bit) */
                    *(u32 *)(pb + 7 + 33) = 2;                /* root directory cluster */
                    *(u16 *)(pb + 7 + 37) = 1;                /* FSInfo sector */
                    *(u16 *)(pb + 7 + 39) = 6;                /* backup boot sector */
                }
            } else *(u16 *)(pb + 7 + 11) = (u16)fsz;          /* sectors per FAT */
        }
        *(u16 *)(pb + 7 + 13) = 63;                           /* sectors per track */
        *(u16 *)(pb + 7 + 15) = 255;                          /* heads */
        *(u32 *)(pb + 7 + 17) = hid;                          /* hidden sectors */
        if (tot > 0xFFFF) { *(u16 *)(pb + 7 + 8) = 0; *(u32 *)(pb + 7 + 21) = tot; }
        else { *(u16 *)(pb + 7 + 8) = (u16)tot; *(u32 *)(pb + 7 + 21) = 0; }
        return 0;
    }
    if (!ok) return 0x1F;
    {   /* media ID: info level, serial, label, file system type */
        u8 *x = bs + (f32 ? 64 : 36);                         /* drive number ... */
        if (x[2] != 0x29) return 0x1F;                        /* no extended boot signature */
        if (minor == 0x66) {
            *(u16 *)pb = 0;
            mcpy(pb + 2, x + 3, 4);
            mcpy(pb + 6, x + 7, 11);
            mcpy(pb + 17, x + 18, 8);
            return 0;
        }
        mcpy(x + 3, pb + 2, 4);
        mcpy(x + 7, pb + 6, 11);
        mcpy(x + 18, pb + 17, 8);
        r = absio(drv, 0, 1, (u32)bs, 1);
        return r < 0 ? 0x1F : (u32)(r & 0xFF);
    }
}

/* MS-DOS's drive parameter block of drive drv (0 = A:), through the list of lists */
static u8 *dpb_of(u32 vm, u32 *client, int drv)
{
    struct v86regs r;
    u32 hi = *(u32 *)(vm + 4), p, n;
    mset(&r, 0, sizeof(r)); r.eax = 0x5200; v86_int(vm, client, 0x21, &r);
    p = *(u32 *)(hi + r.es * 16 + (r.ebx & 0xFFFF));
    for (n = 0; n < 32 && (p & 0xFFFF) != 0xFFFF; n++) {
        u8 *d = (u8 *)(hi + (p >> 16) * 16 + (p & 0xFFFF));
        if (d[0] == drv) return d;
        p = *(u32 *)(d + 0x19);
    }
    return 0;
}

u32 __cdecl fsd_int21(u32 vm, u32 *client)
{
    u32 ax = client[7] & 0xFFFF, cx = client[6] & 0xFFFF, hi = *(u32 *)(vm + 4), p, n;
    int drv = (int)(client[4] & 0xFF) - 1;
    u8 minor = (u8)cx, cat = (u8)(cx >> 8), *rh, *dpb = 0;
    struct v86regs r;
    u32 sp, ss;
    if ((ax >> 8) == 0x60) {
        /* TRUENAME of a USB letter's root ("E:", "E:\\"): "E:\\"; of a device on it ("E:CON"): "E:/CON". MS-DOS asks the redirector
           for it (the letter is a network one to the kernel), and FORMAT, which compares
           the drive of TRUENAME("E:\\") with its own, said "Cannot format an ASSIGNed or
           SUBSTed drive". Other paths go on as before. */
        u32 ds = *(u16 *)((u8 *)client + 0x3C), es = *(u16 *)((u8 *)client + 0x38);
        const u8 *p = (const u8 *)(hi + ds * 16 + (client[1] & 0xFFFF));
        u8 *o = (u8 *)(hi + es * 16 + (client[0] & 0xFFFF));
        int d = (p[0] | 0x20) - 'a';
        if (d >= 0 && d < 26 && p[1] == ':' && flb[d] && ISUSB(flb[d])) {
            static const char devs[] = "CON\0NUL\0PRN\0AUX\0";
            const char *q;
            if (!p[2] || ((p[2] == '\\' || p[2] == '/') && !p[3])) {
                o[0] = (u8)('A' + d); o[1] = ':'; o[2] = '\\'; o[3] = 0;
                client[11] &= ~1UL;
                return 0;
            }
            /* a device on the letter ("E:CON", FORMAT's check): "E:/CON", as MS-DOS gives it */
            for (q = devs; *q; q += 4)
                if (upc(p[2]) == (u8)q[0] && upc(p[3]) == (u8)q[1] && upc(p[4]) == (u8)q[2] &&
                    (!p[5] || p[5] == ':' || p[5] == '.')) {
                    o[0] = (u8)('A' + d); o[1] = ':'; o[2] = '/';
                    o[3] = (u8)q[0]; o[4] = (u8)q[1]; o[5] = (u8)q[2]; o[6] = 0;
                    client[11] &= ~1UL;
                    return 0;
                }
        }
    }
    if (ax == 0x7303) {
        /* extended free space (DS:DX "X:\", ES:DI the structure, CX its size): IFSMGR
           3.11 does not route it to an FSD, and MS-DOS answers it from its own idea of
           the drive, nothing (FORMAT then printed "0 bytes total disk space"; DIR falls
           back to 36h, which comes here). Answered from the volume. */
        u32 ds = *(u16 *)((u8 *)client + 0x3C), es = *(u16 *)((u8 *)client + 0x38);
        const u8 *p = (const u8 *)(hi + ds * 16 + (client[5] & 0xFFFF));
        u8 *o = (u8 *)(hi + es * 16 + (client[0] & 0xFFFF));
        struct vol *v;
        u32 spc, tot, fre;
        int d = (p[0] | 0x20) - 'a', e = 0;
        if (p[1] != ':' || d < 0 || d >= 26) return 1;
        for (v = vols; v && v->drive != d; v = v->next) ;
        if (!v) return 1;
        if (cx < 44) e = 0x18;                                  /* bad length */
        else {
            enter();
            if (v->fl && vready(v)) e = 1;
            else if (v->freecnt == 0xFFFFFFFFUL || v->freecnt > v->maxclus) count_free(v);
            if (!e && v->freecnt == 0xFFFFFFFFUL) e = 1;
            spc = 1UL << v->cshift; tot = v->maxclus - 1; fre = v->freecnt;
            if (leave_core(e ? E_GENERAL : 0)) e = e ? e : 1;
            if (e) e = v->fl && !v->ok ? 0x15 : 0x1F;           /* not ready / general failure */
            else {
                mset(o, 0, 44);
                *(u16 *)o = 44;
                *(u32 *)(o + 4) = spc;              /* sectors per cluster */
                *(u32 *)(o + 8) = 512;              /* bytes per sector */
                *(u32 *)(o + 12) = fre;             /* available clusters */
                *(u32 *)(o + 16) = tot;             /* total clusters */
                *(u32 *)(o + 20) = fre * spc;       /* available sectors */
                *(u32 *)(o + 24) = tot * spc;       /* total sectors */
                *(u32 *)(o + 28) = fre;             /* available allocation units */
                *(u32 *)(o + 32) = tot;             /* total allocation units */
            }
        }
        if (e) { client[7] = (client[7] & 0xFFFF0000UL) | (u32)e; client[11] |= 1; }
        else client[11] &= ~1UL;
        return 0;
    }
    if ((ax >> 8) == 0x71 && ax != 0x7100) {                      /* long file names (lfn.c) */
        u32 dx = client[5] & 0xFFFF, rr = lfn_int21(vm, client);
        if (rr) logf("fat32: 71%x passed on (dx %x)\r\n", ax & 0xFF, dx, 0);
        return rr;
    }
    if (ax == 0x7305 && (cx == 0xFFFF)) {            /* extended absolute read/write: DL drive (1 = A:), SI 1 = write */
        u32 ds = *(u16 *)((u8 *)client + 0x3C);
        u8 *pk = (u8 *)(hi + ds * 16 + (client[4] & 0xFFFF));
        u32 fp = *(u32 *)(pk + 6);
        int d = (int)(client[5] & 0xFF) - 1, rr;
        if (d < 0 || !ours(d)) return 1;
        rr = absio(d, *(u32 *)pk, *(u16 *)(pk + 4), hi + (fp >> 16) * 16 + (fp & 0xFFFF), (int)(client[1] & 1));
        if (rr < 0) return 1;
        if (rr) { client[7] = (client[7] & 0xFFFF0000UL) | (u32)(rr & 0xFF); client[11] |= 1; }
        else client[11] &= ~1UL;
        return 0;
    }
    if ((ax >> 8) == 0x16 || (ax >> 8) == 0x13) {        /* extended FCB with the volume attribute */
        u32 ds = *(u16 *)((u8 *)client + 0x3C);
        u8 *fcb = (u8 *)(hi + ds * 16 + (client[5] & 0xFFFF));
        int d;
        if (fcb[0] != 0xFF || !(fcb[6] & A_VOL)) return 1;
        d = fcb[7] - 1;
        if (d < 0) { mset(&r, 0, sizeof(r)); r.eax = 0x1900; v86_int(vm, client, 0x21, &r); d = (int)(r.eax & 0xFF); }
        if (!ours(d)) return 1;
        client[7] = (client[7] & 0xFFFFFF00UL) | (label_op(d, fcb + 8, (ax >> 8) == 0x16) ? 0xFF : 0);
        return 0;
    }
    /* 4408h removable?, 4409h remote?, 440Eh/440Fh logical drive map: IFSMGR answers them
       wrongly for an FSD's drive (DISKCOPY: "does not exist or is non-removable") */
    if ((ax == 0x4408 || ax == 0x4409 || ax == 0x440E || ax == 0x440F) && (client[4] & 0xFF) == 0) {
        mset(&r, 0, sizeof(r)); r.eax = 0x1900; v86_int(vm, client, 0x21, &r);
        drv = (int)(r.eax & 0xFF);
    }
    if ((ax == 0x4408 || ax == 0x4409 || ax == 0x440E || ax == 0x440F) && drv >= 0 && ours(drv)) {
        u16 attr = 0;
        if (usb_empty(drv)) {                        /* no stick: no such drive (File Manager's drive list) */
            client[7] = (client[7] & 0xFFFF0000UL) | 0x0F; client[11] |= 1;
            return 0;
        }
        if (ax == 0x4409) {
            u8 *d = dpb_of(vm, client, drv);
            if (d) {
                u32 dev = *(u32 *)(d + 0x13);
                attr = *(u16 *)(hi + (dev >> 16) * 16 + (dev & 0xFFFF) + 4);
            }
            client[5] = (client[5] & 0xFFFF0000UL) | (attr & ~0x9000u);          /* local, not SUBST */
        } else if (ax == 0x4408) client[7] = (client[7] & 0xFFFF0000UL) | (drv < 26 && flb[drv] ? 0 : 1);
        else client[7] &= 0xFFFFFF00UL;                                      /* one letter per device */
        client[11] &= ~1UL;
        return 0;
    }
    if (ax == 0x4411 && drv >= 0 && ours(drv) && (cat == 0x08 || cat == 0x48)) {
        /* "is 440Dh with this CX supported?": as the driver would say (MS-DOS asks it too) */
        static const u8 sup[] = { 0x40, 0x41, 0x42, 0x46, 0x47, 0x4A, 0x4B, 0x60, 0x61, 0x62, 0x66, 0x67, 0x68, 0x6A, 0x6B };
        int k;
        for (k = 0; k < (int)sizeof(sup) && sup[k] != minor; k++) ;
        if (k < (int)sizeof(sup)) { client[7] &= 0xFFFF0000UL; client[11] &= ~1UL; }
        else { client[7] = (client[7] & 0xFFFF0000UL) | 1; client[11] |= 1; }
        return 0;
    }
    if ((ax == 0x6900 || ax == 0x6901) && drv >= 0 && ours(drv)) {     /* get/set media ID */
        cat = 0x08;
        minor = (u8)(ax == 0x6900 ? 0x66 : 0x46);
        cx = 0x0800 | minor;
    } else if (ax != 0x440D || (cat != 0x08 && cat != 0x48) || drv < 0 || !ours(drv)) return 1;
    if (minor == 0x4A || minor == 0x4B || minor == 0x6A || minor == 0x6B) {
        client[11] &= ~1UL;
        return 0;
    }
    if (drv < 26 && flb[drv] && ISUSB(flb[drv])) {
        u32 e = usb_ioctl(drv, cat, minor, (u8 *)(hi + *(u16 *)((u8 *)client + 0x3C) * 16 + (client[5] & 0xFFFF)), hi);
        if (e) {
            client[7] = (client[7] & 0xFFFF0000UL) | e;
            client[11] |= 1;
            logf("fat32: drive %x: IOCTL 440D %x: error %x\r\n", drv, cx, e);
        } else client[11] &= ~1UL;
        return 0;
    }
    /* the drive's DPB: device header at +13h, unit at +1 */
    mset(&r, 0, sizeof(r)); r.eax = 0x5200; v86_int(vm, client, 0x21, &r);
    p = *(u32 *)(hi + r.es * 16 + (r.ebx & 0xFFFF));
    for (n = 0; n < 32 && (p & 0xFFFF) != 0xFFFF; n++) {
        u8 *d = (u8 *)(hi + (p >> 16) * 16 + (p & 0xFFFF));
        if (d[0] == drv) { dpb = d; break; }
        p = *(u32 *)(d + 0x19);
    }
    if (!dpb) return 1;
    {
        u32 dev = *(u32 *)(dpb + 0x13);
        u8 *dh = (u8 *)(hi + (dev >> 16) * 16 + (dev & 0xFFFF));
        if (!(*(u16 *)(dh + 4) & 0x40)) return 1;              /* no generic IOCTL: MS-DOS's answer */
        ss = *(u16 *)((u8 *)client + 0x34);
        sp = client[12] & 0xFFFF;
        client[12] = (client[12] & 0xFFFF0000UL) | ((sp - 64) & 0xFFFE);
        rh = (u8 *)(hi + ss * 16 + ((sp - 64) & 0xFFFE));
        mset(rh, 0, 24);
        rh[0] = 23;
        rh[1] = dpb[1];
        rh[2] = 0x13;
        rh[0x0D] = cat;
        rh[0x0E] = minor;
        *(u16 *)(rh + 0x0F) = (u16)client[1];                  /* SI */
        *(u16 *)(rh + 0x11) = (u16)client[0];                  /* DI */
        *(u16 *)(rh + 0x13) = (u16)client[5];                  /* DS:DX: the parameter block */
        *(u16 *)(rh + 0x15) = *(u16 *)((u8 *)client + 0x3C);
        v86_devcall(vm, client, dev >> 16, *(u16 *)(dh + 6), *(u16 *)(dh + 8), ss, (sp - 64) & 0xFFFE);
        client[12] = (client[12] & 0xFFFF0000UL) | sp;
        if (minor == 0x46 || minor == 0x40 || minor == 0x41 || minor == 0x42) {   /* the disk changed under us */
            struct vol *v;
            for (v = vols; v; v = v->next) if (v->drive == drv) { cache_discard(v); v->gen = 0xFFFFFFFFUL; v->freecnt = 0xFFFFFFFFUL; }
        }
        if (*(u16 *)(rh + 3) & 0x8000) {
            client[7] = (client[7] & 0xFFFF0000UL) | ((rh[3] & 0x0F) + 0x13);
            client[11] |= 1;
            logf("fat32: drive %x: IOCTL 440D %x: driver error %x\r\n", drv, cx, rh[3]);
        } else client[11] &= ~1UL;
    }
    return 0;
}

void __cdecl fsd_system_exit(u32 vm, u32 *client)
{
    struct v86regs r;
    struct file *f;
    struct vol *v;
    for (f = files; f; f = f->next) file_sync(f);
    for (v = vols; v; v = v->next) fsinfo_write(v);
    /* everything on the disk: the volumes we changed are clean again (FAT[1]), last;
       a volume whose changes did not all write stays marked */
    if (!cache_flush()) {
        for (v = vols; v; v = v->next) if (v->marked && !v->wasdirty && !v->fl) { fat_clean(v, 1); v->marked = 0; }
        cache_flush();
    }
    /* MS-DOS's buffers and SMARTDRV's cache may hold sectors we changed */
    mset(&r, 0, sizeof(r)); r.eax = 0x4A10; r.ebx = 2; v86_int(vm, client, 0x2F, &r);
    mset(&r, 0, sizeof(r)); r.eax = 0x0D00; v86_int(vm, client, 0x21, &r);
    dos_rebuild_dpbs(vm, client, -1);
    cdfs_exit();
    usb_exit();
    logf("fat32: exit, MS-DOS told to re-read the drives\r\n", 0, 0, 0);
}
