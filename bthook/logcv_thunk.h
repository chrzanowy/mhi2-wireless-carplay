/* SPDX-License-Identifier: GPL-3.0-or-later
 * The two interposers of the register mode as ARM assembly: tracing::Channel::logCV (variadic tail-jump thunk) and the tracing::Channel
 * constructor (a one instruction tail jump into the C function wlcp_ctor_c), plus two helpers that return the interposers' own addresses
 * (pc relative, no GOT: the answer cannot be changed by symbol interposition). Included by wlcp_bthook.c (register build, 32-bit ARM) and
 * by test/thunk_arm_test.sh, which assembles THIS text and runs it on an ARM machine.
 * Needs: struct thunk_state wlcp_thunk_state (hidden), void *wlcp_resolve_real(void) (hidden), void *wlcp_ctor_c(...) (hidden). */
/* tracing::Channel::logCV(short, const char *, ...) is variadic, so it is NOT wrapped by a C function (a wrapper cannot know how many
 * stack words to pass on). This is a tail-jump thunk: it never touches r0-r3, sp or the stacked arguments and ends in `bx ip`, so
 * the real logCV runs with exactly the caller's registers and stack and returns straight to btstack. Only ip is used as scratch, plus
 * lr, which is shifted down by THUNK_SHIFT_HI + _LO (MU1161: 0x11ed00) for the three compares and shifted back before the jump (any signal saves/restores it whole).
 * On the MU1161, with lr - 0x11ed00 equal to 0x14 / 0xb0 / 0x114 (return addresses 0x11ed14 / 0x11edb0 / 0x11ee14) the matching site word is set
 * (the value stored is lr, non-zero). Slow path only, real pointer NULL: push r0-r3,r4,lr (24 bytes, keeps 8 byte alignment), call
 * wlcp_resolve_real, pop all, jump; if it is still NULL return 0 to the caller. ARM mode, position independent (one pc relative
 * word to the state struct, no GOT, no text relocation). */
#include "bthook_addrs.h"
#define THUNK_STR_(x) #x
#define THUNK_STR(x) THUNK_STR_(x)
__asm__(
    "    .text\n"
    "    .arm\n"
    "    .align 2\n"
    "    .global _ZN7tracing7Channel5logCVEsPKcz\n"
    "    .type _ZN7tracing7Channel5logCVEsPKcz, %function\n"
    "_ZN7tracing7Channel5logCVEsPKcz:\n"
    ".Lwlcp_logcv_start:\n"
    "    ldr   ip, .Lwlcp_ts\n"
    ".Lwlcp_pc:\n"
    "    add   ip, pc, ip\n"
    "    sub   lr, lr, #" THUNK_STR(THUNK_SHIFT_HI) "\n"
    "    sub   lr, lr, #" THUNK_STR(THUNK_SHIFT_LO) "\n"
    "    cmp   lr, #" THUNK_STR(THUNK_DID_OK) "\n"
    "    streq lr, [ip, #8]\n"
    "    cmp   lr, #" THUNK_STR(THUNK_DID_FAIL) "\n"
    "    streq lr, [ip, #12]\n"
    "    cmp   lr, #" THUNK_STR(THUNK_DID_OFF) "\n"
    "    streq lr, [ip, #16]\n"
    "    add   lr, lr, #" THUNK_STR(THUNK_SHIFT_LO) "\n"
    "    add   lr, lr, #" THUNK_STR(THUNK_SHIFT_HI) "\n"
    "    ldr   ip, [ip]\n"
    "    cmp   ip, #0\n"
    "    bxne  ip\n"
    "    push  {r0, r1, r2, r3, r4, lr}\n"
    "    bl    wlcp_resolve_real\n"
    "    mov   ip, r0\n"
    "    pop   {r0, r1, r2, r3, r4, lr}\n"
    "    cmp   ip, #0\n"
    "    bxne  ip\n"
    "    mov   r0, #0\n"
    "    bx    lr\n"
    ".Lwlcp_ts:\n"
    "    .word wlcp_thunk_state - (.Lwlcp_pc + 8)\n"
    "    .size _ZN7tracing7Channel5logCVEsPKcz, . - _ZN7tracing7Channel5logCVEsPKcz\n"
    "    .global wlcp_self_logcv\n"
    "    .hidden wlcp_self_logcv\n"
    "    .type wlcp_self_logcv, %function\n"
    "wlcp_self_logcv:\n"
    "    adr   r0, .Lwlcp_logcv_start\n"
    "    bx    lr\n"
    "    .size wlcp_self_logcv, . - wlcp_self_logcv\n"
    "    .global wlcp_self_ctor\n"
    "    .hidden wlcp_self_ctor\n"
    "    .type wlcp_self_ctor, %function\n"
    "wlcp_self_ctor:\n"
    "    adr   r0, .Lwlcp_ctor_start\n"
    "    bx    lr\n"
    "    .size wlcp_self_ctor, . - wlcp_self_ctor\n"
    "    .global _ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj\n"
    "    .type _ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj, %function\n"
    "_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj:\n"
    ".Lwlcp_ctor_start:\n"
    "    b     wlcp_ctor_c\n"
    "    .size _ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj, . - _ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj\n"
);
