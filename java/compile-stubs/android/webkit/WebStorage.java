package android.webkit;

import java.util.Map;

/** API 37 exposes the provider constructor as @SystemApi. Compile only. */
public class WebStorage {
    public WebStorage() {}
    public static class Origin {
        protected Origin(String origin, long quota, long usage) {}
    }
    public void deleteOrigin(String origin) {}
    public void deleteAllData() {}
    public void getOrigins(ValueCallback<Map> callback) {}
    public void getUsageForOrigin(String origin, ValueCallback<Long> callback) {}
    public void getQuotaForOrigin(String origin, ValueCallback<Long> callback) {}
}
