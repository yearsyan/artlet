package android.webkit;

// Compile-only declarations. ART supplies both JS result classes.
public class JsPromptResult extends JsResult {
    public JsPromptResult(ResultReceiver receiver) { super(receiver); }
    public String getStringResult() { throw new UnsupportedOperationException(); }
    public void confirm(String value) { throw new UnsupportedOperationException(); }
}
