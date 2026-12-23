package com.android.internal.view;

import android.view.InputQueue;
import android.view.SurfaceHolder;

// Compile-only subset implemented by AOSP DecorView.
public interface RootViewSurfaceTaker {
    SurfaceHolder.Callback2 willYouTakeTheSurface();
    InputQueue.Callback willYouTakeTheInputQueue();
}
