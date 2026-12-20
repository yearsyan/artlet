package com.android.internal.pm.pkg.component;

import android.content.IntentFilter;

public interface ParsedIntentInfo {
    IntentFilter getIntentFilter();
    int getLabelRes();
    CharSequence getNonLocalizedLabel();
    int getIcon();
}
