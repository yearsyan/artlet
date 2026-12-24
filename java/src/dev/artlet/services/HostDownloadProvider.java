package dev.artlet.services;

import android.app.DownloadManager;
import android.content.ContentProvider;
import android.content.ContentUris;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * In-process ContentProvider for authority "downloads" powering Android's real DownloadManager API.
 *
 * Uses SQLite (<data-dir>/system/downloads.db) so DownloadManager.Query SQL selection/sort clauses
 * execute natively, performs real asynchronous HTTP(S) downloads on daemon threads, updates byte
 * progress, registers completed downloads in MediaStore when scannable, and emits
 * DownloadManager.ACTION_DOWNLOAD_COMPLETE broadcasts.
 */
public final class HostDownloadProvider extends ContentProvider {
    public static final String AUTHORITY = "downloads";

    // Constants from android.provider.Downloads.Impl (hidden platform constants).
    private static final int DESTINATION_EXTERNAL = 0;
    private static final int DESTINATION_CACHE_PARTITION_PURGEABLE = 2;
    private static final int DESTINATION_FILE_URI = 4;
    private static final int DESTINATION_NON_DOWNLOADMANAGER_DOWNLOAD = 6;

    private static final int STATUS_PENDING = 190;
    private static final int STATUS_RUNNING = 192;
    private static final int STATUS_SUCCESS = 200;
    private static final int STATUS_CANCELED = 490;
    private static final int STATUS_UNKNOWN_ERROR = 491;
    private static final int STATUS_FILE_ERROR = 492;

    private static final String TABLE = "downloads";
    private static final String CREATE_TABLE_SQL =
            "CREATE TABLE IF NOT EXISTS downloads ("
                    + "_id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    + "_data TEXT,"
                    + "mediaprovider_uri TEXT,"
                    + "destination INTEGER DEFAULT 0,"
                    + "title TEXT,"
                    + "description TEXT,"
                    + "uri TEXT,"
                    + "status INTEGER DEFAULT 190,"
                    + "hint TEXT,"
                    + "mimetype TEXT,"
                    + "total_bytes INTEGER DEFAULT -1,"
                    + "lastmod INTEGER DEFAULT 0,"
                    + "current_bytes INTEGER DEFAULT 0,"
                    + "allow_write INTEGER DEFAULT 0,"
                    + "local_uri TEXT,"
                    + "reason INTEGER DEFAULT 0,"
                    + "scanned INTEGER DEFAULT 0,"
                    + "visibility INTEGER DEFAULT 0,"
                    + "notificationpackage TEXT,"
                    + "deleted INTEGER DEFAULT 0,"
                    + "is_public_api INTEGER DEFAULT 1,"
                    + "is_visible_in_downloads_ui INTEGER DEFAULT 1"
                    + ")";

    private final DeviceState mState;
    private final Context mAppContext;
    private final Object mDbLock = new Object();
    private SQLiteDatabase mDb;
    private final ExecutorService mExecutor;
    private final ConcurrentHashMap<Long, ActiveJob> mActiveJobs = new ConcurrentHashMap<>();

    private static final class ActiveJob {
        final AtomicBoolean cancelled = new AtomicBoolean(false);
        volatile Future<?> future;
    }

    public HostDownloadProvider(DeviceState state, Context appContext) {
        mState = state;
        mAppContext = appContext;
        mExecutor = Executors.newCachedThreadPool(r -> {
            Thread t = new Thread(r, "artlet-download-worker");
            t.setDaemon(true);
            return t;
        });
    }

    @Override
    public boolean onCreate() {
        ensureDb();
        return true;
    }

    private SQLiteDatabase ensureDb() {
        synchronized (mDbLock) {
            if (mDb == null || !mDb.isOpen()) {
                File sysDir = mState.hostSystemDir();
                File dbFile = new File(sysDir, "downloads.db");
                mDb = SQLiteDatabase.openOrCreateDatabase(dbFile, null);
                mDb.execSQL(CREATE_TABLE_SQL);
            }
            return mDb;
        }
    }

    public void shutdown() {
        for (ActiveJob job : mActiveJobs.values()) {
            job.cancelled.set(true);
            Future<?> f = job.future;
            if (f != null) {
                f.cancel(true);
            }
        }
        mActiveJobs.clear();
        mExecutor.shutdownNow();
        synchronized (mDbLock) {
            if (mDb != null && mDb.isOpen()) {
                mDb.close();
                mDb = null;
            }
        }
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection,
                        String[] selectionArgs, String sortOrder) {
        SQLiteDatabase db = ensureDb();
        long rowId = parseRowId(uri);
        String where = selection;
        String[] whereArgs = selectionArgs;
        if (rowId >= 0) {
            String idClause = "_id = ?";
            if (where == null || where.trim().isEmpty()) {
                where = idClause;
                whereArgs = new String[]{Long.toString(rowId)};
            } else {
                where = "(" + where + ") AND " + idClause;
                String[] merged = new String[(whereArgs != null ? whereArgs.length : 0) + 1];
                if (whereArgs != null) {
                    System.arraycopy(whereArgs, 0, merged, 0, whereArgs.length);
                }
                merged[merged.length - 1] = Long.toString(rowId);
                whereArgs = merged;
            }
        }
        String[] cols = normalizeProjection(projection);
        synchronized (mDbLock) {
            return db.query(TABLE, cols, where, whereArgs, null, null, sortOrder);
        }
    }

    @Override
    public String getType(Uri uri) {
        long id = parseRowId(uri);
        if (id >= 0) {
            try (Cursor c = query(uri, new String[]{"mimetype"}, null, null, null)) {
                if (c != null && c.moveToFirst()) {
                    String mime = c.getString(0);
                    if (mime != null && !mime.isEmpty()) return mime;
                }
            }
            return "application/octet-stream";
        }
        return "vnd.android.cursor.dir/download";
    }

    @Override
    public Uri insert(Uri uri, ContentValues input) {
        if (input == null) return null;
        String urlStr = input.getAsString("uri");
        String title = input.getAsString("title");
        String description = input.getAsString("description");
        String mimeType = input.getAsString("mimetype");
        String hint = input.getAsString("hint");
        String existingData = input.getAsString("_data");
        Integer destObj = input.getAsInteger("destination");
        int destination = destObj != null ? destObj : DESTINATION_CACHE_PARTITION_PURGEABLE;
        Integer statusObj = input.getAsInteger("status");
        int initialStatus = statusObj != null ? statusObj : STATUS_PENDING;
        Long totalObj = input.getAsLong("total_bytes");
        long totalBytes = totalObj != null ? totalObj : -1L;
        Integer scannedObj = input.getAsInteger("scanned");
        int scanned = scannedObj != null ? scannedObj : 0;
        Integer allowWriteObj = input.getAsInteger("allow_write");
        int allowWrite = allowWriteObj != null ? allowWriteObj : 0;

        Map<String, String> headers = extractRequestHeaders(input);

        File targetFile = resolveTargetFile(destination, hint, existingData, urlStr, title, mimeType);
        if (title == null || title.isEmpty()) {
            title = targetFile.getName();
        }
        if (mimeType == null || mimeType.isEmpty()) {
            mimeType = guessMimeType(targetFile.getName());
        }

        long now = System.currentTimeMillis();
        boolean preCompleted = (destination == DESTINATION_NON_DOWNLOADMANAGER_DOWNLOAD
                || initialStatus == STATUS_SUCCESS);

        ContentValues row = new ContentValues();
        row.put("_data", targetFile.getAbsolutePath());
        row.put("destination", destination);
        row.put("title", title);
        row.put("description", description != null ? description : "");
        row.put("uri", urlStr != null ? urlStr : "");
        row.put("status", preCompleted ? STATUS_SUCCESS : STATUS_PENDING);
        row.put("hint", hint);
        row.put("mimetype", mimeType);
        row.put("total_bytes", preCompleted && targetFile.isFile() ? targetFile.length() : totalBytes);
        row.put("current_bytes", preCompleted && targetFile.isFile() ? targetFile.length() : 0L);
        row.put("lastmod", now);
        row.put("allow_write", allowWrite);
        row.put("scanned", scanned);
        row.put("notificationpackage", mState.packageName);

        long id;
        synchronized (mDbLock) {
            id = ensureDb().insert(TABLE, null, row);
        }
        if (id < 0) return null;

        Uri inserted = ContentUris.withAppendedId(
                Uri.parse("content://downloads/my_downloads"), id);
        if (preCompleted) {
            maybeIndexInMediaStore(id, targetFile, mimeType, scanned);
            notifyDownloadChanged(id);
        } else if (urlStr != null && !urlStr.isEmpty()) {
            startAsyncDownload(id, urlStr, targetFile, mimeType, scanned, headers);
        }
        return inserted;
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        List<Long> ids = new ArrayList<>();
        List<String> paths = new ArrayList<>();
        try (Cursor c = query(uri, new String[]{"_id", "_data", "destination"}, selection, selectionArgs, null)) {
            if (c != null) {
                while (c.moveToNext()) {
                    ids.add(c.getLong(0));
                    int dest = c.getInt(2);
                    if (dest != DESTINATION_NON_DOWNLOADMANAGER_DOWNLOAD) {
                        paths.add(c.getString(1));
                    }
                }
            }
        }
        for (Long id : ids) {
            ActiveJob job = mActiveJobs.remove(id);
            if (job != null) {
                job.cancelled.set(true);
                Future<?> f = job.future;
                if (f != null) f.cancel(true);
            }
        }
        for (String p : paths) {
            if (p != null && !p.isEmpty()) {
                File f = new File(p);
                if (f.isFile()) {
                    f.delete();
                }
            }
        }
        int deleted;
        synchronized (mDbLock) {
            long rowId = parseRowId(uri);
            if (rowId >= 0) {
                deleted = ensureDb().delete(TABLE, "_id = ?", new String[]{Long.toString(rowId)});
            } else {
                deleted = ensureDb().delete(TABLE, selection, selectionArgs);
            }
        }
        if (deleted > 0) {
            HostContentService.notifySettings(Uri.parse("content://downloads/my_downloads"));
        }
        return deleted;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        if (values == null) return 0;
        long rowId = parseRowId(uri);
        int updated;
        synchronized (mDbLock) {
            if (rowId >= 0) {
                updated = ensureDb().update(TABLE, values, "_id = ?", new String[]{Long.toString(rowId)});
            } else {
                updated = ensureDb().update(TABLE, values, selection, selectionArgs);
            }
        }
        if (updated > 0) {
            notifyDownloadChanged(rowId);
        }
        return updated;
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        long id = parseRowId(uri);
        if (id < 0) {
            throw new FileNotFoundException("Download URI missing ID: " + uri);
        }
        String path = null;
        int status = -1;
        try (Cursor c = query(uri, new String[]{"_data", "status"}, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                path = c.getString(0);
                status = c.getInt(1);
            }
        }
        if (path == null || path.isEmpty()) {
            throw new FileNotFoundException("Unknown download ID: " + id);
        }
        if (status != STATUS_SUCCESS) {
            throw new FileNotFoundException("Download " + id + " is not complete (status=" + status + ")");
        }
        File file = new File(path);
        if (!file.isFile()) {
            throw new FileNotFoundException("Downloaded file missing: " + path);
        }
        int pfdMode = ParcelFileDescriptor.parseMode(mode != null ? mode : "r");
        return ParcelFileDescriptor.open(file, pfdMode);
    }

    @Override
    public Bundle call(String method, String arg, Bundle extras) {
        if ("mediastore_downloads_deleted".equals(method) && extras != null) {
            long[] ids = extras.getLongArray("ids");
            if (ids != null) {
                for (long id : ids) {
                    delete(ContentUris.withAppendedId(
                            Uri.parse("content://downloads/my_downloads"), id), null, null);
                }
            }
        }
        return new Bundle();
    }

    private void startAsyncDownload(long id,
                                    String urlStr,
                                    File targetFile,
                                    String initialMime,
                                    int scanned,
                                    Map<String, String> headers) {
        ActiveJob job = new ActiveJob();
        mActiveJobs.put(id, job);
        job.future = mExecutor.submit(() -> executeDownload(id, urlStr, targetFile, initialMime, scanned, headers, job));
    }

    private void executeDownload(long id,
                                 String urlStr,
                                 File targetFile,
                                 String initialMime,
                                 int scanned,
                                 Map<String, String> headers,
                                 ActiveJob job) {
        HttpURLConnection conn = null;
        File tempFile = new File(targetFile.getParentFile(), "." + targetFile.getName() + ".part." + id);
        try {
            if (job.cancelled.get()) {
                finishDownload(id, STATUS_CANCELED, 0L, -1L, initialMime, null, scanned);
                return;
            }
            updateRowProgress(id, STATUS_RUNNING, 0L, -1L, initialMime);

            File parent = targetFile.getParentFile();
            if (parent != null) parent.mkdirs();

            URL url = new URL(urlStr);
            conn = (HttpURLConnection) url.openConnection();
            conn.setInstanceFollowRedirects(true);
            conn.setConnectTimeout(15_000);
            conn.setReadTimeout(30_000);
            for (Map.Entry<String, String> h : headers.entrySet()) {
                conn.setRequestProperty(h.getKey(), h.getValue());
            }

            int code = conn.getResponseCode();
            if (code < 200 || code >= 300) {
                finishDownload(id, code >= 400 ? code : STATUS_UNKNOWN_ERROR, 0L, -1L, initialMime, null, scanned);
                return;
            }

            long contentLength = conn.getContentLengthLong();
            String respMime = conn.getContentType();
            String finalMime = initialMime;
            if (respMime != null && !respMime.isEmpty()) {
                int semi = respMime.indexOf(';');
                String cleanMime = (semi > 0 ? respMime.substring(0, semi) : respMime).trim();
                if (!cleanMime.isEmpty() && !"application/octet-stream".equals(cleanMime)) {
                    finalMime = cleanMime;
                }
            }
            updateRowProgress(id, STATUS_RUNNING, 0L, contentLength, finalMime);

            long downloaded = 0L;
            long lastNotify = System.currentTimeMillis();
            try (InputStream in = conn.getInputStream();
                 FileOutputStream out = new FileOutputStream(tempFile)) {
                byte[] buf = new byte[16 * 1024];
                int n;
                while ((n = in.read(buf)) >= 0) {
                    if (job.cancelled.get() || Thread.currentThread().isInterrupted()) {
                        out.close();
                        tempFile.delete();
                        finishDownload(id, STATUS_CANCELED, downloaded, contentLength, finalMime, null, scanned);
                        return;
                    }
                    out.write(buf, 0, n);
                    downloaded += n;
                    long now = System.currentTimeMillis();
                    if (now - lastNotify >= 200L) {
                        updateRowProgress(id, STATUS_RUNNING, downloaded, contentLength, finalMime);
                        lastNotify = now;
                    }
                }
                out.getFD().sync();
            }

            if (job.cancelled.get()) {
                tempFile.delete();
                finishDownload(id, STATUS_CANCELED, downloaded, contentLength, finalMime, null, scanned);
                return;
            }
            if (targetFile.exists()) {
                targetFile.delete();
            }
            if (!tempFile.renameTo(targetFile)) {
                tempFile.delete();
                finishDownload(id, STATUS_FILE_ERROR, downloaded, contentLength, finalMime, null, scanned);
                return;
            }
            long finalLen = targetFile.length();
            finishDownload(id, STATUS_SUCCESS, finalLen, finalLen, finalMime, targetFile, scanned);
        } catch (Throwable t) {
            tempFile.delete();
            int failStatus = job.cancelled.get() ? STATUS_CANCELED : STATUS_UNKNOWN_ERROR;
            finishDownload(id, failStatus, 0L, -1L, initialMime, null, scanned);
        } finally {
            if (conn != null) {
                conn.disconnect();
            }
            mActiveJobs.remove(id);
        }
    }

    private void updateRowProgress(long id, int status, long currentBytes, long totalBytes, String mimeType) {
        ContentValues cv = new ContentValues();
        cv.put("status", status);
        cv.put("current_bytes", currentBytes);
        if (totalBytes >= 0) {
            cv.put("total_bytes", totalBytes);
        }
        if (mimeType != null && !mimeType.isEmpty()) {
            cv.put("mimetype", mimeType);
        }
        cv.put("lastmod", System.currentTimeMillis());
        synchronized (mDbLock) {
            if (mDb == null || !mDb.isOpen()) return;
            mDb.update(TABLE, cv, "_id = ?", new String[]{Long.toString(id)});
        }
        notifyDownloadChanged(id);
    }

    private void finishDownload(long id,
                                int status,
                                long currentBytes,
                                long totalBytes,
                                String mimeType,
                                File completedFile,
                                int scanned) {
        String mediaUri = null;
        if (status == STATUS_SUCCESS && completedFile != null) {
            Uri msUri = maybeIndexInMediaStore(id, completedFile, mimeType, scanned);
            if (msUri != null) {
                mediaUri = msUri.toString();
            }
        }
        ContentValues cv = new ContentValues();
        cv.put("status", status);
        cv.put("current_bytes", currentBytes);
        cv.put("total_bytes", totalBytes);
        cv.put("lastmod", System.currentTimeMillis());
        if (mimeType != null && !mimeType.isEmpty()) {
            cv.put("mimetype", mimeType);
        }
        if (mediaUri != null) {
            cv.put("mediaprovider_uri", mediaUri);
        }
        synchronized (mDbLock) {
            if (mDb == null || !mDb.isOpen()) return;
            mDb.update(TABLE, cv, "_id = ?", new String[]{Long.toString(id)});
        }
        notifyDownloadChanged(id);

        if (mAppContext != null) {
            Intent done = new Intent(DownloadManager.ACTION_DOWNLOAD_COMPLETE);
            done.setPackage(mState.packageName);
            done.putExtra(DownloadManager.EXTRA_DOWNLOAD_ID, id);
            mAppContext.sendBroadcast(done);
        }
    }

    private Uri maybeIndexInMediaStore(long downloadId, File file, String mimeType, int scanned) {
        // MEDIA_NOT_SCANNABLE = 2; index unless explicitly marked non-scannable.
        if (scanned == 2 || file == null || !file.isFile()) return null;
        ContentProvider cp = HostContentResolver.getLocalProvider("media");
        if (cp instanceof HostMediaStoreProvider) {
            return ((HostMediaStoreProvider) cp).indexExistingFile(file, mimeType, "downloads");
        }
        return null;
    }

    private void notifyDownloadChanged(long id) {
        Uri base = Uri.parse("content://downloads/my_downloads");
        Uri target = id >= 0 ? ContentUris.withAppendedId(base, id) : base;
        HostContentService.notifySettings(target);
    }

    private File resolveTargetFile(int destination,
                                   String hint,
                                   String existingData,
                                   String urlStr,
                                   String title,
                                   String mimeType) {
        if (destination == DESTINATION_NON_DOWNLOADMANAGER_DOWNLOAD
                && existingData != null && !existingData.isEmpty()) {
            return new File(existingData);
        }
        if (destination == DESTINATION_FILE_URI && hint != null && !hint.isEmpty()) {
            Uri hintUri = Uri.parse(hint);
            if ("file".equals(hintUri.getScheme()) && hintUri.getPath() != null) {
                File f = new File(hintUri.getPath());
                File parent = f.getParentFile();
                if (parent != null) parent.mkdirs();
                return f;
            }
        }
        File downloadsDir = (destination == DESTINATION_CACHE_PARTITION_PURGEABLE)
                ? new File(mState.guestCacheDir(), "downloads")
                : mState.guestSharedStorageDir("Download");
        downloadsDir.mkdirs();

        String baseName = sanitizeFilename(deriveFilename(urlStr, title, mimeType));
        File candidate = new File(downloadsDir, baseName);
        if (!candidate.exists()) {
            return candidate;
        }
        int dot = baseName.lastIndexOf('.');
        String stem = dot > 0 ? baseName.substring(0, dot) : baseName;
        String ext = dot > 0 ? baseName.substring(dot) : "";
        for (int i = 1; i < 1000; i++) {
            File next = new File(downloadsDir, stem + "-" + i + ext);
            if (!next.exists()) return next;
        }
        return new File(downloadsDir, stem + "-" + System.currentTimeMillis() + ext);
    }

    private static String deriveFilename(String urlStr, String title, String mimeType) {
        if (urlStr != null && !urlStr.isEmpty()) {
            Uri u = Uri.parse(urlStr);
            String last = u.getLastPathSegment();
            if (last != null && !last.isEmpty() && !"/".equals(last)) {
                return last;
            }
        }
        if (title != null && !title.isEmpty()) {
            return title;
        }
        String ext = mimeType != null ? MimeTypeMap.getSingleton().getExtensionFromMimeType(mimeType) : null;
        return "download" + (ext != null && !ext.isEmpty() ? "." + ext : ".bin");
    }

    private static String sanitizeFilename(String raw) {
        if (raw == null || raw.trim().isEmpty()) return "download.bin";
        String s = raw.replace('\\', '_').replace('/', '_').replace('\0', '_').trim();
        while (s.startsWith(".")) s = s.substring(1);
        return s.isEmpty() ? "download.bin" : s;
    }

    private static String guessMimeType(String filename) {
        int dot = filename.lastIndexOf('.');
        if (dot > 0 && dot + 1 < filename.length()) {
            String ext = filename.substring(dot + 1).toLowerCase(Locale.ROOT);
            String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
            if (mime != null && !mime.isEmpty()) return mime;
        }
        return "application/octet-stream";
    }

    private static Map<String, String> extractRequestHeaders(ContentValues values) {
        Map<String, String> out = new LinkedHashMap<>();
        for (String key : values.keySet()) {
            if (key != null && key.startsWith("http_header_")) {
                String raw = values.getAsString(key);
                if (raw == null) continue;
                int colon = raw.indexOf(':');
                if (colon > 0) {
                    out.put(raw.substring(0, colon).trim(), raw.substring(colon + 1).trim());
                }
            }
        }
        return out;
    }

    private static long parseRowId(Uri uri) {
        if (uri == null) return -1L;
        List<String> segs = uri.getPathSegments();
        if (segs == null || segs.size() < 2) return -1L;
        try {
            return Long.parseLong(segs.get(segs.size() - 1));
        } catch (NumberFormatException ignored) {
            return -1L;
        }
    }

    private static String[] normalizeProjection(String[] projection) {
        if (projection == null || projection.length == 0) return null;
        String[] out = new String[projection.length];
        for (int i = 0; i < projection.length; i++) {
            String col = projection[i];
            if ("local_filename".equals(col)) {
                out[i] = "_data AS local_filename";
            } else if ("media_type".equals(col)) {
                out[i] = "mimetype AS media_type";
            } else if ("total_size".equals(col)) {
                out[i] = "total_bytes AS total_size";
            } else if ("last_modified_timestamp".equals(col)) {
                out[i] = "lastmod AS last_modified_timestamp";
            } else if ("bytes_so_far".equals(col)) {
                out[i] = "current_bytes AS bytes_so_far";
            } else {
                out[i] = col;
            }
        }
        return out;
    }
}
