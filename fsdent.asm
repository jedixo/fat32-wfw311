; fsdent.asm - FAT32.386: DDB, control dispatch and VMM/VxD service wrappers (cdecl)
; for the FAT32 file system driver for Windows for Workgroups 3.11's IFSMGR.
        bits 32

%macro VxDCall 1
        int 20h
        dd %1
%endmacro

VMM_Get_Sys_VM_Handle   equ 00010003h
VMM_Create_Semaphore    equ 00010025h
VMM_Wait_Semaphore      equ 00010027h
VMM_Signal_Semaphore    equ 00010028h
VMM__HeapAllocate       equ 0001004Fh
VMM__HeapFree           equ 00010051h
VMM_Begin_Nest_V86_Exec equ 00010082h
VMM_Exec_Int            equ 00010084h
VMM_End_Nest_Exec       equ 00010086h
VMM_Save_Client_State   equ 0001008Dh
VMM_Restore_Client_State equ 0001008Eh
VMM_Get_Profile_String  equ 000100B3h
BlockDev_Get_Device_List equ 00100003h
BlockDev_Send_Command   equ 00100004h
IFSMgr_Get_Version      equ 04840000h
IFSMgr_RegisterMount    equ 04840001h
IFSMgr_Get_DOSTime      equ 04840007h

segment _LTEXT public class=CODE use32 align=16
segment _LDATA public class=CODE use32 align=16

extern _fsd_device_init
extern _fsd_system_exit
extern _fsd_api

segment _LDATA
global FAT32_DDB
FAT32_DDB:
        dd 0                    ; next
        dw 030Ah                ; SDK version
        dw 3F32h                ; device id (for the PM API: INT 2Fh AX=1684h)
        db 1, 0                 ; version 1.0
        dw 0                    ; flags
        db 'FAT32   '           ; name
        dd 0A0011100h           ; init order: after IFSMGR (A0011000h)
        dd Control
        dd Api, Api             ; V86/PM API (status for FAT32.CPL)
        dd 0, 0                 ; V86/PM API CS:IP
        dd 0                    ; reference data
        dd 0, 0                 ; services

segment _LTEXT
; EAX = message, EBX = VM, EBP = client registers
Control:
        cmp eax, 1              ; Device_Init
        je .init
        cmp eax, 5              ; System_Exit
        je .exit
        clc
        ret
.init:  pushad
        push ebp
        push ebx
        call _fsd_device_init
        add esp, 8
        popad
        clc
        ret
.exit:  pushad
        push ebp
        push ebx
        call _fsd_system_exit
        add esp, 8
        popad
        clc
        ret

; V86/PM API: EBX = VM, EBP = client registers -> fsd_api(client, linear of ES:DI)
Api:    pushad
        mov ax, 3810h           ; client ES : client EBX (VFAT's drive list call)
        VxDCall 0001001Ch       ; Map_Flat
        push eax
        mov ax, 3800h           ; client ES : client EDI
        VxDCall 0001001Ch
        push eax
        push ebp
        call _fsd_api
        add esp, 12
        popad
        ret

; void *vmm_alloc(u32 size): zeroed, locked heap memory
global _vmm_alloc
_vmm_alloc:
        push 1                  ; HEAPZEROINIT
        push dword [esp+8]
        VxDCall VMM__HeapAllocate
        add esp, 8
        ret

global _vmm_free
_vmm_free:
        push 0
        push dword [esp+8]
        VxDCall VMM__HeapFree
        add esp, 8
        ret

; u32 vmm_sem_create(void)
global _vmm_sem_create
_vmm_sem_create:
        xor ecx, ecx
        VxDCall VMM_Create_Semaphore
        jnc .ok
        xor eax, eax
.ok:    ret

global _vmm_sem_wait
_vmm_sem_wait:
        mov eax, [esp+4]
        mov ecx, 1              ; Block_Svc_Ints
        VxDCall VMM_Wait_Semaphore
        ret

global _vmm_sem_signal
_vmm_sem_signal:
        mov eax, [esp+4]
        VxDCall VMM_Signal_Semaphore
        ret

; const char *vmm_profile_string(const char *section, const char *key): NULL if absent
global _vmm_profile_string
_vmm_profile_string:
        push esi
        push edi
        mov esi, [esp+12]
        mov edi, [esp+16]
        xor edx, edx
        VxDCall VMM_Get_Profile_String
        jnc .ok
        xor edx, edx
.ok:    mov eax, edx
        pop edi
        pop esi
        ret

; const char *vmm_profile_next(const char *prev, const char *key): the next value of a
; repeated key (device=) in the same section, NULL at the end
global _vmm_profile_next
_vmm_profile_next:
        push edi
        mov edx, [esp+8]
        mov edi, [esp+12]
        VxDCall 000100B4h       ; Get_Next_Profile_String
        jnc .ok
        xor edx, edx
.ok:    mov eax, edx
        pop edi
        ret

; void *bd_device_list(void): the first BlockDev device descriptor
global _bd_device_list
_bd_device_list:
        push edi
        VxDCall BlockDev_Get_Device_List
        mov eax, edi
        pop edi
        ret

; void bd_send(void *bdd, void *bcb): the completion routine signals the semaphore
; the command block keeps at +20h (BD_CB_Reserved_Client)
global _bd_send
_bd_send:
        push esi
        push edi
        mov edi, [esp+12]
        mov esi, [esp+16]
        mov dword [esi+0Ch], bd_done
        VxDCall BlockDev_Send_Command
        pop edi
        pop esi
        ret
bd_done:
        push eax
        mov eax, [esi+20h]
        VxDCall VMM_Signal_Semaphore
        pop eax
        ret

; u32 ifs_get_version(void): the VxD call at ifs_gv_site is dynamically linked by VMM on
; first use; fsd_device_init reads the patched call to find IFSMGR's service table
global _ifs_get_version
global _ifs_gv_site
_ifs_get_version:
_ifs_gv_site:
        VxDCall IFSMgr_Get_Version
        ret

; int ifs_register_mount(void *proc): FSD slot
global _ifs_register_mount
_ifs_register_mount:
        push 0
        push 16h                ; IFS interface version of WfW 3.11
        push dword [esp+12]
        VxDCall IFSMgr_RegisterMount
        add esp, 12
        ret

; u32 ifs_dostime(void): date << 16 | time
global _ifs_dostime
_ifs_dostime:
        push ecx
        push edx
        VxDCall IFSMgr_Get_DOSTime
        pop edx
        pop ecx
        ret

; V86 INT 21h hook (generic IOCTL for our drives): EAX = 21h, EBX = VM, EBP = client.
; fsd_int21 returns 0 when it served the call (CF clear), 1 to pass it on (CF set).
extern _fsd_int21
global _thk_int21
_thk_int21:
        pushad
        cld
        push ebp
        push ebx
        call _fsd_int21
        add esp, 8
        bt eax, 0
        popad
        ret

; V86 INT 25h / 26h hook: EAX = interrupt, EBX = VM, EBP = client.
; fsd_int2526(intno, vm, client): 0 served, 1 pass on
extern _fsd_int2526
global _thk_int2526
_thk_int2526:
        pushad
        cld
        push ebp
        push ebx
        push eax
        call _fsd_int2526
        add esp, 12
        bt eax, 0
        popad
        ret

; u32 vmm_hook_v86_abs(u32 intno): 0 = hooked (thk_int2526)
global _vmm_hook_v86_abs
_vmm_hook_v86_abs:
        push esi
        mov eax, [esp+8]
        mov esi, _thk_int2526
        VxDCall 00010041h       ; Hook_V86_Int_Chain
        sbb eax, eax
        pop esi
        ret

; u32 vmm_hook_v86_21(void): 0 = hooked
global _vmm_hook_v86_21
_vmm_hook_v86_21:
        push esi
        mov eax, 21h
        mov esi, _thk_int21
        VxDCall 00010041h       ; Hook_V86_Int_Chain
        sbb eax, eax
        pop esi
        ret

; void v86_devcall(u32 vm, u32 *client, u32 seg, u32 strategy, u32 interrupt, u32 es, u32 bx):
; an MS-DOS device driver's strategy and interrupt routines, ES:BX = request header
global _v86_devcall
_v86_devcall:
        pushad
        mov ebx, [esp+36]
        mov ebp, [esp+40]
        sub esp, 6Ch
        mov edi, esp
        VxDCall VMM_Save_Client_State
        VxDCall VMM_Begin_Nest_V86_Exec
        mov eax, [esp+6Ch+56]
        mov [ebp+38h], ax       ; ES
        mov eax, [esp+6Ch+60]
        mov [ebp+10h], eax      ; EBX
        mov ecx, [esp+6Ch+44]
        mov edx, [esp+6Ch+48]
        VxDCall 00010048h       ; Simulate_Far_Call (CX:EDX)
        VxDCall 00010085h       ; Resume_Exec
        mov eax, [esp+6Ch+56]
        mov [ebp+38h], ax
        mov eax, [esp+6Ch+60]
        mov [ebp+10h], eax
        mov ecx, [esp+6Ch+44]
        mov edx, [esp+6Ch+52]
        VxDCall 00010048h
        VxDCall 00010085h
        VxDCall VMM_End_Nest_Exec
        mov esi, esp
        VxDCall VMM_Restore_Client_State
        add esp, 6Ch
        popad
        ret

; void v86_int(u32 vm, u32 *client, int intno, struct v86regs *r)
; r: eax, ebx, ecx, edx, esi, edi, ds, es, flags (u32 each)
global _v86_int
_v86_int:
        pushad
        mov ebx, [esp+36]
        mov ebp, [esp+40]
        sub esp, 6Ch
        mov edi, esp
        VxDCall VMM_Save_Client_State
        VxDCall VMM_Begin_Nest_V86_Exec
        mov esi, [esp+6Ch+48]
        mov eax, [esi]
        mov [ebp+1Ch], eax
        mov eax, [esi+4]
        mov [ebp+10h], eax
        mov eax, [esi+8]
        mov [ebp+18h], eax
        mov eax, [esi+12]
        mov [ebp+14h], eax
        mov eax, [esi+16]
        mov [ebp+4], eax
        mov eax, [esi+20]
        mov [ebp+0], eax
        mov eax, [esi+24]
        mov [ebp+3Ch], ax
        mov eax, [esi+28]
        mov [ebp+38h], ax
        mov eax, [esp+6Ch+44]
        VxDCall VMM_Exec_Int
        mov esi, [esp+6Ch+48]
        mov eax, [ebp+1Ch]
        mov [esi], eax
        mov eax, [ebp+10h]
        mov [esi+4], eax
        mov eax, [ebp+18h]
        mov [esi+8], eax
        mov eax, [ebp+14h]
        mov [esi+12], eax
        mov eax, [ebp+4]
        mov [esi+16], eax
        mov eax, [ebp+0]
        mov [esi+20], eax
        movzx eax, word [ebp+3Ch]
        mov [esi+24], eax
        movzx eax, word [ebp+38h]
        mov [esi+28], eax
        mov eax, [ebp+2Ch]
        mov [esi+32], eax
        VxDCall VMM_End_Nest_Exec
        mov esi, esp
        VxDCall VMM_Restore_Client_State
        add esp, 6Ch
        popad
        ret

; u32 vmm_global_v86(u32 size, u32 flags): V86 linear address of a buffer below 1 MB in
; every VM (GVDAInstance: each VM its own copy), Device_Init only; 0 = none
global _vmm_global_v86
_vmm_global_v86:
        push dword [esp+8]
        push dword [esp+8]
        VxDCall 000100A8h       ; _Allocate_Global_V86_Data_Area
        add esp, 8
        ret

; u32 vmm_temp_v86(u32 size): V86 linear address of a temporary buffer (init only), 0 = none
global _vmm_temp_v86
_vmm_temp_v86:
        push 0
        push dword [esp+8]
        VxDCall 000100A9h       ; _Allocate_Temp_V86_Data_Area
        add esp, 8
        ret

global _vmm_temp_v86_free
_vmm_temp_v86_free:
        VxDCall 000100AAh       ; _Free_Temp_V86_Data_Area
        ret

; u32 vmm_ms(void): milliseconds since Windows started
global _vmm_ms
_vmm_ms:
        VxDCall 0001003Fh       ; Get_System_Time
        ret

; const char *vmm_config_dir(void): the Windows directory, with a trailing backslash
global _vmm_config_dir
_vmm_config_dir:
        VxDCall 000100B7h       ; Get_Config_Directory
        mov eax, edx
        ret

; u32 bd_register(void *bdd): 0 = registered (BlockDev_Register_Device, init only)
global _bd_register
_bd_register:
        push edi
        mov edi, [esp+8]
        VxDCall 00100001h
        sbb eax, eax
        pop edi
        ret

; BlockDev command procedure of the CD test device: every command fails (BDS_Media_Error)
global _bd_cmd_fail
_bd_cmd_fail:
        mov word [esi+6], 14h
        VxDCall 00100005h       ; BlockDev_Command_Complete
        ret
global _bd_sync_nop
_bd_sync_nop:
        clc
        ret

; WINDISK.386 (device 3D33h) services for the CD file system (cdcs.c): cdecl, 6 arguments
%macro WDCALL 2
global %1
%1:
        push ebp
        mov ebp, esp
        push dword [ebp+28]
        push dword [ebp+24]
        push dword [ebp+20]
        push dword [ebp+16]
        push dword [ebp+12]
        push dword [ebp+8]
        VxDCall %2
        add esp, 24
        pop ebp
        ret
%endmacro
WDCALL _wd_blk_io, 3D330002h    ; (h, lba_lo, lba_hi, count, buf, write): 0 ok
WDCALL _wd_cd_media, 3D330004h  ; (h): bit 0 medium, bits 8-15 changes; < 0 error
WDCALL _wd_cd_lookup, 3D330006h ; (unit, struct pdrinfo *): 0 found
WDCALL _wd_cd_command, 3D330005h ; (h, const u8 *cdb, void *buf, len, u8 *sense): a packet command, 0 ok

; VSHARE.386 (device 483h, file sharing and byte-range locks; the services VFAT.386 uses).
; Each: u32 vs_N(a, b, c, d, e), 0 = allowed. The five arguments are passed on as they are.
%macro VSCALL 2
global %1
%1:
        push ebp
        mov ebp, esp
        push dword [ebp+24]
        push dword [ebp+20]
        push dword [ebp+16]
        push dword [ebp+12]
        push dword [ebp+8]
        VxDCall %2
        add esp, 20
        pop ebp
        ret
%endmacro
VSCALL _vs_open, 04830001h      ; (struct shrec *new, enum proc, ctx): sharing check
VSCALL _vs_lock, 04830002h      ; (u32 *head, start, length, pid, handle)
VSCALL _vs_unlock, 04830003h    ; (u32 *head, start, length, pid, handle)
VSCALL _vs_remove, 04830004h    ; (u32 *head, 0, handle): a handle's locks at close
VSCALL _vs_check, 04830005h     ; (u32 head, start, length, pid, handle): read/write range

; byte out to the debug port (QEMU -debugcon)
global _dbg_out
_dbg_out:
        mov al, [esp+4]
        out 0E9h, al
        ret

; ---- long file names for protected-mode callers (Windows programs, DPMI programs) ----
; WfW reflects a protected-mode INT 21h it does not know to V86 mode without translating
; its pointers. A PM callback takes over the PM INT 21h vector (as DOSLFN's LFNXLAT.386
; does): AH=71h goes to V86MMGR_Xlat_API with a script from lfn_pm_script (lfn.c), which
; copies the strings and buffers below 1 MB and runs the INT 21h in V86 mode, where
; fsd_int21 answers it; any other function goes on to the previous handler.
segment _LDATA
pm21_ofs        dd 0
pm21_sel        dd 0
segment _LTEXT
extern _lfn_pm_script
extern _lfn_pm_after

; u32 vmm_hook_pm_21(void): 0 = hooked (Device_Init)
global _vmm_hook_pm_21
_vmm_hook_pm_21:
        pushad
        mov eax, 21h
        VxDCall 00010044h       ; Get_PM_Int_Vector: CX:EDX
        movzx ecx, cx
        mov [pm21_ofs], edx
        mov [pm21_sel], ecx
        mov esi, thk_pm21
        xor edx, edx
        VxDCall 0001000Ch       ; Allocate_PM_Call_Back: EAX = selector:offset
        jc .fail
        movzx edx, ax
        mov ecx, eax
        shr ecx, 16
        mov eax, 21h
        VxDCall 00010045h       ; Set_PM_Int_Vector
        popad
        xor eax, eax
        ret
.fail:  popad
        mov eax, 1
        ret

; the callback: EBX = VM, EBP = client registers
thk_pm21:
        movzx eax, word [ebp+1Ch]       ; Client_AX
        cmp ah, 71h
        je .lfn
        mov edx, [pm21_ofs]
        mov ecx, [pm21_sel]
        VxDCall 00010049h       ; Simulate_Far_Jmp: on to the previous handler
        ret
.lfn:
        VxDCall 00010047h       ; Simulate_Iret: the call is ours
        push eax                ; the function, for lfn_pm_after
        push ebx
        push ebp
        push eax
        call _lfn_pm_script     ; (AX, client): the translation script
        add esp, 8
        pop ebx
        mov edx, eax
        VxDCall 00060006h       ; V86MMGR_Xlat_API
        pop eax
        push ebx
        push ebp
        push eax
        call _lfn_pm_after      ; (AX, client): results in registers the script put back
        add esp, 8
        pop ebx
        ret
