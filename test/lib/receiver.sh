# SPDX-License-Identifier: GPL-3.0-or-later
# The receiver end to end: WL installed, started through the installed wrapper with the real guard.
use wrapper guard
rx_unit() { g_reap; wl_unit; id_put; }
rwrun() { mkguard; BT_GUARD=$GR bt_run; }    # the installed wrapper with the guard replaced by a short-round copy
