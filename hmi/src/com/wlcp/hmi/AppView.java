/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import com.pmcp.ui.ext.ChoiceListener;
import com.pmcp.ui.ext.Entry;
import com.pmcp.ui.ext.MenuExtension;
import com.pmcp.ui.ext.MenuHost;
import com.pmcp.ui.ext.Page;
import com.pmcp.ui.ext.Row;

/**
 * The settings app's page logic behind SettingsEntry (hmi/APP-DESIGN.md 4.1-4.3): created only by SettingsEntry (by name), so it may use
 * com.pmcp.ui.ext. Every call comes on the HMI thread inside pmcp-ui's callbacks; widgets are touched only there, from
 * the worker's last snapshot (AppRuntime). Any Throwable switches the app off for this HMI start (our own guard;
 * pmcp-ui has its own).
 */
public final class AppView implements MenuExtension {
    private MenuHost host;
    private Entry entry;
    private Page page;
    private Row[] rows;
    private AppModel.RowSpec[] specs;
    private AppModel.Ui ui;
    private AppRuntime rt;
    private boolean off;
    /** The extension API agreed with pmcp-ui (SettingsEntry.apiVersion): 1 = 6 rows, 2 = 24 rows (scrolling). */
    private final int api;

    public AppView() {
        this(SettingsEntry.hostApi());
    }

    /** Host tests: a fixed API. */
    AppView(int api) {
        this.api = api == 2 ? 2 : 1;
    }

    public int apiVersion() {
        return api;
    }

    public String id() {
        return "wlcp";
    }

    public void attach(MenuHost h) {
        try {
            drop();
            off = false;
            host = h;
            if (AppRuntime.disabled()) {
                off = true;
                host = null;
                return;
            }
            ui = new AppModel.Ui();
            ui.maxRows = api == 2 ? AppModel.MAX_ROWS_2 : AppModel.MAX_ROWS;
            rt = AppRuntime.start(true);
            if (rt == null) {
                off = true;
                return;
            }
            entry = h.addEntry(Texts.ENTRY, AppModel.entryValue(rt.snapshot()), new Act(this, AppModel.A_NONE, -1));
            rt.log(entry == null ? "attach: no entry (the host took an earlier one)"
                    : "attach: entry added (api ".concat(String.valueOf(api)).concat(")"));
        } catch (Throwable t) {
            fail(t);
        }
    }

    public void refresh() {
        if (off || rt == null) return;
        try {
            rt.touch();
            AppModel.Snapshot s = rt.snapshot();
            if (entry != null) {
                entry.setValue(AppModel.entryValue(s));
                entry.setEnabled(!s.appDisabled);
            }
            if (page != null && page.isOpen()) show();
        } catch (Throwable t) {
            fail(t);
        }
    }

    public void detach() {
        try {
            if (rt != null) rt.stop(true);
        } catch (Throwable t) {
            // nothing more to stop
        }
        drop();
    }

    public void failure() {
        detach();
        off = true;
    }

    private void drop() {
        host = null;
        entry = null;
        page = null;
        rows = null;
        specs = null;
        rt = null;
    }

    private void fail(Throwable t) {
        off = true;
        try {
            if (host != null) host.log("app off: ".concat(String.valueOf(t)));
        } catch (Throwable ignored) {
            // the host's log is best effort
        }
        try {
            AppRuntime.markOff(t);
        } catch (Throwable ignored) {
            // wl internals missing: nothing runs anyway
        }
        drop();
    }

    /** The entry was tapped (or Pages.open): the main page. */
    void open() {
        ui.view = AppModel.VIEW_MAIN;
        show();
    }

    /** (Re)builds the page for the current view; openPage on an open page replaces its content. */
    private void show() {
        rt.touch();
        AppModel.Snapshot s = rt.snapshot();
        long now = System.currentTimeMillis();
        AppModel.reconcile(s, ui, now);
        Page p = host.openPage(AppModel.title(ui.view));
        page = p;
        if (p == null) {
            rows = null;
            specs = null;
            return;
        }
        AppModel.RowSpec[] r = AppModel.rows(s, ui, now);
        specs = r;
        rows = new Row[r.length];
        for (int i = 0; i < r.length; i++) {
            AppModel.RowSpec spec = r[i];
            int kind = spec.kind == AppModel.CHOICE ? Page.CHOICE : spec.kind == AppModel.BUTTON ? Page.BUTTON : Page.TEXT;
            Runnable press = spec.kind == AppModel.TEXT ? null : new Act(this, spec.action, i);
            Row row = p.addRow(kind, spec.label, spec.value, press);
            if (row == null) break;
            rows[i] = row;
        }
        p.onBack(new Act(this, -1, -1));
        if (ui.view == AppModel.VIEW_CONFIRM) {
            p.confirm(AppModel.question(ui.question), AppModel.okText(ui.question), Texts.CANCEL,
                    new Act(this, ui.question, -1));
        }
    }

    /** The question page (at most 4 rows, so pmcp-ui shows the note): OK in the popup, Cancel row or back returns. */
    private void ask(int question) {
        ui.question = question;
        ui.backView = ui.view == AppModel.VIEW_CONFIRM ? ui.backView : ui.view;
        ui.view = AppModel.VIEW_CONFIRM;
        show();
    }

    /** A tap on a row (BUTTON or CHOICE), the entry (action A_NONE, row -1) or back (action -1). */
    void press(int action, int row) {
        if (action == -1 || action == AppModel.A_CANCEL) {
            if (ui.view == AppModel.VIEW_CONFIRM) {
                ui.view = ui.backView;
                show();
            } else if (ui.view == AppModel.VIEW_CONSENT) {
                ui.view = AppModel.VIEW_PHONES;
                ui.consent = null;
                show();
            } else if (ui.view != AppModel.VIEW_MAIN) {
                ui.view = AppModel.VIEW_MAIN;
                show();
            } else if (page != null) {
                Page p = page;
                page = null;
                rows = null;
                p.close();
            }
            return;
        }
        if (row < 0) {
            open();
            return;
        }
        if (action == AppModel.A_STATUS) {
            ui.view = AppModel.VIEW_STATUS;
            show();
        } else if (action == AppModel.A_PHONES) {
            ui.view = AppModel.VIEW_PHONES;
            show();
        } else if (action == AppModel.A_CONSENT) {
            ui.consent = readConsent();
            ui.view = AppModel.VIEW_CONSENT;
            show();
        } else if (action == AppModel.A_RESTART) {
            ask(AppModel.Q_RESTART);
        } else if (action >= AppModel.A_CHOICE && page != null && rows != null && row < rows.length && rows[row] != null) {
            AppModel.RowSpec spec = specs[row];
            page.setChoices(rows[row], spec.choices, spec.selected, new Act(this, action, row));
        }
    }

    /** The factory consent list, read once when its page opens (an in-memory copy, no I/O); any Throwable: null
     *  ("Not available yet"), logged, the app stays on. */
    private ConsentList.Entry[] readConsent() {
        try {
            ConsentList.Entry[] c = ConsentList.read();
            rt.log(c == null ? "consent list: not available" : "consent list: ".concat(String.valueOf(c.length)).concat(" entries shown"));
            return c;
        } catch (Throwable t) {
            rt.log("consent list: read failed: ".concat(String.valueOf(t)));
            return null;
        }
    }

    /** OK of the restart question (Q_RESTART) or of "This ends the running CarPlay." (Q_OFF). */
    void confirmed(int action) {
        if (ui.view != AppModel.VIEW_CONFIRM || ui.question != action) return;
        ui.view = ui.backView;
        if (action == AppModel.Q_RESTART) {
            long seq = System.currentTimeMillis() % 999999999L + 1;
            ui.restartSeq = seq;
            ui.restartAt = System.currentTimeMillis();
            rt.enqueueRestart(seq);
        } else if (action == AppModel.Q_OFF) {
            setChoice(SettingsFile.K_WIRELESS, 0);
        }
        show();
    }

    /** An item of a drop-down was tapped. */
    void chosen(int action, int index) {
        int key = action - AppModel.A_CHOICE;
        if (key < 0 || key > 3) return;
        int value = AppModel.valueOf(key, index);
        AppModel.Snapshot s = rt.snapshot();
        if (value == AppModel.shown(s, ui, key)) return;
        if (key == SettingsFile.K_WIRELESS && value == 0 && s.status.present && s.status.state.equals("connected")) {
            ask(AppModel.Q_OFF);
            return;
        }
        setChoice(key, value);
        show();
    }

    private void setChoice(int key, int value) {
        ui.pending[key] = value;
        ui.pendingId[key] = rt.enqueueWrite(key, value);
    }

    /** Every callback object: guards each call; a Throwable switches the app off. */
    private static final class Act implements Runnable, ChoiceListener {
        private final AppView owner;
        private final int action;
        private final int row;

        Act(AppView owner, int action, int row) {
            this.owner = owner;
            this.action = action;
            this.row = row;
        }

        public void run() {
            AppView o = owner;
            if (o.off || o.rt == null) return;
            try {
                if (action <= -2) o.confirmed(action);
                else o.press(action, row);
            } catch (Throwable t) {
                o.fail(t);
            }
        }

        public void chosen(int index) {
            AppView o = owner;
            if (o.off || o.rt == null) return;
            try {
                o.chosen(action, index);
            } catch (Throwable t) {
                o.fail(t);
            }
        }
    }
}
