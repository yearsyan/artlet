package android.app;

// Compile-only declaration. The Android 17 framework installs the process delegate.
public final class AppCompatCallbacks {
    public static native void install(long[] disabled, long[] enabled, long[] loggable,
                                      boolean logToStatsd, int targetSdkVersion);
}
