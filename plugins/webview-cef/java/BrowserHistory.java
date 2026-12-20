package dev.artlet.cef;

import android.graphics.Bitmap;
import android.webkit.WebBackForwardList;
import android.webkit.WebHistoryItem;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/** Immutable copy of the browser's committed entries, never backed by the live stack. */
final class BrowserHistory extends WebBackForwardList {
    static final BrowserHistory EMPTY = new BrowserHistory(new Item[0], -1);
    private final Item[] entries;
    private final int index;

    static final class Item extends WebHistoryItem {
        private final int id;
        private final String url, original, title;
        Item(JSONObject entry) throws JSONException {
            id = entry.getInt("id");
            url = entry.getString("url");
            String source = entry.optString("userTypedURL");
            original = source.isEmpty() ? url : source;
            title = entry.optString("title");
        }
        public int getId() { return id; }
        @Override public String getUrl() { return url; }
        @Override public String getOriginalUrl() { return original; }
        @Override public String getTitle() { return title; }
        @Override public Bitmap getFavicon() { return null; }
        @Override protected Item clone() { return this; }
    }

    BrowserHistory(String message) throws JSONException {
        JSONObject data = new JSONObject(message);
        JSONArray list = data.getJSONArray("entries");
        int first = list.length() > 1 && "about:blank".equals(list.getJSONObject(0).optString("url")) ? 1 : 0;
        entries = new Item[list.length() - first];
        for (int i = 0; i < entries.length; ++i) entries[i] = new Item(list.getJSONObject(first + i));
        index = data.getInt("currentIndex") - first;
    }

    private BrowserHistory(Item[] entries, int index) {
        this.entries = entries;
        this.index = index;
    }
    BrowserHistory cleared() {
        Item item = getCurrentItem();
        return item == null ? EMPTY : new BrowserHistory(new Item[]{item}, 0);
    }
    Item target(int offset) {
        long at = (long) index + offset;
        return at >= 0 && at < entries.length ? entries[(int) at] : null;
    }
    @Override public Item getCurrentItem() { return getItemAtIndex(index); }
    @Override public int getCurrentIndex() { return index; }
    @Override public int getSize() { return entries.length; }
    @Override public Item getItemAtIndex(int i) { return i < 0 || i >= entries.length ? null : entries[i]; }
    @Override protected BrowserHistory clone() { return this; }
}
