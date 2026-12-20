package dev.artlet.cef;

import android.net.Uri;
import android.os.Message;
import android.util.SparseArray;
import android.webkit.WebView;

import org.json.JSONArray;
import org.json.JSONException;

import java.util.ArrayList;

/** Last tapped main-frame element. Never query form contents. */
final class PageNodes {
    private final SparseArray<Message> queries = new SparseArray<>();
    private final ArrayList<Runnable> waiting = new ArrayList<>();
    private int query, generation;
    private boolean pending, editable;
    private String href, title, src;

    void reset() {
        ++generation;
        editable = false;
        href = title = src = null;
        pending = false;
        for (Runnable reply : waiting) reply.run();
        waiting.clear();
    }

    void close() {
        reset();
        while (queries.size() > 0) images(queries.keyAt(0), false);
    }

    void touch(CefEngine engine, int x, int y, float scale) {
        reset();
        int token = generation;
        pending = true;
        String script = "(function(){const e=document.elementFromPoint(" + x / scale + "," + y / scale
                + ");if(!e)return null;const a=e.closest('a[href]');return ["
                + "a?a.href.slice(0,65536):'',a?a.innerText.slice(0,4096):'',"
                + "e.tagName==='IMG'?(e.currentSrc||e.src).slice(0,65536):'',"
                + "e.isContentEditable||e.matches('textarea,input:not([type]),input:is("
                + "[type=text],[type=search],[type=email],[type=url],[type=number],[type=tel],"
                + "[type=password])')];})()";
        engine.evaluateJavascript(script, value -> {
            if (generation != token) return;
            try {
                JSONArray node = new JSONArray(value);
                href = nonEmpty(node.optString(0));
                title = nonEmpty(node.optString(1));
                src = nonEmpty(node.optString(2));
                editable = node.optBoolean(3);
            } catch (JSONException ignored) {
                // No element, JavaScript disabled, or navigation during hit testing.
            }
            pending = false;
            for (Runnable reply : waiting) reply.run();
            waiting.clear();
        });
    }

    private static String nonEmpty(String text) { return text.isEmpty() ? null : text; }

    WebView.HitTestResult hitTest() {
        int type = WebView.HitTestResult.UNKNOWN_TYPE;
        String extra = null;
        if (editable) {
            type = WebView.HitTestResult.EDIT_TEXT_TYPE;
        } else if (src != null) {
            type = href == null ? WebView.HitTestResult.IMAGE_TYPE : WebView.HitTestResult.SRC_IMAGE_ANCHOR_TYPE;
            extra = src;
        } else if (href != null) {
            Uri url = Uri.parse(href);
            String scheme = url.getScheme();
            if ("tel".equals(scheme)) type = WebView.HitTestResult.PHONE_TYPE;
            else if ("mailto".equals(scheme)) type = WebView.HitTestResult.EMAIL_TYPE;
            else if ("geo".equals(scheme)) type = WebView.HitTestResult.GEO_TYPE;
            else if (!"javascript".equals(scheme)) type = WebView.HitTestResult.SRC_ANCHOR_TYPE;
            if (type != WebView.HitTestResult.UNKNOWN_TYPE)
                extra = type == WebView.HitTestResult.SRC_ANCHOR_TYPE ? href : url.getSchemeSpecificPart();
        }
        try {
            // These public framework methods are hidden from android.jar.
            Class<WebView.HitTestResult> cl = WebView.HitTestResult.class;
            WebView.HitTestResult hit = cl.getConstructor().newInstance();
            cl.getMethod("setType", int.class).invoke(hit, type);
            cl.getMethod("setExtra", String.class).invoke(hit, extra);
            return hit;
        } catch (ReflectiveOperationException unavailable) {
            return null;
        }
    }

    boolean request(Channel channel, android.os.Handler handler, String method, Message reply) {
        if (reply.getTarget() == null) return false;
        if ("documentHasImages".equals(method)) {
            int id = ++query;
            queries.put(id, reply);
            channel.post('n', id);
            handler.postDelayed(() -> images(id, false), 5000);
            return true;
        }
        Runnable complete = () -> {
            if ("requestImageRef".equals(method)) {
                reply.getData().putString("url", src);
            } else {
                reply.getData().putString("url", href);
                reply.getData().putString("title", title);
                reply.getData().putString("src", src);
            }
            reply.sendToTarget();
        };
        if (pending) waiting.add(complete);
        else complete.run();
        return true;
    }

    void images(int id, boolean found) {
        Message reply = queries.get(id);
        if (reply == null) return;
        queries.remove(id);
        reply.arg1 = found ? 1 : 0;
        reply.sendToTarget();
    }
}
