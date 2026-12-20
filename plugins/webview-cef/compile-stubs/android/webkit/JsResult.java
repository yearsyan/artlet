package android.webkit;

// Compile-only declarations for the public @SystemApi constructor in the framework pack.
public class JsResult {
    public interface ResultReceiver { void onJsResultComplete(JsResult result); }
    public JsResult(ResultReceiver receiver) { throw new UnsupportedOperationException(); }
    public final boolean getResult() { throw new UnsupportedOperationException(); }
    public final void confirm() { throw new UnsupportedOperationException(); }
    public final void cancel() { throw new UnsupportedOperationException(); }
}
