package dev.artlet.bootstrap;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.ResolveInfo;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.BitmapShader;
import android.graphics.Canvas;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.drawable.AdaptiveIconDrawable;
import android.graphics.drawable.Drawable;
import android.util.DisplayMetrics;

import dev.artlet.services.HostPackageManager;

/**
 * Renders the running APK's launcher icon into a desktop-friendly RGBA bitmap and pushes it to
 * the native host window layer (macOS Dock icon / Linux window icon). Invoked asynchronously
 * after readiness only when a desktop window consumer is active so cold-start latency and
 * headless runs stay clean.
 */
final class HostAppIcon {
    private static final int ICON_SIZE = 256;
    // Match the ~80% desktop icon grid (macOS Dock squircle / FreeDesktop taskbar margin).
    private static final int PAD = 24;
    private static final int INNER = ICON_SIZE - PAD * 2;
    private static final float CORNER_RADIUS = 46.0f;

    private HostAppIcon() {}

    static void publish(Context appContext,
                        HostPackageManager pm,
                        ApplicationInfo appInfo,
                        String packageName,
                        String activityClassName,
                        String launcherComponentName,
                        boolean explicitEntry) {
        if (appContext == null || pm == null || appInfo == null) return;
        try {
            Drawable drawable = resolveLauncherDrawable(
                    appContext, pm, appInfo, packageName,
                    activityClassName, launcherComponentName, explicitEntry);
            if (drawable == null) return;
            byte[] rgba = renderToRgba(drawable);
            if (rgba != null) {
                NativeBridge.nativeSetAppIcon(ICON_SIZE, ICON_SIZE, rgba);
            }
        } catch (Throwable ignored) {
            // Broken or exotic icon resources (or older CLIs without the optional JNI hook)
            // must never affect app execution.
        }
    }

    private static Drawable resolveLauncherDrawable(Context appContext,
                                                    HostPackageManager pm,
                                                    ApplicationInfo appInfo,
                                                    String packageName,
                                                    String activityClassName,
                                                    String launcherComponentName,
                                                    boolean explicitEntry) {
        Resources res = null;
        try {
            res = pm.getResourcesForApplication(appInfo);
        } catch (Throwable ignored) {
        }
        if (res == null) {
            res = appContext.getResources();
        }
        Resources.Theme theme = appContext.getTheme();

        int triedRes1 = 0;
        int triedRes2 = 0;

        // 1. Unless --entry explicitly targeted a specific Activity, prefer the package's
        //    MAIN/LAUNCHER component (which preserves <activity-alias android:icon> entries).
        if (!explicitEntry && packageName != null && !packageName.isEmpty()) {
            try {
                Intent launcher = new Intent(Intent.ACTION_MAIN);
                launcher.addCategory(Intent.CATEGORY_LAUNCHER);
                launcher.setPackage(packageName);
                ResolveInfo ri = pm.resolveActivity(launcher, 0);
                if (ri != null && ri.activityInfo != null && ri.activityInfo.icon != 0) {
                    String pkg = nonEmpty(ri.activityInfo.packageName, packageName);
                    Drawable d = loadDrawable(res, theme, pm, appInfo, pkg, ri.activityInfo.icon);
                    if (d != null) return d;
                    triedRes1 = ri.activityInfo.icon;
                }
            } catch (Throwable ignored) {
            }
            if (launcherComponentName != null && !launcherComponentName.isEmpty()) {
                Drawable d = loadComponentIcon(
                        res, theme, pm, appInfo, packageName, launcherComponentName, triedRes1, 0);
                if (d != null) return d;
            }
        }

        // 2. Try the resolved launch Activity's own icon if distinct from what already failed.
        if (activityClassName != null && !activityClassName.isEmpty()
                && packageName != null && !packageName.isEmpty()) {
            try {
                ActivityInfo ai = pm.getActivityInfo(
                        new ComponentName(packageName, activityClassName), 0);
                if (ai != null && ai.icon != 0 && ai.icon != triedRes1) {
                    String pkg = nonEmpty(ai.packageName, packageName);
                    Drawable d = loadDrawable(res, theme, pm, appInfo, pkg, ai.icon);
                    if (d != null) return d;
                    triedRes2 = ai.icon;
                }
            } catch (Throwable ignored) {
            }
        }

        // 3. Always fall back to <application android:icon> when component icons are absent or fail.
        if (appInfo.icon != 0 && appInfo.icon != triedRes1 && appInfo.icon != triedRes2) {
            String pkg = nonEmpty(appInfo.packageName, packageName);
            return loadDrawable(res, theme, pm, appInfo, pkg, appInfo.icon);
        }
        return null;
    }

    private static Drawable loadComponentIcon(Resources res,
                                              Resources.Theme theme,
                                              HostPackageManager pm,
                                              ApplicationInfo appInfo,
                                              String packageName,
                                              String componentClass,
                                              int skipRes1,
                                              int skipRes2) {
        try {
            ActivityInfo ai = pm.getActivityInfo(
                    new ComponentName(packageName, componentClass), 0);
            if (ai == null || ai.icon == 0 || ai.icon == skipRes1 || ai.icon == skipRes2) {
                return null;
            }
            String pkg = nonEmpty(ai.packageName, packageName);
            return loadDrawable(res, theme, pm, appInfo, pkg, ai.icon);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Drawable loadDrawable(Resources res,
                                         Resources.Theme theme,
                                         HostPackageManager pm,
                                         ApplicationInfo appInfo,
                                         String iconPkg,
                                         int iconRes) {
        if (iconRes == 0) return null;
        if (res != null) {
            try {
                Drawable d = res.getDrawableForDensity(
                        iconRes, DisplayMetrics.DENSITY_XXXHIGH, theme);
                if (d != null) return d;
            } catch (Throwable ignored) {
            }
            try {
                Drawable d = res.getDrawable(iconRes, theme);
                if (d != null) return d;
            } catch (Throwable ignored) {
            }
        }
        try {
            return pm.getDrawable(iconPkg, iconRes, appInfo);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static String nonEmpty(String preferred, String fallback) {
        return (preferred != null && !preferred.isEmpty()) ? preferred : fallback;
    }

    private static byte[] renderToRgba(Drawable drawable) {
        Bitmap src = null;
        Bitmap out = null;
        try {
            src = Bitmap.createBitmap(INNER, INNER, Bitmap.Config.ARGB_8888);
            Canvas srcCanvas = new Canvas(src);
            boolean needsRoundedMask;
            if (drawable instanceof AdaptiveIconDrawable) {
                AdaptiveIconDrawable adaptive = (AdaptiveIconDrawable) drawable;
                Drawable bg = adaptive.getBackground();
                Drawable fg = adaptive.getForeground();
                if (bg != null || fg != null) {
                    int extra = Math.round(INNER * AdaptiveIconDrawable.getExtraInsetFraction());
                    drawAdaptiveLayer(bg, srcCanvas, -extra, -extra, INNER + extra, INNER + extra);
                    drawAdaptiveLayer(fg, srcCanvas, -extra, -extra, INNER + extra, INNER + extra);
                    needsRoundedMask = true;
                } else {
                    drawFitted(drawable, srcCanvas, INNER);
                    needsRoundedMask = hasOpaqueCorners(src);
                }
            } else {
                drawFitted(drawable, srcCanvas, INNER);
                needsRoundedMask = hasOpaqueCorners(src);
            }

            out = Bitmap.createBitmap(ICON_SIZE, ICON_SIZE, Bitmap.Config.ARGB_8888);
            Canvas outCanvas = new Canvas(out);
            Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
            if (needsRoundedMask) {
                BitmapShader shader = new BitmapShader(
                        src, Shader.TileMode.CLAMP, Shader.TileMode.CLAMP);
                Matrix matrix = new Matrix();
                matrix.setTranslate(PAD, PAD);
                shader.setLocalMatrix(matrix);
                paint.setShader(shader);
                outCanvas.drawRoundRect(
                        new RectF(PAD, PAD, PAD + INNER, PAD + INNER),
                        CORNER_RADIUS, CORNER_RADIUS, paint);
            } else {
                outCanvas.drawBitmap(src, PAD, PAD, paint);
            }

            int[] argb = new int[ICON_SIZE * ICON_SIZE];
            out.getPixels(argb, 0, ICON_SIZE, 0, 0, ICON_SIZE, ICON_SIZE);
            byte[] rgba = new byte[argb.length * 4];
            boolean hasVisiblePixel = false;
            for (int i = 0; i < argb.length; i++) {
                int c = argb[i];
                int a = (c >>> 24) & 0xff;
                if (a != 0) hasVisiblePixel = true;
                int off = i * 4;
                rgba[off] = (byte) ((c >>> 16) & 0xff);
                rgba[off + 1] = (byte) ((c >>> 8) & 0xff);
                rgba[off + 2] = (byte) (c & 0xff);
                rgba[off + 3] = (byte) a;
            }
            return hasVisiblePixel ? rgba : null;
        } finally {
            if (src != null) src.recycle();
            if (out != null) out.recycle();
        }
    }

    private static void drawAdaptiveLayer(Drawable layer, Canvas canvas,
                                          int left, int top, int right, int bottom) {
        if (layer == null) return;
        Rect saved = layer.copyBounds();
        try {
            layer.setBounds(left, top, right, bottom);
            layer.draw(canvas);
        } finally {
            layer.setBounds(saved);
        }
    }

    private static void drawFitted(Drawable drawable, Canvas canvas, int box) {
        int iw = drawable.getIntrinsicWidth();
        int ih = drawable.getIntrinsicHeight();
        int left = 0;
        int top = 0;
        int right = box;
        int bottom = box;
        if (iw > 0 && ih > 0 && iw != ih) {
            float scale = Math.min((float) box / iw, (float) box / ih);
            int dw = Math.max(1, Math.round(iw * scale));
            int dh = Math.max(1, Math.round(ih * scale));
            left = (box - dw) / 2;
            top = (box - dh) / 2;
            right = left + dw;
            bottom = top + dh;
        }
        Rect saved = drawable.copyBounds();
        try {
            drawable.setBounds(left, top, right, bottom);
            drawable.draw(canvas);
        } finally {
            drawable.setBounds(saved);
        }
    }

    private static boolean hasOpaqueCorners(Bitmap bmp) {
        int w = bmp.getWidth();
        int h = bmp.getHeight();
        if (w < 4 || h < 4) return false;
        return alphaAt(bmp, 0, 0) >= 240
                && alphaAt(bmp, w - 1, 0) >= 240
                && alphaAt(bmp, 0, h - 1) >= 240
                && alphaAt(bmp, w - 1, h - 1) >= 240;
    }

    private static int alphaAt(Bitmap bmp, int x, int y) {
        return (bmp.getPixel(x, y) >>> 24) & 0xff;
    }
}
