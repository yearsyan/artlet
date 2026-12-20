package dev.artlet.services;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.os.Process;
import android.util.AtomicFile;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/** Single guest process. Persist only bounded, app-local exit metadata, never host traces. */
final class HostProcessState {
    private static final int MAX_EXITS = 16;
    private static final int VERSION = 1;
    private static final List<Exit> exits = new ArrayList<>();
    private static DeviceState device;
    private static String failure;
    private static AtomicFile file;

    private static final class Exit {
        final int pid, reason;
        final long time;
        final String process;

        Exit(int pid, int reason, long time, String process) {
            this.pid = pid;
            this.reason = reason;
            this.time = time;
            this.process = process;
        }

        ApplicationExitInfo info() throws ReflectiveOperationException {
            Class<ApplicationExitInfo> type = ApplicationExitInfo.class;
            ApplicationExitInfo info = type.getConstructor().newInstance();
            type.getMethod("setPid", int.class).invoke(info, pid);
            for (String field : new String[]{"setRealUid", "setPackageUid", "setDefiningUid"})
                type.getMethod(field, int.class).invoke(info, device.logicalUid);
            type.getMethod("setPackageName", String.class).invoke(info, device.packageName);
            type.getMethod("setProcessName", String.class).invoke(info, process);
            type.getMethod("setReason", int.class).invoke(info, reason);
            type.getMethod("setTimestamp", long.class).invoke(info, time);
            return info;
        }
    }

    private HostProcessState() {}

    static synchronized void start(DeviceState state) {
        device = state;
        failure = null;
        exits.clear();
        file = new AtomicFile(new File(state.hostExitsDir(), "exits.bin"));
        try (DataInputStream in = new DataInputStream(file.openRead())) {
            if (in.readInt() != VERSION || !state.packageName.equals(in.readUTF())
                    || state.logicalUid != in.readInt()) return;
            int count = in.readInt();
            if (count < 0 || count > MAX_EXITS) return;
            for (int i = 0; i < count; ++i)
                exits.add(new Exit(in.readInt(), in.readInt(), in.readLong(), in.readUTF()));
        } catch (FileNotFoundException firstRun) {
            // No previous orderly shutdown.
        } catch (IOException invalid) {
            exits.clear();
        }
    }

    static synchronized void failed(Throwable error) {
        if (device != null && failure == null && error != null) failure = error.getClass().getName();
    }

    static synchronized List<ActivityManager.ProcessErrorStateInfo> errors() {
        if (device == null || failure == null) return null;
        ActivityManager.ProcessErrorStateInfo info = new ActivityManager.ProcessErrorStateInfo();
        info.pid = Process.myPid();
        info.uid = device.logicalUid;
        info.processName = device.getProcessName();
        info.condition = ActivityManager.ProcessErrorStateInfo.CRASHED;
        info.shortMsg = failure;
        return Collections.singletonList(info);
    }

    static synchronized Object history(Method method, Object[] args) throws ReflectiveOperationException {
        String pkg = (String) args[0];
        int pid = (int) args[1], max = (int) args[2], user = (int) args[3];
        List<ApplicationExitInfo> result = new ArrayList<>();
        if (device != null) {
            if (user != 0 || (pkg != null && !pkg.isEmpty() && !device.packageName.equals(pkg)))
                throw new HostServiceRegistry.AccessDenied("Exit history is limited to the calling app");
            for (Exit exit : exits) {
                if (pid != 0 && pid != exit.pid) continue;
                result.add(exit.info());
                if (max > 0 && result.size() >= max) break;
            }
        }
        return method.getReturnType().getConstructor(List.class).newInstance(result);
    }

    static synchronized void finish() {
        if (device == null) return;
        exits.add(0, new Exit(Process.myPid(), failure == null ? ApplicationExitInfo.REASON_EXIT_SELF
                : ApplicationExitInfo.REASON_CRASH, System.currentTimeMillis(), device.getProcessName()));
        FileOutputStream stream = null;
        try {
            stream = file.startWrite();
            DataOutputStream out = new DataOutputStream(stream);
            out.writeInt(VERSION);
            out.writeUTF(device.packageName);
            out.writeInt(device.logicalUid);
            int count = Math.min(exits.size(), MAX_EXITS);
            out.writeInt(count);
            for (int i = 0; i < count; ++i) {
                Exit exit = exits.get(i);
                out.writeInt(exit.pid);
                out.writeInt(exit.reason);
                out.writeLong(exit.time);
                out.writeUTF(exit.process);
            }
            out.flush();
            file.finishWrite(stream);
        } catch (IOException error) {
            file.failWrite(stream);
            System.err.println("[Artlet][Activity] Cannot persist exit metadata");
        } finally {
            exits.clear();
            device = null;
            file = null;
        }
    }
}
