/* SPDX-License-Identifier: GPL-3.0-or-later
 * Freestanding 32-bit ARM test of the two interposers in ../logcv_thunk.h (the SAME assembly text the library includes). Built by
 * thunk_arm_test.sh with the QNX cross compiler (no libc, static, Linux system calls for output only) and run on an ARM machine
 * (docker, linux/arm/v7). The thunk compares the return address with the three call sites of startBtStack, so the test code is linked so
 * that its own `bl` instructions sit at exactly 0x11ed10, 0x11edac and 0x11ee10 (section .callsites at 0x11ec00).
 *
 * What it proves (review: "the ARM thunk itself: never executed anywhere"):
 *   - the real function sees exactly the caller's r0-r3, the six stacked words, sp and lr, and its result is what the caller gets back;
 *   - r4-r11 survive, in the fast path and in the slow path (real pointer NULL: resolver called, registers saved around it, 8 byte aligned);
 *   - exactly the matching site word is set for the three return addresses and none for other return addresses;
 *   - an unresolvable real function (resolver returns NULL) makes the thunk return 0 to the caller without calling anybody;
 *   - the constructor interposer is a plain tail jump: its four arguments reach the C function unchanged, the result comes back;
 *   - the two "own address" helpers return the interposers' real addresses. */
typedef unsigned int u32;
struct thunk_state { void *real; u32 pad; volatile u32 site[3]; };
struct thunk_state wlcp_thunk_state __attribute__((visibility("hidden")));

extern void *wlcp_self_logcv(void);
extern void *wlcp_self_ctor(void);
extern void _ZN7tracing7Channel5logCVEsPKcz(void);
extern void _ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj(void);

/* ---- results of the callee, filled by real_fn ---- */
u32 rec[16];                 /* 0..3 r0-r3, 4 lr, 5 sp, 6..11 the six stacked words, 12 call count */
u32 resolver_calls, resolver_misaligned, resolver_mode;   /* mode 0: install and return real_fn, 1: return NULL */
extern void real_fn(void);

void *wlcp_resolve_real(void)
{
    u32 sp_now;
    __asm__ volatile("mov %0, sp" : "=r"(sp_now));
    resolver_calls++;
    if (sp_now & 7u) resolver_misaligned++;
    if (resolver_mode == 1) return 0;
    wlcp_thunk_state.real = (void *)real_fn;
    return (void *)real_fn;
}

u32 ctor_args[4], ctor_calls;
void *wlcp_ctor_c(void *self, const void *name, u32 level, u32 flags)
{
    ctor_args[0] = (u32)self; ctor_args[1] = (u32)name; ctor_args[2] = level; ctor_args[3] = flags;
    ctor_calls++;
    return (void *)0x77770001u;
}

struct frame {
    u32 r[4];        /* 0  arguments in r0-r3 */
    u32 stk[6];      /* 16 stacked words */
    u32 ret;         /* 40 r0 after the call */
    u32 clob;        /* 44 bit i: r(5+i) changed; bit 8: sp changed */
    u32 sp_at_call;  /* 48 */
};
extern void run_call(struct frame *f, void *block);
extern char blk_neg1[], blk_neg2[], blk_site1[], blk_neg3[], blk_site2[], blk_neg4[], blk_site3[], blk_neg5[], blk_neg6[];

__asm__(
    "    .text\n    .arm\n    .align 2\n"
    /* the "real logCV": records what it was given, returns 0x1234abcd */
    "    .global real_fn\n    .type real_fn, %function\n"
    "real_fn:\n"
    "    ldr   ip, =rec\n"
    "    stmia ip!, {r0, r1, r2, r3}\n"
    "    str   lr, [ip], #4\n"
    "    str   sp, [ip], #4\n"
    "    ldmia sp, {r0, r1, r2, r3}\n"
    "    stmia ip!, {r0, r1, r2, r3}\n"
    "    ldr   r0, [sp, #16]\n"
    "    ldr   r1, [sp, #20]\n"
    "    stmia ip!, {r0, r1}\n"
    "    ldr   r1, [ip]\n"
    "    add   r1, r1, #1\n"
    "    str   r1, [ip]\n"
    "    ldr   r0, =0x1234abcd\n"
    "    bx    lr\n"
    "    .ltorg\n"
    /* run_call(frame, block): r5-r11 get sentinels, the arguments and six stacked words are loaded, then the code jumps to a block that
     * holds the `bl` to the thunk at its fixed address; the block's next instruction branches to common_after */
    "    .global run_call\n    .type run_call, %function\n"
    "run_call:\n"
    "    push  {r4, r5, r6, r7, r8, r9, r10, r11, lr}\n"
    "    sub   sp, sp, #28\n"
    "    mov   r4, r0\n"
    "    mov   ip, r1\n"
    "    mov   r5, #0x51\n    mov   r6, #0x52\n    mov   r7, #0x53\n    mov   r8, #0x54\n    mov   r9, #0x55\n    mov   r10, #0x56\n    mov   r11, #0x57\n"
    "    add   r0, r4, #16\n"
    "    ldmia r0, {r1, r2, r3}\n    stmia sp, {r1, r2, r3}\n"
    "    ldr   r1, [r4, #28]\n    ldr   r2, [r4, #32]\n    ldr   r3, [r4, #36]\n    add   r0, sp, #12\n    stmia r0, {r1, r2, r3}\n"
    "    str   sp, [r4, #48]\n"
    "    ldmia r4, {r0, r1, r2, r3}\n"
    "    bx    ip\n"
    "common_after:\n"
    "    str   r0, [r4, #40]\n"
    "    mov   r0, #0\n"
    "    cmp   r5, #0x51\n    orrne r0, r0, #1\n    cmp   r6, #0x52\n    orrne r0, r0, #2\n    cmp   r7, #0x53\n    orrne r0, r0, #4\n"
    "    cmp   r8, #0x54\n    orrne r0, r0, #8\n    cmp   r9, #0x55\n    orrne r0, r0, #16\n    cmp   r10, #0x56\n    orrne r0, r0, #32\n"
    "    cmp   r11, #0x57\n    orrne r0, r0, #64\n"
    "    ldr   r1, [r4, #48]\n    cmp   sp, r1\n    orrne r0, r0, #256\n"
    "    str   r0, [r4, #44]\n"
    "    add   sp, sp, #28\n"
    "    pop   {r4, r5, r6, r7, r8, r9, r10, r11, pc}\n"
    /* the blocks: bl at exactly these addresses, linked at 0x11ec00 + offset */
    "    .section .callsites, \"ax\"\n    .arm\n"
    "    .org 0x20\n    .global blk_neg1\nblk_neg1:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .org 0x108\n   .global blk_neg2\nblk_neg2:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .org 0x110\n   .global blk_site1\nblk_site1:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .org 0x118\n   .global blk_neg3\nblk_neg3:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .org 0x1ac\n   .global blk_site2\nblk_site2:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .org 0x1b4\n   .global blk_neg4\nblk_neg4:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .org 0x210\n   .global blk_site3\nblk_site3:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .org 0x218\n   .global blk_neg5\nblk_neg5:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .org 0x2fc\n   .global blk_neg6\nblk_neg6:\n    bl _ZN7tracing7Channel5logCVEsPKcz\n    b common_after\n"
    "    .text\n"
);

#include "../logcv_thunk.h"

static void out(const char *s)
{
    u32 n = 0;
    register u32 r0 __asm__("r0") = 1;
    register const char *r1 __asm__("r1") = s;
    register u32 r2 __asm__("r2");
    register u32 r7 __asm__("r7") = 4;
    while (s[n]) n++;
    r2 = n;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
}
static void num(u32 v)
{
    char b[11]; int i;
    b[10] = 0;
    for (i = 9; i >= 0; i--) { b[i] = "0123456789abcdef"[v & 15]; v >>= 4; if (i == 2) break; }
    b[0] = '0'; b[1] = 'x';
    out(b);
}

static int fails;
static void check(int ok, const char *what)
{
    if (!ok) { out("FAIL: "); out(what); out("\n"); fails++; }
}

static void clear(void)
{
    u32 i;
    for (i = 0; i < 16; i++) rec[i] = 0;
    for (i = 0; i < 3; i++) wlcp_thunk_state.site[i] = 0;
    resolver_calls = resolver_misaligned = 0;
}

static void call_block(void *blk, u32 ra, u32 want_site, int real_set, const char *label)
{
    struct frame f;
    u32 i;
    clear();
    f.r[0] = 0x11110001u; f.r[1] = 0x22220002u; f.r[2] = 0x33330003u; f.r[3] = 0x44440004u;
    for (i = 0; i < 6; i++) f.stk[i] = 0xa0a00000u + i + 1;
    f.ret = f.clob = f.sp_at_call = 0;
    wlcp_thunk_state.real = real_set ? (void *)real_fn : 0;
    resolver_mode = 0;
    run_call(&f, blk);
    out(label); out(": ");
    check(f.ret == 0x1234abcdu, "result of the real function not returned to the caller");
    check(rec[12] == 1, "real function not called exactly once");
    for (i = 0; i < 4; i++) check(rec[i] == f.r[i], "r0-r3 changed on the way to the real function");
    for (i = 0; i < 6; i++) check(rec[6 + i] == f.stk[i], "a stacked argument word changed");
    check(rec[4] == ra, "lr seen by the real function is not the caller's return address");
    check(rec[5] == f.sp_at_call, "sp seen by the real function differs from the caller's");
    check(f.clob == 0, "r5-r11 or sp changed across the call");
    check(resolver_calls == (real_set ? 0u : 1u), "resolver call count");
    check(resolver_misaligned == 0, "resolver entered with a misaligned stack");
    for (i = 0; i < 3; i++) check((wlcp_thunk_state.site[i] != 0) == (want_site == i + 1), "site word set / not set as expected");
    out("done\n");
}

int main_c(void)
{
    struct frame f;
    u32 i;
    void *(*ctor)(void *, const void *, u32, u32);
    /* fast path: three sites and six other return addresses */
    call_block(blk_site1, 0x11ed14, 1, 1, "site 1 (0x11ed10), real set");
    call_block(blk_site2, 0x11edb0, 2, 1, "site 2 (0x11edac), real set");
    call_block(blk_site3, 0x11ee14, 3, 1, "site 3 (0x11ee10), real set");
    call_block(blk_neg1, 0x11ec24, 0, 1, "other return address 0x11ec24");
    call_block(blk_neg2, 0x11ed0c, 0, 1, "other return address 0x11ed0c");
    call_block(blk_neg3, 0x11ed1c, 0, 1, "other return address 0x11ed1c");
    call_block(blk_neg4, 0x11edb8, 0, 1, "other return address 0x11edb8");
    call_block(blk_neg5, 0x11ee1c, 0, 1, "other return address 0x11ee1c");
    call_block(blk_neg6, 0x11ef00, 0, 1, "other return address 0x11ef00");
    /* slow path: real pointer NULL, the resolver installs it */
    call_block(blk_site1, 0x11ed14, 1, 0, "site 1, real NULL: resolver then forward");
    call_block(blk_site3, 0x11ee14, 3, 0, "site 3, real NULL: resolver then forward");
    call_block(blk_neg6, 0x11ef00, 0, 0, "other address, real NULL: resolver then forward");
    /* slow path, resolver cannot resolve: the thunk returns 0 to the caller and calls nobody */
    clear();
    f.r[0] = 0x11110001u; f.r[1] = 0x22220002u; f.r[2] = 0x33330003u; f.r[3] = 0x44440004u;
    for (i = 0; i < 6; i++) f.stk[i] = 0xa0a00000u + i + 1;
    f.ret = 0xdead; f.clob = f.sp_at_call = 0;
    wlcp_thunk_state.real = 0; resolver_mode = 1;
    run_call(&f, blk_site2);
    out("real NULL and unresolvable: ");
    check(f.ret == 0 && rec[12] == 0 && resolver_calls == 1 && f.clob == 0 && resolver_misaligned == 0, "no result 0 / callee called / registers changed");
    check(wlcp_thunk_state.site[1] != 0, "the site is still recorded");
    out("done\n");
    /* constructor interposer: plain tail jump */
    ctor = (void *(*)(void *, const void *, u32, u32))_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj;
    out("constructor interposer: ");
    check(ctor((void *)0x1000, (const void *)0x2000, 7, 2) == (void *)0x77770001u && ctor_calls == 1, "constructor result or call count");
    check(ctor_args[0] == 0x1000 && ctor_args[1] == 0x2000 && ctor_args[2] == 7 && ctor_args[3] == 2, "constructor arguments changed");
    out("done\n");
    out("own address helpers: ");
    check(wlcp_self_logcv() == (void *)_ZN7tracing7Channel5logCVEsPKcz, "wlcp_self_logcv is not the logCV interposer's address");
    check(wlcp_self_ctor() == (void *)_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj, "wlcp_self_ctor is not the constructor interposer's address");
    out("done\n");
    if (fails) { out("THUNK TEST FAILED, checks failed: "); num((u32)fails); out("\n"); return 1; }
    out("THUNK TEST OK\n");
    return 0;
}

__asm__(
    "    .text\n    .arm\n    .global _start\n_start:\n"
    "    bl    main_c\n"
    "    mov   r7, #1\n"
    "    svc   0\n"
);
