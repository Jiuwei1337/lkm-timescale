package com.lkm.uidspeed;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public class RootBridge {
    private static final String MARKER = "__UIDSPEED_CMD_DONE__";
    private Process suProc;
    private BufferedWriter suIn;
    private BufferedReader suOut;
    private volatile String lastError = "";
    private int resolvedUid = -1;
    private String resolvedPkg = "";

    public String getLastError() {
        return lastError;
    }

    public static class Status {
        public boolean rootOk;
        public boolean lkmLoaded;
        public boolean enabled;
        public boolean softOff;
        public int uid;
        public int scaleMilli = 1000;
        public boolean scaleRealtime;
        public boolean trapCntvct = true;
        public boolean scaleSleep = true;
        public long totalJumpMs;
        public long monoOffsetMs;
        public long hitsGettime;
        public long hitsSleep;
        public long hitsVdso;
        public long hitsCntvct;
        public String targetPkg = "";
    }

    public static class CmdResult {
        public int exitCode;
        public String output;
    }

    private synchronized boolean ensureSu() {
        if (suProc != null) {
            try {
                suProc.exitValue();
                closeSu();
            } catch (IllegalThreadStateException alive) {
                return true;
            }
        }
        StringBuilder errs = new StringBuilder();
        String[] candidates = new String[]{"/system/bin/su", "su"};
        for (String suBin : candidates) {
            try {
                suProc = new ProcessBuilder(suBin).redirectErrorStream(true).start();
                suIn = new BufferedWriter(new OutputStreamWriter(suProc.getOutputStream(), "UTF-8"));
                suOut = new BufferedReader(new InputStreamReader(suProc.getInputStream(), "UTF-8"));
                CmdResult r = execLocked("id -u");
                if (r.exitCode == 0 && r.output.trim().equals("0")) {
                    lastError = "";
                    return true;
                }
                if (errs.length() > 0) errs.append("; ");
                errs.append(suBin).append(": exit=").append(r.exitCode).append(" out=").append(r.output.trim());
            } catch (Throwable t) {
                if (errs.length() > 0) errs.append("; ");
                errs.append(suBin).append(": ").append(t.getClass().getSimpleName()).append(": ").append(t.getMessage());
            }
            closeSu();
        }
        lastError = errs.toString();
        return false;
    }

    private CmdResult execLocked(String cmd) {
        CmdResult res = new CmdResult();
        res.exitCode = -1;
        res.output = "";
        if (suIn == null || suOut == null) return res;
        try {
            suIn.write(cmd + "\n");
            suIn.write("echo " + MARKER + "$?\n");
            suIn.flush();
            StringBuilder sb = new StringBuilder();
            String line;
            while ((line = suOut.readLine()) != null) {
                if (line.startsWith(MARKER)) {
                    try {
                        res.exitCode = Integer.parseInt(line.substring(MARKER.length()).trim());
                    } catch (NumberFormatException e) {
                        res.exitCode = 1;
                    }
                    break;
                }
                if (sb.length() > 0) sb.append('\n');
                sb.append(line);
            }
            res.output = sb.toString();
        } catch (Throwable t) {
            closeSu();
        }
        return res;
    }

    public synchronized CmdResult exec(String cmd) {
        if (!ensureSu()) {
            CmdResult r = new CmdResult();
            r.exitCode = -1;
            r.output = (lastError != null && !lastError.isEmpty()) ? ("NO_ROOT (" + lastError + ")") : "NO_ROOT";
            return r;
        }
        return execLocked(cmd);
    }

    public synchronized void closeSu() {
        try { if (suIn != null) suIn.close(); } catch (Throwable ignored) {}
        try { if (suOut != null) suOut.close(); } catch (Throwable ignored) {}
        try { if (suProc != null) suProc.destroy(); } catch (Throwable ignored) {}
        suIn = null;
        suOut = null;
        suProc = null;
    }

    public boolean checkRoot() {
        return exec("true").exitCode == 0;
    }

    public Status readStatus(String currentPkg) {
        Status st = new Status();
        st.targetPkg = currentPkg != null ? currentPkg : "";
        CmdResult r = exec("if [ -e /proc/uid_speed ]; then echo LKM=1; cat /proc/uid_speed; else echo LKM=0; fi");
        if (r.exitCode != 0) {
            st.rootOk = false;
            return st;
        }
        st.rootOk = true;
        for (String line : r.output.split("\n")) {
            int eq = line.indexOf('=');
            if (eq <= 0) continue;
            String k = line.substring(0, eq).trim();
            String v = line.substring(eq + 1).trim();
            try {
                switch (k) {
                    case "LKM": st.lkmLoaded = "1".equals(v); break;
                    case "enabled": st.enabled = "1".equals(v); break;
                    case "soft_off": st.softOff = "1".equals(v); break;
                    case "uid": st.uid = Integer.parseInt(v); break;
                    case "scale_milli": st.scaleMilli = Integer.parseInt(v); break;
                    case "scale_realtime": st.scaleRealtime = "1".equals(v); break;
                    case "trap_cntvct": st.trapCntvct = "1".equals(v); break;
                    case "scale_sleep": st.scaleSleep = "1".equals(v); break;
                    case "total_jump_ms": st.totalJumpMs = Long.parseLong(v); break;
                    case "mono_offset_ms": st.monoOffsetMs = Long.parseLong(v); break;
                    case "hits_gettime": st.hitsGettime = Long.parseLong(v); break;
                    case "hits_sleep": st.hitsSleep = Long.parseLong(v); break;
                    case "hits_vdso": st.hitsVdso = Long.parseLong(v); break;
                    case "hits_cntvct": st.hitsCntvct = Long.parseLong(v); break;
                }
            } catch (NumberFormatException ignored) {}
        }
        if (st.uid > 0 && (st.targetPkg == null || st.targetPkg.isEmpty() || st.uid != resolvedUid)) {
            String p = resolvePkgForUid(st.uid);
            if (!p.isEmpty()) st.targetPkg = p;
        }
        return st;
    }

    private String resolvePkgForUid(int uid) {
        if (uid <= 1000) return "";
        if (uid == resolvedUid) return resolvedPkg;
        CmdResult r = exec("cmd package list packages -U | grep -E 'uid:" + uid + "$' | head -n 1");
        String found = "";
        if (r.exitCode == 0 && r.output != null) {
            Matcher m = Pattern.compile("package:([^\\s]+)\\s").matcher(r.output);
            if (m.find()) {
                found = m.group(1);
            }
        }
        resolvedUid = uid;
        resolvedPkg = found;
        return found;
    }

    public CmdResult loadLkm() {
        return exec("if [ -e /proc/uid_speed ]; then echo already; else insmod /data/1/uid_speed.ko; fi");
    }

    public CmdResult writeProc(String cmd) {
        String safe = cmd.replace("\"", "");
        return exec("printf '%s\\n' \"" + safe + "\" > /proc/uid_speed");
    }

    public static class FgApp {
        public String pkg;
        public int uid;
    }

    public FgApp detectForegroundApp() {
        CmdResult r = exec("dumpsys activity activities | grep -E 'topResumedActivity|mResumedActivity'");
        if (r.exitCode != 0) return null;
        Pattern p = Pattern.compile("\\s([A-Za-z0-9_][A-Za-z0-9_.]*)/[^\\s]+");
        String chosen = null;
        for (String line : r.output.split("\n")) {
            Matcher m = p.matcher(line);
            if (!m.find()) continue;
            String pkg = m.group(1);
            if (pkg.equals("com.lkm.uidspeed") ||
                pkg.equals("com.android.systemui") ||
                pkg.equals("com.android.launcher") ||
                pkg.equals("com.oppo.launcher") ||
                pkg.equals("com.android.permissioncontroller") ||
                pkg.equals("com.sukisu.ultra") ||
                pkg.equals("github.tornaco.android.thanos") ||
                pkg.equals("bin.mt.plus") ||
                pkg.equals("com.android.settings")) {
                continue;
            }
            chosen = pkg;
            break;
        }
        if (chosen == null) return null;

        CmdResult ur = exec("cmd package list packages -U " + chosen + " | grep 'package:" + chosen + " ' | head -n 1");
        if (ur.exitCode != 0) return null;
        Matcher um = Pattern.compile("uid:(\\d+)").matcher(ur.output);
        if (!um.find()) return null;
        FgApp app = new FgApp();
        app.pkg = chosen;
        app.uid = Integer.parseInt(um.group(1));
        return app;
    }

    public boolean isUidRunning(int uid) {
        if (uid <= 1000) return false;
        CmdResult r = exec("ps -A -o UID= 2>/dev/null | grep -qw " + uid);
        return r.exitCode == 0;
    }

    public void setProcessPaused(int uid, boolean pause) {
        if (uid <= 1000) return;
        String sig = pause ? "-STOP" : "-CONT";
        exec("pkill " + sig + " -u " + uid + " 2>/dev/null || true");
    }

    public void safeUnloadAndClose(int pausedUid) {
        if (pausedUid > 1000) {
            setProcessPaused(pausedUid, false);
        }
        exec("if [ -e /proc/uid_speed ]; then echo 'off force' > /proc/uid_speed; rmmod uid_speed; fi");
        closeSu();
    }
}
