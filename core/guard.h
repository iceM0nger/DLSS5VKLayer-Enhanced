#pragma once
#include <windows.h>
#include <csetjmp>
#include <cstdint>

namespace dlssnr {

// VEH + setjmp exception guard (MinGW has no __try/__except). Fail-closed:
// any exception inside Guarded() longjmps back and returns failValue.
void InstallGuard();
void RegisterModuleRange(const char* name, uintptr_t base, uintptr_t size);

// One per thread, kept in a Win32 TLS slot (TlsAlloc) rather than C++ thread_local. The handler runs
// for every exception in the process, on whatever thread raised it -- including OutputDebugString's
// debug-print exception on the first log line. On native Windows, compiler TLS was not set up for the
// thread the handler ran on and reading it faulted inside the handler, so the helper crashed at its
// first log line (Wine allocates TLS more loosely and never showed it). TlsGetValue simply answers
// null for a thread that never armed the guard.
struct GuardState {
    jmp_buf jmp;
    volatile bool active = false;
    volatile DWORD code = 0;
    volatile int hits = 0;
};

// This thread's state, created on first use.
GuardState* GuardThread();

template <class R, class F>
R Guarded(F&& f, R failValue, DWORD* seh) {
    *seh = 0;
    GuardState* g = GuardThread();
    if (!g) return f();  // no slot: run unguarded rather than not at all
    g->hits = 0;
    if (setjmp(g->jmp) == 0) {
        g->active = true;
        R result = f();
        g->active = false;
        return result;
    }
    *seh = g->code;
    return failValue;
}

}  // namespace dlssnr