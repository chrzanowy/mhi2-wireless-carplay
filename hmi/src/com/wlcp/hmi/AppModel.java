/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * The settings app as a pure function (hmi/APP-DESIGN.md 1.2-1.7): the worker's snapshot of the files plus the app's own
 * view state give the rows of the one page. No I/O, no widgets: host-tested by table (TestApp).
 */
final class AppModel {
    private AppModel() {
    }

    static final int VIEW_MAIN = 0, VIEW_STATUS = 1, VIEW_PHONES = 2, VIEW_CONFIRM = 3, VIEW_CONSENT = 4;
    /** The confirm questions (VIEW_CONFIRM): restart, or Wireless CarPlay Off while a session runs. */
    static final int Q_RESTART = -2, Q_OFF = -3;
    /** The row kinds of the host's Page (TEXT, BUTTON, CHOICE). */
    static final int TEXT = 0, BUTTON = 1, CHOICE = 2;
    /** Rows per page: pmcp-ui API 1 (Page.MAX_ROWS) and API 2 (Page2.MAX_ROWS_2, a scrolling page). */
    static final int MAX_ROWS = 6, MAX_ROWS_2 = 24;
    static final int A_NONE = 0, A_STATUS = 1, A_PHONES = 2, A_RESTART = 3, A_CANCEL = 4, A_CONSENT = 5, A_CHOICE = 10;
    static final long SAVE_FAILED_SHOW_MS = 60000L, RESTART_WAIT_MS = 30000L;

    /** What the worker read (one immutable object per tick, published through one volatile reference). */
    static final class Snapshot {
        SettingsFile settings = new SettingsFile();
        boolean btClientOn;
        StatusFile status = new StatusFile();
        /** The heartbeat did not change for 5 s. */
        boolean stale;
        PhonesFile phones = new PhonesFile();
        /** Pairing identifiers of airplayd's peers file; null = unreadable. */
        String[] peers = new String[0];
        /** Confirmed Bluetooth list of this HMI start; null = none ("?"). */
        String[] trusted;
        String version = "-";
        boolean appDisabled;
        /** The id of the last write job done, and per settings key the id of its last failed write. */
        long writeDone;
        final long[] writeFailed = new long[4];
        long resetDone = -1L;
    }

    /** The app's own view state; touched only on the HMI thread inside the host's callbacks. */
    static final class Ui {
        int view = VIEW_MAIN;
        final int[] pending = {-1, -1, -1, -1};
        final long[] pendingId = new long[4];
        long saveFailedAt = -1L;
        long restartSeq;
        long restartAt;
        /** VIEW_CONFIRM: which question (Q_RESTART, Q_OFF) and the view to return to. */
        int question;
        int backView = VIEW_MAIN;
        /** VIEW_CONSENT: the factory consent list read when the page was opened; null = not available. */
        ConsentList.Entry[] consent;
        /** Rows the host's page takes: MAX_ROWS (API 1) or MAX_ROWS_2 (API 2). */
        int maxRows = MAX_ROWS;
    }

    static final class RowSpec {
        final int kind;
        final String label;
        final String value;
        final int action;
        final String[] choices;
        final int selected;

        RowSpec(int kind, String label, String value, int action, String[] choices, int selected) {
            this.kind = kind;
            this.label = label;
            this.value = value;
            this.action = action;
            this.choices = choices;
            this.selected = selected;
        }
    }

    static String title(int view) {
        return view == VIEW_STATUS ? Texts.TITLE_STATUS : view == VIEW_PHONES ? Texts.TITLE_PHONES
                : view == VIEW_CONSENT ? Texts.TITLE_CONSENT : Texts.TITLE_MAIN;
    }

    /** Pending choices end when their write is done (failed: "Settings could not be saved." for a minute); a restart
     *  ends when reset.result carries its seq. */
    static void reconcile(Snapshot s, Ui ui, long now) {
        for (int k = 0; k < 4; k++) {
            long id = ui.pendingId[k];
            if (id != 0 && s.writeDone >= id) {
                if (s.writeFailed[k] == id) ui.saveFailedAt = now;
                ui.pending[k] = -1;
                ui.pendingId[k] = 0;
            }
        }
        if (ui.restartSeq != 0 && s.resetDone == ui.restartSeq) ui.restartSeq = 0;
    }

    /** The one-line state (1.4): the entry's value and the State row. */
    static String state(Snapshot s) {
        StatusFile st = s.status;
        if (!st.present || st.state.equals("off")) return Texts.ST_OFF;
        if (st.state.equals("waiting")) return Texts.ST_WAITING;
        if (st.state.equals("cable")) return Texts.ST_CABLE;
        String base = st.state.equals("connected") ? Texts.ST_CONNECTED : Texts.ST_CONNECTING;
        return st.name == null ? base : base.concat(": ").concat(st.name);
    }

    /** The reason (1.5), or null: the app's own first, then the service's. */
    static String reason(Snapshot s, Ui ui, long now) {
        if (ui.saveFailedAt >= 0 && now - ui.saveFailedAt < SAVE_FAILED_SHOW_MS) return Texts.SAVE_FAILED;
        if (ui.restartSeq != 0) return now - ui.restartAt < RESTART_WAIT_MS ? Texts.RESTARTING : Texts.NO_ANSWER;
        StatusFile st = s.status;
        if (!st.present) return Texts.NOT_RUNNING;
        if (st.bad || s.stale) return Texts.STALE;
        if (!s.settings.ok) return Texts.SETTINGS_BAD;
        if (st.errRecent()) {
            String t = Texts.error(st.err, st.name);
            return t != null ? t : st.err;
        }
        return null;
    }

    static String entryValue(Snapshot s) {
        return state(s);
    }

    static int shown(Snapshot s, Ui ui, int key) {
        return ui.pending[key] >= 0 ? ui.pending[key] : s.settings.value(key, s.btClientOn);
    }

    /** The drop-down items of a settings key and the index of a value (1 = On / Default phone only). */
    static String[] choices(int key) {
        return key == SettingsFile.K_PHONES ? new String[] {Texts.ALL_PHONES, Texts.DEFAULT_ONLY}
                : new String[] {Texts.ON, Texts.OFF};
    }

    static int index(int key, int value) {
        return key == SettingsFile.K_PHONES ? value : value == 1 ? 0 : 1;
    }

    static int valueOf(int key, int index) {
        return key == SettingsFile.K_PHONES ? (index == 1 ? 1 : 0) : index == 0 ? 1 : 0;
    }

    static RowSpec[] rows(Snapshot s, Ui ui, long now) {
        if (ui.view == VIEW_STATUS) return statusRows(s, ui, now);
        if (ui.view == VIEW_PHONES) return phoneRows(s, ui.maxRows);
        if (ui.view == VIEW_CONFIRM) return confirmRows(ui);
        if (ui.view == VIEW_CONSENT) return consentRows(ui.consent, ui.maxRows);
        return mainRows(s, ui, now);
    }

    static RowSpec[] mainRows(Snapshot s, Ui ui, long now) {
        String r = reason(s, ui, now);
        String st = state(s);
        RowSpec[] out = new RowSpec[6];
        out[0] = new RowSpec(BUTTON, Texts.ROW_STATUS, r == null ? st : st.concat(" - ").concat(r), A_STATUS, null, -1);
        out[1] = choice(s, ui, SettingsFile.K_WIRELESS, Texts.ROW_WIRELESS);
        out[2] = choice(s, ui, SettingsFile.K_AUTO, Texts.ROW_AUTO);
        out[3] = choice(s, ui, SettingsFile.K_PHONES, Texts.ROW_PHONES_SET);
        out[4] = choice(s, ui, SettingsFile.K_HOTSPOT, Texts.ROW_HOTSPOT);
        out[5] = new RowSpec(BUTTON, Texts.ROW_PAIRED, pairedValue(s), A_PHONES, null, -1);
        return out;
    }

    private static RowSpec choice(Snapshot s, Ui ui, int key, String label) {
        String[] items = choices(key);
        int sel = index(key, shown(s, ui, key));
        return new RowSpec(CHOICE, label, items[sel], A_CHOICE + key, items, sel);
    }

    static String pairedValue(Snapshot s) {
        String n = s.peers == null ? "?" : String.valueOf(s.peers.length);
        String m = s.trusted == null ? "?" : String.valueOf(s.trusted.length);
        return "CarPlay ".concat(n).concat(", Bluetooth ").concat(m);
    }

    /** The question on its own page: pmcp-ui shows the confirm note only on a page with at most 4 rows. */
    static String question(int q) {
        return q == Q_RESTART ? Texts.CONFIRM_RESTART : Texts.CONFIRM_OFF;
    }

    static String okText(int q) {
        return q == Q_RESTART ? Texts.RESTART : Texts.OK;
    }

    static RowSpec[] confirmRows(Ui ui) {
        return new RowSpec[] {
            new RowSpec(TEXT, question(ui.question), "", A_NONE, null, -1),
            new RowSpec(BUTTON, Texts.CANCEL, "", A_CANCEL, null, -1)};
    }

    static RowSpec[] statusRows(Snapshot s, Ui ui, long now) {
        String r = reason(s, ui, now);
        String name = s.status.present && s.status.name != null ? s.status.name : "-";
        String ver = s.version.concat(" / ").concat(s.status.present ? s.status.ver : "-");
        return new RowSpec[] {
            new RowSpec(TEXT, Texts.ROW_STATE, state(s), A_NONE, null, -1),
            new RowSpec(TEXT, Texts.ROW_PHONE, name, A_NONE, null, -1),
            new RowSpec(TEXT, Texts.ROW_REASON, r == null ? "-" : r, A_NONE, null, -1),
            new RowSpec(TEXT, Texts.ROW_VERSION, ver, A_NONE, null, -1),
            new RowSpec(TEXT, Texts.ROW_LICENCE, Texts.LICENCE_TEXT, A_NONE, null, -1),
            new RowSpec(BUTTON, Texts.ROW_RESTART, "", A_RESTART, null, -1)};
    }

    /** 1.7: one row per phone (newest first), then "Other CarPlay pairings: K"; more than max-1 rows: max-2 and "+K more"
     *  (API 1, max 6: 4 and "+K more"); the last row is always the button to the factory CarPlay consent list (car
     *  2026-12-11). */
    static RowSpec[] phoneRows(Snapshot s, int max) {
        RowSpec[] p = phoneList(s, max - 1);
        RowSpec[] out = new RowSpec[p.length + 1];
        System.arraycopy(p, 0, out, 0, p.length);
        out[p.length] = new RowSpec(BUTTON, Texts.ROW_CONSENT, "", A_CONSENT, null, -1);
        return out;
    }

    /** The factory consent list (newest first): one row per entry, more than max: max-1 and "+K more"; read only. The
     *  factory keeps at most 10 entries, so API 2 (24 rows) shows them all. */
    static RowSpec[] consentRows(ConsentList.Entry[] c, int max) {
        if (c == null) return new RowSpec[] {new RowSpec(TEXT, Texts.CONSENT_NA, "", A_NONE, null, -1)};
        if (c.length == 0) return new RowSpec[] {new RowSpec(TEXT, Texts.CONSENT_EMPTY, "", A_NONE, null, -1)};
        int n = c.length > max ? max - 1 : c.length;
        RowSpec[] out = new RowSpec[c.length > max ? max : c.length];
        for (int i = 0; i < n; i++) out[i] = new RowSpec(TEXT, consentLabel(c[i]), consentValue(c[i]), A_NONE, null, -1);
        if (c.length > max) {
            out[max - 1] = new RowSpec(TEXT, "+".concat(String.valueOf(c.length - n)).concat(Texts.MORE_CONSENT), "",
                    A_NONE, null, -1);
        }
        return out;
    }

    static String consentLabel(ConsentList.Entry e) {
        String a = e.address == null ? "" : e.address;
        if (a.equals(WlRuntime.CONSENT_ADDRESS)) return Texts.CONSENT_OURS;
        String tail = a.length() >= 2 ? "..:".concat(a.substring(a.length() - 2)) : "..:?";
        if (e.name != null && e.name.length() > 0) return e.name.concat(" ").concat(tail);
        return "Phone ".concat(tail);
    }

    /** The last connection method (DSI CONNECTIONMETHOD_*), and "blocked" for a blacklisted entry. */
    static String consentValue(ConsentList.Entry e) {
        int m = e.lastMethod;
        String t = m == 4 ? "CarPlay" : m == 2 ? "CarPlay (unverified)" : m == 8 ? "Android Auto" : m == 1 ? "MirrorLink"
                : m == 32 ? "CarLife" : m == 16 ? "CarPlay (wrong port)" : "method ".concat(String.valueOf(m));
        return e.blacklisted ? t.concat("  blocked") : t;
    }

    private static RowSpec[] phoneList(Snapshot s, int max) {
        PhonesFile p = s.phones;
        int others = 0;
        if (s.peers != null) {
            for (int i = 0; i < s.peers.length; i++) {
                boolean named = false;
                for (int j = 0; j < p.n && !named; j++) named = s.peers[i].equals(p.peer[j]);
                if (!named) others++;
            }
        }
        // car 2026-12-04: a phone paired by Bluetooth only never reaches wlcpd's phones file; it gets its own row
        String[] btOnly = btOnly(s);
        int total = p.n + btOnly.length + (others > 0 ? 1 : 0);
        if (total == 0) return new RowSpec[] {new RowSpec(TEXT, Texts.NO_PHONES, "", A_NONE, null, -1)};
        int shownRows = total > max ? max : total;
        RowSpec[] out = new RowSpec[shownRows];
        int listed = total > max ? max - 1 : total;
        for (int i = 0; i < listed; i++) {
            int j = p.n - 1 - i;
            int k = i - p.n;
            if (j >= 0) out[i] = new RowSpec(TEXT, phoneLabel(p, j), phoneValue(s, j), A_NONE, null, -1);
            else if (k < btOnly.length) out[i] = new RowSpec(TEXT, "Phone ..:".concat(btOnly[k].substring(15)),
                    "CP no  BT yes", A_NONE, null, -1);
            else out[i] = new RowSpec(TEXT, Texts.OTHER_PAIRINGS.concat(String.valueOf(others)), "", A_NONE, null, -1);
        }
        if (total > max) {
            out[max - 1] = new RowSpec(TEXT, "+".concat(String.valueOf(total - listed)).concat(Texts.MORE), "",
                    A_NONE, null, -1);
        }
        return out;
    }

    /** The car's trusted Bluetooth addresses that no entry of the phones file names (either byte order). */
    static String[] btOnly(Snapshot s) {
        if (s.trusted == null) return new String[0];
        PhonesFile p = s.phones;
        String[] tmp = new String[s.trusted.length];
        int c = 0;
        for (int i = 0; i < s.trusted.length; i++) {
            boolean known = false;
            for (int j = 0; j < p.n && !known; j++) known = PhonesFile.listed(new String[] {s.trusted[i]}, p.bt[j]);
            if (!known) tmp[c++] = s.trusted[i];
        }
        String[] out = new String[c];
        System.arraycopy(tmp, 0, out, 0, c);
        return out;
    }

    static String phoneLabel(PhonesFile p, int j) {
        if (p.name[j] != null && p.name[j].length() > 0) return p.name[j];
        return "Phone ..:".concat(p.bt[j].substring(15));
    }

    static String phoneValue(Snapshot s, int j) {
        PhonesFile p = s.phones;
        boolean cp = false;
        if (p.peer[j] != null && s.peers != null) {
            for (int i = 0; i < s.peers.length && !cp; i++) cp = s.peers[i].equals(p.peer[j]);
        }
        String bt = s.trusted == null ? "?" : PhonesFile.listed(s.trusted, p.bt[j]) ? "yes" : "no";
        StringBuffer b = new StringBuffer(40).append("CP ").append(cp ? "yes" : "no").append("  BT ").append(bt);
        String hint = null;
        if (s.status.present && s.status.state.equals("connected") && s.status.name != null
                && s.status.name.equals(p.name[j])) {
            hint = "connected";
        } else if (p.del[j]) {
            hint = "forget now";
        } else if (p.miss[j] > 0 && p.miss[j] < 3) {
            hint = "forget ".concat(String.valueOf(p.miss[j])).concat("/3");
        }
        if (hint != null) b.append("  ").append(hint);
        return b.toString();
    }
}
