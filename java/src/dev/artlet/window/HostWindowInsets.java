package dev.artlet.window;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.Rect;
import android.util.TypedValue;
import android.view.DisplayCutout;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

import dev.artlet.services.DeviceState;
import dev.artlet.services.VirtualDeviceConfig;

import java.lang.reflect.Field;
import java.lang.reflect.Method;

/**
 * Builds authentic Android 17 WindowInsets (statusBars, navigationBars, systemGestures,
 * mandatorySystemGestures, tappableElement, displayCutout) from VirtualDeviceConfig.DisplayConfig
 * and synchronizes them with ViewRootImpl, View.AttachInfo, and HostWindowManager.
 */
public final class HostWindowInsets {
    private HostWindowInsets() {}

    public static final class ComputedInsets {
        public final WindowInsets windowInsets;
        public final int statusBarPx;
        public final int navBarPx;
        public final int cutoutTopPx;
        public final boolean statusBarVisible;
        public final boolean navBarVisible;

        ComputedInsets(WindowInsets windowInsets,
                       int statusBarPx,
                       int navBarPx,
                       int cutoutTopPx,
                       boolean statusBarVisible,
                       boolean navBarVisible) {
            this.windowInsets = windowInsets;
            this.statusBarPx = statusBarPx;
            this.navBarPx = navBarPx;
            this.cutoutTopPx = cutoutTopPx;
            this.statusBarVisible = statusBarVisible;
            this.navBarVisible = navBarVisible;
        }
    }

    /** Builds WindowInsets for WindowManager.getCurrentWindowMetrics() using live DeviceState. */
    public static WindowInsets buildWindowInsets(DeviceState state) {
        if (state == null) return WindowInsets.CONSUMED;
        return compute(state.widthPx, state.heightPx, state.densityDpi,
                VirtualDeviceConfig.get().display, true, true).windowInsets;
    }

    /** Computes WindowInsets respecting Window fullscreen/visibility flags and InsetsController state. */
    public static ComputedInsets computeForWindow(int widthPx,
                                                  int heightPx,
                                                  int densityDpi,
                                                  Activity activity,
                                                  View decorView,
                                                  Object insetsController) {
        VirtualDeviceConfig.DisplayConfig cfg = VirtualDeviceConfig.get().display;
        boolean statusVisible = !isStatusBarHidden(activity, decorView, insetsController);
        boolean navVisible = !isNavBarHidden(activity, decorView, insetsController);
        return compute(widthPx, heightPx, densityDpi, cfg, statusVisible, navVisible);
    }

    public static ComputedInsets compute(int widthPx,
                                         int heightPx,
                                         int densityDpi,
                                         VirtualDeviceConfig.DisplayConfig cfg,
                                         boolean statusBarVisible,
                                         boolean navBarVisible) {
        if (cfg == null || !cfg.hasAnyInsets(densityDpi)) {
            return new ComputedInsets(WindowInsets.CONSUMED, 0, 0, 0, false, false);
        }

        int statusPx = cfg.statusBarPx(densityDpi);
        int navPx = cfg.navigationBarPx(densityDpi);
        int cutTop = cfg.cutoutTopPx(densityDpi);
        int cutLeft = cfg.cutoutLeftPx(densityDpi);
        int cutRight = cfg.cutoutRightPx(densityDpi);
        int cutBottom = cfg.cutoutBottomPx(densityDpi);

        boolean effStatusVis = statusPx > 0 && statusBarVisible;
        boolean effNavVis = navPx > 0 && navBarVisible;
        int effStatusTop = effStatusVis ? statusPx : 0;
        int effNavBottom = effNavVis ? navPx : 0;

        Insets statusAll = Insets.of(0, statusPx, 0, 0);
        Insets statusVis = effStatusVis ? statusAll : Insets.NONE;
        Insets navAll = Insets.of(0, 0, 0, navPx);
        Insets navVis = effNavVis ? navAll : Insets.NONE;
        Insets cutoutInsets = Insets.of(cutLeft, cutTop, cutRight, cutBottom);
        Insets gestureInsets = Insets.of(0, effStatusTop, 0, effNavBottom);

        WindowInsets.Builder builder = new WindowInsets.Builder();
        builder.setInsets(WindowInsets.Type.statusBars(), statusVis);
        builder.setInsetsIgnoringVisibility(WindowInsets.Type.statusBars(), statusAll);
        builder.setVisible(WindowInsets.Type.statusBars(), effStatusVis);

        builder.setInsets(WindowInsets.Type.navigationBars(), navVis);
        builder.setInsetsIgnoringVisibility(WindowInsets.Type.navigationBars(), navAll);
        builder.setVisible(WindowInsets.Type.navigationBars(), effNavVis);

        builder.setInsets(WindowInsets.Type.systemGestures(), gestureInsets);
        builder.setInsets(WindowInsets.Type.mandatorySystemGestures(), gestureInsets);
        builder.setInsets(WindowInsets.Type.tappableElement(), gestureInsets);

        if (cutTop > 0 || cutLeft > 0 || cutRight > 0 || cutBottom > 0) {
            Rect leftRect = cutLeft > 0
                    ? new Rect(0, Math.max(0, heightPx / 2 - cutLeft / 2), cutLeft, Math.min(heightPx, heightPx / 2 + cutLeft / 2))
                    : null;
            Rect topRect = cutTop > 0
                    ? new Rect(Math.max(0, widthPx / 2 - cutTop / 2), 0, Math.min(widthPx, widthPx / 2 + cutTop / 2), cutTop)
                    : null;
            Rect rightRect = cutRight > 0
                    ? new Rect(Math.max(0, widthPx - cutRight), Math.max(0, heightPx / 2 - cutRight / 2),
                               widthPx, Math.min(heightPx, heightPx / 2 + cutRight / 2))
                    : null;
            Rect bottomRect = cutBottom > 0
                    ? new Rect(Math.max(0, widthPx / 2 - cutBottom / 2), Math.max(0, heightPx - cutBottom),
                               Math.min(widthPx, widthPx / 2 + cutBottom / 2), heightPx)
                    : null;
            DisplayCutout cutout = new DisplayCutout(cutoutInsets, leftRect, topRect, rightRect, bottomRect);
            builder.setDisplayCutout(cutout);
            builder.setInsets(WindowInsets.Type.displayCutout(), cutoutInsets);
            builder.setInsetsIgnoringVisibility(WindowInsets.Type.displayCutout(), cutoutInsets);
        }

        return new ComputedInsets(builder.build(), statusPx, navPx, cutTop, effStatusVis, effNavVis);
    }

    /** Updates ViewRootImpl.mLastWindowInsets and AttachInfo inset rects so getRootWindowInsets() works. */
    public static void applyToViewRootShell(Object vri,
                                            Object attachInfo,
                                            ComputedInsets computed,
                                            int widthPx,
                                            int heightPx) {
        if (computed == null) return;
        int top = computed.statusBarVisible ? computed.statusBarPx : 0;
        int bottom = computed.navBarVisible ? computed.navBarPx : 0;
        if (vri != null) {
            setFieldIfPresent(vri.getClass(), vri, "mLastWindowInsets", computed.windowInsets);
            setFieldIfPresent(vri.getClass(), vri, "mApplyInsetsRequested", Boolean.FALSE);
            try {
                Object ic = getFieldIfPresent(vri.getClass(), vri, "mInsetsController");
                if (ic != null) {
                    Object state = ic.getClass().getMethod("getState").invoke(ic);
                    if (state != null) {
                        Method setDf = state.getClass().getMethod("setDisplayFrame", Rect.class);
                        setDf.invoke(state, new Rect(0, 0, widthPx, heightPx));
                    }
                }
            } catch (Throwable ignored) {
                // Best-effort InsetsState frame sync.
            }
        }
        if (attachInfo != null) {
            Rect content = new Rect(0, top, 0, bottom);
            Rect stable = new Rect(0, computed.statusBarPx, 0, computed.navBarPx);
            updateRectField(attachInfo, "mContentInsets", content);
            updateRectField(attachInfo, "mVisibleInsets", content);
            updateRectField(attachInfo, "mStableInsets", stable);
        }
    }

    @SuppressWarnings("deprecation")
    public static boolean isStatusBarHidden(Activity activity, View decorView, Object insetsController) {
        if (activity != null && activity.getWindow() != null) {
            WindowManager.LayoutParams attrs = activity.getWindow().getAttributes();
            if (attrs != null && (attrs.flags & WindowManager.LayoutParams.FLAG_FULLSCREEN) != 0) {
                return true;
            }
        }
        if (decorView != null && (decorView.getSystemUiVisibility() & View.SYSTEM_UI_FLAG_FULLSCREEN) != 0) {
            return true;
        }
        Integer reqVis = readRequestedVisibleTypes(insetsController);
        if (reqVis != null && (reqVis & WindowInsets.Type.statusBars()) == 0) {
            return true;
        }
        return false;
    }

    @SuppressWarnings("deprecation")
    public static boolean isNavBarHidden(Activity activity, View decorView, Object insetsController) {
        if (decorView != null && (decorView.getSystemUiVisibility() & View.SYSTEM_UI_FLAG_HIDE_NAVIGATION) != 0) {
            return true;
        }
        Integer reqVis = readRequestedVisibleTypes(insetsController);
        if (reqVis != null && (reqVis & WindowInsets.Type.navigationBars()) == 0) {
            return true;
        }
        return false;
    }

    @SuppressWarnings("deprecation")
    public static boolean isLightStatusBar(Activity activity, View decorView, Object insetsController) {
        Integer controlled = readAppearanceControlled(insetsController);
        Integer app = readSystemBarsAppearance(insetsController);
        if (app != null && (app & WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS) != 0) {
            return true;
        }
        if (controlled != null && (controlled & WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS) != 0) {
            return false;
        }
        if (decorView != null && (decorView.getSystemUiVisibility() & View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR) != 0) {
            return true;
        }
        int color = getStatusBarColor(activity);
        if (Color.alpha(color) >= 0x40) {
            return isLightColor(color);
        }
        return isLightActivityTheme(activity);
    }

    @SuppressWarnings("deprecation")
    public static boolean isLightNavBar(Activity activity, View decorView, Object insetsController) {
        Integer controlled = readAppearanceControlled(insetsController);
        Integer app = readSystemBarsAppearance(insetsController);
        if (app != null && (app & WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS) != 0) {
            return true;
        }
        if (controlled != null && (controlled & WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS) != 0) {
            return false;
        }
        if (decorView != null && (decorView.getSystemUiVisibility() & View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR) != 0) {
            return true;
        }
        return isLightActivityTheme(activity);
    }

    private static boolean isLightActivityTheme(Activity activity) {
        if (activity == null || activity.getTheme() == null) return true;
        try {
            TypedValue tv = new TypedValue();
            if (activity.getTheme().resolveAttribute(android.R.attr.isLightTheme, tv, true)) {
                return tv.data != 0;
            }
            if (activity.getTheme().resolveAttribute(android.R.attr.colorBackground, tv, true)
                    && tv.type >= TypedValue.TYPE_FIRST_COLOR_INT
                    && tv.type <= TypedValue.TYPE_LAST_COLOR_INT) {
                return isLightColor(tv.data);
            }
        } catch (Throwable ignored) {
            // Fallback to light default.
        }
        return true;
    }

    @SuppressWarnings("deprecation")
    public static int getStatusBarColor(Activity activity) {
        if (activity == null || activity.getWindow() == null) return Color.TRANSPARENT;
        try {
            return activity.getWindow().getStatusBarColor();
        } catch (Throwable ignored) {
            return Color.TRANSPARENT;
        }
    }

    public static boolean isDecorFitsSystemWindows(Activity activity) {
        if (activity == null || activity.getWindow() == null) return true;
        Window win = activity.getWindow();
        try {
            Method m = win.getClass().getMethod("decorFitsSystemWindows");
            Object res = m.invoke(win);
            if (res instanceof Boolean) return (Boolean) res;
        } catch (Throwable ignored) {
            // Fall through to field lookup.
        }
        Object fieldVal = getFieldIfPresent(win.getClass(), win, "mDecorFitsSystemWindows");
        return !(fieldVal instanceof Boolean) || (Boolean) fieldVal;
    }

    public static boolean isLightColor(int color) {
        double lum = (0.299 * Color.red(color) + 0.587 * Color.green(color) + 0.114 * Color.blue(color)) / 255.0;
        return lum >= 0.55;
    }

    private static Integer readSystemBarsAppearance(Object insetsController) {
        if (insetsController == null) return null;
        try {
            Method m = insetsController.getClass().getMethod("getSystemBarsAppearance");
            Object v = m.invoke(insetsController);
            return v instanceof Integer ? (Integer) v : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Integer readAppearanceControlled(Object insetsController) {
        if (insetsController == null) return null;
        Object f = getFieldIfPresent(insetsController.getClass(), insetsController, "mAppearanceControlled");
        return f instanceof Integer ? (Integer) f : null;
    }

    private static Integer readRequestedVisibleTypes(Object insetsController) {
        if (insetsController == null) return null;
        try {
            Method m = insetsController.getClass().getMethod("getRequestedVisibleTypes");
            Object v = m.invoke(insetsController);
            return v instanceof Integer ? (Integer) v : null;
        } catch (Throwable ignored) {
            // Try private field fallback across AOSP revisions.
        }
        Object f = getFieldIfPresent(insetsController.getClass(), insetsController, "mRequestedVisibleTypes");
        return f instanceof Integer ? (Integer) f : null;
    }

    private static void updateRectField(Object obj, String fieldName, Rect src) {
        Object existing = getFieldIfPresent(obj.getClass(), obj, fieldName);
        if (existing instanceof Rect) {
            ((Rect) existing).set(src);
        } else {
            setFieldIfPresent(obj.getClass(), obj, fieldName, new Rect(src));
        }
    }

    private static Object getFieldIfPresent(Class<?> cls, Object target, String fieldName) {
        Class<?> cur = cls;
        while (cur != null) {
            try {
                Field f = cur.getDeclaredField(fieldName);
                f.setAccessible(true);
                return f.get(target);
            } catch (NoSuchFieldException ignored) {
                cur = cur.getSuperclass();
            } catch (Throwable ignored) {
                return null;
            }
        }
        return null;
    }

    private static void setFieldIfPresent(Class<?> cls, Object target, String fieldName, Object value) {
        Class<?> cur = cls;
        while (cur != null) {
            try {
                Field f = cur.getDeclaredField(fieldName);
                f.setAccessible(true);
                f.set(target, value);
                return;
            } catch (NoSuchFieldException ignored) {
                cur = cur.getSuperclass();
            } catch (Throwable ignored) {
                return;
            }
        }
    }
}
