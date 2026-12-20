package dev.artlet.cef;

import android.os.Handler;
import android.os.Looper;
import android.util.SparseArray;
import android.webkit.ValueCallback;
import dev.artlet.webview.WebEngine;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.Collections;
import java.util.HashMap;
import java.util.Iterator;
import java.util.Map;

/** Lazy, hidden management target. Works before a page opens and after all views close. */
final class SiteStorage implements WebEngine.SiteStorage, Channel.Listener {
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Channel channel;
    private final SparseArray<ValueCallback<Map<String, WebEngine.Site>>> pending = new SparseArray<>();
    private int nextId;
    volatile boolean disconnected;

    SiteStorage(File program) {
        channel = new Channel(ui, this, program, true);
        channel.post('I', "\0[]\0\0{}", Channel.DOM_STORAGE | Channel.MANAGEMENT, 1000);
    }

    @Override public void query(String origin, ValueCallback<Map<String, WebEngine.Site>> callback) {
        Looper current = Looper.myLooper();
        Handler target = current == null ? ui : new Handler(current);
        request(origin, false, sites -> target.post(() -> callback.onReceiveValue(sites)));
    }

    @Override public void clear(String origin) {
        request(origin, true, null);
    }

    private void request(String origin, boolean clear, ValueCallback<Map<String, WebEngine.Site>> callback) {
        if (Looper.myLooper() != ui.getLooper()) {
            ui.post(() -> request(origin, clear, callback));
            return;
        }
        if (disconnected || (origin != null && (origin.isEmpty() || origin.length() > 8192))) {
            if (callback != null) callback.onReceiveValue(Collections.emptyMap());
            return;
        }
        int id = ++nextId;
        if (callback != null) {
            pending.put(id, callback);
            ui.postDelayed(() -> finish(id, Collections.emptyMap()), 15000);
        }
        channel.post('w', origin == null ? "" : origin, id, clear ? 1 : 0);
    }

    private void finish(int id, Map<String, WebEngine.Site> sites) {
        ValueCallback<Map<String, WebEngine.Site>> callback = pending.get(id);
        if (callback == null) return;
        pending.remove(id);
        callback.onReceiveValue(sites);
    }

    @Override public void message(ByteBuffer data) {
        if (data.get() != 'w') return;
        int id = data.getInt();
        if (pending.get(id) == null) return;
        Map<String, WebEngine.Site> sites = new HashMap<>();
        try {
            JSONObject values = new JSONObject(new String(data.array(), data.position(), data.remaining(),
                    StandardCharsets.UTF_8));
            for (Iterator<String> names = values.keys(); names.hasNext();) {
                String origin = names.next();
                JSONObject site = values.getJSONObject(origin);
                long usage = site.optLong("usage");
                if (usage > 0) sites.put(origin, new WebEngine.Site(site.optLong("quota"), usage));
            }
        } catch (JSONException invalid) {
            sites.clear();
        }
        finish(id, sites);
    }

    @Override public void disconnected() {
        disconnected = true;
        while (pending.size() > 0) finish(pending.keyAt(0), Collections.emptyMap());
    }
}
