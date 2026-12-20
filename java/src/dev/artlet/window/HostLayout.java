package dev.artlet.window;

import android.view.View;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;

/** Handles requestLayout() during a host traversal using the attached Android ViewRootImpl. */
final class HostLayout {
    private HostLayout() {}

    private static final Method GET_ROOT;
    private static final Method VALID_REQUESTERS;
    private static final Field IN_LAYOUT;
    private static final Field SECOND_PASS;
    private static final Field REQUESTERS;

    static {
        try {
            Class<?> root = Class.forName("android.view.ViewRootImpl");
            GET_ROOT = View.class.getDeclaredMethod("getViewRootImpl");
            VALID_REQUESTERS = root.getDeclaredMethod("getValidLayoutRequesters", ArrayList.class, boolean.class);
            VALID_REQUESTERS.setAccessible(true);
            IN_LAYOUT = root.getDeclaredField("mInLayout");
            SECOND_PASS = root.getDeclaredField("mHandlingLayoutInLayoutRequest");
            REQUESTERS = root.getDeclaredField("mLayoutRequesters");
            IN_LAYOUT.setAccessible(true);
            SECOND_PASS.setAccessible(true);
            REQUESTERS.setAccessible(true);
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    // A child can change size after its parent has already laid it out. Android's
    // View.requestLayout() stops at the first ancestor still marked for layout.
    // Let ViewRootImpl collect these requests and clear the stale ancestor flags.
    // Return true only when the caller needs to measure and lay out once more.
    @SuppressWarnings("unchecked")
    static boolean layout(View view, int width, int height, boolean secondPass) {
        try {
            Object root = GET_ROOT.invoke(view);
            if (root == null) {
                view.layout(0, 0, width, height);
                return false;
            }
            ArrayList<View> requests = (ArrayList<View>) REQUESTERS.get(root);
            if (requests == null) {
                // HostViewRoot allocates the shell without running its constructor.
                requests = new ArrayList<>();
                REQUESTERS.set(root, requests);
            }
            IN_LAYOUT.setBoolean(root, true);
            SECOND_PASS.setBoolean(root, secondPass);
            try {
                view.layout(0, 0, width, height);
            } finally {
                IN_LAYOUT.setBoolean(root, false);
                SECOND_PASS.setBoolean(root, false);
            }
            if (requests.isEmpty()) return false;
            ArrayList<View> pending = (ArrayList<View>) VALID_REQUESTERS.invoke(root, requests, secondPass);
            if (pending == null || pending.isEmpty()) return false;
            if (secondPass) {
                // Match Android's two-pass limit even for a continuously resizing child.
                view.postOnAnimation(() -> {
                    for (View child : pending) {
                        if (child.isAttachedToWindow()) child.requestLayout();
                    }
                });
                return false;
            }
            for (View child : pending) child.requestLayout();
            return true;
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Cannot dispatch Android layout requests", e);
        }
    }
}
