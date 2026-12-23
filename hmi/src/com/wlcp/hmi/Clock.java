/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/** Milliseconds that never go back. For timers only: not a date, not comparable with a file's time or a log stamp. */
interface Clock {
    long now();
}
