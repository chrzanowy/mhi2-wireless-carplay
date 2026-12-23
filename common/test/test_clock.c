/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wl_clock.h: the deadline, the elapsed time and the clock, at the edges where unsigned time goes wrong. */
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "wl_clock.h"

static int g_checks, g_fails;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* due, waiting and left always say the same */
static void agree(const wl_deadline *d, uint64_t now)
{
    int due = wl_deadline_due(d, now), waiting = wl_deadline_waiting(d, now), left = wl_deadline_left_ms(d, now);
    CHECK(!due == !(left == 0));
    CHECK(!waiting == !(left > 0));
    CHECK(due + waiting + (left < 0) == 1);
    CHECK((left < 0) == !d->armed);
}

static uint64_t fake_now(void *ctx) { return *(uint64_t *)ctx; }

int main(void)
{
    static const uint64_t NOWS[] = {0, 1, 999, 1000, 1001, 0x7fffffffu, 0xffffffffu, 0x100000000u, UINT64_MAX - 1, UINT64_MAX};
    static const uint32_t AFTERS[] = {0, 1, 1000, 0x7fffffffu, 0x80000000u, 0xffffffffu};
    wl_deadline d, z;
    size_t i, k, n;

    /* unarmed: nothing, whatever the clock says; all zero bytes are the same as cleared */
    memset(&d, 0, sizeof d);
    for (i = 0; i < sizeof NOWS / sizeof NOWS[0]; i++) {
        CHECK(!wl_deadline_due(&d, NOWS[i]) && !wl_deadline_waiting(&d, NOWS[i]) && wl_deadline_left_ms(&d, NOWS[i]) == -1);
        agree(&d, NOWS[i]);
    }
    wl_deadline_set(&d, 5, 6);
    wl_deadline_clear(&d);
    z = d;
    CHECK(!z.armed && z.at_ms == 0 && wl_deadline_left_ms(&z, UINT64_MAX) == -1);

    /* before, at and after the moment */
    wl_deadline_set(&d, 10000, 250);
    CHECK(d.at_ms == 10250);
    CHECK(!wl_deadline_due(&d, 10000) && wl_deadline_left_ms(&d, 10000) == 250);
    CHECK(!wl_deadline_due(&d, 10249) && wl_deadline_left_ms(&d, 10249) == 1);
    CHECK(wl_deadline_due(&d, 10250) && wl_deadline_left_ms(&d, 10250) == 0);
    CHECK(wl_deadline_due(&d, 99999) && wl_deadline_left_ms(&d, 99999) == 0);

    /* set by a newer clock than the one it is compared with (the bug this type exists for): it waits, it does not fire */
    CHECK(!wl_deadline_due(&d, 9999) && wl_deadline_left_ms(&d, 9999) == 251);
    CHECK(!wl_deadline_due(&d, 0) && wl_deadline_left_ms(&d, 0) == 10250);

    /* 0 ms = due at once, also at time 0; setting again moves it */
    wl_deadline_set(&d, 0, 0);
    CHECK(d.armed && wl_deadline_due(&d, 0));
    wl_deadline_set(&d, 100, 50);
    wl_deadline_set(&d, 140, 50);
    CHECK(!wl_deadline_due(&d, 150) && wl_deadline_due(&d, 190));

    /* the end of the range: saturates, never wraps into the past */
    wl_deadline_set(&d, UINT64_MAX - 10, 100);
    CHECK(d.at_ms == UINT64_MAX && !wl_deadline_due(&d, UINT64_MAX - 1) && wl_deadline_due(&d, UINT64_MAX));
    wl_deadline_set(&d, UINT64_MAX - 100, 100);
    CHECK(d.at_ms == UINT64_MAX);

    /* where a 32-bit millisecond clock wraps (49.7 days) and where its signed difference turns over (24.8 days) */
    wl_deadline_set(&d, 0xffffffffu - 10u, 100);
    CHECK(d.at_ms == 0x100000059u && !wl_deadline_due(&d, 0xffffffffu) && wl_deadline_left_ms(&d, 0xffffffffu) == 90);
    CHECK(!wl_deadline_due(&d, 0x100000058u) && wl_deadline_due(&d, 0x100000059u));
    wl_deadline_set(&d, 0, 0xffffffffu);
    CHECK(!wl_deadline_due(&d, 0x80000000u) && wl_deadline_due(&d, 0xffffffffu));
    CHECK(wl_deadline_left_ms(&d, 0) == INT_MAX);        /* more than an int holds: clamped */
    CHECK(wl_deadline_left_ms(&d, 0x80000000u) == INT_MAX && wl_deadline_left_ms(&d, 0x80000001u) == INT_MAX - 1);

    for (i = 0; i < sizeof NOWS / sizeof NOWS[0]; i++)
        for (k = 0; k < sizeof AFTERS / sizeof AFTERS[0]; k++)
            for (n = 0; n < sizeof NOWS / sizeof NOWS[0]; n++) {
                wl_deadline_set(&d, NOWS[i], AFTERS[k]);
                CHECK(d.at_ms >= NOWS[i]);
                agree(&d, NOWS[n]);
            }

    CHECK(WL_LEFT_MAX_MS == INT_MAX);

    /* waits for poll */
    CHECK(wl_sooner_ms(-1, -1) == -1 && wl_sooner_ms(-1, 5) == 5 && wl_sooner_ms(5, -1) == 5);
    CHECK(wl_sooner_ms(3, 5) == 3 && wl_sooner_ms(5, 3) == 3 && wl_sooner_ms(0, 5) == 0 && wl_sooner_ms(5, 0) == 0);

    /* elapsed: a newer stamp is "just now", never a wrap */
    CHECK(wl_elapsed_ms(1000, 400) == 600 && wl_elapsed_ms(1000, 1000) == 0 && wl_elapsed_ms(1000, 1001) == 0);
    CHECK(wl_elapsed_ms(0, UINT64_MAX) == 0 && wl_elapsed_ms(UINT64_MAX, 0) == UINT64_MAX);
    CHECK(wl_elapsed_ms(0x100000010u, 0xfffffff0u) == 0x20);
    CHECK(wl_elapsed_ns(1000, 400) == 600 && wl_elapsed_ns(1000, 1000) == 0 && wl_elapsed_ns(1000, 1001) == 0);

    /* the clocks: one source, both units; a test's clock behind the same type */
    {
        uint64_t a = wl_mono_ns(), ms = wl_mono_ms(), b = wl_mono_ns(), t = 7;
        wl_clock c = wl_clock_mono();
        CHECK(b >= a && ms >= a / 1000000u && ms <= b / 1000000u);
        CHECK(wl_clock_now_ms(&c) >= ms);
        c.now_ms = fake_now;
        c.ctx = &t;
        CHECK(wl_clock_now_ms(&c) == 7);
        t = 8;
        CHECK(wl_clock_now_ms(&c) == 8);
    }
    printf("test_clock: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails != 0;
}
