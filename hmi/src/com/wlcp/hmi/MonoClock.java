/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * A Clock built from the wall clock (CDC has no monotonic one): a step outside 0..maxStep between two reads is a clock
 * change (time sync, the user setting the clock) and is counted as changeStep. So it must be read at least every maxStep
 * ms. Any thread may read it.
 */
class MonoClock implements Clock {
    private final long maxStep, changeStep;
    private long last = -1L, mono;

    MonoClock(long maxStep, long changeStep) {
        this.maxStep = maxStep;
        this.changeStep = changeStep;
    }

    public final long now() {
        return at(-1L);
    }

    /** The clock for wall time wall (the host tests); below 0: the wall clock, read under the lock so reads keep their order. */
    final synchronized long at(long wall) {
        long w = wall < 0L ? System.currentTimeMillis() : wall;
        long d = w - last;
        if (last < 0L) {
            mono = w;
        } else if (d < 0L || d > maxStep) {
            changed(d);
            mono += changeStep;
        } else {
            mono += d;
        }
        last = w;
        return mono;
    }

    /** The wall clock was changed by about ms. */
    void changed(long ms) {
    }
}
