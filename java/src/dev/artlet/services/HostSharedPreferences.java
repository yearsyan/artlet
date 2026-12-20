package dev.artlet.services;

import android.content.SharedPreferences;
import android.os.Handler;
import android.os.Looper;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.concurrent.Callable;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;

/**
 * Lightweight persistent SharedPreferences backed by XML Properties under <data-dir>/shared_prefs/.
 */
public final class HostSharedPreferences implements SharedPreferences {
    // One FIFO for the process, started lazily. Never run disk I/O, wait on
    // a Future, or invoke listeners under the preference monitor.
    private static final ExecutorService WRITER = Executors.newSingleThreadExecutor(r -> {
        Thread thread = new Thread(r, "ArtletPreferences");
        thread.setDaemon(true);
        return thread;
    });
    private static volatile Future<Boolean> sTail;

    private final File mFile;
    private DiskWrite mQueued;
    private Future<Boolean> mLastWrite;
    private boolean mDeleted;
    private final Map<String, Object> mValues = new HashMap<>();
    private final CopyOnWriteArraySet<OnSharedPreferenceChangeListener> mListeners =
            new CopyOnWriteArraySet<>();

    public HostSharedPreferences(File file) {
        mFile = file;
        loadFromDisk();
    }

    private synchronized void loadFromDisk() {
        if (!mFile.isFile()) return;
        Properties props = new Properties();
        try (FileInputStream fis = new FileInputStream(mFile)) {
            props.loadFromXML(fis);
        } catch (Exception e) {
            System.err.println("[Artlet][SharedPreferences] Failed to load " + mFile + ": " + e);
            return;
        }
        mValues.clear();
        for (String key : props.stringPropertyNames()) {
            String raw = props.getProperty(key);
            if (raw == null || raw.length() < 2 || raw.charAt(1) != ':') continue;
            char type = raw.charAt(0);
            String payload = raw.substring(2);
            try {
                switch (type) {
                    case 'S': mValues.put(key, payload); break;
                    case 'I': mValues.put(key, Integer.parseInt(payload)); break;
                    case 'L': mValues.put(key, Long.parseLong(payload)); break;
                    case 'F': mValues.put(key, Float.parseFloat(payload)); break;
                    case 'B': mValues.put(key, Boolean.parseBoolean(payload)); break;
                    case 'E': {
                        Set<String> set = new HashSet<>();
                        if (!payload.isEmpty()) {
                            Collections.addAll(set, payload.split("\u001f", -1));
                        }
                        mValues.put(key, Collections.unmodifiableSet(set));
                        break;
                    }
                    default: break;
                }
            } catch (Exception ignored) {
                // Skip malformed entry.
            }
        }
    }

    private static synchronized Future<Boolean> enqueue(DiskWrite task) {
        return sTail = WRITER.submit(task);
    }

    private static boolean await(Future<Boolean> write) {
        if (write == null) return true;
        boolean interrupted = false;
        try {
            for (;;) {
                try {
                    return write.get();
                } catch (InterruptedException e) {
                    interrupted = true;
                } catch (ExecutionException e) {
                    System.err.println("[Artlet][SharedPreferences] Write failed: " + e.getCause());
                    return false;
                }
            }
        } finally {
            if (interrupted) Thread.currentThread().interrupt();
        }
    }

    /** Finish all submissions preceding the normal process teardown barrier. */
    public static void waitForPendingWrites() {
        await(sTail);
    }

    /** Called while HostContext serializes cache replacement for this file. */
    public boolean delete() {
        Future<Boolean> last;
        synchronized (this) {
            mDeleted = true;
            last = mLastWrite;
        }
        await(last);
        return !mFile.exists() || mFile.delete();
    }

    private final class DiskWrite implements Callable<Boolean> {
        Map<String, Object> snapshot;

        @Override
        public Boolean call() {
            synchronized (HostSharedPreferences.this) {
                if (snapshot == null) {
                    snapshot = new HashMap<>(mValues);
                    mQueued = null;
                }
            }
            return saveToDisk(snapshot);
        }
    }

    // Consecutive applies share the queued task until the writer takes
    // its snapshot. A commit seals that task at its own memory generation.
    private Future<Boolean> scheduleLocked(boolean sync) {
        if (mQueued == null) {
            mQueued = new DiskWrite();
            mLastWrite = enqueue(mQueued);
        }
        if (sync) {
            mQueued.snapshot = new HashMap<>(mValues);
            mQueued = null;
        }
        return mLastWrite;
    }

    private boolean saveToDisk(Map<String, Object> values) {
        File parent = mFile.getParentFile();
        if (parent != null && !parent.exists()) {
            parent.mkdirs();
        }
        Properties props = new Properties();
        for (Map.Entry<String, Object> entry : values.entrySet()) {
            Object v = entry.getValue();
            if (v instanceof String) {
                props.setProperty(entry.getKey(), "S:" + v);
            } else if (v instanceof Integer) {
                props.setProperty(entry.getKey(), "I:" + v);
            } else if (v instanceof Long) {
                props.setProperty(entry.getKey(), "L:" + v);
            } else if (v instanceof Float) {
                props.setProperty(entry.getKey(), "F:" + v);
            } else if (v instanceof Boolean) {
                props.setProperty(entry.getKey(), "B:" + v);
            } else if (v instanceof Set<?>) {
                StringBuilder sb = new StringBuilder();
                boolean first = true;
                for (Object elem : (Set<?>) v) {
                    if (!first) sb.append('\u001f');
                    sb.append(elem != null ? elem.toString() : "");
                    first = false;
                }
                props.setProperty(entry.getKey(), "E:" + sb);
            }
        }
        File temp = null;
        try {
            temp = File.createTempFile("prefs-", ".tmp", parent);
            try (FileOutputStream fos = new FileOutputStream(temp)) {
                props.storeToXML(fos, "Artlet SharedPreferences", "UTF-8");
                fos.getFD().sync();
            }
            if (!temp.renameTo(mFile)) throw new IOException("atomic rename failed");
            temp = null;
            return true;
        } catch (IOException | RuntimeException e) {
            System.err.println("[Artlet][SharedPreferences] Failed to save " + mFile + ": " + e);
            return false;
        } finally {
            if (temp != null) temp.delete();
        }
    }

    @Override
    public synchronized Map<String, ?> getAll() {
        return new HashMap<>(mValues);
    }

    @Override
    public synchronized String getString(String key, String defValue) {
        Object v = mValues.get(key);
        return v instanceof String ? (String) v : defValue;
    }

    @Override
    @SuppressWarnings("unchecked")
    public synchronized Set<String> getStringSet(String key, Set<String> defValues) {
        Object v = mValues.get(key);
        return v instanceof Set<?> ? new HashSet<>((Set<String>) v) : defValues;
    }

    @Override
    public synchronized int getInt(String key, int defValue) {
        Object v = mValues.get(key);
        return v instanceof Integer ? (Integer) v : defValue;
    }

    @Override
    public synchronized long getLong(String key, long defValue) {
        Object v = mValues.get(key);
        return v instanceof Long ? (Long) v : defValue;
    }

    @Override
    public synchronized float getFloat(String key, float defValue) {
        Object v = mValues.get(key);
        return v instanceof Float ? (Float) v : defValue;
    }

    @Override
    public synchronized boolean getBoolean(String key, boolean defValue) {
        Object v = mValues.get(key);
        return v instanceof Boolean ? (Boolean) v : defValue;
    }

    @Override
    public synchronized boolean contains(String key) {
        return mValues.containsKey(key);
    }

    @Override
    public Editor edit() {
        return new EditorImpl();
    }

    @Override
    public void registerOnSharedPreferenceChangeListener(OnSharedPreferenceChangeListener listener) {
        if (listener != null) mListeners.add(listener);
    }

    @Override
    public void unregisterOnSharedPreferenceChangeListener(OnSharedPreferenceChangeListener listener) {
        if (listener != null) mListeners.remove(listener);
    }

    private final class EditorImpl implements Editor {
        private final Map<String, Object> mPending = new HashMap<>();
        private final Set<String> mRemovals = new HashSet<>();
        private boolean mClear = false;

        private synchronized Editor put(String key, Object value) {
            if (value == null) return remove(key);
            mRemovals.remove(key);
            mPending.put(key, value);
            return this;
        }

        @Override public Editor putString(String k, String v) { return put(k, v); }
        @Override public Editor putStringSet(String k, Set<String> v) {
            return put(k, v == null ? null : Collections.unmodifiableSet(new HashSet<>(v)));
        }
        @Override public Editor putInt(String k, int v) { return put(k, v); }
        @Override public Editor putLong(String k, long v) { return put(k, v); }
        @Override public Editor putFloat(String k, float v) { return put(k, v); }
        @Override public Editor putBoolean(String k, boolean v) { return put(k, v); }
        @Override public synchronized Editor remove(String k) {
            mPending.remove(k);
            mRemovals.add(k);
            return this;
        }
        @Override public synchronized Editor clear() { mClear = true; return this; }

        private boolean publish(boolean sync) {
            Set<String> modified = new HashSet<>();
            Future<Boolean> write;
            synchronized (HostSharedPreferences.this) {
                if (mDeleted) return false;
                synchronized (this) {
                    if (mClear) {
                        modified.addAll(mValues.keySet());
                        mValues.clear();
                        mClear = false;
                    }
                    for (String k : mRemovals) {
                        if (mValues.remove(k) != null) modified.add(k);
                    }
                    for (Map.Entry<String, Object> e : mPending.entrySet()) {
                        if (!e.getValue().equals(mValues.get(e.getKey()))) {
                            mValues.put(e.getKey(), e.getValue());
                            modified.add(e.getKey());
                        }
                    }
                    mRemovals.clear();
                    mPending.clear();
                }
                if (modified.isEmpty() && !sync) return true;
                write = scheduleLocked(sync);
            }
            boolean saved = !sync || await(write);
            if (!modified.isEmpty() && !mListeners.isEmpty()) {
                OnSharedPreferenceChangeListener[] listeners =
                        mListeners.toArray(new OnSharedPreferenceChangeListener[0]);
                Runnable notify = () -> {
                    for (String k : modified) {
                        for (OnSharedPreferenceChangeListener l : listeners) {
                            l.onSharedPreferenceChanged(HostSharedPreferences.this, k);
                        }
                    }
                };
                Looper main = Looper.getMainLooper();
                if (main == null || main == Looper.myLooper()) notify.run();
                else new Handler(main).post(notify);
            }
            return saved;
        }

        @Override public boolean commit() { return publish(true); }
        @Override public void apply() { publish(false); }
    }
}
