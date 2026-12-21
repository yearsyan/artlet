package dev.artlet.services;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextView;

import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** Single-file fallback for hosts without a native open dialog. */
public final class HostDocumentPicker extends Activity {
    private File root;
    private File current;
    private Button navigation;
    private TextView title;
    private ListView list;

    @Override protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        root = HostDocumentsProvider.pickerRoot();
        if (root == null) {
            finish();
            return;
        }
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        int padding = Math.round(16 * getResources().getDisplayMetrics().density);
        layout.setPadding(padding, padding, padding, padding);
        navigation = new Button(this);
        navigation.setAllCaps(false);
        navigation.setOnClickListener(v -> show(null));
        layout.addView(navigation);
        title = new TextView(this);
        title.setTextSize(22);
        layout.addView(title);
        list = new ListView(this);
        layout.addView(list, new LinearLayout.LayoutParams(-1, 0, 1));
        Button cancel = new Button(this);
        cancel.setText("Cancel");
        cancel.setOnClickListener(v -> finish());
        layout.addView(cancel);
        setContentView(layout);
        show(new File(root, Environment.DIRECTORY_DOWNLOADS));
    }

    private void show(File directory) {
        if (directory != null && !HostDocumentsProvider.isWithin(root, directory)) return;
        current = directory;
        navigation.setVisibility(directory == null ? android.view.View.GONE : android.view.View.VISIBLE);
        navigation.setText("☰  Show roots");
        navigation.setContentDescription("Show roots");
        List<File> entries = new ArrayList<>();
        List<String> labels = new ArrayList<>();
        if (directory == null) {
            title.setText("Open from");
            entries.add(new File(root, Environment.DIRECTORY_DOWNLOADS));
            entries.add(new File(root, Environment.DIRECTORY_DOCUMENTS));
            entries.add(root);
            labels.add("Downloads");
            labels.add("Documents");
            labels.add("Internal storage");
        } else {
            title.setText(directory.equals(root) ? "Internal storage" : directory.getName());
            File[] files = directory.listFiles();
            if (files != null) {
                Arrays.sort(files);
                for (File file : files) {
                    if (file.isHidden() || !HostDocumentsProvider.isWithin(root, file)) continue;
                    boolean folder = file.isDirectory();
                    if (!folder && (!file.isFile() || !accepts(file))) continue;
                    entries.add(file);
                    labels.add(file.getName() + (folder ? "/" : ""));
                }
            }
        }
        list.setAdapter(new ArrayAdapter<>(this, android.R.layout.simple_list_item_1, labels));
        list.setOnItemClickListener((parent, view, index, id) -> {
            File file = entries.get(index);
            if (!HostDocumentsProvider.isWithin(root, file)) return;
            if (directory == null || file.isDirectory()) {
                show(file);
            } else if (file.isFile() && accepts(file)) {
                String relative = file.getPath().substring(root.getPath().length() + 1);
                Uri uri = DocumentsContract.buildDocumentUri(HostDocumentsProvider.AUTHORITY, "primary:" + relative);
                int flags = Intent.FLAG_GRANT_READ_URI_PERMISSION;
                if (Intent.ACTION_OPEN_DOCUMENT.equals(getIntent().getAction())) {
                    flags |= Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION;
                }
                setResult(RESULT_OK, new Intent().setData(uri).addFlags(flags));
                finish();
            }
        });
    }

    private boolean accepts(File file) {
        String mime = HostDocumentsProvider.guessMimeType(file.getName());
        String[] types = getIntent().getStringArrayExtra(Intent.EXTRA_MIME_TYPES);
        if (types == null || types.length == 0) types = new String[]{getIntent().getType()};
        for (String type : types) {
            if (type == null || "*/*".equals(type) || type.equalsIgnoreCase(mime)
                    || (type.endsWith("/*") && mime.startsWith(type.substring(0, type.length() - 1)))) return true;
        }
        return false;
    }

    @Override public void onBackPressed() {
        if (current == null) finish();
        else show(current.equals(root) || root.equals(current.getParentFile()) ? null : current.getParentFile());
    }
}
