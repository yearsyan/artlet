package android.webkit;

import java.util.Set;

/** API 37 exposes the provider constructor as @SystemApi. Compile only. */
public class GeolocationPermissions {
    public GeolocationPermissions() {}
    public void getOrigins(ValueCallback<Set<String>> callback) {}
    public void getAllowed(String origin, ValueCallback<Boolean> callback) {}
    public void allow(String origin) {}
    public void clear(String origin) {}
    public void clearAll() {}
}
