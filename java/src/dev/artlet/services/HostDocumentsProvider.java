package dev.artlet.services;

import android.app.Activity;
import android.content.ClipData;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Intent;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * In-process Storage Access Framework (SAF) DocumentsProvider + system file picker resolver
 * for authority "com.android.externalstorage.documents".
 *
 * Supports:
 *   - Document URIs, Tree URIs, Tree Document URIs, and Children queries
 *   - DocumentsContract.call() methods (createDocument, deleteDocument, renameDocument,
 *     removeDocument, isChildDocument) enabling AndroidX DocumentFile
 *   - Persisted opaque host:<id> mappings (<data-dir>/system/doc-grants.xml) so host files
 *     selected through the picker remain accessible across restarts via takePersistableUriPermission
 *   - System picker intent routing for ACTION_OPEN_DOCUMENT, ACTION_CREATE_DOCUMENT,
 *     ACTION_OPEN_DOCUMENT_TREE, ACTION_GET_CONTENT, ACTION_PICK, ACTION_PICK_IMAGES, and
 *     ACTION_CHOOSER wrappers with deterministic queue injection + native dialog hook
 */
public final class HostDocumentsProvider extends ContentProvider {
    public static final String AUTHORITY = "com.android.externalstorage.documents";
    public static final String ACTION_PICK_IMAGES = "android.provider.action.PICK_IMAGES";
    public static final String PICKER_PACKAGE = "com.android.documentsui";
    public static final String PICKER_ACTIVITY = "com.android.documentsui.picker.PickActivity";

    // Hidden AOSP DocumentsContract call method & extra constants.
    private static final String EXTRA_URI = "uri";
    private static final String EXTRA_TARGET_URI = "android.content.extra.TARGET_URI";
    private static final String EXTRA_RESULT = "result";
    private static final String METHOD_CREATE_DOCUMENT = "android:createDocument";
    private static final String METHOD_RENAME_DOCUMENT = "android:renameDocument";
    private static final String METHOD_DELETE_DOCUMENT = "android:deleteDocument";
    private static final String METHOD_REMOVE_DOCUMENT = "android:removeDocument";
    private static final String METHOD_IS_CHILD_DOCUMENT = "android:isChildDocument";

    private static final String MIME_DIR = DocumentsContract.Document.MIME_TYPE_DIR;
    private static final String[] DEFAULT_PROJECTION = new String[]{
            DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME,
            DocumentsContract.Document.COLUMN_MIME_TYPE,
            DocumentsContract.Document.COLUMN_SIZE,
            DocumentsContract.Document.COLUMN_LAST_MODIFIED,
            DocumentsContract.Document.COLUMN_FLAGS,
            DocumentsContract.Document.COLUMN_SUMMARY,
    };

    /** Hook for Phase B interactive desktop dialogs (SDL3 NSOpenPanel / NSSavePanel / Linux dialog). */
    public interface NativeDialogHandler {
        /**
         * @param mode "open", "open_multiple", "save", or "tree"
         * @param mimeType optional requested MIME type
         * @param defaultName optional suggested filename for save dialogs
         * @return list of chosen host file paths, empty list for cancel, or null if unavailable
         */
        List<String> showDialog(String mode, String mimeType, String defaultName);
    }

    public static final class PickerOutcome {
        public final int resultCode;
        public final Intent resultData;
        public final Intent browseIntent;

        public PickerOutcome(int resultCode, Intent resultData) {
            this.resultCode = resultCode;
            this.resultData = resultData;
            this.browseIntent = null;
        }

        private PickerOutcome(Intent request) {
            this.resultCode = Activity.RESULT_CANCELED;
            this.resultData = null;
            this.browseIntent = new Intent(request);
        }
    }

    private static final Object QUEUE_LOCK = new Object();
    private static final Deque<String> sMemoryPickerQueue = new ArrayDeque<>();
    private static volatile NativeDialogHandler sNativeDialogHandler;
    private static volatile HostDocumentsProvider sInstance;

    private final DeviceState mState;
    private final ConcurrentHashMap<String, File> mHostIdToFile = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, String> mPathToHostId = new ConcurrentHashMap<>();
    private final AtomicInteger mNextHostId = new AtomicInteger(1);
    private volatile HostSharedPreferences mGrantPrefs;

    public HostDocumentsProvider(DeviceState state) {
        mState = state;
    }

    static File pickerRoot() {
        HostDocumentsProvider provider = sInstance;
        return provider == null ? null : provider.mState.guestSharedStorageDir();
    }

    public static void setNativeDialogHandler(NativeDialogHandler handler) {
        sNativeDialogHandler = handler;
    }

    /** Queues a deterministic picker selection ("CANCEL", "path", or "path1|path2") for tests/Agent. */
    public static void enqueuePickerSelection(String spec) {
        if (spec == null) return;
        synchronized (QUEUE_LOCK) {
            sMemoryPickerQueue.addLast(spec);
        }
    }

    public static void clearPickerQueue() {
        synchronized (QUEUE_LOCK) {
            sMemoryPickerQueue.clear();
        }
    }

    @Override
    public boolean onCreate() {
        sInstance = this;
        mGrantPrefs = new HostSharedPreferences(new File(mState.hostSystemDir(), "doc-grants.xml"));
        loadHostMappings();
        if (sNativeDialogHandler == null) {
            sNativeDialogHandler = (mode, mimeType, defaultName) -> {
                try {
                    String[] picked = dev.artlet.bootstrap.NativeBridge.nativeShowFileDialog(
                            mode, mimeType, defaultName);
                    if (picked == null) return null;
                    List<String> out = new ArrayList<>(picked.length);
                    for (String p : picked) {
                        if (p != null && !p.isEmpty()) out.add(p);
                    }
                    return out;
                } catch (Throwable ignored) {
                    return null;
                }
            };
        }
        return true;
    }

    public void shutdown() {
        if (sInstance == this) {
            sInstance = null;
        }
        mHostIdToFile.clear();
        mPathToHostId.clear();
        clearPickerQueue();
    }

    public static boolean isSystemPickerIntent(Intent intent) {
        Intent target = unwrapChooser(intent);
        if (target == null) return false;
        if (target.getComponent() != null
                && !PICKER_PACKAGE.equals(target.getComponent().getPackageName())) {
            return false;
        }
        String action = target.getAction();
        if (action == null) return false;
        return Intent.ACTION_OPEN_DOCUMENT.equals(action)
                || Intent.ACTION_CREATE_DOCUMENT.equals(action)
                || Intent.ACTION_OPEN_DOCUMENT_TREE.equals(action)
                || Intent.ACTION_GET_CONTENT.equals(action)
                || ACTION_PICK_IMAGES.equals(action)
                || (Intent.ACTION_PICK.equals(action) && isMediaOrFilePick(target));
    }

    public static android.content.pm.ResolveInfo createPickerResolveInfo() {
        android.content.pm.ActivityInfo ai = new android.content.pm.ActivityInfo();
        ai.packageName = PICKER_PACKAGE;
        ai.name = PICKER_ACTIVITY;
        ai.exported = true;
        ai.enabled = true;
        ai.applicationInfo = new android.content.pm.ApplicationInfo();
        ai.applicationInfo.packageName = PICKER_PACKAGE;
        ai.applicationInfo.enabled = true;
        android.content.pm.ResolveInfo ri = new android.content.pm.ResolveInfo();
        ri.activityInfo = ai;
        ri.isDefault = true;
        return ri;
    }

    /**
     * Resolves a picker request into an Activity result or an in-process browse request.
     * Returns null if the intent is not a supported picker action or provider is unavailable.
     */
    public static PickerOutcome handlePickerIntent(Intent rawIntent) {
        HostDocumentsProvider provider = sInstance;
        if (provider == null || !isSystemPickerIntent(rawIntent)) return null;
        Intent intent = unwrapChooser(rawIntent);
        String action = intent.getAction();
        String mimeType = intent.getType();
        String suggestedTitle = intent.getStringExtra(Intent.EXTRA_TITLE);
        boolean allowMultiple = intent.getBooleanExtra(Intent.EXTRA_ALLOW_MULTIPLE, false);

        String mode;
        if (Intent.ACTION_CREATE_DOCUMENT.equals(action)) {
            mode = "save";
        } else if (Intent.ACTION_OPEN_DOCUMENT_TREE.equals(action)) {
            mode = "tree";
        } else if (allowMultiple) {
            mode = "open_multiple";
        } else {
            mode = "open";
        }

        List<String> chosen = provider.popQueuedSelection();
        if (chosen == null) {
            NativeDialogHandler handler = sNativeDialogHandler;
            if (handler != null) {
                try {
                    chosen = handler.showDialog(mode, mimeType, suggestedTitle);
                } catch (Throwable ignored) {
                    chosen = null;
                }
            }
        }

        // An empty selection is an explicit cancellation. Only fall back to
        // browsing guest files when there was no dialog and no queued result.
        if (chosen == null && (Intent.ACTION_OPEN_DOCUMENT.equals(action)
                || Intent.ACTION_GET_CONTENT.equals(action))) {
            return new PickerOutcome(intent);
        }

        if (chosen == null && Intent.ACTION_CREATE_DOCUMENT.equals(action)) {
            // In headless mode without an explicit queue entry, create under <sharedStorage>/Documents/.
            String name = sanitizeFilename(
                    (suggestedTitle != null && !suggestedTitle.trim().isEmpty())
                            ? suggestedTitle : defaultNameForMime(mimeType));
            File docs = provider.mState.guestSharedStorageDir("Documents");
            File target = new File(docs, name);
            chosen = new ArrayList<>();
            chosen.add(target.getAbsolutePath());
        }

        if (chosen == null || chosen.isEmpty()) {
            return new PickerOutcome(Activity.RESULT_CANCELED, null);
        }

        if (Intent.ACTION_OPEN_DOCUMENT_TREE.equals(action)) {
            File dir = new File(chosen.get(0));
            if (!dir.exists()) dir.mkdirs();
            if (!dir.isDirectory()) {
                return new PickerOutcome(Activity.RESULT_CANCELED, null);
            }
            String docId = provider.registerFileAsDocId(dir);
            Uri treeUri = DocumentsContract.buildTreeDocumentUri(AUTHORITY, docId);
            Intent data = new Intent();
            data.setData(treeUri);
            data.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                    | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                    | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION
                    | Intent.FLAG_GRANT_PREFIX_URI_PERMISSION);
            return new PickerOutcome(Activity.RESULT_OK, data);
        }

        if (Intent.ACTION_CREATE_DOCUMENT.equals(action)) {
            File target = new File(chosen.get(0));
            File parent = target.getParentFile();
            if (parent != null) parent.mkdirs();
            try {
                if (!target.exists()) target.createNewFile();
            } catch (IOException ignored) {
                return new PickerOutcome(Activity.RESULT_CANCELED, null);
            }
            Uri docUri = provider.buildDocumentUriForFile(target);
            Intent data = new Intent();
            data.setData(docUri);
            data.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                    | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                    | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            return new PickerOutcome(Activity.RESULT_OK, data);
        }

        List<Uri> uris = new ArrayList<>();
        for (String p : chosen) {
            if (p == null || p.trim().isEmpty()) continue;
            File f = new File(p.trim());
            if (!f.exists()) continue;
            uris.add(provider.buildDocumentUriForFile(f));
        }
        if (uris.isEmpty()) {
            return new PickerOutcome(Activity.RESULT_CANCELED, null);
        }
        Intent data = new Intent();
        data.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        if (uris.size() == 1 || !allowMultiple) {
            data.setData(uris.get(0));
        } else {
            ClipData clip = ClipData.newRawUri("selected", uris.get(0));
            for (int i = 1; i < uris.size(); i++) {
                clip.addItem(new ClipData.Item(uris.get(i)));
            }
            data.setClipData(clip);
        }
        return new PickerOutcome(Activity.RESULT_OK, data);
    }

    public Uri buildDocumentUriForFile(File file) {
        String docId = registerFileAsDocId(file);
        return DocumentsContract.buildDocumentUri(AUTHORITY, docId);
    }

    // ---- ContentProvider overrides ----

    @Override
    public Cursor query(Uri uri, String[] projection, String selection,
                        String[] selectionArgs, String sortOrder) {
        String[] cols = (projection != null && projection.length > 0) ? projection : DEFAULT_PROJECTION;
        MatrixCursor cursor = new MatrixCursor(cols);
        if (uri == null) return cursor;

        boolean childrenQuery = isChildrenUri(uri);
        String docId = extractDocumentId(uri);
        if (docId == null) return cursor;
        File target = resolveDocId(docId);
        if (target == null || !target.exists()) return cursor;

        if (childrenQuery) {
            File[] children = target.listFiles();
            if (children != null) {
                for (File child : children) {
                    String childDocId = childDocId(docId, child.getName());
                    addFileRow(cursor, cols, childDocId, child);
                }
            }
        } else {
            addFileRow(cursor, cols, docId, target);
        }
        return cursor;
    }

    @Override
    public String getType(Uri uri) {
        String docId = extractDocumentId(uri);
        if (docId == null) return null;
        File f = resolveDocId(docId);
        if (f == null || !f.exists()) return null;
        return f.isDirectory() ? MIME_DIR : guessMimeType(f.getName());
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        String docId = extractDocumentId(uri);
        File file = docId != null ? resolveDocId(docId) : null;
        if (file == null) {
            throw new FileNotFoundException("Unknown SAF document URI: " + uri);
        }
        if (file.isDirectory()) {
            throw new FileNotFoundException("Cannot open directory as file: " + uri);
        }
        int pfdMode = ParcelFileDescriptor.parseMode(mode != null ? mode : "r");
        if ((pfdMode & ParcelFileDescriptor.MODE_CREATE) != 0) {
            File parent = file.getParentFile();
            if (parent != null) parent.mkdirs();
        }
        return ParcelFileDescriptor.open(file, pfdMode);
    }

    @Override
    public Bundle call(String method, String arg, Bundle extras) {
        Bundle out = new Bundle();
        if (method == null || extras == null) return out;
        Uri uri = extras.getParcelable(EXTRA_URI);

        switch (method) {
            case METHOD_CREATE_DOCUMENT: {
                String parentId = extractDocumentId(uri);
                File parent = parentId != null ? resolveDocId(parentId) : null;
                if (parent == null || !parent.isDirectory()) return out;
                String mime = extras.getString(DocumentsContract.Document.COLUMN_MIME_TYPE);
                String displayName = sanitizeFilename(
                        extras.getString(DocumentsContract.Document.COLUMN_DISPLAY_NAME));
                boolean isDir = MIME_DIR.equals(mime);
                if (!isDir && displayName.indexOf('.') < 0 && mime != null) {
                    String ext = MimeTypeMap.getSingleton().getExtensionFromMimeType(mime);
                    if (ext != null && !ext.isEmpty()) {
                        displayName = displayName + "." + ext;
                    }
                }
                File created = deduplicateFile(parent, displayName);
                boolean ok;
                if (isDir) {
                    ok = created.mkdirs();
                } else {
                    try {
                        ok = created.createNewFile();
                    } catch (IOException e) {
                        ok = false;
                    }
                }
                if (ok) {
                    String newDocId = childDocId(parentId, created.getName());
                    Uri resultUri = buildMatchingDocumentUri(uri, newDocId);
                    out.putParcelable(EXTRA_URI, resultUri);
                }
                return out;
            }
            case METHOD_DELETE_DOCUMENT:
            case METHOD_REMOVE_DOCUMENT: {
                String docId = extractDocumentId(uri);
                File f = docId != null ? resolveDocId(docId) : null;
                if (f != null && f.exists()) {
                    deleteRecursively(f);
                }
                return out;
            }
            case METHOD_RENAME_DOCUMENT: {
                String docId = extractDocumentId(uri);
                File f = docId != null ? resolveDocId(docId) : null;
                String newName = sanitizeFilename(
                        extras.getString(DocumentsContract.Document.COLUMN_DISPLAY_NAME));
                if (f != null && f.exists() && f.getParentFile() != null) {
                    File dest = new File(f.getParentFile(), newName);
                    if (f.renameTo(dest)) {
                        String newDocId = siblingDocId(docId, dest.getName(), dest);
                        out.putParcelable(EXTRA_URI, buildMatchingDocumentUri(uri, newDocId));
                    }
                }
                return out;
            }
            case METHOD_IS_CHILD_DOCUMENT: {
                Uri targetUri = extras.getParcelable(EXTRA_TARGET_URI);
                String parentId = extractDocumentId(uri);
                String childId = extractDocumentId(targetUri);
                File parent = parentId != null ? resolveDocId(parentId) : null;
                File child = childId != null ? resolveDocId(childId) : null;
                boolean isChild = false;
                if (parent != null && child != null) {
                    try {
                        String p = parent.getCanonicalPath();
                        String c = child.getCanonicalPath();
                        isChild = c.equals(p) || c.startsWith(p + File.separator);
                    } catch (IOException ignored) {
                        isChild = false;
                    }
                }
                out.putBoolean(EXTRA_RESULT, isChild);
                return out;
            }
            default:
                return out;
        }
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        return null;
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        return 0;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        return 0;
    }

    // ---- Document ID resolution & persistence ----

    private String registerFileAsDocId(File file) {
        try {
            File canonical = file.getCanonicalFile();
            File sharedRoot = mState.guestSharedStorageDir().getCanonicalFile();
            String rootPath = sharedRoot.getPath();
            String filePath = canonical.getPath();
            if (filePath.equals(rootPath)) {
                return "primary:";
            }
            if (filePath.startsWith(rootPath + File.separator)) {
                String rel = filePath.substring(rootPath.length() + 1).replace('\\', '/');
                return "primary:" + rel;
            }
            String existing = mPathToHostId.get(filePath);
            if (existing != null) {
                return "host:" + existing;
            }
            String id = Integer.toString(mNextHostId.getAndIncrement());
            mHostIdToFile.put(id, canonical);
            mPathToHostId.put(filePath, id);
            saveHostMapping(id, filePath);
            return "host:" + id;
        } catch (IOException e) {
            return "primary:" + sanitizeFilename(file.getName());
        }
    }

    private File resolveDocId(String docId) {
        if (docId == null) return null;
        if (docId.startsWith("primary:")) {
            String rel = docId.substring("primary:".length());
            File root = mState.guestSharedStorageDir();
            if (rel.isEmpty()) return root;
            File candidate = new File(root, rel);
            return isWithin(root, candidate) ? candidate : null;
        }
        if (docId.startsWith("host:")) {
            String rest = docId.substring("host:".length());
            int slash = rest.indexOf('/');
            String id = slash >= 0 ? rest.substring(0, slash) : rest;
            String sub = slash >= 0 ? rest.substring(slash + 1) : "";
            File base = mHostIdToFile.get(id);
            if (base == null) return null;
            if (sub.isEmpty()) return base;
            File candidate = new File(base, sub);
            return isWithin(base, candidate) ? candidate : null;
        }
        return null;
    }

    private String childDocId(String parentDocId, String childName) {
        if (parentDocId.endsWith(":")) {
            return parentDocId + childName;
        }
        return parentDocId + "/" + childName;
    }

    private String siblingDocId(String oldDocId, String newName, File dest) {
        int slash = oldDocId.lastIndexOf('/');
        if (slash > 0) {
            return oldDocId.substring(0, slash + 1) + newName;
        }
        int colon = oldDocId.indexOf(':');
        if (oldDocId.startsWith("primary:") && colon >= 0) {
            return "primary:" + newName;
        }
        return registerFileAsDocId(dest);
    }

    private static Uri buildMatchingDocumentUri(Uri templateUri, String docId) {
        if (templateUri != null && DocumentsContract.isTreeUri(templateUri)) {
            return DocumentsContract.buildDocumentUriUsingTree(templateUri, docId);
        }
        return DocumentsContract.buildDocumentUri(AUTHORITY, docId);
    }

    private static boolean isChildrenUri(Uri uri) {
        List<String> segs = uri.getPathSegments();
        return segs != null && !segs.isEmpty() && "children".equals(segs.get(segs.size() - 1));
    }

    private static String extractDocumentId(Uri uri) {
        if (uri == null) return null;
        List<String> segs = uri.getPathSegments();
        if (segs == null || segs.size() < 2) return null;
        // /document/<id>[/children]
        if ("document".equals(segs.get(0))) {
            return segs.get(1);
        }
        // /tree/<treeId>/document/<docId>[/children]
        if ("tree".equals(segs.get(0))) {
            if (segs.size() >= 4 && "document".equals(segs.get(2))) {
                return segs.get(3);
            }
            return segs.get(1);
        }
        return null;
    }

    private static void addFileRow(MatrixCursor cursor, String[] cols, String docId, File file) {
        boolean isDir = file.isDirectory();
        String mime = isDir ? MIME_DIR : guessMimeType(file.getName());
        int flags = DocumentsContract.Document.FLAG_SUPPORTS_DELETE
                | DocumentsContract.Document.FLAG_SUPPORTS_RENAME;
        if (isDir) {
            flags |= DocumentsContract.Document.FLAG_DIR_SUPPORTS_CREATE;
        } else {
            flags |= DocumentsContract.Document.FLAG_SUPPORTS_WRITE;
        }
        Object[] row = new Object[cols.length];
        for (int i = 0; i < cols.length; i++) {
            String col = cols[i];
            if (DocumentsContract.Document.COLUMN_DOCUMENT_ID.equals(col)) {
                row[i] = docId;
            } else if (DocumentsContract.Document.COLUMN_DISPLAY_NAME.equals(col)
                    || OpenableColumns.DISPLAY_NAME.equals(col)) {
                row[i] = file.getName();
            } else if (DocumentsContract.Document.COLUMN_MIME_TYPE.equals(col)) {
                row[i] = mime;
            } else if (DocumentsContract.Document.COLUMN_SIZE.equals(col)
                    || OpenableColumns.SIZE.equals(col)) {
                row[i] = isDir ? 0L : file.length();
            } else if (DocumentsContract.Document.COLUMN_LAST_MODIFIED.equals(col)) {
                row[i] = file.lastModified();
            } else if (DocumentsContract.Document.COLUMN_FLAGS.equals(col)) {
                row[i] = flags;
            } else if ("_id".equals(col)) {
                row[i] = Math.abs(docId.hashCode());
            } else {
                row[i] = null;
            }
        }
        cursor.addRow(row);
    }

    // In-process selections are already guest paths. Host selections enter via NativeBridge.

    private List<String> popQueuedSelection() {
        String raw = null;
        synchronized (QUEUE_LOCK) {
            if (!sMemoryPickerQueue.isEmpty()) {
                raw = sMemoryPickerQueue.removeFirst();
            }
        }
        if (raw == null) return null;
        String trimmed = raw.trim();
        if (trimmed.isEmpty() || "CANCEL".equalsIgnoreCase(trimmed)) {
            return new ArrayList<>();
        }
        List<String> out = new ArrayList<>();
        for (String part : trimmed.split("\\|")) {
            String p = part.trim();
            if (!p.isEmpty()) out.add(p);
        }
        return out;
    }

    private void loadHostMappings() {
        HostSharedPreferences prefs = mGrantPrefs;
        if (prefs == null) return;
        int maxId = 0;
        for (Map.Entry<String, ?> e : prefs.getAll().entrySet()) {
            if (!(e.getValue() instanceof String)) continue;
            String id = e.getKey();
            String path = (String) e.getValue();
            File f = new File(path);
            mHostIdToFile.put(id, f);
            mPathToHostId.put(path, id);
            try {
                int num = Integer.parseInt(id);
                if (num > maxId) maxId = num;
            } catch (NumberFormatException ignored) {
                // Non-numeric key ignored.
            }
        }
        mNextHostId.set(maxId + 1);
    }

    private void saveHostMapping(String id, String path) {
        HostSharedPreferences prefs = mGrantPrefs;
        if (prefs == null) return;
        prefs.edit().putString(id, path).commit();
    }

    private static Intent unwrapChooser(Intent intent) {
        if (intent == null) return null;
        if (Intent.ACTION_CHOOSER.equals(intent.getAction())) {
            Intent inner = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            return inner != null ? inner : intent;
        }
        return intent;
    }

    private static boolean isMediaOrFilePick(Intent intent) {
        String type = intent.getType();
        if (type != null && (type.startsWith("image/") || type.startsWith("video/")
                || type.startsWith("audio/") || "*/*".equals(type))) {
            return true;
        }
        Uri data = intent.getData();
        return data != null && "content".equals(data.getScheme()) && "media".equals(data.getAuthority());
    }

    static boolean isWithin(File root, File candidate) {
        try {
            String r = root.getCanonicalPath();
            String c = candidate.getCanonicalPath();
            return c.equals(r) || c.startsWith(r + File.separator);
        } catch (IOException ignored) {
            return false;
        }
    }

    private static String defaultNameForMime(String mime) {
        String ext = mime != null ? MimeTypeMap.getSingleton().getExtensionFromMimeType(mime) : null;
        return "document" + (ext != null && !ext.isEmpty() ? "." + ext : ".txt");
    }

    private static String sanitizeFilename(String raw) {
        if (raw == null || raw.trim().isEmpty()) return "untitled";
        String s = raw.replace('\\', '_').replace('/', '_').replace('\0', '_').trim();
        while (s.startsWith(".")) s = s.substring(1);
        return s.isEmpty() ? "untitled" : s;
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

    private static void deleteRecursively(File f) {
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) {
                for (File k : kids) deleteRecursively(k);
            }
        }
        f.delete();
    }

    static String guessMimeType(String filename) {
        int dot = filename.lastIndexOf('.');
        if (dot > 0 && dot + 1 < filename.length()) {
            String ext = filename.substring(dot + 1).toLowerCase(Locale.ROOT);
            String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
            if (mime != null && !mime.isEmpty()) return mime;
        }
        return "application/octet-stream";
    }
}
