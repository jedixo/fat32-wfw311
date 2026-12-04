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
extern int __cdecl wd_cd_command(u32 h, const u8 *cdb, void *buf, u32 len, u8 *sense);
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
    u8 joliet;                  /* ISO 9660 read through the Joliet (Unicode) directory tree */
    u32 session;                /* the last session's start (multisession discs) */
    u32 hdir, hoff;             /* cd_lookup: the directory and offset of the last name found there */
    u8 audio, ntrk;             /* an audio CD: its tracks as TRACKnn.WAV (cd_audio) */
    u8 tno[99];
    u32 tstart[99], tlen[99];   /* each track's first sector and length (sectors) */
    u32 pstart[4];              /* UDF: start sector of each reference's (underlying) partition */
    u8 ptype[4];                /* 1 physical, 2 sparable, 3 virtual (VAT), 4 metadata (UDF 2.50+) */
    u16 ppkt[4];                /* sparable: packet length in blocks */
    u32 *spare[4], nspare[4];   /* sparable: (original block, mapped sector) pairs */
    u32 *vat, nvat;             /* virtual: each virtual block's logical block */
    u32 metafe;                 /* metadata: the metadata file's File Entry (sector | ref << 30) */
};
static int udf_pref;            /* [FAT32] UDF=1: UDF before ISO 9660 on a disc with both */
#define CDMAGIC 0x53464443UL
static struct cdvol *cdv[26];   /* by drive */
#define CDSLEN 0x58
static u8 *cdsp[26];            /* MS-DOS's CDS of the drive (linear, in the system VM) */
static u8 cdssave[26][CDSLEN];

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

#define CDRA 32768UL            /* read-ahead for small reads of a CD file (cf_read) */
static void cd_drop(struct cdvol *v) { int i; for (i = 0; i < NCDC; i++) if (cdc[i].v == v) cdc[i].valid = 0; if (cbv == v || cbv == (void *)&v->audio) cbv = 0; }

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

/* ---- UDF partitions: physical (type 1 maps) and, through type 2 maps, sparable (CD-RW /
   DVD-RW packet writing: a sparing table moves defective packets elsewhere), virtual
   (CD-R / DVD-R written incrementally: the VAT, at the end of the recorded area, gives
   each virtual block's place) and metadata (UDF 2.50+: the metadata file's extents give
   each metadata block's place). Sparing and VAT; the metadata partition beyond it. ---- */
#define UDF_BAD 0xFFFFFFFFUL

static int udf_map(struct cdvol *v, u32 fe, u32 pos, u32 *sec, u32 *run, u8 **emb);
static int cd_bytes(struct cdvol *v, u32 lba, u32 pos, u8 *buf, u32 n);

/* block blk of partition reference ref -> disc sector; *cnt: how many blocks follow it
   there (at least 1); UDF_BAD when not mapped */
static u32 udf_psn(struct cdvol *v, u32 ref, u32 blk, u32 *cnt)
{
    u32 k, pk, s, run;
    u8 *emb;
    *cnt = 1;
    if (ref >= 4) return UDF_BAD;
    switch (v->ptype[ref]) {
    case 1:
        *cnt = 0x10000UL;
        return v->pstart[ref] + blk;
    case 2:
        pk = blk & ~(u32)(v->ppkt[ref] - 1);
        *cnt = v->ppkt[ref] - (blk - pk);
        for (k = 0; k < v->nspare[ref]; k++)
            if (v->spare[ref][2 * k] == pk) return v->spare[ref][2 * k + 1] + (blk - pk);
        return v->pstart[ref] + blk;
    case 3:
        if (!v->vat || blk >= v->nvat || v->vat[blk] == UDF_BAD) return UDF_BAD;
        return v->pstart[ref] + v->vat[blk];
    case 4:
        if (udf_map(v, v->metafe, blk * 2048, &s, &run, &emb) != 0) return UDF_BAD;
        *cnt = run / 2048 ? run / 2048 : 1;
        return s;
    }
    return UDF_BAD;
}

static void udf_free(struct cdvol *v)
{
    int k;
    for (k = 0; k < 4; k++) { if (v->spare[k]) vmm_free(v->spare[k]); v->spare[k] = 0; v->nspare[k] = 0; v->ptype[k] = 0; }
    if (v->vat) vmm_free(v->vat);
    v->vat = 0; v->nvat = 0;
}

/* n bytes at sector lba (byte offset off on) of the disc */
static int cd_raw(struct cdvol *v, u32 lba, u32 off, u8 *buf, u32 n)
{
    while (n) {
        u8 *s = cd_sector(v, lba + off / 2048);
        u32 k = 2048 - off % 2048;
        if (!s) return -1;
        if (k > n) k = n;
        mcpy(buf, s + off % 2048, k);
        buf += k; off += k; n -= k;
    }
    return 0;
}

/* a sparable map's first good sparing table -> (original block, mapped sector) pairs */
static void udf_sparing(struct cdvol *v, int ref, const u8 *m)
{
    u32 nt = m[42], tsize = *(const u32 *)(m + 44), t, n, k;
    for (t = 0; t < nt && t < 4; t++) {
        u32 loc = *(const u32 *)(m + 48 + 4 * t);
        u8 *h = udf_tag(v, loc, 0), hdr[56];
        if (!h || mcmp_(h + 17, "*UDF Sparing Table", 18)) continue;
        mcpy(hdr, h, 56);
        n = *(u16 *)(hdr + 48);
        if (56 + n * 8 > tsize || n > 4096) continue;
        if (!n) return;
        if (!(v->spare[ref] = vmm_alloc(n * 8))) return;
        if (cd_raw(v, loc, 56, (u8 *)v->spare[ref], n * 8)) { vmm_free(v->spare[ref]); v->spare[ref] = 0; continue; }
        /* unused (FFFFFFFFh) and defective (FFFFFFF0h) entries never match a packet */
        for (k = 0; k < n; k++) if (v->spare[ref][2 * k] >= 0xFFFFFFF0UL) v->spare[ref][2 * k] = UDF_BAD - 1;
        v->nspare[ref] = n;
        logf("fat32: CD drive %x: UDF sparing table, %x entries\r\n", v->drive, n, 0);
        return;
    }
}

/* the VAT of virtual reference ref (physical partition pst..pst+plen, reference phys): its
   File Entry in the last recorded sector, which is 0, 2, 150 or 152 sectors before the end
   READ CAPACITY gives (run-out, post-gap), looked at from the lowest */
static int udf_vat(struct cdvol *v, u32 phys, u32 pst, u32 plen)
{
    static const u16 back[4] = { 152, 150, 2, 0 };
    u8 cdb[12], cap[8];
    u32 last, p, k;
    mset(cdb, 0, sizeof(cdb));
    cdb[0] = 0x25;                                      /* READ CAPACITY */
    if (wd_cd_command(v->h, cdb, cap, 8, 0)) return -1;
    last = (u32)cap[0] << 24 | (u32)cap[1] << 16 | (u32)cap[2] << 8 | cap[3];
    for (k = 0; k < 4; k++) {
        u8 *s;
        u32 size, ft, hd = 0, n;
        p = last - back[k];
        if (p < pst || p >= pst + plen || p > last) continue;
        if (!(s = udf_tag(v, p, 261)) && !(s = udf_tag(v, p, 266))) continue;
        ft = s[27];
        size = *(u32 *)(s + 56);
        if ((ft != 248 && ft != 0) || *(u32 *)(s + 60) || size < 36 || size > 4UL << 20) continue;
        if (ft == 248) {                                /* UDF 2.00+: a header, then the entries */
            u8 h[2];
            if (cd_bytes(v, p | phys << 30, 0, h, 2)) continue;
            hd = *(u16 *)h;
            if (hd < 152 || hd >= size) continue;
            n = (size - hd) / 4;
        } else {                                        /* UDF 1.50: the entries, then "*UDF Virtual Alloc Tbl" */
            u8 id[24];
            if (cd_bytes(v, p | phys << 30, size - 36, id, 24) || mcmp_(id + 1, "*UDF Virtual Alloc Tbl", 22)) continue;
            n = (size - 36) / 4;
        }
        if (!(v->vat = vmm_alloc(n * 4 + 4))) return -1;
        if (cd_bytes(v, p | phys << 30, hd, (u8 *)v->vat, n * 4)) { vmm_free(v->vat); v->vat = 0; continue; }
        v->nvat = n;
        logf("fat32: CD drive %x: UDF VAT at %x, %x blocks\r\n", v->drive, p, n);
        return 0;
    }
    return -1;
}

/* anchor at 256 -> volume descriptors -> partition maps -> file set descriptor -> root
   File Entry; 0 ok */
static int udf_mount(struct cdvol *v)
{
    u8 *s, maps[4][64];
    u32 vloc, vlen, i, k, fsdblk = 0, nmaps = 0, rootblk, pend = 0, cnt;
    u32 pnum[4], pst[4], plen[4], np = 0, mapnum[4];
    u16 fsdref = 0, rootref;
    int lvd = 0;
    udf_free(v);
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
            for (m = d + 440, k = 0; k < nmaps && k < 4 && m + m[1] <= d + 2048 && m[1]; k++) {
                mcpy(maps[k], m, m[1] > 64 ? 64 : m[1]);
                if (m[0] == 1) { v->ptype[k] = 1; mapnum[k] = *(u16 *)(m + 4); }
                else if (m[0] == 2 && !mcmp_(m + 5, "*UDF Sparable Partition", 23)) { v->ptype[k] = 2; mapnum[k] = *(u16 *)(m + 38); v->ppkt[k] = *(u16 *)(m + 40); }
                else if (m[0] == 2 && !mcmp_(m + 5, "*UDF Virtual Partition", 22)) { v->ptype[k] = 3; mapnum[k] = *(u16 *)(m + 38); }
                else if (m[0] == 2 && !mcmp_(m + 5, "*UDF Metadata Partition", 23)) { v->ptype[k] = 4; mapnum[k] = *(u16 *)(m + 38); }
                else { v->ptype[k] = 0; mapnum[k] = 0xFFFFFFFFUL; }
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
    v->udf = 1;                                             /* cd_bytes on UDF entries from here */
    for (k = 0; k < nmaps; k++) {
        u32 j, phys = 4;
        if (v->pstart[k] == 0xFFFFFFFFUL) { v->ptype[k] = 0; continue; }
        if (v->ptype[k] == 2) {
            if (v->ppkt[k] != 32 && v->ppkt[k] != 16) { v->ptype[k] = 0; continue; }
            udf_sparing(v, (int)k, maps[k]);
            continue;
        }
        if (v->ptype[k] != 3 && v->ptype[k] != 4) continue;
        for (j = 0; j < nmaps; j++) if (j != k && (v->ptype[j] == 1 || v->ptype[j] == 2) && mapnum[j] == mapnum[k]) phys = j;
        if (phys == 4) { v->ptype[k] = 0; continue; }       /* the partition it lies on */
        for (i = 0; i < np && pnum[i] != mapnum[k]; i++) ;
        if (v->ptype[k] == 3 && udf_vat(v, phys, pst[i], plen[i])) {
            logf("fat32: CD drive %x: UDF virtual partition without a VAT\r\n", v->drive, 0, 0);
            v->ptype[k] = 0;
        }
        if (v->ptype[k] == 4) {                             /* the metadata file's File Entry */
            u32 fe = udf_psn(v, phys, *(u32 *)(maps[k] + 40), &cnt);
            if (fe == UDF_BAD || (!udf_tag(v, fe, 261) && !udf_tag(v, fe, 266))) { v->ptype[k] = 0; continue; }
            v->metafe = fe | phys << 30;
        }
    }
    if (fsdref >= 4 || !v->ptype[fsdref]) {
        logf("fat32: CD drive %x: UDF partition map not supported\r\n", v->drive, 0, 0);
        v->udf = 0;
        return -1;
    }
    if ((k = udf_psn(v, fsdref, fsdblk, &cnt)) == UDF_BAD || !(s = udf_tag(v, k, 256))) {
        logf("fat32: CD drive %x: UDF without file set\r\n", v->drive, 0, 0);
        v->udf = 0;
        return -1;
    }
    rootblk = *(u32 *)(s + 404);
    rootref = *(u16 *)(s + 408);
    if (rootref >= 4 || (k = udf_psn(v, rootref, rootblk, &cnt)) == UDF_BAD) { v->udf = 0; return -1; }
    s = cd_sector(v, k);
    if (!s || (*(u16 *)s != 261 && *(u16 *)s != 266)) { v->udf = 0; return -1; }
    v->root = k | (u32)rootref << 30;
    v->rootsize = *(u32 *)(s + 60) ? 0xFFFFFFFFUL : *(u32 *)(s + 56);
    v->blocks = pend;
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
    if (adt > 2) return -1;
    for (;;) {
        u32 typ, rec;
        static const u8 adsz[3] = { 8, 16, 20 };           /* short, long, extended descriptors */
        if (p + adsz[adt] > end) return -1;
        len = *(u32 *)(s + p);
        typ = len >> 30;
        len &= 0x3FFFFFFFUL;
        rec = len;
        if (adt == 2) {                                     /* extended: recorded length, location at +12 */
            rec = *(u32 *)(s + p + 4) & 0x3FFFFFFFUL;
            blk = *(u32 *)(s + p + 12);
            ref = *(u16 *)(s + p + 16);
        } else {
            blk = *(u32 *)(s + p + 4);
            if (adt) ref = *(u16 *)(s + p + 8);
        }
        p += adsz[adt];
        if (!len) return -1;
        if (ref >= 4 || !v->ptype[ref]) return -1;
        if (typ == 3) {                                     /* the descriptors go on elsewhere */
            u32 c, ps = udf_psn(v, ref, blk, &c);
            if (++hops > 64 || ps == UDF_BAD || !(s = udf_tag(v, ps, 258))) return -1;
            p = 24;
            end = 24 + *(u32 *)(s + 20);
            if (end > 2048) return -1;
            continue;
        }
        if (pos < base + len) {
            u32 off = pos - base;
            u32 c;
            *run = len - off;
            if (typ) return 1;
            if (off >= rec) return 1;                       /* past the recorded part: zeros */
            if (*run > rec - off) *run = rec - off;
            *sec = udf_psn(v, ref, blk + off / 2048, &c);
            if (*sec == UDF_BAD) return -1;
            if (v->ptype[ref] != 1 && *run > c * 2048 - off % 2048) *run = c * 2048 - off % 2048;   /* to the block's (packet's) end */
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

static void cd_srch_drop(struct cdvol *v);

/* the last session's start, from the table of contents (READ TOC, format 1: session
   information) through WINDISK's packet command finds a multisession disc's
   newest volume; 0 when the drive cannot tell (one session, a DVD, a WINDISK without it) */
static u32 cd_lastsession(struct cdvol *v);

/* ---- audio CDs: each track a WAV file (44-byte header, then the track's 44.1 kHz 16-bit
   stereo samples, 2352 bytes a sector, read with READ CD through WINDISK's packet command).
   Windows NT's CDFS shows .CDA stubs for its CD player; WfW's MCI plays tracks by number,
   so the tracks themselves are of more use: COPY E:\TRACK01.WAV, a WAV editor. A disc is an
   audio CD when READ TOC (format 0) shows only audio tracks (control bit 2 clear). ---- */
static int cd_audio(struct cdvol *v)
{
    static u8 toc[4 + 100 * 8];
    u8 cdb[12];
    u32 n, k, lead = 0;
    mset(cdb, 0, sizeof(cdb));
    cdb[0] = 0x43;                                      /* READ TOC, format 0, LBA */
    cdb[7] = (u8)(sizeof(toc) >> 8); cdb[8] = (u8)sizeof(toc);
    mset(toc, 0, sizeof(toc));
    if (wd_cd_command(v->h, cdb, toc, sizeof(toc), 0)) return 0;
    n = (((u32)toc[0] << 8 | toc[1]) - 2) / 8;
    if (n > 100) n = 100;
    v->ntrk = 0;
    for (k = 0; k < n; k++) {
        const u8 *d = toc + 4 + k * 8;
        u32 lba = (u32)d[4] << 24 | (u32)d[5] << 16 | (u32)d[6] << 8 | d[7];
        if (d[2] == 0xAA) { lead = lba; continue; }
        if (d[1] & 4) return 0;                         /* a data track: not an audio CD */
        if (v->ntrk < 99) { v->tno[v->ntrk] = d[2]; v->tstart[v->ntrk] = lba; v->ntrk++; }
    }
    if (!v->ntrk || !lead) return 0;
    for (k = 0; k < v->ntrk; k++) {
        u32 end = k + 1 < v->ntrk ? v->tstart[k + 1] : lead;
        v->tlen[k] = end > v->tstart[k] ? end - v->tstart[k] : 0;
    }
    v->audio = 1;
    return 1;
}

/* the 44-byte WAV header of a track of n sectors */
static void cd_wavhdr(u32 n, u8 *h)
{
    u32 data = n * 2352;
    mset(h, 0, 44);
    mcpy(h, "RIFF", 4); *(u32 *)(h + 4) = 36 + data; mcpy(h + 8, "WAVEfmt ", 8);
    *(u32 *)(h + 16) = 16; *(u16 *)(h + 20) = 1; *(u16 *)(h + 22) = 2;     /* PCM, stereo */
    *(u32 *)(h + 24) = 44100; *(u32 *)(h + 28) = 176400; *(u16 *)(h + 32) = 4; *(u16 *)(h + 34) = 16;
    mcpy(h + 36, "data", 4); *(u32 *)(h + 40) = data;
}

static u32 cd_lastsession(struct cdvol *v)
{
    u8 cdb[12], toc[12];
    u32 lba;
    mset(cdb, 0, sizeof(cdb));
    mset(toc, 0, sizeof(toc));
    cdb[0] = 0x43;                                      /* READ TOC/PMA/ATIP */
    cdb[2] = 1;                                         /* format 1: multisession information */
    cdb[8] = sizeof(toc);
    if (wd_cd_command(v->h, cdb, toc, sizeof(toc), 0)) return 0;
    if (toc[3] <= 1) return 0;                          /* the last session number: one session */
    lba = (u32)toc[8] << 24 | (u32)toc[9] << 16 | (u32)toc[10] << 8 | toc[11];
    return lba < 0x00400000UL ? lba : 0;                /* within a CD (8 GB at most): else not trusted */
}

/* the disc there and its volume read; 0 or an error */
static int cd_ready(struct cdvol *v)
{
    int m = wd_cd_media(v->h), chg, pvd = 0, nsr = 0, jol = 0, pass;
    u32 lba, iblocks = 0, iroot = 0, irootsize = 0, jroot = 0, jrootsize = 0;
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
    v->joliet = 0;
    cd_drop(v);
    udf_free(v);
    v->hdir = 0xFFFFFFFFUL;                                        /* the old disc's sparing table, VAT */
    cd_srch_drop(v);                                    /* searches of the old disc end */
    /* the volume recognition sequence from sector 16 of the last session (a multisession
       CD-R's newest volume is there; the first session when that has none): ISO 9660
       descriptors (CD001), then for UDF BEA01, NSR02 / NSR03, TEA01. A supplementary
       descriptor with a Joliet escape sequence (%/@, %/C, %/E: UCS-2 levels 1-3) gives the
       Unicode directory tree, read in place of the primary one. */
    v->session = cd_lastsession(v);
    v->audio = 0;
    if (cd_audio(v)) {                                  /* an audio CD: its tracks as WAV files */
        v->root = 0; v->rootsize = v->ntrk; v->blocks = v->tstart[v->ntrk - 1] + v->tlen[v->ntrk - 1];
        mcpy(v->label, "AUDIO_CD   ", 11);
        v->mchg = chg; v->valid = 1;
        cd_stat(v);
        logf("fat32: CD drive %x: audio CD, %x tracks, %x sectors\r\n", v->drive, v->ntrk, v->blocks);
        return 0;
    }
    for (pass = 0; pass < 2 && !pvd && !nsr; pass++) {
        u32 base = pass ? 0 : v->session;
        if (pass && !v->session) break;
        for (lba = base + 16; lba < base + 64; lba++) {
            u8 *s = cd_sector(v, lba);
            if (!s) {
                if (base) break;                        /* the last session's descriptors do not read */
                logf("fat32: CD drive %x: sector %x not read\r\n", v->drive, lba, 0);
                return E_NOTREADY;
            }
            if (!mcmp_(s + 1, "CD001", 5)) {
                if (s[0] == 1 && !pvd) {                /* primary */
                    int k;
                    pvd = 1;
                    iblocks = *(u32 *)(s + 80);
                    iroot = *(u32 *)(s + 156 + 2);
                    irootsize = *(u32 *)(s + 156 + 10);
                    mset(ilabel, ' ', 11);
                    for (k = 0; k < 11 && s[40 + k] && s[40 + k] != ' '; k++) ilabel[k] = s[40 + k];
                } else if (s[0] == 2 && !jol && s[88] == '%' && s[89] == '/' && (s[90] == '@' || s[90] == 'C' || s[90] == 'E')) {
                    jol = 1;                            /* Joliet */
                    jroot = *(u32 *)(s + 156 + 2);
                    jrootsize = *(u32 *)(s + 156 + 10);
                }
                continue;
            }
            if (!mcmp_(s + 1, "NSR02", 5) || !mcmp_(s + 1, "NSR03", 5)) { nsr = 1; continue; }
            if (!mcmp_(s + 1, "BEA01", 5) || !mcmp_(s + 1, "TEA01", 5) || !mcmp_(s + 1, "BOOT2", 5) ||
                !mcmp_(s + 1, "CDW02", 5)) continue;
            break;
        }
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
    v->root = jol ? jroot : iroot;
    v->rootsize = jol ? jrootsize : irootsize;
    v->joliet = (u8)jol;
    mcpy(v->label, ilabel, 11);
    v->mchg = chg;
    v->valid = 1;
    cd_stat(v);
    logf("fat32: CD drive %x: volume %x blocks, root at %x", v->drive, v->blocks, v->root);
    logf(" (Joliet %x, session at %x)\r\n", (u32)jol, v->session, 0);
    return 0;
}

/* the long name of the entry cd_next returned last (the long-name API, lfn.c) */
static struct lname cdln;

/* ISO 9660 name (len bytes, "NAME.EXT;1"; Joliet: UCS-2 big-endian) -> FCB name (an alias
   when it does not fit 8.3) and the long name in ln */
static int iso_name(const u8 *n, int len, int joliet, u8 *out, struct lname *ln)
{
    static u8 asc[LMAX + 1];
    int k, cnt = 0;
    mset(out, ' ', 11);
    ln->n = 0;
    if (len == 1 && n[0] == 0) { out[0] = '.'; ln->c[0] = '.'; ln->n = 1; return 1; }
    if (len == 1 && n[0] == 1) { out[0] = out[1] = '.'; ln->c[0] = ln->c[1] = '.'; ln->n = 2; return 1; }
    for (k = 0; k + (joliet ? 1 : 0) < len && cnt < LMAX; k += joliet ? 2 : 1) {
        u16 c = (u16)(joliet ? (u16)n[k] << 8 | n[k + 1] : oem2u(n[k]));
        if (c == ';') break;                                /* the version */
        ln->c[cnt] = c;
        asc[cnt] = (u8)(c < 0x80 ? c : 0xFF);
        cnt++;
    }
    if (cnt && ln->c[cnt - 1] == '.') cnt--;
    ln->n = cnt;
    return fcb_make(asc, cnt, out);
}

/* a UDF dstring (compression ID 8: 8-bit, 16: UCS-2 big-endian) -> the long name */
static void udf_lname(const u8 *d, int len, struct lname *ln)
{
    int k, n = 0;
    if (len >= 1 && (d[0] == 8 || d[0] == 254)) for (k = 1; k < len && n < LMAX; k++) ln->c[n++] = d[k];
    else if (len >= 1 && (d[0] == 16 || d[0] == 255)) for (k = 1; k + 1 < len && n < LMAX; k += 2) ln->c[n++] = (u16)((u16)d[k] << 8 | d[k + 1]);
    ln->n = n;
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
        u32 lfi, liu, blk, ref, sec, cnt;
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
        udf_lname(nm, (int)lfi, &cdln);
        blk = *(u32 *)(fid + 24);
        ref = *(u16 *)(fid + 28);
        if (ref >= 4 || (sec = udf_psn(v, ref, blk, &cnt)) == UDF_BAD) continue;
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

/* the audio CD's root: entry *off is track *off */
static int cd_audnext(struct cdvol *v, u32 *off, struct cdent *e)
{
    u32 k = *off, n;
    if (k >= v->ntrk) return 0;
    (*off)++;
    n = v->tno[k];
    mcpy(e->name, "TRACK", 5);
    e->name[5] = (u8)('0' + n / 10); e->name[6] = (u8)('0' + n % 10); e->name[7] = ' ';
    mcpy(e->name + 8, "WAV", 3);
    cdln.c[0] = 'T'; cdln.c[1] = 'r'; cdln.c[2] = 'a'; cdln.c[3] = 'c'; cdln.c[4] = 'k';
    cdln.c[5] = e->name[5]; cdln.c[6] = e->name[6];
    cdln.c[7] = '.'; cdln.c[8] = 'w'; cdln.c[9] = 'a'; cdln.c[10] = 'v'; cdln.n = 11;
    e->lba = k;
    e->size = v->tlen[k] >= (0xFFFFFFFFUL - 44) / 2352 ? 0xFFFFFFFFUL : 44 + v->tlen[k] * 2352;
    e->time = 0x00210000UL;                             /* 1980-01-01 */
    e->attr = A_RO;
    return 1;
}

/* n bytes at byte pos of track k's WAV file */
static int cd_audread(struct cdvol *v, u32 k, u32 pos, u8 *buf, u32 n, u32 *done)
{
    *done = 0;
    while (n) {
        u32 sec, off, cnt, chunk;
        if (pos < 44) {
            u8 h[44];
            cd_wavhdr(v->tlen[k], h);
            chunk = 44 - pos < n ? 44 - pos : n;
            mcpy(buf, h + pos, chunk);
        } else {
            sec = v->tstart[k] + (pos - 44) / 2352;
            off = (pos - 44) % 2352;
            if (sec >= v->tstart[k] + v->tlen[k]) break;
            if (!(cbv == (void *)&v->audio && sec >= cbstart && sec < cbstart + cbcount)) {
                u8 cdb[12];
                cnt = v->tstart[k] + v->tlen[k] - sec;
                if (cnt > BOUNCE / 2352) cnt = BOUNCE / 2352;           /* 27 sectors */
                mset(cdb, 0, sizeof(cdb));
                cdb[0] = 0xBE; cdb[1] = 1 << 2;                         /* READ CD, CD-DA */
                cdb[2] = (u8)(sec >> 24); cdb[3] = (u8)(sec >> 16); cdb[4] = (u8)(sec >> 8); cdb[5] = (u8)sec;
                cdb[8] = (u8)cnt; cdb[9] = 0x10;                        /* user data: 2352 bytes */
                bb = 0; cbv = 0;
                if (wd_cd_command(v->h, cdb, bounce, cnt * 2352, 0)) return E_GENERAL;
                st.secread += cnt * 4;
                cbv = (void *)&v->audio; cbstart = sec; cbcount = cnt;  /* the buffer: audio sectors */
            }
            chunk = (cbstart + cbcount - sec) * 2352 - off;
            if (chunk > n) chunk = n;
            mcpy(buf, bounce + (sec - cbstart) * 2352 + off, chunk);
        }
        buf += chunk; pos += chunk; n -= chunk; *done += chunk;
    }
    return 0;
}

/* the directory record at byte *off of the extent (lba, size), past the padding at sector
   ends; 0 at the end (or a read error: *err). Valid until the next sector read. */
static u8 *iso_rec(struct cdvol *v, u32 lba, u32 size, u32 *off, int *err)
{
    while (*off < size) {
        u8 *s = cd_sector(v, lba + *off / 2048), *r;
        if (!s) { *err = E_NOTREADY; return 0; }
        r = s + *off % 2048;
        if (!r[0] || *off % 2048 + r[0] > 2048) { *off = (*off / 2048 + 1) * 2048; continue; }
        return r;
    }
    return 0;
}

/* directory record at byte offset *off of the extent (lba, size); 1 found (off advanced), 0 end.
   Its long name in cdln. A file recorded in several extents (flag 80h on all but the last
   record, as for files over 4 GB on DVDs) is one entry; its extents
   are read as one while they follow each other on the disc (as mastering tools write them). */
static int cd_next(struct cdvol *v, u32 lba, u32 size, u32 *off, struct cdent *e, int *err)
{
    static u8 rec[256];
    u8 *r;
    if (v->audio) { *err = 0; (void)lba; (void)size; return cd_audnext(v, off, e); }
    if (v->udf) return udf_next(v, lba, size, off, e, err);
    *err = 0;
    while ((r = iso_rec(v, lba, size, off, err)) != 0) {
        mcpy(rec, r, r[0]);
        *off += rec[0];
        if (rec[25] & 4) continue;                      /* associated file */
        if (!iso_name(rec + 33, rec[32], v->joliet, e->name, &cdln)) continue;
        if (lba == v->root && e->name[0] == '.') continue;  /* no "." / ".." in the root */
        e->lba = *(u32 *)(rec + 2);
        e->size = *(u32 *)(rec + 10);
        e->time = iso_time(rec + 18);
        e->attr = (u8)(A_RO | ((rec[25] & 2) ? A_DIR : 0) | ((rec[25] & 1) ? A_HID : 0));
        if (rec[25] & 0x80) {                           /* more extents of this file follow */
            u32 next = e->lba + (e->size + 2047) / 2048;
            int contig = 1;
            for (;;) {
                u32 o2 = *off, xl, xs;
                u8 *r2 = iso_rec(v, lba, size, &o2, err), fl;
                int k;
                if (!r2 || r2[32] != rec[32]) break;
                for (k = 0; k < rec[32] && r2[33 + k] == rec[33 + k]; k++) ;
                if (k < rec[32]) break;                 /* another name: the extents ended early */
                xl = *(u32 *)(r2 + 2); xs = *(u32 *)(r2 + 10); fl = r2[25];
                *off = o2 + r2[0];
                if (xl != next) contig = 0;
                if (contig) {
                    e->size = e->size + xs < e->size ? 0xFFFFFFFFUL : e->size + xs;
                    next = xl + (xs + 2047) / 2048;
                }
                if (!(fl & 0x80)) break;
            }
            if (*err) return 0;
        }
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
        /* from where the last name was found in this directory, then from its start up to
           there (XCOPY and the like look up names in directory order: each one found at
           once, not after reading the directory from its beginning) */
        {
            u32 start = v->hdir == lba && v->hoff < size ? v->hoff : 0, at;
            int pass;
            for (pass = 0; pass < 2 && !found; pass++) {
                off = pass ? 0 : start;
                if (pass && !start) break;
                for (at = off; cd_next(v, lba, size, &off, e, &err); at = off) {
                    if (pass && at >= start) break;
                    if (match(want, e->name)) { found = 1; v->hdir = lba; v->hoff = at; break; }
                }
                if (err) return err;
            }
        }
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
    if (v->audio) {                                     /* a track of an audio CD */
        r = cd_audread(v, f->lba, pos, buf, n, &done);
        n = done;
    }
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
            /* from the transfer buffer when the last read brought this sector in; else read,
               and for small reads on to CDRA bytes of the extent (MS-DOS programs reading a
               CD a few hundred bytes at a time: a drive command per 32 KB, not per request).
               The buffer is also FAT's read cache (file_rw): whoever fills it takes it. */
            if (!(cbv == v && sec >= cbstart && sec < cbstart + cbcount)) {
                u32 ext = t == 0 && v->udf ? run : f->size - pos;     /* bytes of this extent from pos */
                cnt = (off + want + 2047) / 2048;
                if (cnt < CDRA / 2048) {
                    u32 more = (off + ext + 2047) / 2048;
                    cnt = more < CDRA / 2048 ? more : CDRA / 2048;
                }
                if (cnt > BOUNCE / 2048) cnt = BOUNCE / 2048;
                bb = 0; cbv = 0;
                if (wd_blk_io(v->h, sec * 4, 0, cnt * 4, bounce, 0)) { r = E_NOTREADY; break; }
                st.secread += cnt * 4;
                cbv = v; cbstart = sec; cbcount = cnt;
            }
            chunk = (cbstart + cbcount - sec) * 2048 - off;
            if (chunk > want) chunk = want;
            mcpy(buf + done, bounce + (sec - cbstart) * 2048 + off, chunk);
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

/* search contexts: a context is a directory (its extent), shared by every search of it;
   the key in the DTA says which context, its generation and where the next record is:
   context (6 bits) << 26 | generation (5 bits) << 21 | byte offset (21 bits). A context
   handed to another directory since (the least recently used one goes) has a new
   generation: the old search ends ("no more files"), never continues in that directory.
   FFFFFFFFh: no more (context 63 is not used, so no key is FFFFFFFFh). */
#define NCDSRCH 63
#define CDKEY(ctx, gen, off) ((u32)(ctx) << 26 | (u32)(gen) << 21 | (off))
struct cdsrch { struct cdvol *v; u32 lba, size, use; u8 gen; };
static struct cdsrch cds[NCDSRCH];
static u32 cdsnext;                 /* use counter */

/* a disc change: the drive's contexts are taken back (new generation at their next use) */
static void cd_srch_drop(struct cdvol *v)
{
    int i;
    for (i = 0; i < NCDSRCH; i++) if (cds[i].v == v) { cds[i].v = 0; cds[i].use = 0; }
}

/* the context for directory lba on v: its own, else the least recently used */
static int cd_ctx(struct cdvol *v, u32 lba, u32 size)
{
    int i, best = 0;
    for (i = 0; i < NCDSRCH; i++)
        if (cds[i].v == v && cds[i].lba == lba && cds[i].size == size) { cds[i].use = ++cdsnext; return i; }
    for (i = 1; i < NCDSRCH; i++) if (cds[i].use < cds[best].use) best = i;
    cds[best].v = v; cds[best].lba = lba; cds[best].size = size;
    cds[best].gen = (u8)((cds[best].gen + 1) & 31);
    cds[best].use = ++cdsnext;
    return best;
}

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
        *(u32 *)(se + 13) = CDKEY(ctx, s->gen, 1);
        return 0;
    }
    while (cd_next(s->v, s->lba, s->size, &off, &e, &err)) {
        if ((e.attr & (A_HID | A_DIR)) & ~attr) continue;
        if (!match(se + 1, e.name)) continue;
        if (off >= 1UL << 21) break;                    /* past what a key holds (2 MB of directory) */
        *(u32 *)(se + 13) = CDKEY(ctx, s->gen, off);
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
        ctx = cd_ctx(v, e.lba, e.size);
        r = cd_find(ir, &cds[ctx], se, 0, ctx);
        return leave(ir, r == E_NOMORE ? E_NOFILE : r);
    } else {
        u32 key = *(u32 *)(se + 13);
        int ctx = (int)(key >> 26);
        if (key == 0xFFFFFFFFUL || ctx >= NCDSRCH || cds[ctx].v != v || cds[ctx].gen != ((key >> 21) & 31))
            return leave(ir, E_NOMORE);
        cds[ctx].use = ++cdsnext;
        return leave(ir, cd_find(ir, &cds[ctx], se, key & 0x1FFFFFUL, ctx));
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
    if (!(cdcmem = vmm_alloc(NCDC * 2048))) { vmm_temp_v86_free(); return; }
    for (i = 0; i < NCDC; i++) cdc[i].data = cdcmem + i * 2048;
    /* MSCDEX: its drives (1501h: 5 bytes each, at most 130) and their letters (150Dh) */
    mset(&r, 0, sizeof(r)); r.eax = 0x1501; r.es = la >> 4; r.ebx = la & 15; v86_int(vm, client, 0x2F, &r);
    mset(&r, 0, sizeof(r)); r.eax = 0x150D; r.es = la >> 4; r.ebx = (la & 15) + 0xA0; v86_int(vm, client, 0x2F, &r);
    for (i = 0; i < n && ndrv < NCDDRV; i++) {
        u8 sub = p[i * 5], letter = p[0xA0 + i];
        u32 fp = *(u32 *)(p + i * 5 + 1);
        u8 *hdr = (u8 *)(hi + (fp >> 16) * 16 + (fp & 0xFFFF));
        struct bdd *b;
        struct cdvol *v;
        if (letter >= 26 || mcmp_(hdr + 10, "WINCD001", 8)) continue;
        if (wd_cd_lookup(sub, &info)) { logf("fat32: CD %x: WINDISK has no unit %x\r\n", letter, sub, 0); continue; }
        if (start[letter] != 0xFFFFFFFFUL) continue;
        v = vmm_alloc(sizeof(*v));
        if (!v) break;
        v->magic = CDMAGIC;
        v->h = info.handle;
        v->drive = letter;
        if (!(b = standin("FAT32CD"))) { vmm_free(v); logf("fat32: CD %x: BlockDev refused\r\n", letter, 0, 0); continue; }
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

/* ---- the long-name API (lfn.c) on CD/DVD drives: read only ----
   Paths are resolved here by long names (Joliet, UDF, ISO 9660 level 2) or by their 8.3
   aliases; open, CD and attributes go on to IFSMGR as the 8.3 call with the alias path,
   as for the FAT drives. Calls that would write get "access denied". */
static struct cdvol *cdvol_of(int drive)
{
    return drive >= 0 && drive < 26 && cdv[drive] && cdv[drive]->magic == CDMAGIC ? cdv[drive] : 0;
}

struct cpath {
    struct cdent e;             /* the last component (exists: 1, 2 = a directory itself / the root) */
    int exists;
    u32 dlba, dsize;            /* the directory holding it */
    struct lname name, lname;   /* as given; on the disc */
    char sp[LPMAX + 16], lp[LPMAX + 16];
    int spd, lpd;
};
static struct cpath cpa;

/* does entry e (long name cdln) answer the name nm (a long name, or the alias) */
static int cd_is(const struct cdent *e, const struct lname *nm)
{
    struct lname sn;
    char s[13];
    int i;
    if (leq(nm, &cdln)) return 1;
    dotname(e->name, s);
    for (i = 0; s[i]; i++) sn.c[i] = oem2u((u8)s[i]);
    sn.n = i;
    return leq(nm, &sn);
}

/* resolve the absolute path full on CD volume v; 0, E_NOPATH, E_NOFILE, an error */
static int cwalk(struct cdvol *v, int drive, const char *full, struct cpath *p, int wild)
{
    u32 dl[64], ds[64], lba = v->root, size = v->rootsize;
    int sl[64], ll[64], depth = 0, slen = 2, llen = 2, err;
    const char *s = full, *q;
    char nm[LMAX + 2];
    p->sp[0] = p->lp[0] = (char)('A' + drive); p->sp[1] = p->lp[1] = ':'; p->sp[2] = p->lp[2] = 0;
    p->exists = 2; p->e.lba = lba; p->e.size = size; p->e.attr = A_DIR | A_RO; p->e.time = 0;
    p->dlba = lba; p->dsize = size; p->name.n = 0;
    for (;;) {
        int n, last;
        u32 off = 0;
        while (*s == '\\' || *s == '/') s++;
        if (!*s) break;
        for (q = s; *q && *q != '\\' && *q != '/'; q++) ;
        n = (int)(q - s);
        while (*q == '\\' || *q == '/') q++;
        last = !*q;
        if (n == 1 && s[0] == '.') { s += n; continue; }
        if (n == 2 && s[0] == '.' && s[1] == '.') {
            if (depth) { depth--; lba = dl[depth]; size = ds[depth]; slen = sl[depth]; llen = ll[depth]; p->sp[slen] = 0; p->lp[llen] = 0; }
            p->exists = 2; p->e.lba = lba; p->e.size = size; p->e.attr = A_DIR | A_RO; p->dlba = lba; p->dsize = size;
            s += n;
            continue;
        }
        while (n && (s[n - 1] == ' ' || s[n - 1] == '.')) n--;
        if (!n || n > LMAX || lfrom(s, n, &p->name) || !lvalid(&p->name)) return last ? E_NOFILE : E_NOPATH;
        p->dlba = lba; p->dsize = size; p->spd = slen; p->lpd = llen;
        if (lhaswild(&p->name)) {
            if (!last || !wild) return last ? E_NOFILE : E_NOPATH;
            p->exists = 0;
            return 0;
        }
        p->exists = 0;
        while (cd_next(v, lba, size, &off, &p->e, &err)) if (cd_is(&p->e, &p->name)) { p->exists = 1; break; }
        if (err) return err;
        if (p->exists) {
            char sh[13];
            p->lname = cdln;
            dotname(p->e.name, sh);
            lto(&cdln, nm, sizeof(nm));
            if ((slen = lapp(p->sp, slen, sh)) < 0 || (llen = lapp(p->lp, llen, nm)) < 0) return E_NOPATH;
        }
        if (last) return 0;
        if (!p->exists || !(p->e.attr & A_DIR) || depth >= 64) return E_NOPATH;
        dl[depth] = lba; ds[depth] = size; sl[depth] = p->spd; ll[depth] = p->lpd; depth++;
        lba = p->e.lba; size = p->e.size;
        s = q;
    }
    p->spd = slen; p->lpd = llen;
    if (!depth) { p->sp[2] = '\\'; p->sp[3] = 0; p->lp[2] = '\\'; p->lp[3] = 0; }
    return 0;
}

/* a CD entry as a FAT directory entry, for lfill */
static void cd_dent(const struct cdent *e, struct dent *d)
{
    mset(d, 0, sizeof(*d));
    mcpy(d->name, e->name, 11);
    d->attr = e->attr;
    d->size = e->size;
    d->time = (u16)e->time; d->date = (u16)(e->time >> 16);
    d->ctime = d->time; d->cdate = d->date; d->adate = d->date;
}

/* the next match of search s (a CD one); 0, E_NOMORE, an error */
static int cd_lsnext(struct lsrch *s, u8 *fd, int dosfmt, int *lossy)
{
    struct cdent e;
    struct dent d;
    struct lname sn;
    int err;
    char sh[13];
    while (cd_next((struct cdvol *)s->cv, s->clba, s->csize, &s->coff, &e, &err)) {
        int i;
        if ((e.attr & (A_HID | A_SYS | A_DIR)) & ~s->cl) continue;
        if ((e.attr & s->ch) != s->ch) continue;
        dotname(e.name, sh);
        for (i = 0; sh[i]; i++) sn.c[i] = oem2u((u8)sh[i]);
        sn.n = i;
        if (!lmatch(&s->pat, &cdln, &sn, e.name)) continue;
        cd_dent(&e, &d);
        *lossy = lfill(fd, &d, &cdln, dosfmt);
        return 0;
    }
    return err ? err : E_NOMORE;
}

/* a path call (sub: 71xxh's low byte) on CD drive v; DS:DX/DS:SI already in full; the error */
static int cd_lfn(u32 vm, u32 *client, u8 sub, int drive, struct cdvol *v, const char *full, u8 *esdi)
{
    struct v86regs r;
    int err, k, wild = sub == 0x4E || sub == 0x60;
    if (sub == 0x39 || sub == 0x3A || sub == 0x41 || sub == 0x56) return E_ACCESS;   /* read only */
    vmm_sem_wait(fsdsem);
    err = cd_ready(v);
    if (!err) err = cwalk(v, drive, full, &cpa, wild);
    if (!err && sub == 0x4E) {                              /* FINDFIRST */
        struct lsrch *s;
        int best = 0, i, lossy = 0;
        if (cpa.exists == 2 && !cpa.name.n) { vmm_sem_signal(fsdsem); return E_NOFILE; }
        for (i = 0; i < NLS; i++) if (!lsr[i].v && !lsr[i].cv) { best = i; break; } else if (lsr[i].use < lsr[best].use) best = i;
        s = &lsr[best];
        s->vm = vm; s->use = ++lsuse; s->v = 0; s->cv = v;
        s->clba = cpa.dlba; s->csize = cpa.dsize; s->coff = 0;
        s->cl = (u8)CCX(client); s->ch = (u8)(CCX(client) >> 8);
        s->pat = cpa.name;
        err = cd_lsnext(s, esdi, CSI(client) == 1, &lossy);
        vmm_sem_signal(fsdsem);
        if (err) { s->cv = 0; return err == E_NOMORE ? E_NOFILE : err; }
        SETW(client, 7, LSH(best)); SETW(client, 6, lossy);
        return 0;
    }
    vmm_sem_signal(fsdsem);
    if (err) return err;
    if (sub == 0x60) {                                      /* TRUENAME: 0 full, 1 short, 2 long */
        u8 cl = (u8)CCX(client);
        char *src = cl == 1 ? cpa.sp : cpa.lp;
        if (cl > 2) return E_INVFN;
        if (!cpa.exists) {
            char o[LMAX + 2];
            if (cl == 1 && !lhaswild(&cpa.name)) return E_NOFILE;
            lto(&cpa.name, o, sizeof(o));
            lapp(src, cl == 1 ? cpa.spd : cpa.lpd, o);
        }
        for (k = 0; src[k] && k < LPMAX; k++) esdi[k] = (u8)src[k];
        esdi[k] = 0;
        return 0;
    }
    if (!cpa.exists) return sub == 0x3B ? E_NOPATH : (sub == 0x6C && (CDX(client) & 0x10)) ? E_ACCESS : E_NOFILE;
    mset(&r, 0, sizeof(r));
    if (sub == 0x6C) {                                      /* open: by the alias, through IFSMGR */
        if (cpa.exists == 2 || (cpa.e.attr & A_DIR)) return E_ACCESS;
        r.eax = 0x6C00; r.ebx = CBX(client) & 0x60FF; r.ecx = CCX(client); r.edx = CDX(client) & 0xFF;
        if ((err = lcall(vm, client, &r, cpa.sp, 1)) != 0) return err;
        SETW(client, 7, r.eax); SETW(client, 6, r.ecx);
        return 0;
    }
    if (sub == 0x43) {
        u8 bl = (u8)CBX(client);
        u16 t = (u16)cpa.e.time, dt = (u16)(cpa.e.time >> 16);
        switch (bl) {
        case 0: SETW(client, 6, cpa.e.attr); return 0;
        case 2: SETW(client, 7, cpa.e.size); SETW(client, 5, cpa.e.size >> 16); return 0;
        case 4: SETW(client, 6, t); SETW(client, 0, dt); return 0;
        case 6: SETW(client, 0, dt); return 0;
        case 8: SETW(client, 6, t); SETW(client, 0, dt); SETW(client, 1, 0); return 0;
        }
        return bl & 1 ? E_ACCESS : E_INVFN;                 /* the odd ones set */
    }
    if (sub == 0x3B) {                                      /* CD: by the alias path, through IFSMGR */
        if (!(cpa.e.attr & A_DIR)) return E_NOPATH;
        r.eax = 0x3B00;
        return lcall(vm, client, &r, cpa.sp, 0);
    }
    return E_INVFN;
}

/* 7147h on a CD drive: the current directory (MS-DOS's, in aliases) in long names */
static int cd_pwd(int drive, struct cdvol *v, const char *full, u8 *out)
{
    int err, k;
    vmm_sem_wait(fsdsem);
    err = cd_ready(v);
    if (!err) err = cwalk(v, drive, full, &cpa, 0);
    vmm_sem_signal(fsdsem);
    if (err) return err;
    for (k = 0; cpa.lp[3 + k] && k < LPMAX; k++) out[k] = (u8)cpa.lp[3 + k];
    out[k] = 0;
    return 0;
}
