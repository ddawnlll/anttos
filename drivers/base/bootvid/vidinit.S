/*
 * PROJECT:     ReactOS Boot Video Driver
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 *              or MIT (https://spdx.org/licenses/MIT)
 * PURPOSE:     Forward-compatible VidInitialize() entry-point -- Assembly stubs
 * COPYRIGHT:   Copyright 2026 Hermès Bélusca-Maïto <hermes.belusca-maito@reactos.org>
 */

#if defined(_M_IX86) || defined(_M_AMD64)
#include <asm.inc>
#else
#error Unknown architecture
#endif

#ifndef _WIN32_WINNT_WIN6 // See psdk/sdkddkver.h
#define _WIN32_WINNT_WIN6   0x0600
#endif


/* PUBLIC FUNCTIONS ***********************************************************/

// BOOLEAN __cdecl VidInitialize_Trampoline(PVOID p1, PVOID p2);
// VOID __cdecl init_VidInitialize(VOID);

#ifndef BOOTVID_EXPORTS_VERSION
#error BOOTVID_EXPORTS_VERSION not defined!
#endif

/**
 * @brief
 * Version-specific VidInitialize() export.
 *
 * The exported VidInitialize(), that forwards to the actual implementation.
 * Because it is exported, its prototype should match what spec2def generates
 * in the exports, depending on the exports version.
 *
 * BOOLEAN
 * NTAPI
 * VidInitialize(VIDINIT_PARAMS);
 **/

#if defined(_M_IX86)
    .code

    EXTERN _init_VidInitialize:PROC
        // _init_VidInitialize PROTO
    EXTERN _VidInitialize_Stub:DWORD
#ifdef _CONTROL_FLOW_GUARD
    EXTERN ___guard_check_icall_fptr:PROC
#endif

    PUBLIC _VidInitialize_Trampoline
    FUNC _VidInitialize_Trampoline
        /* Setup local stack frame */
        push ebp
        mov  ebp, esp

        call _init_VidInitialize

        /* Restore frame */
        leave // mov esp, ebp ; pop ebp
        /* __fallthrough */
    ENDFUNC

#if (BOOTVID_EXPORTS_VERSION >= _WIN32_WINNT_WIN6)
#define VidInitialize_NAME _VidInitialize@8 // (_In_ INT Phase, _In_ BOOLEAN SetMode)
#else
#define VidInitialize_NAME _VidInitialize@4 // (_In_ BOOLEAN SetMode)
#endif
    PUBLIC VidInitialize_NAME
    FUNC VidInitialize_NAME
    #ifdef _CONTROL_FLOW_GUARD
        /* __guard_check_icall_fptr() expects the target address in ECX.
         * All VidInitialize() arguments are on the stack, so ECX is free. */
        mov  ecx, dword ptr [_VidInitialize_Stub]
        call dword ptr [___guard_check_icall_fptr]
        jmp  ecx // Tail-call the validated stub.
    #else
        jmp dword ptr [_VidInitialize_Stub] // Tail-call the stub.
    #endif
    ENDFUNC

    END

#elif defined(_M_AMD64)
    .code

    EXTERN init_VidInitialize:PROC
    EXTERN VidInitialize_Stub:QWORD
#ifdef _CONTROL_FLOW_GUARD
    EXTERN __guard_dispatch_icall_fptr:PROC
#endif

    PUBLIC VidInitialize_Trampoline
    FUNC VidInitialize_Trampoline
        /*
         * Save registers:
         * - Save RCX and RDX (they are the 2 maximum parameters used by VidInitialize)
         *   to ensure they survive init_VidInitialize() before we invoke the final stub.
         */
        /* Save original parameters (RCX, RDX) into their home space */
        mov [rsp + 16], rdx
        mov [rsp + 8], rcx

        /* Align the stack on 16 bytes (8 bytes were already pushed by our caller)
         * and add home parameter space (4 slots) for the function being called. */
        sub rsp, (8+4*8)
        .allocstack (8+4*8)
        .endprolog

        call init_VidInitialize

        //.beginepilog
        /* Wind back the stack */
        //.freestack (8+4*8)
        add rsp, (8+4*8)

        /* Restore the original parameters for the final stub call */
        mov rcx, [rsp + 8]
        mov rdx, [rsp + 16]
        //.endepilog
        /* __fallthrough */
    ENDFUNC

    PUBLIC VidInitialize
    FUNC VidInitialize
        .endprolog
    #ifdef _CONTROL_FLOW_GUARD
        /* __guard_dispatch_icall_fptr() validates RAX and tail-jumps
         * directly to it while preserving RSP, RCX, and RDX. */
        mov rax, qword ptr [VidInitialize_Stub]
        jmp qword ptr [__guard_dispatch_icall_fptr] // Validate and tail-call the stub.
    #else
        /* Without rip, GNU as cuts the address to 32 bits. */
        jmp qword ptr VidInitialize_Stub[rip] // Tail-call the stub.
    #endif
    ENDFUNC

    END

#else
#error Unknown architecture
#endif

/* EOF */
