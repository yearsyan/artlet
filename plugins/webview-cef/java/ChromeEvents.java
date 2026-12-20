package dev.artlet.cef;

import android.webkit.ConsoleMessage;
import android.webkit.DownloadListener;
import android.webkit.JsPromptResult;
import android.webkit.JsResult;
import android.webkit.WebChromeClient;
import android.webkit.WebView;

import org.json.JSONException;
import org.json.JSONObject;
import java.util.concurrent.atomic.AtomicBoolean;

/** App-owned browser UI. Never print messages or open a host dialog or file. */
final class ChromeEvents {
    static void deliver(WebView view, Channel channel, DownloadListener download, String message) {
        JSONObject event;
        try {
            event = new JSONObject(message);
        } catch (JSONException invalid) {
            return;
        }
        WebChromeClient chrome = view.getWebChromeClient();
        String url = event.optString("url");
        String text = event.optString("message");
        switch (event.optString("event")) {
            case "download":
                if (download != null) download.onDownloadStart(url, view.getSettings().getUserAgentString(),
                        event.optString("disposition"), event.optString("mime"), event.optLong("size", -1));
                break;
            case "console":
                if (chrome != null) {
                    ConsoleMessage.MessageLevel level;
                    switch (event.optInt("level")) {
                        case 1: level = ConsoleMessage.MessageLevel.DEBUG; break;
                        case 3: level = ConsoleMessage.MessageLevel.WARNING; break;
                        case 4: case 5: level = ConsoleMessage.MessageLevel.ERROR; break;
                        default: level = ConsoleMessage.MessageLevel.LOG;
                    }
                    chrome.onConsoleMessage(new ConsoleMessage(text, url, event.optInt("line"), level));
                }
                break;
            case "dialog":
                dialog(view, chrome, channel, url, text, event);
                break;
        }
    }

    private static void dialog(WebView view, WebChromeClient chrome, Channel channel, String url,
                               String text, JSONObject event) {
        int id = event.optInt("id"), type = event.optInt("type");
        AtomicBoolean answered = new AtomicBoolean();
        JsResult.ResultReceiver receiver = result -> {
            if (!answered.compareAndSet(false, true)) return;
            String value = result instanceof JsPromptResult ? ((JsPromptResult) result).getStringResult() : "";
            channel.post('j', value == null ? "" : value, id, result.getResult() ? 1 : 0);
        };
        JsResult result = type == 2 ? new JsPromptResult(receiver) : new JsResult(receiver);
        if (chrome != null) {
            boolean handled;
            switch (type) {
                case 0: handled = chrome.onJsAlert(view, url, text, result); break;
                case 1: handled = chrome.onJsConfirm(view, url, text, result); break;
                case 2: handled = chrome.onJsPrompt(view, url, text, event.optString("default"),
                        (JsPromptResult) result); break;
                case 3: handled = chrome.onJsBeforeUnload(view, url, text, result); break;
                default: handled = false;
            }
            if (handled || answered.get()) return;
        }
        if (type == 0 || type == 3) result.confirm();
        else result.cancel();
    }
}
