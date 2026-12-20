package android.view;

import android.graphics.Canvas;
import android.graphics.Rect;
import android.os.Parcel;
import android.os.Parcelable;

/**
 * Compile-only stub exposing AOSP's public no-arg Surface() constructor so HostSurface can
 * cleanly subclass android.view.Surface when compiling against public SDK android.jar.
 * Never packaged into artlet-framework.jar; resolved from AOSP framework.jar at runtime.
 */
public class Surface implements Parcelable {
    public static final int ROTATION_0 = 0;
    public static final int ROTATION_90 = 1;
    public static final int ROTATION_180 = 2;
    public static final int ROTATION_270 = 3;

    public static class OutOfResourcesException extends RuntimeException {
        public OutOfResourcesException() {}
        public OutOfResourcesException(String name) { super(name); }
    }

    public Surface() {}

    public boolean isValid() { return false; }

    public Canvas lockCanvas(Rect inOutDirty)
            throws OutOfResourcesException, IllegalArgumentException {
        return null;
    }

    public void unlockCanvasAndPost(Canvas canvas) {}

    public void release() {}

    @Override
    public int describeContents() { return 0; }

    @Override
    public void writeToParcel(Parcel dest, int flags) {}
}
