package com.android.internal.pm.pkg.component;

import java.util.List;

// Compile-only API 37 metadata. Never expose these objects to guest callers.
public interface ParsedComponent {
    String getName();
    java.util.Map<String, android.content.pm.PackageManager.Property> getProperties();
    int getDescriptionRes();
    int getFlags();
    int getIcon();
    int getLabelRes();
    android.os.Bundle getMetaData();
    CharSequence getNonLocalizedLabel();
    List<ParsedIntentInfo> getIntents();
}
