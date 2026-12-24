package dev.artlet.services;

import android.content.ContentProvider;
import android.content.ContentResolver;
import android.content.ContentUris;
import android.content.ContentValues;
import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;
import android.graphics.BitmapFactory;
import android.net.Uri;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import org.json.JSONArray;
import org.json.JSONException;

/**
 * In-process ContentProvider for authorities "media" and "media_legacy" backing Android MediaStore.
 *
 * Stores metadata in SQLite (<data-dir>/system/mediastore.db) and maps media rows to real files
 * under <data-dir>/storage/emulated/0/<relative_path>/<display_name>. Supports Images, Video,
 * Audio, Downloads, and Files collections, IS_PENDING scoped-storage writes, Bundle queryArgs
 * (API 26+), file rename/move on update, and disk deletion on delete.
 */
public final class HostMediaStoreProvider extends ContentProvider {
    public static final String AUTHORITY = "media";
    public static final String AUTHORITY_LEGACY = "media_legacy";

    public static final int MEDIA_TYPE_NONE = 0;
    public static final int MEDIA_TYPE_IMAGE = 1;
    public static final int MEDIA_TYPE_AUDIO = 2;
    public static final int MEDIA_TYPE_VIDEO = 3;
    public static final int MEDIA_TYPE_DOCUMENT = 6;

    private static final String TABLE = "files";
    private static final String[] AUDIO_COLUMNS = {
        "artist TEXT", "artist_id INTEGER", "album TEXT", "album_artist TEXT",
        "year INTEGER", "album_id INTEGER", "track INTEGER", "genre TEXT", "genre_id INTEGER",
        "cd_track_number TEXT", "compilation TEXT", "composer TEXT", "datetaken INTEGER",
        "writer TEXT", "disc_number TEXT", "author TEXT", "is_music INTEGER DEFAULT 0",
        "is_ringtone INTEGER DEFAULT 0", "is_alarm INTEGER DEFAULT 0",
        "is_notification INTEGER DEFAULT 0", "is_podcast INTEGER DEFAULT 0"
    };
    private static final String CREATE_TABLE_SQL =
            "CREATE TABLE IF NOT EXISTS files ("
                    + "_id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    + "_data TEXT NOT NULL,"
                    + "_display_name TEXT,"
                    + "_size INTEGER DEFAULT 0,"
                    + "mime_type TEXT,"
                    + "title TEXT,"
                    + "date_added INTEGER DEFAULT 0,"
                    + "date_modified INTEGER DEFAULT 0,"
                    + "relative_path TEXT,"
                    + "bucket_id TEXT,"
                    + "bucket_display_name TEXT,"
                    + "volume_name TEXT DEFAULT 'external_primary',"
                    + "media_type INTEGER DEFAULT 0,"
                    + "is_pending INTEGER DEFAULT 0,"
                    + "is_trashed INTEGER DEFAULT 0,"
                    + "width INTEGER DEFAULT 0,"
                    + "height INTEGER DEFAULT 0,"
                    + "duration INTEGER DEFAULT 0,"
                    + "orientation INTEGER DEFAULT 0,"
                    + "is_download INTEGER DEFAULT 0,"
                    + "owner_package_name TEXT,"
                    + String.join(",", AUDIO_COLUMNS)
                    + ")";

    private final DeviceState mState;
    private final Object mDbLock = new Object();
    private SQLiteDatabase mDb;

    private static final class ParsedUri {
        final String volume;
        final String collection; // images, video, audio, downloads, file
        final long rowId;

        ParsedUri(String volume, String collection, long rowId) {
            this.volume = volume;
            this.collection = collection;
            this.rowId = rowId;
        }
    }

    public HostMediaStoreProvider(DeviceState state) {
        mState = state;
    }

    @Override
    public boolean onCreate() {
        ensureDb();
        return true;
    }

    // Android exposes unary SQLite scalar functions. Adapt simple MediaStore
    // predicates using a JSON pair so bound patterns stay bound and NULL survives.
    private static final Pattern REGEXP = Pattern.compile(
            "'(?:''|[^'])*'|\"(?:\"\"|[^\"])*\"|--[^\\n]*|/\\*.*?\\*/"
            + "|\\b([a-z_][a-z_0-9]*)\\s+(NOT\\s+)?REGEXP\\s*('(?:''|[^'])*'|\\?\\d*)",
            Pattern.CASE_INSENSITIVE | Pattern.DOTALL);

    private static String mediaSelection(String selection) {
        if (selection == null || !selection.toUpperCase(Locale.ROOT).contains("REGEXP")) return selection;
        Matcher matcher = REGEXP.matcher(selection);
        StringBuffer result = new StringBuffer();
        while (matcher.find()) {
            if (matcher.group(1) == null) continue; // quoted text or comment
            String call = "artlet_regexp(json_array(" + matcher.group(3) + "," + matcher.group(1) + "))";
            matcher.appendReplacement(result, Matcher.quoteReplacement(
                    matcher.group(2) == null ? call : "(NOT " + call + ")"));
        }
        return matcher.appendTail(result).toString();
    }

    private volatile Pattern lastPattern;

    private String regexp(String input) {
        try {
            JSONArray pair = new JSONArray(input);
            if (pair.isNull(0) || pair.isNull(1)) return null;
            String expression = pair.getString(0);
            Pattern pattern = lastPattern;
            if (pattern == null || !pattern.pattern().equals(expression)) {
                lastPattern = pattern = Pattern.compile(expression);
            }
            return pattern.matcher(pair.getString(1)).find() ? "1" : "0";
        } catch (JSONException e) {
            throw new IllegalArgumentException("Invalid REGEXP arguments", e);
        }
    }

    private SQLiteDatabase ensureDb() {
        synchronized (mDbLock) {
            if (mDb == null || !mDb.isOpen()) {
                File sysDir = mState.hostSystemDir();
                File dbFile = new File(sysDir, "mediastore.db");
                SQLiteDatabase db = SQLiteDatabase.openOrCreateDatabase(dbFile, null);
                try {
                    db.setCustomScalarFunction("artlet_regexp", this::regexp);
                    if (db.getVersion() < 1) {
                        db.beginTransaction();
                        try {
                            db.execSQL(CREATE_TABLE_SQL);
                            // Pre-versioned catalogs already have the files table.
                            java.util.Set<String> existing = new java.util.HashSet<>();
                            try (Cursor columns = db.rawQuery("PRAGMA table_info(files)", null)) {
                                while (columns.moveToNext()) existing.add(columns.getString(1));
                            }
                            for (String column : AUDIO_COLUMNS) {
                                if (existing.contains(column.substring(0, column.indexOf(' ')))) continue;
                                db.execSQL("ALTER TABLE files ADD COLUMN " + column);
                            }
                            db.setVersion(1);
                            db.setTransactionSuccessful();
                        } finally {
                            db.endTransaction();
                        }
                    }
                    mDb = db;
                } finally {
                    if (mDb != db) db.close();
                }
            }
            return mDb;
        }
    }

    public void shutdown() {
        synchronized (mDbLock) {
            if (mDb != null && mDb.isOpen()) {
                mDb.close();
                mDb = null;
            }
        }
    }

    /**
     * Indexes an already-written file (e.g. from DownloadManager) into MediaStore and returns its URI.
     */
    public Uri indexExistingFile(File file, String mimeType, String collectionHint) {
        if (file == null || !file.isFile()) return null;
        try {
            file = file.getCanonicalFile();
        } catch (IOException ignored) {
            // Keep caller path if canonicalization fails.
        }
        String mime = (mimeType != null && !mimeType.isEmpty())
                ? mimeType : guessMimeType(file.getName());
        int mediaType = inferMediaType(collectionHint, mime);
        String relPath = computeRelativePath(file);
        long nowSec = System.currentTimeMillis() / 1000L;
        int[] dims = (mediaType == MEDIA_TYPE_IMAGE) ? probeImageSize(file) : new int[]{0, 0};

        SQLiteDatabase db = ensureDb();
        synchronized (mDbLock) {
            try (Cursor existing = db.query(TABLE, new String[]{"_id"}, "_data = ?",
                    new String[]{file.getAbsolutePath()}, null, null, null)) {
                if (existing != null && existing.moveToFirst()) {
                    long existingId = existing.getLong(0);
                    ContentValues upd = new ContentValues();
                    upd.put("_size", file.length());
                    upd.put("mime_type", mime);
                    upd.put("date_modified", nowSec);
                    upd.put("is_pending", 0);
                    if (dims[0] > 0) upd.put("width", dims[0]);
                    if (dims[1] > 0) upd.put("height", dims[1]);
                    db.update(TABLE, upd, "_id = ?", new String[]{Long.toString(existingId)});
                    return buildItemUri("external_primary", collectionFor(mediaType, collectionHint), existingId);
                }
            }
            ContentValues cv = new ContentValues();
            cv.put("_data", file.getAbsolutePath());
            cv.put("_display_name", file.getName());
            cv.put("_size", file.length());
            cv.put("mime_type", mime);
            cv.put("title", stripExtension(file.getName()));
            cv.put("date_added", nowSec);
            cv.put("date_modified", nowSec);
            cv.put("relative_path", relPath);
            populateBucket(cv, file.getParentFile());
            cv.put("volume_name", "external_primary");
            cv.put("media_type", mediaType);
            cv.put("is_pending", 0);
            cv.put("is_trashed", 0);
            cv.put("is_download", "downloads".equals(collectionHint) ? 1 : 0);
            cv.put("width", dims[0]);
            cv.put("height", dims[1]);
            cv.put("owner_package_name", mState.packageName);
            long id = db.insert(TABLE, null, cv);
            if (id < 0) return null;
            Uri itemUri = buildItemUri("external_primary", collectionFor(mediaType, collectionHint), id);
            HostContentService.notifySettings(itemUri);
            return itemUri;
        }
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection,
                        String[] selectionArgs, String sortOrder) {
        Bundle args = new Bundle();
        if (selection != null) args.putString(ContentResolver.QUERY_ARG_SQL_SELECTION, selection);
        if (selectionArgs != null) args.putStringArray(ContentResolver.QUERY_ARG_SQL_SELECTION_ARGS, selectionArgs);
        if (sortOrder != null) args.putString(ContentResolver.QUERY_ARG_SQL_SORT_ORDER, sortOrder);
        return query(uri, projection, args, null);
    }

    @Override
    public Cursor query(Uri uri, String[] projection, Bundle queryArgs, CancellationSignal signal) {
        SQLiteDatabase db = ensureDb();
        ParsedUri parsed = parseUri(uri);
        String userSelection = queryArgs != null
                ? queryArgs.getString(ContentResolver.QUERY_ARG_SQL_SELECTION) : null;
        String[] userArgs = queryArgs != null
                ? queryArgs.getStringArray(ContentResolver.QUERY_ARG_SQL_SELECTION_ARGS) : null;
        String sortOrder = queryArgs != null
                ? queryArgs.getString(ContentResolver.QUERY_ARG_SQL_SORT_ORDER) : null;
        if (sortOrder == null && queryArgs != null) {
            String[] sortCols = queryArgs.getStringArray(ContentResolver.QUERY_ARG_SORT_COLUMNS);
            if (sortCols != null && sortCols.length > 0) {
                int dir = queryArgs.getInt(ContentResolver.QUERY_ARG_SORT_DIRECTION,
                        ContentResolver.QUERY_SORT_DIRECTION_ASCENDING);
                StringBuilder sb = new StringBuilder();
                for (int i = 0; i < sortCols.length; i++) {
                    if (i > 0) sb.append(", ");
                    sb.append(sortCols[i]);
                }
                sb.append(dir == ContentResolver.QUERY_SORT_DIRECTION_DESCENDING ? " DESC" : " ASC");
                sortOrder = sb.toString();
            }
        }
        String limit = null;
        if (queryArgs != null && queryArgs.containsKey(ContentResolver.QUERY_ARG_LIMIT)) {
            int lim = queryArgs.getInt(ContentResolver.QUERY_ARG_LIMIT, -1);
            int off = queryArgs.getInt(ContentResolver.QUERY_ARG_OFFSET, 0);
            if (lim >= 0) {
                limit = off > 0 ? (off + "," + lim) : Integer.toString(lim);
            }
        }
        // MediaStore.QUERY_ARG_MATCH_PENDING: 1=INCLUDE, 2=EXCLUSIVE, 3=EXCLUDE (default exclude on collection queries)
        int matchPending = queryArgs != null ? queryArgs.getInt("android:query-arg-match-pending", 0) : 0;

        List<String> clauses = new ArrayList<>();
        List<String> args = new ArrayList<>();
        if (parsed.rowId >= 0) {
            clauses.add("_id = ?");
            args.add(Long.toString(parsed.rowId));
        } else {
            if ("images".equals(parsed.collection)) {
                clauses.add("media_type = " + MEDIA_TYPE_IMAGE);
            } else if ("video".equals(parsed.collection)) {
                clauses.add("media_type = " + MEDIA_TYPE_VIDEO);
            } else if ("audio".equals(parsed.collection)) {
                clauses.add("media_type = " + MEDIA_TYPE_AUDIO);
            } else if ("downloads".equals(parsed.collection)) {
                clauses.add("(is_download = 1 OR relative_path LIKE 'Download/%')");
            }
            if (matchPending == 2) {
                clauses.add("is_pending = 1");
            } else if (matchPending != 1) {
                clauses.add("is_pending = 0");
            }
            clauses.add("is_trashed = 0");
        }
        if (userSelection != null && !userSelection.trim().isEmpty()) {
            clauses.add("(" + mediaSelection(userSelection) + ")");
            if (userArgs != null) {
                for (String a : userArgs) args.add(a);
            }
        }

        String where = clauses.isEmpty() ? null : joinAnd(clauses);
        String[] whereArgs = args.isEmpty() ? null : args.toArray(new String[0]);

        synchronized (mDbLock) {
            refreshFileSizesLocked(db, where, whereArgs);
            return db.query(TABLE, projection, where, whereArgs, null, null, sortOrder, limit);
        }
    }

    @Override
    public String getType(Uri uri) {
        ParsedUri parsed = parseUri(uri);
        if (parsed.rowId >= 0) {
            try (Cursor c = query(uri, new String[]{"mime_type"}, null, null, null)) {
                if (c != null && c.moveToFirst()) {
                    String mime = c.getString(0);
                    if (mime != null && !mime.isEmpty()) return mime;
                }
            }
            return "application/octet-stream";
        }
        switch (parsed.collection) {
            case "images": return "vnd.android.cursor.dir/image";
            case "video": return "vnd.android.cursor.dir/video";
            case "audio": return "vnd.android.cursor.dir/audio";
            case "downloads": return "vnd.android.cursor.dir/download";
            default: return "vnd.android.cursor.dir/file";
        }
    }

    @Override
    public Uri insert(Uri uri, ContentValues input) {
        ParsedUri parsed = parseUri(uri);
        ContentValues src = input != null ? new ContentValues(input) : new ContentValues();

        String displayName = src.getAsString("_display_name");
        String mimeType = src.getAsString("mime_type");
        String relPath = src.getAsString("relative_path");
        String title = src.getAsString("title");
        Integer pendingObj = src.getAsInteger("is_pending");
        int isPending = pendingObj != null ? pendingObj : 0;

        if (relPath == null || relPath.trim().isEmpty()) {
            relPath = defaultRelativePath(parsed.collection);
        }
        relPath = sanitizeRelativePath(relPath);

        if (displayName == null || displayName.trim().isEmpty()) {
            String ext = mimeType != null ? MimeTypeMap.getSingleton().getExtensionFromMimeType(mimeType) : null;
            displayName = "media_" + System.currentTimeMillis() + (ext != null && !ext.isEmpty() ? "." + ext : "");
        } else {
            displayName = sanitizeFilename(displayName);
        }
        if (mimeType == null || mimeType.isEmpty()) {
            mimeType = guessMimeType(displayName);
        }
        if (title == null || title.isEmpty()) {
            title = stripExtension(displayName);
        }

        File targetDir = mState.guestSharedStorageDir(relPath);
        targetDir.mkdirs();
        File targetFile = deduplicateFile(targetDir, displayName);
        try {
            if (!targetFile.exists()) {
                targetFile.createNewFile();
            }
        } catch (IOException e) {
            System.err.println("[Artlet][MediaStore] Failed creating placeholder file " + targetFile + ": " + e);
            return null;
        }

        int mediaType = inferMediaType(parsed.collection, mimeType);
        long nowSec = System.currentTimeMillis() / 1000L;
        ContentValues row = new ContentValues();
        row.put("_data", targetFile.getAbsolutePath());
        row.put("_display_name", targetFile.getName());
        row.put("_size", targetFile.length());
        row.put("mime_type", mimeType);
        row.put("title", title);
        row.put("date_added", nowSec);
        row.put("date_modified", nowSec);
        row.put("relative_path", relPath);
        populateBucket(row, targetDir);
        row.put("volume_name", normalizeVolume(parsed.volume));
        row.put("media_type", mediaType);
        row.put("is_pending", isPending);
        row.put("is_trashed", 0);
        row.put("is_download", "downloads".equals(parsed.collection) ? 1 : 0);
        row.put("owner_package_name", mState.packageName);
        if (src.containsKey("width")) row.put("width", src.getAsInteger("width"));
        if (src.containsKey("height")) row.put("height", src.getAsInteger("height"));
        if (src.containsKey("duration")) row.put("duration", src.getAsLong("duration"));
        if (src.containsKey("orientation")) row.put("orientation", src.getAsInteger("orientation"));

        long id;
        synchronized (mDbLock) {
            id = ensureDb().insert(TABLE, null, row);
        }
        if (id < 0) return null;

        Uri itemUri = ContentUris.withAppendedId(uri, id);
        if (isPending == 0) {
            HostContentService.notifySettings(itemUri);
        }
        return itemUri;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        if (values == null) return 0;
        SQLiteDatabase db = ensureDb();
        ParsedUri parsed = parseUri(uri);
        ContentValues upd = new ContentValues(values);
        long nowSec = System.currentTimeMillis() / 1000L;
        upd.put("date_modified", nowSec);

        synchronized (mDbLock) {
            String where = parsed.rowId >= 0 ? "_id = ?" : selection;
            String[] whereArgs = parsed.rowId >= 0 ? new String[]{Long.toString(parsed.rowId)} : selectionArgs;

            // Handle file rename/move and refresh size/dimensions on update (e.g. IS_PENDING 1 -> 0).
            try (Cursor c = db.query(TABLE, new String[]{"_id", "_data", "_display_name", "relative_path", "media_type"},
                    where, whereArgs, null, null, null)) {
                if (c != null) {
                    while (c.moveToNext()) {
                        long rowId = c.getLong(0);
                        File curFile = new File(c.getString(1));
                        String curName = c.getString(2);
                        String curRel = c.getString(3);
                        int mediaType = c.getInt(4);

                        String nextName = upd.containsKey("_display_name")
                                ? sanitizeFilename(upd.getAsString("_display_name")) : curName;
                        String nextRel = upd.containsKey("relative_path")
                                ? sanitizeRelativePath(upd.getAsString("relative_path")) : curRel;
                        if (curFile.exists() && (!nextName.equals(curName) || !nextRel.equals(curRel))) {
                            File destDir = mState.guestSharedStorageDir(nextRel);
                            destDir.mkdirs();
                            File dest = deduplicateFile(destDir, nextName);
                            if (curFile.renameTo(dest)) {
                                curFile = dest;
                                ContentValues movePatch = new ContentValues();
                                movePatch.put("_data", dest.getAbsolutePath());
                                movePatch.put("_display_name", dest.getName());
                                movePatch.put("relative_path", nextRel);
                                populateBucket(movePatch, destDir);
                                db.update(TABLE, movePatch, "_id = ?", new String[]{Long.toString(rowId)});
                            }
                        }
                        if (curFile.isFile()) {
                            ContentValues statPatch = new ContentValues();
                            statPatch.put("_size", curFile.length());
                            if (mediaType == MEDIA_TYPE_IMAGE) {
                                int[] dims = probeImageSize(curFile);
                                if (dims[0] > 0) statPatch.put("width", dims[0]);
                                if (dims[1] > 0) statPatch.put("height", dims[1]);
                            }
                            db.update(TABLE, statPatch, "_id = ?", new String[]{Long.toString(rowId)});
                        }
                    }
                }
            }
            upd.remove("_data");
            int updated = db.update(TABLE, upd, where, whereArgs);
            if (updated > 0) {
                HostContentService.notifySettings(uri);
            }
            return updated;
        }
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        SQLiteDatabase db = ensureDb();
        ParsedUri parsed = parseUri(uri);
        String where = parsed.rowId >= 0 ? "_id = ?" : selection;
        String[] whereArgs = parsed.rowId >= 0 ? new String[]{Long.toString(parsed.rowId)} : selectionArgs;

        List<String> paths = new ArrayList<>();
        int deleted;
        synchronized (mDbLock) {
            try (Cursor c = db.query(TABLE, new String[]{"_data"}, where, whereArgs, null, null, null)) {
                if (c != null) {
                    while (c.moveToNext()) paths.add(c.getString(0));
                }
            }
            deleted = db.delete(TABLE, where, whereArgs);
        }
        for (String p : paths) {
            if (p != null && !p.isEmpty()) {
                File f = new File(p);
                if (f.isFile()) f.delete();
            }
        }
        if (deleted > 0) {
            HostContentService.notifySettings(uri);
        }
        return deleted;
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        ParsedUri parsed = parseUri(uri);
        if (parsed.rowId < 0) {
            throw new FileNotFoundException("MediaStore URI missing row ID: " + uri);
        }
        String path = null;
        synchronized (mDbLock) {
            try (Cursor c = ensureDb().query(TABLE, new String[]{"_data"},
                    "_id = ?", new String[]{Long.toString(parsed.rowId)}, null, null, null)) {
                if (c != null && c.moveToFirst()) {
                    path = c.getString(0);
                }
            }
        }
        if (path == null || path.isEmpty()) {
            throw new FileNotFoundException("MediaStore row not found: " + uri);
        }
        File file = new File(path);
        File parent = file.getParentFile();
        if (parent != null) parent.mkdirs();
        int pfdMode = ParcelFileDescriptor.parseMode(mode != null ? mode : "r");
        return ParcelFileDescriptor.open(file, pfdMode);
    }

    @Override
    public Bundle call(String method, String arg, Bundle extras) {
        Bundle out = new Bundle();
        if ("scan_file".equals(method) && arg != null && !arg.isEmpty()) {
            File f = new File(arg);
            if (f.isFile()) {
                Uri indexed = indexExistingFile(f, null, null);
                if (indexed != null) {
                    out.putParcelable("uri", indexed);
                }
            }
        }
        return out;
    }

    private void refreshFileSizesLocked(SQLiteDatabase db, String where, String[] whereArgs) {
        try (Cursor c = db.query(TABLE, new String[]{"_id", "_data", "_size", "media_type", "width"},
                where, whereArgs, null, null, null)) {
            if (c == null) return;
            while (c.moveToNext()) {
                long id = c.getLong(0);
                String path = c.getString(1);
                long recorded = c.getLong(2);
                int mediaType = c.getInt(3);
                int width = c.getInt(4);
                File f = path != null ? new File(path) : null;
                if (f != null && f.isFile()) {
                    long actual = f.length();
                    boolean needDims = (mediaType == MEDIA_TYPE_IMAGE && width == 0 && actual > 0);
                    if (actual != recorded || needDims) {
                        ContentValues cv = new ContentValues();
                        cv.put("_size", actual);
                        if (needDims) {
                            int[] dims = probeImageSize(f);
                            if (dims[0] > 0) cv.put("width", dims[0]);
                            if (dims[1] > 0) cv.put("height", dims[1]);
                        }
                        db.update(TABLE, cv, "_id = ?", new String[]{Long.toString(id)});
                    }
                }
            }
        } catch (Throwable ignored) {
            // Best-effort refresh.
        }
    }

    private static ParsedUri parseUri(Uri uri) {
        if (uri == null) return new ParsedUri("external_primary", "file", -1L);
        List<String> segs = uri.getPathSegments();
        if (segs == null || segs.isEmpty()) {
            return new ParsedUri("external_primary", "file", -1L);
        }
        String volume = segs.get(0);
        String collection = segs.size() >= 2 ? segs.get(1) : "file";
        long rowId = -1L;
        String last = segs.get(segs.size() - 1);
        try {
            rowId = Long.parseLong(last);
        } catch (NumberFormatException ignored) {
            // Collection URI without trailing numeric ID.
        }
        return new ParsedUri(volume, collection, rowId);
    }

    private static Uri buildItemUri(String volume, String collection, long id) {
        Uri.Builder b = new Uri.Builder().scheme("content").authority(AUTHORITY).appendPath(volume);
        if ("images".equals(collection) || "video".equals(collection) || "audio".equals(collection)) {
            b.appendPath(collection).appendPath("media");
        } else if ("downloads".equals(collection)) {
            b.appendPath("downloads");
        } else {
            b.appendPath("file");
        }
        return ContentUris.withAppendedId(b.build(), id);
    }

    private static String collectionFor(int mediaType, String hint) {
        if ("downloads".equals(hint)) return "downloads";
        switch (mediaType) {
            case MEDIA_TYPE_IMAGE: return "images";
            case MEDIA_TYPE_VIDEO: return "video";
            case MEDIA_TYPE_AUDIO: return "audio";
            default: return "file";
        }
    }

    private static int inferMediaType(String collection, String mime) {
        if ("images".equals(collection)) return MEDIA_TYPE_IMAGE;
        if ("video".equals(collection)) return MEDIA_TYPE_VIDEO;
        if ("audio".equals(collection)) return MEDIA_TYPE_AUDIO;
        if (mime != null) {
            String lower = mime.toLowerCase(Locale.ROOT);
            if (lower.startsWith("image/")) return MEDIA_TYPE_IMAGE;
            if (lower.startsWith("video/")) return MEDIA_TYPE_VIDEO;
            if (lower.startsWith("audio/")) return MEDIA_TYPE_AUDIO;
            if (lower.startsWith("text/") || lower.equals("application/pdf")) return MEDIA_TYPE_DOCUMENT;
        }
        return MEDIA_TYPE_NONE;
    }

    private static String defaultRelativePath(String collection) {
        switch (collection) {
            case "images": return "Pictures/";
            case "video": return "Movies/";
            case "audio": return "Music/";
            case "downloads": return "Download/";
            default: return "Documents/";
        }
    }

    private String computeRelativePath(File file) {
        try {
            String root = mState.guestSharedStorageDir().getCanonicalPath();
            String parent = file.getParentFile() != null ? file.getParentFile().getCanonicalPath() : root;
            if (parent.startsWith(root + File.separator)) {
                String rel = parent.substring(root.length() + 1).replace('\\', '/');
                return rel.endsWith("/") ? rel : (rel + "/");
            }
        } catch (IOException ignored) {
            // Fall through to default.
        }
        return "Download/";
    }

    private static String normalizeVolume(String vol) {
        if (vol == null || vol.isEmpty() || "external".equals(vol)) {
            return "external_primary";
        }
        return vol;
    }

    private static String sanitizeRelativePath(String rel) {
        String normalized = rel.replace('\\', '/').trim();
        StringBuilder out = new StringBuilder();
        for (String part : normalized.split("/")) {
            if (part.isEmpty() || ".".equals(part) || "..".equals(part)) continue;
            out.append(part).append('/');
        }
        return out.length() == 0 ? "Documents/" : out.toString();
    }

    private static String sanitizeFilename(String raw) {
        String s = raw.replace('\\', '_').replace('/', '_').replace('\0', '_').trim();
        while (s.startsWith(".")) s = s.substring(1);
        return s.isEmpty() ? ("file_" + System.currentTimeMillis()) : s;
    }

    private static File deduplicateFile(File dir, String name) {
        File candidate = new File(dir, name);
        if (!candidate.exists()) return candidate;
        int dot = name.lastIndexOf('.');
        String stem = dot > 0 ? name.substring(0, dot) : name;
        String ext = dot > 0 ? name.substring(dot) : "";
        for (int i = 1; i < 1000; i++) {
            File next = new File(dir, stem + " (" + i + ")" + ext);
            if (!next.exists()) return next;
        }
        return new File(dir, stem + "_" + System.currentTimeMillis() + ext);
    }

    private static String stripExtension(String name) {
        int dot = name.lastIndexOf('.');
        return dot > 0 ? name.substring(0, dot) : name;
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

    private static void populateBucket(ContentValues cv, File parentDir) {
        String dirPath = parentDir != null ? parentDir.getAbsolutePath().toLowerCase(Locale.ROOT) : "";
        String bucketName = parentDir != null ? parentDir.getName() : "0";
        cv.put("bucket_id", Integer.toString(dirPath.hashCode()));
        cv.put("bucket_display_name", bucketName);
    }

    private static int[] probeImageSize(File file) {
        try {
            BitmapFactory.Options opts = new BitmapFactory.Options();
            opts.inJustDecodeBounds = true;
            BitmapFactory.decodeFile(file.getAbsolutePath(), opts);
            if (opts.outWidth > 0 && opts.outHeight > 0) {
                return new int[]{opts.outWidth, opts.outHeight};
            }
        } catch (Throwable ignored) {
            // Optional image dimension probing.
        }
        return new int[]{0, 0};
    }

    private static String joinAnd(List<String> clauses) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < clauses.size(); i++) {
            if (i > 0) sb.append(" AND ");
            sb.append(clauses.get(i));
        }
        return sb.toString();
    }
}
