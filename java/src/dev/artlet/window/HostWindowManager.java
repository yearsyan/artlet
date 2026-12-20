package dev.artlet.window;

import android.graphics.Rect;
import android.view.Display;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewParent;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.WindowMetrics;

import dev.artlet.services.DeviceState;
import dev.artlet.services.HostServiceRegistry;

import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * Host WindowManager implementation backed by DeviceState.
 * Tracks attached overlay windows (Dialogs, Compose AlertDialogs, Popups) and notifies
 * HostViewRoot so multi-window rendering, input routing, and SemanticsOwner inspection work.
 */
public final class HostWindowManager implements WindowManager {
    public interface OverlayWindowListener {
        void onOverlayAdded(View view, WindowManager.LayoutParams params);
        void onOverlayUpdated(View view, WindowManager.LayoutParams params);
        void onOverlayRemoved(View view);
    }

    private final DeviceState mState;
    private final List<View> mRootViews = new ArrayList<>();
    private Display mDefaultDisplay;
    private OverlayWindowListener mOverlayListener;

    // Placeholder ViewParent assigned synchronously when addView() runs before
    // HostViewRoot.attach() registers mOverlayListener (e.g. Dialog.show() inside
    // Activity.onCreate()). Matches WindowManagerGlobal.addView() so callers checking
    // decorView.getParent() != null immediately after show() proceed normally.
    private static final ViewParent PENDING_PARENT = (ViewParent) Proxy.newProxyInstance(
            ViewParent.class.getClassLoader(),
            new Class<?>[]{ViewParent.class},
            (proxy, method, args) -> {
                String name = method.getName();
                if ("equals".equals(name) && args != null && args.length == 1) {
                    return proxy == args[0];
                }
                if ("hashCode".equals(name) && (args == null || args.length == 0)) {
                    return System.identityHashCode(proxy);
                }
                if ("toString".equals(name) && (args == null || args.length == 0)) {
                    return "ArtletPendingOverlayParent";
                }
                return HostServiceRegistry.defaultValueFor(method.getReturnType());
            });

    private static volatile Method sAssignParentMethod;

    private static Method getAssignParentMethod() {
        Method m = sAssignParentMethod;
        if (m == null) {
            try {
                m = View.class.getDeclaredMethod("assignParent", ViewParent.class);
                m.setAccessible(true);
                sAssignParentMethod = m;
            } catch (Throwable ignored) {
                return null;
            }
        }
        return m;
    }

    private static void assignPendingParent(View view) {
        if (view == null || view.getParent() != null) return;
        Method m = getAssignParentMethod();
        if (m == null) return;
        try {
            m.invoke(view, PENDING_PARENT);
        } catch (Throwable ignored) {
            // Best-effort pending parent assignment.
        }
    }

    static void clearPendingParent(View view) {
        if (view == null || view.getParent() != PENDING_PARENT) return;
        Method m = getAssignParentMethod();
        if (m == null) return;
        try {
            m.invoke(view, new Object[]{null});
        } catch (Throwable ignored) {
            // Best-effort pending parent clear.
        }
    }

    public HostWindowManager(DeviceState state) {
        mState = state;
    }

    public void setDefaultDisplay(Display display) {
        mDefaultDisplay = display;
    }

    public void setOverlayWindowListener(OverlayWindowListener listener) {
        mOverlayListener = listener;
    }

    public List<View> getRootViews() {
        return Collections.unmodifiableList(mRootViews);
    }

    private static WindowManager.LayoutParams toWindowLayoutParams(ViewGroup.LayoutParams params) {
        if (params instanceof WindowManager.LayoutParams) {
            return (WindowManager.LayoutParams) params;
        }
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams();
        if (params != null) {
            lp.width = params.width;
            lp.height = params.height;
        }
        return lp;
    }

    @Override
    public void addView(View view, ViewGroup.LayoutParams params) {
        if (view == null) return;
        WindowManager.LayoutParams wlp = toWindowLayoutParams(params);
        view.setLayoutParams(wlp);
        if (!mRootViews.contains(view)) {
            mRootViews.add(view);
            OverlayWindowListener listener = mOverlayListener;
            if (listener != null) {
                listener.onOverlayAdded(view, wlp);
            } else {
                assignPendingParent(view);
            }
        }
    }

    @Override
    public void updateViewLayout(View view, ViewGroup.LayoutParams params) {
        if (view == null || params == null) return;
        WindowManager.LayoutParams wlp = toWindowLayoutParams(params);
        view.setLayoutParams(wlp);
        OverlayWindowListener listener = mOverlayListener;
        if (listener != null && mRootViews.contains(view)) {
            listener.onOverlayUpdated(view, wlp);
        }
    }

    @Override
    public void removeView(View view) {
        if (view != null && mRootViews.remove(view)) {
            clearPendingParent(view);
            OverlayWindowListener listener = mOverlayListener;
            if (listener != null) {
                listener.onOverlayRemoved(view);
            }
        }
    }

    @Override
    public void removeViewImmediate(View view) {
        removeView(view);
    }

    @Override
    @SuppressWarnings("deprecation")
    public Display getDefaultDisplay() {
        return mDefaultDisplay;
    }

    @Override
    public WindowMetrics getCurrentWindowMetrics() {
        return new WindowMetrics(
                new Rect(0, 0, mState.widthPx, mState.heightPx),
                HostWindowInsets.buildWindowInsets(mState));
    }

    @Override
    public WindowMetrics getMaximumWindowMetrics() {
        return getCurrentWindowMetrics();
    }

    // Hidden WindowManager method invoked by android.view.Window.setWindowManager().
    public WindowManager createLocalWindowManager(Window parentWindow) {
        return this;
    }
}
