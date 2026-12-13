/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/** Every text of the settings app (hmi/APP-DESIGN.md 1.2-1.7), English ASCII only. */
final class Texts {
    private Texts() {
    }

    static final String ENTRY = "Wireless CarPlay";
    static final String TITLE_MAIN = "Wireless CarPlay";
    static final String TITLE_STATUS = "Wireless CarPlay status";
    static final String TITLE_PHONES = "Paired phones";
    static final String TITLE_CONSENT = "CarPlay consent list";
    static final String ROW_CONSENT = "CarPlay consent list (car)";
    static final String CONSENT_NA = "Not available yet";
    static final String CONSENT_OURS = "Wireless CarPlay (all phones)";
    static final String CONSENT_EMPTY = "The list is empty";
    static final String MORE_CONSENT = " more";

    static final String ROW_STATUS = "Status";
    static final String ROW_WIRELESS = "Wireless CarPlay";
    static final String ROW_AUTO = "Connect automatically";
    static final String ROW_PHONES_SET = "Phones";
    static final String ROW_HOTSPOT = "Wi-Fi hotspot on at start";
    static final String ROW_PAIRED = "Paired phones";

    static final String ROW_STATE = "State";
    static final String ROW_PHONE = "Phone";
    static final String ROW_REASON = "Reason";
    static final String ROW_VERSION = "Version";
    static final String ROW_LICENCE = "Licence";
    static final String LICENCE_TEXT = "GPL-3.0-or-later. Based on LIVI by Lasse Heitgres (github.com/f-io/LIVI)";
    static final String ROW_RESTART = "Restart wireless CarPlay";

    static final String ON = "On";
    static final String OFF = "Off";
    static final String ALL_PHONES = "All phones";
    static final String DEFAULT_ONLY = "Default phone only";

    static final String ST_OFF = "Off";
    static final String ST_WAITING = "Waiting for phone";
    static final String ST_CONNECTING = "Connecting";
    static final String ST_CONNECTED = "Connected";
    static final String ST_CABLE = "iPhone on cable - wireless paused";

    static final String CONFIRM_OFF = "This ends the running CarPlay.";
    static final String CONFIRM_RESTART = "Restart wireless CarPlay? A running CarPlay ends.";
    static final String OK = "OK";
    static final String CANCEL = "Cancel";
    static final String RESTART = "Restart";

    static final String NOT_RUNNING = "Wireless CarPlay is not running.";
    static final String STALE = "Status not updated (service stopped?).";
    static final String SAVE_FAILED = "Settings could not be saved.";
    static final String SETTINGS_BAD = "Settings file damaged - defaults used.";
    static final String RESTARTING = "Restarting...";
    static final String NO_ANSWER = "No answer from the service.";

    static final String NO_PHONES = "No phones known yet";
    static final String OTHER_PAIRINGS = "Other CarPlay pairings: ";
    static final String MORE = " more (see GEM status)";

    /** The reason text of an error code of the status file (1.5); null for an unknown code. */
    static String error(String code, String name) {
        if (code == null) return null;
        if (code.equals("E_LATCHED")) return "Service stopped after repeated faults. Use Restart.";
        if (code.equals("E_STUCK")) return "Service does not respond. Switch the ignition off and on.";
        if (code.equals("E_NO_HOTSPOT")) return "Car Wi-Fi hotspot is off.";
        if (code.equals("E_MFI")) return "Authentication chip did not answer.";
        if (code.equals("E_AUTH")) return "iPhone refused authentication.";
        if (code.equals("E_PAIR_REFUSED")) return "Pairing refused - reconnect over Bluetooth and try again.";
        if (code.equals("E_UNKNOWN_PEER")) {
            return "iPhone knows another car identity. On the iPhone: Settings > General > CarPlay > this car > Forget This Car.";
        }
        if (code.equals("E_POLICY")) return (name == null ? "The phone" : name).concat(" is not the default phone.");
        if (code.equals("E_NO_DEFAULT")) return "No default phone set - all phones allowed.";
        if (code.equals("E_SESSION_TIMEOUT")) return "iPhone joined but CarPlay did not start.";
        if (code.equals("E_PHONE_GONE")) return "iPhone left the car Wi-Fi.";
        if (code.equals("E_SETTINGS")) return SETTINGS_BAD;
        if (code.equals("E_TIMEOUT")) return NO_ANSWER;
        if (code.equals("E_STALE")) return STALE;
        return null;
    }
}
