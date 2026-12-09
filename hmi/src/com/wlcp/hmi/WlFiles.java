/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;

/**
 * File and UDP I/O with our daemons (DESIGN.md "IPC"). Only J9 CDC 1.1 API (checked by RefCheck against the unit's own
 * class library): no java.nio, no StringBuilder, no try-with-resources.
 */
final class WlFiles {
    private final String session;
    private final String request;
    private final String state;
    private final String kill;
    private final String log;
    private final String logOk;
    private final int udpPort;
    private final byte[] buffer = new byte[Session.MAX_BYTES + 1];

    /** One log file: at this size it becomes LOG.1 (an older .1 is replaced), so at most 2 x 24 KB (WL log budget 512 KB in
     *  /mnt/ota/wlcp/logs, user decision 2026-11-28). */
    static final int LOG_CAP = 24 * 1024;

    WlFiles(String session, String request, String state, String kill, String log, int udpPort) {
        this(session, request, state, kill, log, null, udpPort);
    }

    /** logOk: a marker file the guard keeps while the log's file system has at least 1024 KB free (J9 here has no free-space
     *  call); without it nothing is logged. null: no marker needed (tests). */
    WlFiles(String session, String request, String state, String kill, String log, String logOk, int udpPort) {
        this.logOk = logOk;
        this.session = session;
        this.request = request;
        this.state = state;
        this.kill = kill;
        this.log = log;
        this.udpPort = udpPort;
    }

    boolean killSwitch() {
        return new File(kill).exists();
    }

    /** HFP_DROP_ON next to the kill switch: drop the session phone's HFP while a wireless session lives (HfpDrop, V5-10). */
    boolean hfpDropOn() {
        String dir = new File(kill).getParent();
        return dir != null && new File(dir, "HFP_DROP_ON").exists();
    }

    /** A switch file next to the kill switch (HFP_DROP_ON, BT_DELETE_WATCH_OFF): its full path. */
    String switchPath(String name) {
        String dir = new File(kill).getParent();
        return dir == null ? name : new File(dir, name).getPath();
    }

    boolean exists(String path) {
        return new File(path).exists();
    }

    boolean delete(String path) {
        return new File(path).delete();
    }

    /** mtime of the session file, 0 when it does not exist. */
    long sessionMtime() {
        File f = new File(session);
        return f.isFile() ? f.lastModified() : 0L;
    }

    /** The session file content (at most Session.MAX_BYTES + 1 bytes are read), or -1. Data in buffer(). */
    int readSession() {
        FileInputStream in = null;
        try {
            in = new FileInputStream(session);
            int n = 0;
            while (n < buffer.length) {
                int r = in.read(buffer, n, buffer.length - n);
                if (r < 0) break;
                n += r;
            }
            return n;
        } catch (IOException e) {
            return -1;
        } finally {
            close(in);
        }
    }

    byte[] buffer() {
        return buffer;
    }

    /** Writes path.new, then renames it over path (one rename: readers see the old or the new file). */
    boolean writeAtomic(String path, String text) {
        File tmp = new File(path.concat(".new"));
        FileOutputStream out = null;
        try {
            out = new FileOutputStream(tmp);
            out.write(text.getBytes("UTF-8"));
            out.getFD().sync();
            out.close();
            out = null;
            return tmp.renameTo(new File(path));
        } catch (IOException e) {
            return false;
        } finally {
            close(out);
        }
    }

    boolean writeRequest(String text) {
        return writeAtomic(request, text);
    }

    boolean writeState(String text) {
        return writeAtomic(state, text);
    }

    /** One datagram to 127.0.0.1:udpPort; a lost nudge is fine (the request file is what counts). */
    boolean nudge(String text) {
        DatagramSocket s = null;
        try {
            byte[] b = text.getBytes("UTF-8");
            s = new DatagramSocket();
            s.send(new DatagramPacket(b, b.length, InetAddress.getByName("127.0.0.1"), udpPort));
            return true;
        } catch (IOException e) {
            return false;
        } finally {
            if (s != null) s.close();
        }
    }

    /** Appends one line to the log; only when its directory exists (WL installed) and the guard's free-space marker is
     *  there; at LOG_CAP the file becomes LOG.1 and a fresh one starts. */
    void log(String line) {
        File f = new File(log);
        File dir = f.getParentFile();
        if (dir == null || !dir.isDirectory()) return;
        if (logOk != null && !new File(logOk).exists()) return;
        FileOutputStream out = null;
        try {
            if (f.length() >= LOG_CAP) {
                File old = new File(log.concat(".1"));
                old.delete();
                if (!f.renameTo(old)) f.delete();
            }
            out = new FileOutputStream(log, true);
            out.write(line.getBytes("UTF-8"));
            out.write('\n');
        } catch (IOException e) {
            // logging must never matter
        } finally {
            close(out);
        }
    }

    private static void close(Object c) {
        try {
            if (c instanceof FileInputStream) ((FileInputStream) c).close();
            else if (c instanceof FileOutputStream) ((FileOutputStream) c).close();
        } catch (IOException e) {
            // nothing
        }
    }
}
