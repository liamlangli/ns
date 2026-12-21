#include "ns_win_ffi.h"

#if defined(_WIN32) && !defined(NS_XCLIB)
#include <windows.h>

typedef void (*ns_win_ffi_trampoline_fn)(void *fn, const u64 *args, u64 nargs, u64 *out);

// Verified x86-64 Win64 ABI trampoline:
//   void tramp(void *fn [RCX], const u64 *args [RDX], u64 nargs [R8], u64 *out [R9])
// Saves callee-saved regs, keeps 16-byte stack alignment (5 pushes + sub 0x220),
// copies args[4..nargs-1] to [rsp+0x20..], loads RCX..R9 and XMM0..XMM3 from
// args[0..3], calls fn, stores RAX to out[0] and XMM0 to out[1].
static const u8 ns_win_ffi_trampoline_code[] = {
    0x55,                               // push rbp
    0x48, 0x89, 0xE5,                   // mov rbp, rsp
    0x53,                               // push rbx
    0x56,                               // push rsi
    0x57,                               // push rdi
    0x41, 0x54,                         // push r12
    0x48, 0x81, 0xEC, 0x20, 0x02, 0x00, 0x00, // sub rsp, 544
    0x48, 0x89, 0xCB,                   // mov rbx, rcx
    0x49, 0x89, 0xD2,                   // mov r10, rdx
    0x4D, 0x89, 0xCC,                   // mov r12, r9
    0x49, 0x83, 0xF8, 0x04,             // cmp r8, 4
    0x76, 0x11,                         // jbe .load (skip 17 bytes)
    0x49, 0x8D, 0x48, 0xFC,             // lea rcx, [r8 - 4]
    0x49, 0x8D, 0x72, 0x20,             // lea rsi, [r10 + 32]
    0x48, 0x8D, 0x7C, 0x24, 0x20,       // lea rdi, [rsp + 32]
    0xFC,                               // cld
    0xF3, 0x48, 0xA5,                   // rep movsq
    // .load:
    0x49, 0x8B, 0x0A,                   // mov rcx, [r10]
    0x49, 0x8B, 0x52, 0x08,             // mov rdx, [r10 + 8]
    0x4D, 0x8B, 0x42, 0x10,             // mov r8, [r10 + 16]
    0x4D, 0x8B, 0x4A, 0x18,             // mov r9, [r10 + 24]
    0x66, 0x48, 0x0F, 0x6E, 0xC1,       // movq xmm0, rcx
    0x66, 0x48, 0x0F, 0x6E, 0xCA,       // movq xmm1, rdx
    0x66, 0x49, 0x0F, 0x6E, 0xD0,       // movq xmm2, r8
    0x66, 0x49, 0x0F, 0x6E, 0xD9,       // movq xmm3, r9
    0xFF, 0xD3,                         // call rbx
    0x49, 0x89, 0x04, 0x24,             // mov [r12], rax
    0x66, 0x41, 0x0F, 0xD6, 0x44, 0x24, 0x08, // movq [r12 + 8], xmm0
    0x48, 0x81, 0xC4, 0x20, 0x02, 0x00, 0x00, // add rsp, 544
    0x41, 0x5C,                         // pop r12
    0x5F,                               // pop rdi
    0x5E,                               // pop rsi
    0x5B,                               // pop rbx
    0x5D,                               // pop rbp
    0xC3                                // ret
};

static INIT_ONCE ns_win_ffi_once = INIT_ONCE_STATIC_INIT;
static ns_win_ffi_trampoline_fn ns_win_ffi_trampoline = NULL;

static BOOL CALLBACK ns_win_ffi_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    void *page = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!page) return FALSE;
    memcpy(page, ns_win_ffi_trampoline_code, sizeof(ns_win_ffi_trampoline_code));
    DWORD old_protect = 0;
    if (!VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old_protect)) {
        VirtualFree(page, 0, MEM_RELEASE);
        return FALSE;
    }
    FlushInstructionCache(GetCurrentProcess(), page, sizeof(ns_win_ffi_trampoline_code));
    ns_win_ffi_trampoline = (ns_win_ffi_trampoline_fn)page;
    return TRUE;
}

ns_bool ns_win_ffi_call(void *fn, const u64 *args, i32 nargs, u64 *out_rax, u64 *out_xmm0) {
    if (!fn || nargs < 0 || nargs > NS_WIN_FFI_MAX_ARGS) return false;
    if (!InitOnceExecuteOnce(&ns_win_ffi_once, ns_win_ffi_init, NULL, NULL) || !ns_win_ffi_trampoline) {
        return false;
    }
    u64 padded[NS_WIN_FFI_MAX_ARGS];
    memset(padded, 0, sizeof(padded));
    if (nargs > 0 && args) memcpy(padded, args, (size_t)nargs * sizeof(u64));
    u64 out[2] = {0, 0};
    ns_win_ffi_trampoline(fn, padded, (u64)nargs, out);
    if (out_rax) *out_rax = out[0];
    if (out_xmm0) *out_xmm0 = out[1];
    return true;
}

void *ns_win_ffi_callback_alloc(ns_win_ffi_cb_fn handler, void *user) {
    if (!handler) return NULL;
    // Give each callback its own RW->RX page so installing a new callback
    // never drops execute permission on a live thunk running on another thread.
    u8 *slot = (u8 *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!slot) return NULL;
    u64 uval = (u64)(uintptr_t)user;
    u64 hval = (u64)(uintptr_t)handler;
    // mov rdx, rcx; movabs rcx, user; movabs rax, handler; jmp rax
    slot[0] = 0x48; slot[1] = 0x89; slot[2] = 0xCA;
    slot[3] = 0x48; slot[4] = 0xB9;
    memcpy(slot + 5, &uval, 8);
    slot[13] = 0x48; slot[14] = 0xB8;
    memcpy(slot + 15, &hval, 8);
    slot[23] = 0xFF; slot[24] = 0xE0;
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, 4096, PAGE_EXECUTE_READ, &old_protect)) {
        VirtualFree(slot, 0, MEM_RELEASE);
        return NULL;
    }
    FlushInstructionCache(GetCurrentProcess(), slot, 32);
    return (void *)slot;
}

#endif
