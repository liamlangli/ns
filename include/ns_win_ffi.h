#pragma once

#include "ns_type.h"

#if defined(_WIN32) && !defined(NS_XCLIB)

#define NS_WIN_FFI_MAX_ARGS 64

typedef void (*ns_win_ffi_cb_fn)(void *user, void *arg);

// Call a Windows x64 ABI function pointer with up to NS_WIN_FFI_MAX_ARGS
// 64-bit slots (integers, pointers, f32 in low 32 bits, f64 bits).
// Both GPR and XMM argument registers are loaded for slots 0..3.
ns_bool ns_win_ffi_call(void *fn, const u64 *args, i32 nargs, u64 *out_rax, u64 *out_xmm0);

// Allocate a callable void(*)(void *arg) thunk that invokes handler(user, arg).
void *ns_win_ffi_callback_alloc(ns_win_ffi_cb_fn handler, void *user);

#endif
