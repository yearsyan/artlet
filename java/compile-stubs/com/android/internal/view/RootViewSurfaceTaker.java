package com.android.internal.view;

import android.view.InputQueue;

// Compile-only subset implemented by AOSP DecorView.
public interface RootViewSurfaceTaker {
    InputQueue.Callback willYouTakeTheInputQueue();
}
