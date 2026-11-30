/* fat32cpl.c - FAT32.CPL: Control Panel applet "32-bit File System", the status of
   FAT32.386 (the FAT32 file system driver for WfW 3.11). Asks the VxD through its
   PM API (device 3F32h, INT 2Fh AX=1684h): AX=0 version, AX=1 status to ES:DI. */
#include <windows.h>
#include <string.h>
#include "fat32cpl.h"

#define CPL_INIT 1
#define CPL_GETCOUNT 2
#define CPL_INQUIRE 3
#define CPL_DBLCLK 5
typedef struct { int idIcon, idName, idInfo; LONG lData; } CPLINFO;

/* the status block of FAT32.386 (fat32.c: struct fstat) */
#pragma pack(1)
struct dstat { BYTE state, fat, unit, spcshift; DWORD start, total, freec, opens; };
struct fstat {
    WORD ver, size;
    BYTE ifsok, swapdrive, swapstate, debug;
    DWORD swapkb;
    DWORD requests, secread, secwritten, hits, misses, errors;
    struct dstat d[26];
};
#pragma pack()

static HINSTANCE hinst;
static struct fstat st;

static void (FAR *vxd_entry(void))(void)
{
    void (FAR *e)(void) = 0;
    _asm {
        push di
        push es
        mov ax, 1684h
        mov bx, 3F32h
        xor di, di
        mov es, di
        int 2Fh
        mov word ptr e, di
        mov word ptr e + 2, es
        pop es
        pop di
    }
    return e;
}

/* 0 = no driver, else bytes read */
static int get_status(void)
{
    void (FAR *e)(void) = vxd_entry();
    struct fstat FAR *p = &st;
    unsigned sz = sizeof(st), n = 0;
    if (!e) return 0;
    _fmemset(p, 0, sizeof(st));
    _asm {
        push di
        push es
        mov ax, 1
        mov cx, sz
        les di, p
        call dword ptr e
        jnc done
        xor ax, ax
    done:
        mov n, ax
        pop es
        pop di
    }
    return (int)n;
}

/* "1,234,567" */
static void commas(char *out, DWORD v)
{
    char tmp[16];
    int i = 0, k = 0, n;
    do { tmp[i++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (n = i; n--; ) {
        out[k++] = tmp[n];
        if (n && n % 3 == 0) out[k++] = ',';
    }
    out[k] = 0;
}

static DWORD mb(DWORD clusters, int shift)
{
    /* clusters of 512 << shift bytes, in MB */
    return shift >= 11 ? clusters << (shift - 11) : clusters >> (11 - shift);
}

static const char *why(int s)
{
    switch (s) {
    case DS_MOUNTED: return "32-bit (FAT32.386)";
    case DS_MAPPED: return "not mounted (open files at start?)";
    case DS_IFSMGR: return "taken by VFAT.386 or MS-DOS";
    case DS_NOBD: return "no 32-bit disk access for its disk";
    case DS_CYL: return "starts beyond cylinder 1023";
    case DS_FAT16: return "FAT16 (not in [FAT32] Drives=)";
    case DS_NOTWANTED: return "not in [FAT32] Drives=";
    case DS_NOBOOT: return "no boot sector found";
    }
    return "";
}

static void fill(HWND dlg)
{
    char line[160], a[16], b[16];
    HWND lb = GetDlgItem(dlg, IDC_LIST);
    int i, n = get_status();
    DWORD acc;
    SendMessage(lb, LB_RESETCONTENT, 0, 0);
    if (!n) {
        SetDlgItemText(dlg, IDC_STATUS, "FAT32.386 is not loaded. Add device=fat32.386 to the [386Enh] "
                       "section of SYSTEM.INI (with 32BitDiskAccess=on) and restart Windows.");
        SetDlgItemText(dlg, IDC_SWAP, "");
        SetDlgItemText(dlg, IDC_COUNTERS, "");
        return;
    }
    wsprintf(line, "FAT32.386 is loaded%s.", (LPSTR)(st.ifsok ? "" :
             ", but the file system manager (IFSMGR.386) was not recognised: MS-DOS keeps all drives"));
    SetDlgItemText(dlg, IDC_STATUS, line);
    for (i = 0; i < 26; i++) {
        struct dstat *d = &st.d[i];
        if (!d->state) continue;
        if (d->state == DS_MOUNTED) {
            commas(a, mb(d->total, d->spcshift));
            commas(b, mb(d->freec, d->spcshift));
            if (d->fat == 12 && !d->total)
                wsprintf(line, "%c:\tFloppy\tno disk\t\t\t%02Xh\t%s", 'A' + i, d->unit, (LPSTR)why(d->state));
            else if (d->fat == 12) {
                /* floppies: KB (clusters of 512 << spcshift bytes) */
                commas(a, (d->total << d->spcshift) / 2);
                commas(b, (d->freec << d->spcshift) / 2);
                wsprintf(line, "%c:\tFAT12\t%s KB\t%s KB free\t%d KB\t%02Xh\t%s",
                         'A' + i, (LPSTR)a, (LPSTR)b, (1 << d->spcshift) / 2, d->unit, (LPSTR)why(d->state));
            } else if ((d->fat == 0xCD || d->fat == 0xDF) && !d->total)
                wsprintf(line, "%c:\tCD/DVD\tno disc\t\t\t\t%s", 'A' + i, (LPSTR)why(d->state));
            else if (d->fat == 0xCD || d->fat == 0xDF)
                wsprintf(line, "%c:\t%s\t%s MB\t(disc)\t2 KB\t\t%s", 'A' + i,
                         (LPSTR)(d->fat == 0xDF ? "UDF" : "ISO"), (LPSTR)a, (LPSTR)why(d->state));
            else
                wsprintf(line, "%c:\tFAT%d\t%s MB\t%s MB free\t%d KB\t%02Xh\t%s",
                         'A' + i, d->fat, (LPSTR)a, (LPSTR)b, (1 << d->spcshift) / 2, d->unit, (LPSTR)why(d->state));
        } else wsprintf(line, "%c:\t\t\t\t\t\t%s", 'A' + i, (LPSTR)why(d->state));
        SendMessage(lb, LB_ADDSTRING, 0, (LPARAM)(LPSTR)line);
    }
    if (st.swapdrive == 0xFF) line[0] = 0, lstrcpy(line, "Permanent swap file: none made by FAT32.386 (temporary swap files keep their drive with MS-DOS).");
    else if (st.swapstate == 1) { commas(a, st.swapkb); wsprintf(line, "Permanent swap file on %c: (%s KB), paged through 32-bit disk access.", 'A' + st.swapdrive, (LPSTR)a); }
    else if (st.swapstate == 2) { commas(a, st.swapkb); wsprintf(line, "Permanent swap file made on %c: (%s KB): Windows uses it from its next start.", 'A' + st.swapdrive, (LPSTR)a); }
    else wsprintf(line, "Permanent swap file on %c: could not be made (no room, or no contiguous space below cylinder 1023).", 'A' + st.swapdrive);
    SetDlgItemText(dlg, IDC_SWAP, line);
    acc = st.hits + st.misses;
    commas(a, st.secread / 2);
    commas(b, st.secwritten / 2);
    wsprintf(line, "%lu requests;  %s KB read, %s KB written;  FAT/directory cache %lu%% hits;  %lu disk errors.",
             st.requests, (LPSTR)a, (LPSTR)b, acc ? st.hits * 100 / acc : 0UL, st.errors);
    SetDlgItemText(dlg, IDC_COUNTERS, line);
}

BOOL FAR PASCAL __export DlgProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG: {
        static int tabs[] = { 16, 46, 96, 156, 186, 210 };
        SendDlgItemMessage(dlg, IDC_LIST, LB_SETTABSTOPS, sizeof(tabs) / sizeof(tabs[0]), (LPARAM)(int FAR *)tabs);
        fill(dlg);
        return TRUE;
    }
    case WM_COMMAND:
        if (wp == IDC_REFRESH) { fill(dlg); return TRUE; }
        if (wp == IDOK || wp == IDCANCEL) { EndDialog(dlg, 0); return TRUE; }
        break;
    }
    return FALSE;
}

LONG FAR PASCAL __loadds __export CPlApplet(HWND hcpl, UINT msg, LPARAM l1, LPARAM l2)
{
    (void)l1;
    switch (msg) {
    case CPL_INIT: return 1;
    case CPL_GETCOUNT: return 1;
    case CPL_INQUIRE: {
        CPLINFO FAR *ci = (CPLINFO FAR *)l2;
        ci->idIcon = ID_ICON;
        ci->idName = IDS_NAME;
        ci->idInfo = IDS_INFO;
        ci->lData = 0;
        return 0;
    }
    case CPL_DBLCLK:
        DialogBox(hinst, MAKEINTRESOURCE(ID_DLG), hcpl, (DLGPROC)DlgProc);
        return 0;
    }
    return 0;
}

int FAR PASCAL LibMain(HINSTANCE h, WORD ds, WORD heap, LPSTR cmd)
{
    (void)ds; (void)heap; (void)cmd;
    hinst = h;
    return 1;
}
