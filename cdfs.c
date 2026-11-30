/* cdfs.c - the CD/DVD file system of FAT32.386 (ISO 9660 and UDF, 8.3 names and aliases),
   included by fat32.c.

   The CD/DVD drives are WINDISK's (WINDISK.386, device 3D33h): svc_cd_lookup lists them,
   svc_blk_io reads 2048-byte sectors, svc_cd_media reports the medium and its changes.
   MSCDEX keeps giving them their drive letters through WINDISK's WINCD.SYS; at Device_Init
   each drive letter of a WINCD.SYS unit gets a BlockDev device of its own (INT 13h number
   8Fh down, never a BIOS drive) so that IFSMGR maps the letter and asks us to mount it, as
   for the FAT drives. File requests for those letters then never reach MSCDEX. */

extern u32 __cdecl vmm_temp_v86(u32 size);
extern void __cdecl vmm_temp_v86_free(void);

/* WINDISK.386 services (fsdent.asm) */
extern int __cdecl wd_cd_lookup(u32 unit, void *info);
extern int __cdecl wd_blk_io(u32 h, u32 lba_lo, u32 lba_hi, u32 count, void *buf, u32 write);
extern int __cdecl wd_cd_media(u32 h);
struct wdinfo {                 /* WINDISK's struct pdrinfo */
    u32 handle, sectors_lo, sectors_hi, ssize;
    u8 removable, wprot, cdrom, present;
    char model[41], serial[21];
    u8 bios, pad;
    u32 letters;
};

static int mcmp_(const void *a, const char *b, u32 n)
{
    const u8 *p = a;
    for (; n; n--, p++, b++) if (*p != (u8)*b) return 1;
    return 0;
}

#define E_NOTREADY 0x15
#define NCDDRV 8
struct cdvol {
    u32 magic;                  /* 'CDFS' */
    u32 h;                      /* WINDISK's handle */
    u8 drive, valid;
    int mchg;                   /* WINDISK's medium change count when the volume was read */
    int seen;                   /* the change count last seen (a wait for a new disc once) */
    u32 root, rootsize, blocks; /* root directory extent and size, volume size (2048-byte blocks) */
    u8 label[11];
    u8 udf;                     /* UDF (root and entries: File Entry sector | partition << 30) */
    u32 pstart[4];              /* UDF: start sector of each partition reference (type 1 maps) */
};
static int udf_pref;            /* [FAT32] UDF=1: UDF before ISO 9660 on a disc with both */
#define CDMAGIC 0x53464443UL
static struct cdvol *cdv[26];   /* by drive */
#define CDSLEN 0x58
static u8 *cdsp[26];            /* MS-DOS's CDS of the drive (linear, in the system VM) */
static u8 cdssave[26][CDSLEN];
static u8 cdbdd[NCDDRV][0x80];

/* ---- sectors: a few cached (directories), file data in runs through the bounce buffer ---- */
#define NCDC 16
extern u32 __cdecl vmm_ms(void);
#define CD_SPINUP 3000          /* ms to wait for a just-changed disc */
struct cdcache { struct cdvol *v; u32 lba, use; u8 valid; u8 *data; };
static struct cdcache cdc[NCDC];
static u8 *cdcmem;
static u32 cduse;

static u8 *cd_sector(struct cdvol *v, u32 lba)
{
    int i, best = 0;
    for (i = 0; i < NCDC; i++)
        if (cdc[i].valid && cdc[i].v == v && cdc[i].lba == lba) { cdc[i].use = ++cduse; return cdc[i].data; }
    for (i = 1; i < NCDC; i++) if (!cdc[i].valid || cdc[i].use < cdc[best].use) { best = i; if (!cdc[i].valid) break; }
    cdc[best].valid = 0;
    if (wd_blk_io(v->h, lba * 4, 0, 4, cdc[best].data, 0)) return 0;    /* 512-byte units */
    st.secread += 4;
    cdc[best].v = v; cdc[best].lba = lba; cdc[best].valid = 1; cdc[best].use = ++cduse;
    return cdc[best].data;
}

static void cd_drop(struct cdvol *v) { int i; for (i = 0; i < NCDC; i++) if (cdc[i].v == v) cdc[i].valid = 0; }

/* ---- names: a disc's name -> FCB name (8.3). Names that do not fit get an alias made of
   their first letters, "~" and a hash of the whole name (the same at every look):
   "Program Files" -> PRO~5A1C, "readme.html" -> REA~0B7E.HTM ---- */
static int fcb_legal(u8 c)
{
    if (c >= 'A' && c <= 'Z') return 1;
    if (c >= '0' && c <= '9') return 1;
    return c == '!' || c == '#' || c == '$' || c == '%' || c == '&' || c == '\'' || c == '(' ||
           c == ')' || c == '-' || c == '@' || c == '^' || c == '_' || c == '`' || c == '{' ||
           c == '}' || c == '~';
}

/* c[len]: the name in ASCII (anything else as 0FFh) */
static int fcb_make(const u8 *c, int len, u8 *out)
{
    int i, k, dot = -1, fits = 1;
    u32 h = 2166136261UL;
    static const char hex[] = "0123456789ABCDEF";
    mset(out, ' ', 11);
    if (len <= 0) return 0;
    for (k = 0; k < len; k++) if (c[k] == '.') dot = k;
    if (dot == 0 || dot > 8 || (dot < 0 && len > 8) || (dot > 0 && len - dot - 1 > 3)) fits = 0;
    for (k = 0; k < len && fits; k++)
        if (k != dot && !fcb_legal(upc(c[k]))) fits = 0;
    if (fits) {
        for (k = 0, i = 0; k < (dot < 0 ? len : dot); k++) out[i++] = upc(c[k]);
        if (dot > 0) for (k = dot + 1, i = 8; k < len; k++) out[i++] = upc(c[k]);
        return 1;
    }
    for (k = 0; k < len; k++) { h ^= c[k]; h *= 16777619UL; }
    h ^= h >> 16;
    for (k = 0, i = 0; k < (dot > 0 ? dot : len) && i < 3; k++)
        if (fcb_legal(upc(c[k]))) out[i++] = upc(c[k]);
    out[i++] = '~';
    out[i++] = hex[(h >> 12) & 15]; out[i++] = hex[(h >> 8) & 15];
    out[i++] = hex[(h >> 4) & 15]; out[i++] = hex[h & 15];
    if (dot > 0)
        for (k = dot + 1, i = 8; k < len && i < 11; k++)
            if (fcb_legal(upc(c[k]))) out[i++] = upc(c[k]);
    return 1;
}

/* ---- UDF (ECMA-167 / OSTA UDF 1.02-2.60, type 1 partition maps) ---- */
#define UDF_SEC(x) ((x) & 0x3FFFFFFFUL)
#define UDF_REF(x) ((x) >> 30)

/* a descriptor with tag identifier id at sector lba (checksum checked); 0 if not */
static u8 *udf_tag(struct cdvol *v, u32 lba, u16 id)
{
    u8 *s = cd_sector(v, lba), sum = 0;
    int k;
    if (!s || *(u16 *)s != id) return 0;
    for (k = 0; k < 16; k++) if (k != 4) sum += s[k];
    return sum == s[4] ? s : 0;
}

/* a dstring / d-characters (compression ID 8 or 16 first) -> ASCII (0FFh for others) */
static int udf_chars(const u8 *d, int len, u8 *out, int max)
{
    int n = 0, k;
    if (len < 1) return 0;
    if (d[0] == 8 || d[0] == 254) {
        for (k = 1; k < len && n < max; k++) out[n++] = d[k] < 0x80 ? d[k] : 0xFF;
    } else if (d[0] == 16 || d[0] == 255) {
        for (k = 1; k + 1 < len && n < max; k += 2) out[n++] = (!d[k] && d[k + 1] < 0x80) ? d[k + 1] : 0xFF;
    }
    return n;
}

/* UDF timestamp -> DOS time | date << 16 */
static u32 udf_time(const u8 *t)
{
    u32 y = *(u16 *)(t + 2);
    y = y < 1980 ? 0 : y - 1980 > 127 ? 127 : y - 1980;
    return ((u32)t[6] << 11 | (u32)t[7] << 5 | t[8] / 2) | ((y << 9 | (u32)t[4] << 5 | t[5]) << 16);
}

/* anchor at 256 -> volume descriptors -> file set descriptor -> root File Entry; 0 ok */
static int udf_mount(struct cdvol *v)
{
    u8 *s;
    u32 vloc, vlen, i, k, fsdblk = 0, nmaps = 0, rootblk, pend = 0;
    u32 pnum[4], pst[4], plen[4], np = 0, mapnum[4];
    u16 fsdref = 0, rootref;
    int lvd = 0;
    if (!(s = udf_tag(v, 256, 2))) { logf("fat32: CD drive %x: UDF without anchor\r\n", v->drive, 0, 0); return -1; }
    vlen = *(u32 *)(s + 16) / 2048;
    vloc = *(u32 *)(s + 20);
    if (vlen > 64) vlen = 64;
    mset(v->label, ' ', 11);
    for (i = 0; i < vlen; i++) {
        u8 *d = cd_sector(v, vloc + i);
        u16 id;
        if (!d) return -1;
        id = *(u16 *)d;
        if (id == 8) break;                                 /* terminator */
        if (id == 5 && np < 4) {                            /* partition */
            pnum[np] = *(u16 *)(d + 22);
            pst[np] = *(u32 *)(d + 188);
            plen[np] = *(u32 *)(d + 192);
            np++;
        } else if (id == 6 && !lvd) {                       /* logical volume */
            u8 lab[16], *m;
            int n;
            if (*(u32 *)(d + 212) != 2048) return -1;
            lvd = 1;
            fsdblk = *(u32 *)(d + 252);
            fsdref = *(u16 *)(d + 256);
            nmaps = *(u32 *)(d + 268);
            n = udf_chars(d + 84, d[84 + 127] < 128 ? d[84 + 127] : 127, lab, 16);
            for (k = 0; k < 11 && k < (u32)n; k++) v->label[k] = (u8)(fcb_legal(upc(lab[k])) ? upc(lab[k]) : '_');
            for (m = d + 440, k = 0; k < nmaps && k < 4 && m < d + 2048 - 6; k++) {
                if (m[0] != 1 || !m[1]) { mapnum[k] = 0xFFFFFFFFUL; if (!m[1]) break; }
                else mapnum[k] = *(u16 *)(m + 4);           /* type 1: partition number */
                m += m[1];
            }
            nmaps = k;
        }
    }
    if (!lvd || !np) { logf("fat32: CD drive %x: UDF without volume descriptors\r\n", v->drive, 0, 0); return -1; }
    for (k = 0; k < 4; k++) v->pstart[k] = 0xFFFFFFFFUL;
    for (k = 0; k < nmaps; k++)
        for (i = 0; i < np; i++)
            if (mapnum[k] == pnum[i]) { v->pstart[k] = pst[i]; if (pst[i] + plen[i] > pend) pend = pst[i] + plen[i]; }
    if (fsdref >= 4 || v->pstart[fsdref] == 0xFFFFFFFFUL) {
        logf("fat32: CD drive %x: UDF partition map not supported (type 2: metadata, sparing)\r\n", v->drive, 0, 0);
        return -1;
    }
    if (!(s = udf_tag(v, v->pstart[fsdref] + fsdblk, 256))) { logf("fat32: CD drive %x: UDF without file set\r\n", v->drive, 0, 0); return -1; }
    rootblk = *(u32 *)(s + 404);
    rootref = *(u16 *)(s + 408);
    if (rootref >= 4 || v->pstart[rootref] == 0xFFFFFFFFUL) return -1;
    s = cd_sector(v, v->pstart[rootref] + rootblk);
    if (!s || (*(u16 *)s != 261 && *(u16 *)s != 266)) return -1;
    v->root = (v->pstart[rootref] + rootblk) | (u32)rootref << 30;
    v->rootsize = *(u32 *)(s + 60) ? 0xFFFFFFFFUL : *(u32 *)(s + 56);
    v->blocks = pend;
    v->udf = 1;
    return 0;
}

/* where byte pos of the data of File Entry fe lies: 0 sector *sec (bytes in that extent from
   pos: *run), 1 not recorded (zeros, *run bytes), 2 inside the entry itself (*emb, *run bytes;
   valid until the next sector read), -1 past the end or an error */
static int udf_map(struct cdvol *v, u32 fe, u32 pos, u32 *sec, u32 *run, u8 **emb)
{
    u8 *s = cd_sector(v, UDF_SEC(fe));
    u32 p, end, base = 0, lad, len, blk, ref = UDF_REF(fe);
    int adt, hops = 0;
    if (!s) return -1;
    if (*(u16 *)s == 261) { lad = *(u32 *)(s + 172); p = 176 + *(u32 *)(s + 168); }
    else if (*(u16 *)s == 266) { lad = *(u32 *)(s + 212); p = 216 + *(u32 *)(s + 208); }
    else return -1;
    adt = *(u16 *)(s + 34) & 7;
    end = p + lad;
    if (end > 2048) return -1;
    if (adt == 3) {                                         /* data embedded in the entry */
        if (pos >= lad) return -1;
        *emb = s + p + pos;
        *run = lad - pos;
        return 2;
    }
    if (adt > 1) return -1;                                 /* extended allocation descriptors */
    for (;;) {
        u32 typ;
        if (p + (adt ? 16 : 8) > end) return -1;
        len = *(u32 *)(s + p);
        blk = *(u32 *)(s + p + 4);
        typ = len >> 30;
        len &= 0x3FFFFFFFUL;
        if (adt) { ref = *(u16 *)(s + p + 8); p += 16; } else p += 8;
        if (!len) return -1;
        if (ref >= 4 || v->pstart[ref] == 0xFFFFFFFFUL) return -1;
        if (typ == 3) {                                     /* the descriptors go on elsewhere */
            if (++hops > 64 || !(s = udf_tag(v, v->pstart[ref] + blk, 258))) return -1;
            p = 24;
            end = 24 + *(u32 *)(s + 20);
            if (end > 2048) return -1;
            continue;
        }
        if (pos < base + len) {
            u32 off = pos - base;
            *run = len - off;
            if (typ) return 1;
            *sec = v->pstart[ref] + blk + off / 2048;
            return 0;
        }
        base += len;
    }
}

/* the status block (FAT32.CPL): fat 0CDh ISO 9660 / 0DFh UDF, size in 2048-byte blocks */
static void cd_stat(struct cdvol *v)
{
    struct dstat *d = &st.d[v->drive];
    d->fat = (u8)(v->udf ? 0xDF : 0xCD);
    d->spcshift = 2;
    d->total = v->blocks;
    d->freec = 0;
}

/* the disc there and its volume read; 0 or an error */
static int cd_ready(struct cdvol *v)
{
    int m = wd_cd_media(v->h), chg, pvd = 0, nsr = 0;
    u32 lba, iblocks = 0, iroot = 0, irootsize = 0;
    u8 ilabel[11];
    /* a disc was just changed and the drive is not ready yet (it spins the new one up):
       wait for it a little, as a DOS program asking right after a swap would otherwise
       get "not ready" */
    if (m >= 0 && !(m & 1) && ((m >> 8) & 0xFF) != v->seen) {
        u32 t0 = vmm_ms();
        while (vmm_ms() - t0 < CD_SPINUP && !((m = wd_cd_media(v->h)) & 1) && m >= 0)
            ;
    }
    if (m >= 0) v->seen = (m >> 8) & 0xFF;
    if (!v->valid) logf("fat32: CD drive %x: media %x\r\n", v->drive, (u32)m, 0);
    if (m < 0 || !(m & 1)) { v->valid = 0; st.d[v->drive].total = 0; return E_NOTREADY; }
    chg = (m >> 8) & 0xFF;
    if (v->valid && chg == v->mchg) return 0;
    v->valid = 0;
    v->udf = 0;
    cd_drop(v);
    /* the volume recognition sequence from sector 16: ISO 9660 descriptors (CD001), then
       for UDF BEA01, NSR02 / NSR03, TEA01 */
    for (lba = 16; lba < 64; lba++) {
        u8 *s = cd_sector(v, lba);
        if (!s) {
            logf("fat32: CD drive %x: sector %x not read\r\n", v->drive, lba, 0);
            return E_NOTREADY;
        }
        if (!mcmp_(s + 1, "CD001", 5)) {
            if (s[0] == 1 && !pvd) {                    /* primary */
                int k;
                pvd = 1;
                iblocks = *(u32 *)(s + 80);
                iroot = *(u32 *)(s + 156 + 2);
                irootsize = *(u32 *)(s + 156 + 10);
                mset(ilabel, ' ', 11);
                for (k = 0; k < 11 && s[40 + k] && s[40 + k] != ' '; k++) ilabel[k] = s[40 + k];
            }
            continue;
        }
        if (!mcmp_(s + 1, "NSR02", 5) || !mcmp_(s + 1, "NSR03", 5)) { nsr = 1; continue; }
        if (!mcmp_(s + 1, "BEA01", 5) || !mcmp_(s + 1, "TEA01", 5) || !mcmp_(s + 1, "BOOT2", 5) ||
            !mcmp_(s + 1, "CDW02", 5)) continue;
        break;
    }
    if (nsr && (!pvd || udf_pref) && udf_mount(v) == 0) {
        v->mchg = chg;
        v->valid = 1;
        cd_stat(v);
        logf("fat32: CD drive %x: UDF, %x blocks, root entry at %x\r\n", v->drive, v->blocks, v->root);
        return 0;
    }
    if (!pvd) {
        logf("fat32: CD drive %x: no ISO 9660 or UDF volume (UDF %x)\r\n", v->drive, (u32)nsr, 0);
        return E_NOTREADY;
    }
    v->udf = 0;
    v->blocks = iblocks;
    v->root = iroot;
    v->rootsize = irootsize;
    mcpy(v->label, ilabel, 11);
    v->mchg = chg;
    v->valid = 1;
    cd_stat(v);
    logf("fat32: CD drive %x: volume %x blocks, root at %x\r\n", v->drive, v->blocks, v->root);
    return 0;
}

/* ISO 9660 name (len bytes, "NAME.EXT;1") -> FCB name (an alias when it does not fit 8.3) */
static int iso_fcb(const u8 *n, int len, u8 *out)
{
    int k;
    mset(out, ' ', 11);
    if (len == 1 && n[0] == 0) { out[0] = '.'; return 1; }
    if (len == 1 && n[0] == 1) { out[0] = out[1] = '.'; return 1; }
    for (k = 0; k < len; k++) if (n[k] == ';') { len = k; break; }
    if (len && n[len - 1] == '.') len--;
    return fcb_make(n, len, out);
}

/* ISO 9660 recording time -> DOS time | date << 16 */
static u32 iso_time(const u8 *t)
{
    u32 y = t[0] >= 80 ? t[0] - 80 : 0;
    return ((u32)t[3] << 11 | (u32)t[4] << 5 | t[5] / 2) | ((y << 9 | (u32)t[1] << 5 | t[2]) << 16);
}

struct cdent { u32 lba, size, time; u8 attr, name[11]; };

/* n bytes at byte pos of a file's data (ISO 9660: the extent at lba; UDF: File Entry lba) */
static int cd_bytes(struct cdvol *v, u32 lba, u32 pos, u8 *buf, u32 n)
{
    while (n) {
        u32 sec, run, k;
        u8 *emb, *s;
        int t;
        if (!v->udf) { sec = lba + pos / 2048; run = 0xFFFFFFFFUL; t = 0; }
        else if ((t = udf_map(v, lba, pos, &sec, &run, &emb)) < 0) return E_NOTREADY;
        k = run < n ? run : n;
        if (t == 2) mcpy(buf, emb, k);
        else if (t == 1) mset(buf, 0, k);
        else {
            if (!(s = cd_sector(v, sec))) return E_NOTREADY;
            if (k > 2048 - pos % 2048) k = 2048 - pos % 2048;
            mcpy(buf, s + pos % 2048, k);
        }
        buf += k; pos += k; n -= k;
    }
    return 0;
}

/* UDF: the File Identifier Descriptor at byte *off of directory dir (size bytes) */
static int udf_next(struct cdvol *v, u32 dir, u32 size, u32 *off, struct cdent *e, int *err)
{
    static u8 fid[38], nm[256], asc[128];
    *err = 0;
    while (*off + 38 <= size) {
        u32 lfi, liu, blk, ref, sec;
        u8 *s;
        int n;
        if ((*err = cd_bytes(v, dir, *off, fid, 38)) != 0) return 0;
        if (*(u16 *)fid != 257) return 0;                   /* no more (or damaged) */
        lfi = fid[19];
        liu = *(u16 *)(fid + 36);
        if (lfi && (*err = cd_bytes(v, dir, *off + 38 + liu, nm, lfi)) != 0) return 0;
        *off += (38 + liu + lfi + 3) & ~3UL;
        if (fid[18] & 0x0C || !lfi) continue;               /* deleted, parent */
        n = udf_chars(nm, (int)lfi, asc, sizeof(asc));
        if (!fcb_make(asc, n, e->name)) continue;
        blk = *(u32 *)(fid + 24);
        ref = *(u16 *)(fid + 28);
        if (ref >= 4 || v->pstart[ref] == 0xFFFFFFFFUL) continue;
        sec = v->pstart[ref] + blk;
        s = cd_sector(v, sec);
        if (!s) { *err = E_NOTREADY; return 0; }
        if (*(u16 *)s != 261 && *(u16 *)s != 266) continue;
        e->lba = sec | ref << 30;
        e->size = *(u32 *)(s + 60) ? 0xFFFFFFFFUL : *(u32 *)(s + 56);
        e->time = udf_time(s + (*(u16 *)s == 261 ? 84 : 92));
        e->attr = (u8)(A_RO | (s[27] == 4 ? A_DIR : 0) | ((fid[18] & 1) ? A_HID : 0));
        return 1;
    }
    return 0;
}

/* directory record at byte offset *off of the extent (lba, size); 1 found (off advanced), 0 end */
static int cd_next(struct cdvol *v, u32 lba, u32 size, u32 *off, struct cdent *e, int *err)
{
    if (v->udf) return udf_next(v, lba, size, off, e, err);
    *err = 0;
    while (*off < size) {
        u8 *s = cd_sector(v, lba + *off / 2048), *r;
        if (!s) { *err = E_NOTREADY; return 0; }
        r = s + *off % 2048;
        if (!r[0] || *off % 2048 + r[0] > 2048) { *off = (*off / 2048 + 1) * 2048; continue; }
        *off += r[0];
        if (r[25] & 4) continue;                        /* associated file */
        if (!iso_fcb(r + 33, r[32], e->name)) continue; /* name not 8.3: not shown */
        if (lba == v->root && e->name[0] == '.') continue;  /* no "." / ".." in the root */
        e->lba = *(u32 *)(r + 2);
        e->size = *(u32 *)(r + 10);
        e->time = iso_time(r + 18);
        e->attr = (u8)(A_RO | ((r[25] & 2) ? A_DIR : 0) | ((r[25] & 1) ? A_HID : 0));
        return 1;
    }
    return 0;
}

/* path -> entry (the root: attr A_DIR, lba root); 0, E_NOFILE or E_NOPATH */
static int cd_lookup(struct cdvol *v, const char *path, struct cdent *e)
{
    const char *p = path, *q;
    u32 lba = v->root, size = v->rootsize;
    while (*p == '\\') p++;
    e->lba = lba; e->size = size; e->attr = A_DIR | A_RO; e->time = 0;
    mset(e->name, ' ', 11);
    while (*p) {
        u8 want[11];
        u32 off = 0;
        int err, found = 0;
        for (q = p; *q && *q != '\\'; q++) ;
        if (fcbname(p, (int)(q - p), want)) return *q ? E_NOPATH : E_NOFILE;
        while (cd_next(v, lba, size, &off, e, &err)) if (match(want, e->name)) { found = 1; break; }
        if (err) return err;
        while (*q == '\\') q++;
        if (!found) return *q ? E_NOPATH : E_NOFILE;
        if (!*q) return 0;
        if (!(e->attr & A_DIR)) return E_NOPATH;
        lba = e->lba; size = e->size;
        p = q;
    }
    return 0;
}

static struct cdvol *CDV(struct ioreq *ir) { return (struct cdvol *)ir->ir_rh; }

/* ---- handles ---- */
struct cdfile { u32 lba, size; };

static int __cdecl cf_read(struct ioreq *ir)
{
    struct cdfile *f = (struct cdfile *)ir->ir_fh;
    struct cdvol *v = CDV(ir);
    u32 pos = ir->ir_pos, n = ir->ir_length, done = 0;
    u8 *buf = ir->ir_data;
    int r;
    enter();
    if ((r = cd_ready(v)) != 0) { ir->ir_length = 0; return leave(ir, r); }
    if (pos >= f->size) n = 0; else if (n > f->size - pos) n = f->size - pos;
    while (done < n) {
        u32 sec, run, off = pos % 2048, want = n - done, cnt, chunk;
        u8 *emb;
        int t;
        if (!v->udf) { sec = f->lba + pos / 2048; run = want; t = 0; }
        else if ((t = udf_map(v, f->lba, pos, &sec, &run, &emb)) < 0) { r = E_NOTREADY; break; }
        if (want > run) want = run;
        if (t == 2) { mcpy(buf + done, emb, want); chunk = want; }
        else if (t == 1) { mset(buf + done, 0, want); chunk = want; }
        else {
            cnt = (off + want + 2047) / 2048;
            if (cnt > BOUNCE / 2048) cnt = BOUNCE / 2048;
            if (wd_blk_io(v->h, sec * 4, 0, cnt * 4, bounce, 0)) { r = E_NOTREADY; break; }
            st.secread += cnt * 4;
            chunk = cnt * 2048 - off;
            if (chunk > want) chunk = want;
            mcpy(buf + done, bounce + off, chunk);
        }
        done += chunk;
        pos += chunk;
    }
    ir->ir_length = done;
    ir->ir_pos += done;
    return leave(ir, r);
}

static int __cdecl cf_write(struct ioreq *ir) { ir->ir_length = 0; ir->ir_error = E_ACCESS; return E_ACCESS; }
static int __cdecl cf_seek(struct ioreq *ir)
{
    struct cdfile *f = (struct cdfile *)ir->ir_fh;
    if (ir->ir_flags == 2) ir->ir_pos += f->size;
    else if (ir->ir_flags != 0) { ir->ir_error = E_INVFN; return E_INVFN; }
    ir->ir_error = 0;
    return 0;
}
static int __cdecl cf_close(struct ioreq *ir)
{
    if (ir->ir_flags == 2) vmm_free((void *)ir->ir_fh);
    ir->ir_error = 0;
    return 0;
}
static int __cdecl cf_ok(struct ioreq *ir) { ir->ir_error = 0; return 0; }
static int __cdecl cf_times(struct ioreq *ir)
{
    if (ir->ir_flags == 1) { ir->ir_error = E_ACCESS; return E_ACCESS; }
    ir->ir_error = 0;           /* ir_aux2 still holds what open returned */
    return 0;
}
static struct hmisc cf_hmisc = { 0x314, 1, 7, { cf_seek, cf_close, cf_ok, cf_ok, cf_times, fn_unsup, fn_unsup } };

/* ---- volume functions ---- */
static int __cdecl cv_open(struct ioreq *ir)
{
    struct cdvol *v = CDV(ir);
    struct cdent e;
    struct cdfile *f;
    int r;
    enter();
    if ((r = cd_ready(v)) != 0) return leave(ir, r);
    if ((ir->ir_flags & 7) != 0 || (ir->ir_options & 0x0F) == 2) return leave(ir, E_ACCESS);
    r = cd_lookup(v, ir->ir_ppath, &e);
    if (r) return leave(ir, (r == E_NOFILE && (ir->ir_options & 0x10)) ? E_ACCESS : r);
    if (!(ir->ir_options & 0x0F)) return leave(ir, E_EXISTS);
    if (e.attr & A_DIR) return leave(ir, E_ACCESS);
    f = vmm_alloc(sizeof(*f));
    if (!f) return leave(ir, E_NOMEM);
    f->lba = e.lba;
    f->size = e.size;
    ir->ir_fh = (u32)f;
    ((void **)ir->ir_aux1)[0] = cf_read;
    ((void **)ir->ir_aux1)[1] = cf_write;
    ((void **)ir->ir_aux1)[2] = &cf_hmisc;
    ir->ir_pos = e.size;
    ir->ir_aux2 = e.time;
    ir->ir_length = e.attr;
    ir->ir_options = 1;
    return leave(ir, 0);
}

static int __cdecl cv_attrib(struct ioreq *ir)
{
    struct cdvol *v = CDV(ir);
    struct cdent e;
    int r;
    enter();
    if ((r = cd_ready(v)) != 0) return leave(ir, r);
    if (ir->ir_flags != 0) return leave(ir, E_ACCESS);
    if ((r = cd_lookup(v, ir->ir_ppath, &e)) != 0) return leave(ir, r);
    ir->ir_length = e.attr;
    return leave(ir, 0);
}

static int __cdecl cv_dir(struct ioreq *ir)
{
    struct cdvol *v = CDV(ir);
    struct cdent e;
    int r;
    enter();
    if (ir->ir_flags != 2) return leave(ir, E_ACCESS);
    if ((r = cd_ready(v)) != 0) return leave(ir, r);
    r = cd_lookup(v, ir->ir_ppath, &e);
    return leave(ir, r || !(e.attr & A_DIR) ? E_NOPATH : 0);
}

static int __cdecl cv_diskinfo(struct ioreq *ir)
{
    struct cdvol *v = CDV(ir);
    u32 tot;
    int r;
    enter();
    if ((r = cd_ready(v)) != 0) return leave(ir, r);
    tot = v->blocks;
    ir->ir_options = 1;
    while (tot > 0xFFF6UL && ir->ir_options < 64) { ir->ir_options <<= 1; tot >>= 1; }
    if (tot > 0xFFF6UL) tot = 0xFFF6UL;
    ir->ir_pos = tot;
    ir->ir_aux2 = 0;
    ir->ir_length = 2048;
    return leave(ir, 0);
}

static int __cdecl cv_ro(struct ioreq *ir) { ir->ir_error = E_ACCESS; return E_ACCESS; }
static int __cdecl cv_flush(struct ioreq *ir) { ir->ir_error = 0; return 0; }

/* search contexts: key = context << 24 | byte offset of the next record */
#define NCDSRCH 32
struct cdsrch { struct cdvol *v; u32 lba, size; };
static struct cdsrch cds[NCDSRCH];
static u32 cdsnext;

static int cd_find(struct ioreq *ir, struct cdsrch *s, u8 *se, u32 off, int ctx)
{
    struct cdent e;
    u8 attr = se[12];
    int err;
    if (attr == A_VOL) {                                /* the volume label: once */
        if (off) { *(u32 *)(se + 13) = 0xFFFFFFFFUL; return E_NOMORE; }
        { int k; mcpy(se + 30, s->v->label, 11); for (k = 10; k >= 0 && se[30 + k] == ' '; k--) ; se[31 + k] = 0; }
        se[21] = A_VOL;
        *(u32 *)(se + 22) = 0; *(u32 *)(se + 26) = 0;
        *(u32 *)(se + 13) = (u32)ctx << 24 | 1;
        return 0;
    }
    while (cd_next(s->v, s->lba, s->size, &off, &e, &err)) {
        if ((e.attr & (A_HID | A_DIR)) & ~attr) continue;
        if (!match(se + 1, e.name)) continue;
        *(u32 *)(se + 13) = (u32)ctx << 24 | off;
        se[21] = e.attr;
        *(u16 *)(se + 22) = (u16)e.time;
        *(u16 *)(se + 24) = (u16)(e.time >> 16);
        *(u32 *)(se + 26) = (e.attr & A_DIR) ? 0 : e.size;
        dotname(e.name, (char *)se + 30);
        ir->ir_aux2 = e.time;
        return 0;
    }
    *(u32 *)(se + 13) = 0xFFFFFFFFUL;
    return err ? err : E_NOMORE;
}

static int __cdecl cv_search(struct ioreq *ir)
{
    struct cdvol *v = CDV(ir);
    u8 *se = ir->ir_data;
    int r;
    enter();
    if ((r = cd_ready(v)) != 0) return leave(ir, r);
    if (ir->ir_flags == 0) {
        static char dpath[260];
        const char *p = ir->ir_ppath, *last = p, *q;
        struct cdent e;
        int ctx;
        u32 n;
        for (q = p; *q; q++) if (*q == '\\') last = q;
        n = (u32)(last - p);
        if (n >= sizeof(dpath)) return leave(ir, E_NOPATH);
        mcpy(dpath, p, n);
        dpath[n] = 0;
        if (cd_lookup(v, dpath, &e) || !(e.attr & A_DIR)) return leave(ir, E_NOPATH);
        if (*last == '\\') last++;
        mset(se, 0, 43);
        if (!*last) mset(se + 1, '?', 11);
        else if (fcbname(last, (int)(q - last), se + 1)) return leave(ir, E_NOFILE);
        se[0] = (u8)(v->drive + 1);
        se[12] = (u8)(ir->ir_length & 0x1E);
        ctx = (int)(cdsnext++ % NCDSRCH);
        cds[ctx].v = v; cds[ctx].lba = e.lba; cds[ctx].size = e.size;
        r = cd_find(ir, &cds[ctx], se, 0, ctx);
        return leave(ir, r == E_NOMORE ? E_NOFILE : r);
    } else {
        u32 key = *(u32 *)(se + 13);
        int ctx = (int)(key >> 24);
        if (key == 0xFFFFFFFFUL || ctx >= NCDSRCH || cds[ctx].v != v) return leave(ir, E_NOMORE);
        return leave(ir, cd_find(ir, &cds[ctx], se, key & 0xFFFFFFUL, ctx));
    }
}

static struct vfunc cd_vfunc = { 0x314, 1, 13, {
    cv_ro, cv_dir, cv_attrib, cv_flush, cv_diskinfo, cv_open, cv_ro, cv_search,
    fn_unsup, fn_unsup, fn_unsup, fn_unsup, fn_unsup } };

/* mount: a drive letter cdfs_init handed to IFSMGR */
static int cd_mount(struct ioreq *ir)
{
    struct cdvol *v = cdv[ir->ir_user];
    ir->ir_rh = (u32)v;
    ir->ir_aux1 = (u32)&cd_vfunc;
    st.d[v->drive].state = DS_MOUNTED;
    st.d[v->drive].fat = 0xCD;
    logf("fat32: CD drive %x mounted\r\n", v->drive, 0, 0);
    return 0;
}

/* Device_Init: WINDISK's CD drives that MSCDEX serves through WINCD.SYS */
static void cdfs_init(u32 vm, u32 *client, u8 *flags, u8 *i13, u32 *start)
{
    struct v86regs r;
    struct wdinfo info;
    u32 la, hi = *(u32 *)(vm + 4), n, i;
    u8 *p;
    int ndrv = 0;
    const char *s = vmm_profile_string("FAT32", "CD");
    if (s && (*s == '0' || upc(*s) == 'N' || upc(*s) == 'F')) return;
    s = vmm_profile_string("FAT32", "UDF");
    udf_pref = s && (*s == '1' || upc(*s) == 'Y' || upc(*s) == 'T');
    /* WINDISK.386 there? (a call to a VxD that is not loaded is fatal) */
    mset(&r, 0, sizeof(r)); r.eax = 0x1684; r.ebx = 0x3D33; v86_int(vm, client, 0x2F, &r);
    if (!r.es && !(r.edi & 0xFFFF)) { logf("fat32: no WINDISK.386: CD drives stay with MSCDEX\r\n", 0, 0, 0); return; }
    /* MSCDEX: its drives (INT 2Fh 1501h: subunit + far pointer to the device header each) */
    mset(&r, 0, sizeof(r)); r.eax = 0x1500; v86_int(vm, client, 0x2F, &r);
    n = r.ebx & 0xFFFF;
    if (!n || n > 26) return;
    la = vmm_temp_v86(0x100);
    if (!la) return;
    p = (u8 *)(hi + la);
    /* WINDISK with the CD lookup service (6)? WINDISK.SYS's INT 2Fh API, WINF_INFO: caps bit 0.
       WINDISK 1.2 has no such service, and a call to a service a VxD does not have is fatal */
    mset(p, 0, 0x100);
    *(u16 *)p = 1;                                      /* winapireq: fn WINF_INFO */
    *(u16 *)(p + 2) = 0xFFFF;                           /* status */
    *(u32 *)(p + 16) = 0x40;                            /* buflen */
    *(u32 *)(p + 24) = ((la >> 4) << 16) | ((la & 15) + 0x20);  /* buf: seg:off of the wininfo */
    mset(&r, 0, sizeof(r)); r.eax = 0xD301; r.es = la >> 4; r.ebx = la & 15; v86_int(vm, client, 0x2F, &r);
    if (*(u16 *)(p + 2) != 0 || !(p[0x20 + 14] & 1)) {
        logf("fat32: WINDISK has no CD lookup service: CD drives stay with MSCDEX\r\n", 0, 0, 0);
        vmm_temp_v86_free();
        return;
    }
    /* MSCDEX: its drives (1501h: 5 bytes each, at most 130) and their letters (150Dh) */
    mset(&r, 0, sizeof(r)); r.eax = 0x1501; r.es = la >> 4; r.ebx = la & 15; v86_int(vm, client, 0x2F, &r);
    mset(&r, 0, sizeof(r)); r.eax = 0x150D; r.es = la >> 4; r.ebx = (la & 15) + 0xA0; v86_int(vm, client, 0x2F, &r);
    if (!cdcmem) cdcmem = vmm_alloc(NCDC * 2048);
    if (!cdcmem) { vmm_temp_v86_free(); return; }
    for (i = 0; i < NCDC; i++) cdc[i].data = cdcmem + i * 2048;
    for (i = 0; i < n && ndrv < NCDDRV; i++) {
        u8 sub = p[i * 5], letter = p[0xA0 + i];
        u32 fp = *(u32 *)(p + i * 5 + 1);
        u8 *hdr = (u8 *)(hi + (fp >> 16) * 16 + (fp & 0xFFFF));
        struct bdd *b = (struct bdd *)cdbdd[ndrv];
        struct cdvol *v;
        if (letter >= 26 || mcmp_(hdr + 10, "WINCD001", 8)) continue;
        if (wd_cd_lookup(sub, &info)) { logf("fat32: CD %x: WINDISK has no unit %x\r\n", letter, sub, 0); continue; }
        if (start[letter] != 0xFFFFFFFFUL) continue;
        v = vmm_alloc(sizeof(*v));
        if (!v) break;
        v->magic = CDMAGIC;
        v->h = info.handle;
        v->drive = letter;
        mset(b, 0, sizeof(cdbdd[0]));
        b->major = 3; b->minor = 0x0A; b->type = 5;
        b->int13 = (u8)(0x8F - ndrv);
        b->flags = 1 | 0x10;
        b->name = (u32)"FAT32CD";
        b->maxsec_lo = 1; b->secsize = 512; b->heads = 1; b->cyls = 1; b->spt = 1;
        *(u32 *)((u8 *)b + 0x28) = (u32)bd_sync_nop;
        *(u32 *)((u8 *)b + 0x2C) = (u32)bd_cmd_fail;
        if (bd_register(b)) { vmm_free(v); logf("fat32: CD %x: BlockDev refused\r\n", letter, 0, 0); continue; }
        start[letter] = 1UL << 16;
        i13[letter] = b->int13;
        flags[letter] |= 0x13;
        cdv[letter] = v;
        st.d[letter].state = DS_MAPPED;
        st.d[letter].fat = 0xCD;
        ndrv++;
        logf("fat32: CD drive %x: WINDISK unit %x (%s)\r\n", letter, sub, (u32)info.model);
    }
    vmm_temp_v86_free();
    /* the CDS of each CD letter as MSCDEX made it (list of lists +16h: CDS array) */
    mset(&r, 0, sizeof(r)); r.eax = 0x5200; v86_int(vm, client, 0x21, &r);
    {
        u32 fp = *(u32 *)(hi + r.es * 16 + (r.ebx & 0xFFFF) + 0x16);
        for (i = 0; i < 26; i++) if (cdv[i]) {
            cdsp[i] = (u8 *)(hi + (fp >> 16) * 16 + (fp & 0xFFFF) + i * CDSLEN);
            mcpy(cdssave[i], cdsp[i], CDSLEN);
        }
    }
}

/* Windows' exit: the CDS of the CD letters as MSCDEX made them */
static void cdfs_exit(void)
{
    int i;
    for (i = 0; i < 26; i++) if (cdsp[i]) {
        int k;
        for (k = 0; k < CDSLEN && cdsp[i][k] == cdssave[i][k]; k++) ;
        if (k < CDSLEN) {
            logf("fat32: CD drive %x: CDS changed at %x, put back\r\n", i, k, 0);
            mcpy(cdsp[i], cdssave[i], CDSLEN);
        }
    }
}
