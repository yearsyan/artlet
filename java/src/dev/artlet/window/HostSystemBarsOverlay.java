package dev.artlet.window;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.View;

import dev.artlet.services.VirtualDeviceConfig;

import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * Optional lightweight virtual Android status bar & gesture navigation pill views rendered
 * above the Activity DecorView (on both CPU and GPU renderers) without polluting the app's
 * View hierarchy, WindowManager overlays, or UI inspection tree.
 */
final class HostSystemBarsOverlay {
    private HostSystemBarsOverlay() {}

    static final class StatusBarView extends View {
        private final Paint mBgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint mFgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint mStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint mTextPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint mCutoutPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF mRect = new RectF();
        private final Path mPath = new Path();

        private boolean mLightIcons = true;
        private int mBackgroundColor = Color.TRANSPARENT;
        private int mCutoutTopPx = 0;

        StatusBarView(Context context) {
            super(context);
            mBgPaint.setStyle(Paint.Style.FILL);
            mFgPaint.setStyle(Paint.Style.FILL);
            mStrokePaint.setStyle(Paint.Style.STROKE);
            mStrokePaint.setStrokeCap(Paint.Cap.ROUND);
            mTextPaint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
            mCutoutPaint.setStyle(Paint.Style.FILL);
            mCutoutPaint.setColor(0xFF111214);
        }

        void updateStyle(boolean lightIcons, int backgroundColor, int cutoutTopPx) {
            if (mLightIcons != lightIcons || mBackgroundColor != backgroundColor || mCutoutTopPx != cutoutTopPx) {
                mLightIcons = lightIcons;
                mBackgroundColor = backgroundColor;
                mCutoutTopPx = cutoutTopPx;
                invalidate();
            }
        }

        @Override
        protected void onDraw(Canvas canvas) {
            int w = getWidth();
            int h = getHeight();
            if (w <= 0 || h <= 0) return;

            float density = getResources().getDisplayMetrics().density;
            if (density <= 0f) density = 2f;

            if (Color.alpha(mBackgroundColor) > 0) {
                mBgPaint.setColor(mBackgroundColor);
                canvas.drawRect(0f, 0f, w, h, mBgPaint);
            }

            int fg = mLightIcons ? 0xE6111318 : 0xF2FFFFFF;
            int fgMuted = mLightIcons ? 0x66111318 : 0x66FFFFFF;
            mFgPaint.setColor(fg);
            mStrokePaint.setColor(fg);
            mTextPaint.setColor(fg);

            VirtualDeviceConfig.Snapshot snap = VirtualDeviceConfig.get();
            float cy = h * 0.5f;
            float sidePad = Math.max(8f * density, h * 0.35f);

            // 1. Clock on the left.
            String clockText = (snap.display.clock != null && !snap.display.clock.isEmpty())
                    ? snap.display.clock
                    : new SimpleDateFormat("HH:mm", Locale.US).format(new Date());
            float textSize = Math.min(h * 0.52f, 13f * density);
            mTextPaint.setTextSize(textSize);
            Paint.FontMetrics fm = mTextPaint.getFontMetrics();
            float baseline = cy - (fm.ascent + fm.descent) * 0.5f;
            canvas.drawText(clockText, sidePad, baseline, mTextPaint);

            // 2. Optional centered punch-hole camera cutout.
            if (mCutoutTopPx > 0) {
                float r = Math.min(Math.min(mCutoutTopPx, h) * 0.30f, 9f * density);
                if (r >= 2f) {
                    canvas.drawCircle(w * 0.5f, cy, r, mCutoutPaint);
                }
            }

            // 3. Status icons on the right (drawn right-to-left: battery, Wi-Fi, Bluetooth, GPS).
            float iconH = Math.min(h * 0.48f, 12f * density);
            float gap = Math.max(5f * density, iconH * 0.45f);
            float rightX = w - sidePad;

            // Battery outline + terminal nub + fill level.
            float batW = iconH * 1.75f;
            float batH = iconH * 0.88f;
            float nubW = Math.max(1.5f * density, iconH * 0.14f);
            float nubH = batH * 0.44f;
            float batRight = rightX - nubW - 1f;
            float batLeft = batRight - batW;
            float batTop = cy - batH * 0.5f;
            float stroke = Math.max(1.1f * density, iconH * 0.11f);

            mFgPaint.setColor(fg);
            mRect.set(batRight + 1f, cy - nubH * 0.5f, rightX, cy + nubH * 0.5f);
            canvas.drawRoundRect(mRect, nubW * 0.5f, nubW * 0.5f, mFgPaint);

            mStrokePaint.setStrokeWidth(stroke);
            mRect.set(batLeft, batTop, batRight, batTop + batH);
            canvas.drawRoundRect(mRect, 2f * density, 2f * density, mStrokePaint);

            float fillInset = stroke + 1f;
            float fillMaxW = Math.max(0f, (batRight - batLeft) - 2f * fillInset);
            float fillW = fillMaxW * (snap.display.batteryPercent / 100.0f);
            if (fillW > 0.5f) {
                mFgPaint.setColor(snap.display.batteryPercent <= 15 ? 0xFFE53935 : fg);
                mRect.set(batLeft + fillInset, batTop + fillInset,
                        batLeft + fillInset + fillW, batTop + batH - fillInset);
                canvas.drawRoundRect(mRect, 1f * density, 1f * density, mFgPaint);
            }
            rightX = batLeft - gap;

            // Wi-Fi fan icon when enabled.
            if (snap.wifi.supported && snap.wifi.enabled) {
                float wifiW = iconH * 1.15f;
                float cx = rightX - wifiW * 0.5f;
                float botY = cy + iconH * 0.36f;
                int wifiColor = snap.wifi.connected ? fg : fgMuted;
                mFgPaint.setColor(wifiColor);
                mStrokePaint.setColor(wifiColor);
                mStrokePaint.setStrokeWidth(Math.max(1.2f * density, iconH * 0.12f));
                canvas.drawCircle(cx, botY, Math.max(1.2f * density, iconH * 0.11f), mFgPaint);
                float r1 = iconH * 0.42f;
                float r2 = iconH * 0.78f;
                mRect.set(cx - r1, botY - r1, cx + r1, botY + r1);
                canvas.drawArc(mRect, -135f, 90f, false, mStrokePaint);
                mRect.set(cx - r2, botY - r2, cx + r2, botY + r2);
                canvas.drawArc(mRect, -135f, 90f, false, mStrokePaint);
                rightX -= (wifiW + gap);
            }

            // Bluetooth rune when enabled.
            if (snap.bluetooth.supported && snap.bluetooth.enabled) {
                float btW = iconH * 0.65f;
                float cx = rightX - btW * 0.5f;
                float halfH = iconH * 0.45f;
                float dx = btW * 0.45f;
                mStrokePaint.setColor(fg);
                mStrokePaint.setStrokeWidth(Math.max(1.1f * density, iconH * 0.10f));
                mPath.reset();
                mPath.moveTo(cx - dx, cy - halfH * 0.45f);
                mPath.lineTo(cx + dx, cy + halfH * 0.45f);
                mPath.lineTo(cx, cy + halfH);
                mPath.lineTo(cx, cy - halfH);
                mPath.lineTo(cx + dx, cy - halfH * 0.45f);
                mPath.lineTo(cx - dx, cy + halfH * 0.45f);
                canvas.drawPath(mPath, mStrokePaint);
                rightX -= (btW + gap);
            }

            // Location pin indicator when a GPS fix is active.
            if (snap.location.supported && snap.location.enabled && snap.location.hasFix) {
                float pinR = iconH * 0.28f;
                float cx = rightX - pinR;
                mFgPaint.setColor(fg);
                canvas.drawCircle(cx, cy - pinR * 0.35f, pinR, mFgPaint);
                mPath.reset();
                mPath.moveTo(cx - pinR * 0.72f, cy - pinR * 0.05f);
                mPath.lineTo(cx + pinR * 0.72f, cy - pinR * 0.05f);
                mPath.lineTo(cx, cy + iconH * 0.46f);
                mPath.close();
                canvas.drawPath(mPath, mFgPaint);
            }
        }
    }

    static final class NavBarView extends View {
        private final Paint mPillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF mRect = new RectF();
        private boolean mLightIcons = true;

        NavBarView(Context context) {
            super(context);
            mPillPaint.setStyle(Paint.Style.FILL);
        }

        void updateStyle(boolean lightIcons) {
            if (mLightIcons != lightIcons) {
                mLightIcons = lightIcons;
                invalidate();
            }
        }

        @Override
        protected void onDraw(Canvas canvas) {
            int w = getWidth();
            int h = getHeight();
            if (w <= 0 || h <= 0) return;
            float density = getResources().getDisplayMetrics().density;
            if (density <= 0f) density = 2f;

            float pillW = Math.min(108f * density, w * 0.32f);
            float pillH = Math.min(4f * density, h * 0.30f);
            float left = (w - pillW) * 0.5f;
            float top = h * 0.55f - pillH * 0.5f;
            mPillPaint.setColor(mLightIcons ? 0x8C111318 : 0xCCFFFFFF);
            mRect.set(left, top, left + pillW, top + pillH);
            canvas.drawRoundRect(mRect, pillH * 0.5f, pillH * 0.5f, mPillPaint);
        }
    }
}
