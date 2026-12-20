package com.android.internal.compat;

// Compile-only declarations. Rules and target SDK evaluation belong to AOSP.
public final class CompatibilityRules {
    public static native void loadSystemRules();
    public static native boolean isChangeEnabled(long changeId, int targetSdkVersion);
}
