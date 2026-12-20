package dev.artlet.bootstrap;

import android.os.HandlerThread;

import java.lang.reflect.Field;
import java.util.Map;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/** Prepare for DestroyJavaVM without cancelling work owned by the application. */
final class HostShutdown {
    private HostShutdown() {}

    // A fixed pool (e.g. the default AndroidX disk executor) otherwise keeps a
    // non-daemon thread alive forever. Let the pool retire its own idle workers.
    // Running tasks can finish, drain the queue and submit follow-up work.
    static void retireIdleWorkers(String wakeDir) {
        try {
            Field target = Thread.class.getDeclaredField("target");
            target.setAccessible(true);
            Class<?> worker = Class.forName("java.util.concurrent.ThreadPoolExecutor$Worker");
            Field owner = worker.getDeclaredField("this$0");
            owner.setAccessible(true);

            for (Thread t : Thread.getAllStackTraces().keySet()) {
                if (t == Thread.currentThread() || t.isDaemon() || !t.isAlive()) {
                    continue;
                }
                // Only framework singletons belong to Android. Application
                // HandlerThreads manage their own loopers, including delayed work.
                String clsName = t.getClass().getName();
                if (t instanceof HandlerThread
                        && (clsName.equals("com.android.internal.os.BackgroundThread")
                                || clsName.equals("android.net.ConnectivityThread"))) {
                    ((HandlerThread) t).quitSafely();
                    continue;
                }
                if (clsName.equals("android.os.FileObserver$ObserverThread")) {
                    retireFileObserverThread(t, wakeDir);
                    continue;
                }
                Object task = target.get(t);
                if (!worker.isInstance(task)) {
                    continue;
                }
                ThreadPoolExecutor pool = (ThreadPoolExecutor) owner.get(task);
                // No reflection into application Runnables, custom executors or schedulers.
                if (pool.getClass() == ThreadPoolExecutor.class && !pool.isShutdown()) {
                    pool.setKeepAliveTime(20, TimeUnit.MILLISECONDS);
                    pool.allowCoreThreadTimeOut(true);
                }
            }
        } catch (ReflectiveOperationException | RuntimeException e) {
            // Different libcore layouts may not expose these fields. The CLI
            // enforces a deadline even if a worker never exits.
            System.err.println("[Artlet] Unable to retire idle workers: " + e);
        }
    }

    private static void retireFileObserverThread(Thread observerThread, String wakeDir) {
        try {
            Field fdField = observerThread.getClass().getDeclaredField("m_fd");
            fdField.setAccessible(true);
            int fd = fdField.getInt(observerThread);
            if (fd < 3) {
                return;
            }
            if (NativeBridge.nativeWakeInotifyFd(fd, wakeDir)) {
                fdField.setInt(observerThread, -1);
                try {
                    observerThread.join(500);
                } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                }
                // Only Linux closes a replacement EOF pipe here. On macOS the native
                // observer releases its own kqueue after the wait returns.
                if (!observerThread.isAlive()) {
                    NativeBridge.nativeCloseFd(fd);
                }
            }
        } catch (Throwable ignored) {
            // Best-effort shutdown of AOSP's process-global FileObserver thread.
        }
    }

    static String describeRemainingNonDaemonThreads() {
        StringBuilder sb = new StringBuilder();
        Thread cur = Thread.currentThread();
        int count = 0;
        for (Map.Entry<Thread, StackTraceElement[]> e : Thread.getAllStackTraces().entrySet()) {
            Thread t = e.getKey();
            if (t == cur || t.isDaemon() || !t.isAlive()) {
                continue;
            }
            if (count > 0) sb.append(", ");
            if (count >= 12) {
                sb.append("...");
                break;
            }
            sb.append(t.getName()).append('(').append(t.getState());
            StackTraceElement[] st = e.getValue();
            if (st != null && st.length > 0) {
                sb.append('@').append(st[0].getClassName()).append('.').append(st[0].getMethodName());
            }
            sb.append(')');
            count++;
        }
        return sb.toString();
    }
}
