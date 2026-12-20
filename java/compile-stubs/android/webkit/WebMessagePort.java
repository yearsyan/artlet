package android.webkit;

import android.os.Handler;

/** Provider-side constructor is @SystemApi. Never packaged in the runtime. */
public abstract class WebMessagePort {
    public WebMessagePort() {}
    public abstract static class WebMessageCallback {
        public void onMessage(WebMessagePort port, WebMessage message) {}
    }
    public abstract void postMessage(WebMessage message);
    public abstract void close();
    public abstract void setWebMessageCallback(WebMessageCallback callback);
    public abstract void setWebMessageCallback(WebMessageCallback callback, Handler handler);
}
