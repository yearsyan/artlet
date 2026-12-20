package dev.artlet.inspection;

import android.content.res.Resources;
import android.graphics.Rect;
import android.view.View;
import android.view.ViewGroup;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityNodeProvider;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.CompoundButton;
import android.widget.EditText;
import android.widget.ImageView;
import android.widget.TextView;

import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * ClassLoader-isolated UI Inspector extracting BOTH:
 *   1. Native Android View hierarchies (across base Activity + Dialog/Popup overlay windows), and
 *   2. Jetpack Compose SemanticsOwner trees (merged or unmerged) via pure reflection against the
 *      APK's PathClassLoader without any compile-time Compose dependency in artlet-framework.
 */
public final class ViewTreeInspector {
    public static final class WindowLayer {
        public final View rootView;
        public final int offsetX;
        public final int offsetY;
        public final int windowIndex;

        public WindowLayer(View rootView, int offsetX, int offsetY, int windowIndex) {
            this.rootView = rootView;
            this.offsetX = offsetX;
            this.offsetY = offsetY;
            this.windowIndex = windowIndex;
        }
    }

    private ViewTreeInspector() {}

    public static String dumpTreeJson(View rootView) {
        List<WindowLayer> layers = new ArrayList<>(1);
        if (rootView != null) {
            layers.add(new WindowLayer(rootView, 0, 0, 0));
        }
        return dumpTreeJson(layers, false);
    }

    public static String dumpTreeJson(List<WindowLayer> layers, boolean unmergedCompose) {
        StringBuilder sb = new StringBuilder(4096);
        sb.append('[');
        int[] emittedCount = new int[]{0};
        if (layers != null) {
            for (WindowLayer layer : layers) {
                if (layer != null && layer.rootView != null) {
                    walkView(layer.rootView, layer.offsetX, layer.offsetY,
                            layer.offsetX, layer.offsetY, layer.windowIndex,
                            unmergedCompose, emittedCount, sb);
                }
            }
        }
        sb.append(']');
        return sb.toString();
    }

    private static void walkView(View view,
                                 int offsetX,
                                 int offsetY,
                                 int windowOffsetX,
                                 int windowOffsetY,
                                 int windowIndex,
                                 boolean unmergedCompose,
                                 int[] emittedCount,
                                 StringBuilder sb) {
        if (view.getVisibility() != View.VISIBLE) {
            return;
        }

        int left = offsetX + view.getLeft() + Math.round(view.getTranslationX());
        int top = offsetY + view.getTop() + Math.round(view.getTranslationY());
        int right = left + view.getWidth();
        int bottom = top + view.getHeight();

        String testTag = resolveTestTag(view);
        String role = resolveRole(view);
        String text = resolveText(view);
        boolean clickable = view.isClickable() || view.hasOnClickListeners();
        List<String> actions = clickable ? List.of("click") : List.of();

        String nodeId = (windowIndex == 0 ? "view:" : ("win" + windowIndex + ":view:")) + emittedCount[0];
        emitNode(sb, emittedCount, nodeId, testTag, role, text, left, top, right, bottom,
                view.isEnabled(), actions);

        // ClassLoader-isolated Compose SemanticsOwner bridge: SemanticsNode.getBoundsInRoot()
        // is relative to AndroidComposeView's own (0, 0), so shifting by (left, top) yields
        // exact global screen coordinates for both base Activity and Dialog/Popup windows.
        // For R8-obfuscated release Compose APKs where SemanticsOwner methods are renamed,
        // fall back transparently to Android's public AccessibilityNodeProvider contract.
        boolean walkedCompose = false;
        Object semanticsOwner = tryGetComposeSemanticsOwner(view);
        if (semanticsOwner != null) {
            walkedCompose = walkComposeSemanticsOwner(semanticsOwner, left, top, windowIndex,
                    unmergedCompose, emittedCount, sb);
        }
        if (!walkedCompose) {
            walkAccessibilityNodeProvider(view, left, top, windowIndex, emittedCount, sb);
        }

        if (view instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) view;
            int childOffsetX = left - view.getScrollX();
            int childOffsetY = top - view.getScrollY();
            for (int i = 0; i < vg.getChildCount(); i++) {
                View child = vg.getChildAt(i);
                if (child != null) {
                    walkView(child, childOffsetX, childOffsetY, windowOffsetX, windowOffsetY,
                            windowIndex, unmergedCompose, emittedCount, sb);
                }
            }
        }
    }

    private static Object tryGetComposeSemanticsOwner(View view) {
        String clsName = view.getClass().getName();
        if (!clsName.contains("ComposeView")) {
            return null;
        }
        try {
            Method m = view.getClass().getMethod("getSemanticsOwner");
            return m.invoke(view);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static boolean walkComposeSemanticsOwner(Object semanticsOwner,
                                                     int hostOffsetX,
                                                     int hostOffsetY,
                                                     int windowIndex,
                                                     boolean unmerged,
                                                     int[] emittedCount,
                                                     StringBuilder sb) {
        try {
            Class<?> ownerCls = semanticsOwner.getClass();
            Method rootMethod = null;
            if (unmerged) {
                try {
                    rootMethod = ownerCls.getMethod("getUnmergedRootSemanticsNode");
                } catch (NoSuchMethodException ignored) {
                    // Fall back to getRootSemanticsNode below.
                }
            }
            if (rootMethod == null) {
                rootMethod = ownerCls.getMethod("getRootSemanticsNode");
            }
            Object rootNode = rootMethod.invoke(semanticsOwner);
            if (rootNode != null) {
                walkComposeNode(rootNode, hostOffsetX, hostOffsetY, windowIndex, unmerged, emittedCount, sb);
                return true;
            }
        } catch (NoSuchMethodException ignored) {
            // Expected on R8-minified release Compose APKs; caller falls back to AccessibilityNodeProvider.
            return false;
        } catch (Throwable t) {
            System.err.println("[Artlet][ComposeInspector] Warning walking SemanticsOwner: " + t);
            return false;
        }
        return false;
    }

    private static Method sGetChildIdMethod;
    private static Method sGetVirtualDescendantIdMethod;
    private static boolean sA11yReflectionInit;

    private static void ensureA11yReflection() {
        if (sA11yReflectionInit) return;
        sA11yReflectionInit = true;
        try {
            sGetChildIdMethod = AccessibilityNodeInfo.class.getMethod("getChildId", int.class);
            sGetVirtualDescendantIdMethod =
                    AccessibilityNodeInfo.class.getMethod("getVirtualDescendantId", long.class);
        } catch (Throwable t) {
            System.err.println("[Artlet][A11yInspector] Warning resolving AccessibilityNodeInfo helpers: " + t);
        }
    }

    private static void walkAccessibilityNodeProvider(View view,
                                                      int hostOffsetX,
                                                      int hostOffsetY,
                                                      int windowIndex,
                                                      int[] emittedCount,
                                                      StringBuilder sb) {
        AccessibilityNodeProvider provider;
        try {
            provider = view.getAccessibilityNodeProvider();
        } catch (Throwable ignored) {
            return;
        }
        if (provider == null) {
            return;
        }
        ensureA11yReflection();
        if (sGetChildIdMethod == null || sGetVirtualDescendantIdMethod == null) {
            return;
        }
        try {
            AccessibilityNodeInfo root = provider.createAccessibilityNodeInfo(
                    AccessibilityNodeProvider.HOST_VIEW_ID);
            if (root == null) {
                return;
            }
            int[] viewLoc = new int[2];
            view.getLocationOnScreen(viewLoc);
            int shiftX = hostOffsetX - viewLoc[0];
            int shiftY = hostOffsetY - viewLoc[1];
            Set<Integer> visited = new HashSet<>();
            visited.add(AccessibilityNodeProvider.HOST_VIEW_ID);
            walkA11yVirtualChildren(provider, root, hostOffsetX, hostOffsetY, shiftX, shiftY,
                    windowIndex, 0, visited, emittedCount, sb);
        } catch (Throwable t) {
            System.err.println("[Artlet][A11yInspector] Warning walking AccessibilityNodeProvider: " + t);
        }
    }

    private static void walkA11yVirtualChildren(AccessibilityNodeProvider provider,
                                                AccessibilityNodeInfo parent,
                                                int hostOffsetX,
                                                int hostOffsetY,
                                                int shiftX,
                                                int shiftY,
                                                int windowIndex,
                                                int depth,
                                                Set<Integer> visited,
                                                int[] emittedCount,
                                                StringBuilder sb) {
        if (depth > 64) return;
        int childCount = parent.getChildCount();
        for (int i = 0; i < childCount; i++) {
            int virtualId;
            try {
                long childId = (Long) sGetChildIdMethod.invoke(parent, i);
                virtualId = (Integer) sGetVirtualDescendantIdMethod.invoke(null, childId);
            } catch (Throwable ignored) {
                continue;
            }
            if (!visited.add(virtualId)) {
                continue;
            }
            AccessibilityNodeInfo child;
            try {
                child = provider.createAccessibilityNodeInfo(virtualId);
            } catch (Throwable ignored) {
                continue;
            }
            if (child == null) {
                continue;
            }

            Rect rect = new Rect();
            child.getBoundsInScreen(rect);
            if (rect.isEmpty()) {
                child.getBoundsInParent(rect);
                rect.offset(hostOffsetX, hostOffsetY);
            } else if (shiftX != 0 || shiftY != 0) {
                rect.offset(shiftX, shiftY);
            }

            String testTag = child.getViewIdResourceName() != null ? child.getViewIdResourceName() : "";
            CharSequence txt = child.getText();
            CharSequence desc = child.getContentDescription();
            String text = (txt != null && txt.length() > 0)
                    ? txt.toString()
                    : (desc != null ? desc.toString() : "");

            List<String> actions = new ArrayList<>();
            boolean clickable = child.isClickable();
            boolean scrollable = child.isScrollable();
            boolean editable = child.isEditable();
            for (AccessibilityNodeInfo.AccessibilityAction act : child.getActionList()) {
                int aid = act.getId();
                if (aid == AccessibilityNodeInfo.ACTION_CLICK) clickable = true;
                else if (aid == AccessibilityNodeInfo.ACTION_SET_TEXT) editable = true;
                else if (aid == AccessibilityNodeInfo.ACTION_SCROLL_FORWARD
                        || aid == AccessibilityNodeInfo.ACTION_SCROLL_BACKWARD) scrollable = true;
            }
            if (clickable) actions.add("click");
            if (editable) actions.add("set_text");
            if (scrollable) actions.add("scroll");

            String role = resolveA11yRole(child, clickable, editable, text);
            boolean meaningful = !testTag.isEmpty() || !text.isEmpty() || !actions.isEmpty()
                    || child.isHeading() || child.isCheckable();
            if (meaningful && rect.right > rect.left && rect.bottom > rect.top
                    && child.isVisibleToUser()) {
                String nodeId = "a11y:" + windowIndex + ":" + virtualId;
                emitNode(sb, emittedCount, nodeId, testTag, role, text,
                        rect.left, rect.top, rect.right, rect.bottom,
                        child.isEnabled(), actions);
            }

            walkA11yVirtualChildren(provider, child, hostOffsetX, hostOffsetY, shiftX, shiftY,
                    windowIndex, depth + 1, visited, emittedCount, sb);
        }
    }

    private static String resolveA11yRole(AccessibilityNodeInfo info,
                                          boolean clickable,
                                          boolean editable,
                                          String text) {
        CharSequence cls = info.getClassName();
        String cn = cls != null ? cls.toString() : "";
        if (info.isHeading()) return "heading";
        if (editable || cn.contains("EditText")) return "edit_text";
        if (cn.contains("CheckBox")) return "checkbox";
        if (cn.contains("Switch") || cn.contains("ToggleButton")) return "switch";
        if (cn.contains("RadioButton")) return "radio_button";
        if (cn.contains("Tab")) return "tab";
        if (cn.contains("Button") || clickable) return "button";
        if (cn.contains("ImageView")) return "image";
        if (!text.isEmpty() || cn.contains("TextView")) return "text";
        return "compose_node";
    }

    @SuppressWarnings("unchecked")
    private static void walkComposeNode(Object node,
                                        int hostOffsetX,
                                        int hostOffsetY,
                                        int windowIndex,
                                        boolean unmerged,
                                        int[] emittedCount,
                                        StringBuilder sb) throws Exception {
        Class<?> nodeCls = node.getClass();
        int id = (Integer) nodeCls.getMethod("getId").invoke(node);
        Object rect = nodeCls.getMethod("getBoundsInRoot").invoke(node);

        int left = hostOffsetX;
        int top = hostOffsetY;
        int right = hostOffsetX;
        int bottom = hostOffsetY;
        if (rect != null) {
            Class<?> rCls = rect.getClass();
            left = hostOffsetX + Math.round((Float) rCls.getMethod("getLeft").invoke(rect));
            top = hostOffsetY + Math.round((Float) rCls.getMethod("getTop").invoke(rect));
            right = hostOffsetX + Math.round((Float) rCls.getMethod("getRight").invoke(rect));
            bottom = hostOffsetY + Math.round((Float) rCls.getMethod("getBottom").invoke(rect));
        }

        String testTag = "";
        StringBuilder textBuilder = new StringBuilder();
        String contentDesc = "";
        String explicitRole = "";
        boolean isHeading = false;
        boolean enabled = true;
        List<String> actions = new ArrayList<>();

        Object config = nodeCls.getMethod("getConfig").invoke(node);
        if (config instanceof Iterable<?>) {
            for (Object entryObj : (Iterable<?>) config) {
                if (!(entryObj instanceof Map.Entry<?, ?>)) continue;
                Map.Entry<?, ?> entry = (Map.Entry<?, ?>) entryObj;
                Object keyObj = entry.getKey();
                Object valObj = entry.getValue();
                if (keyObj == null) continue;
                String keyName;
                try {
                    keyName = String.valueOf(keyObj.getClass().getMethod("getName").invoke(keyObj));
                } catch (Throwable ignored) {
                    keyName = keyObj.toString();
                }

                switch (keyName) {
                    case "TestTag":
                        if (valObj != null) testTag = valObj.toString();
                        break;
                    case "Text":
                        if (valObj instanceof List<?>) {
                            for (Object item : (List<?>) valObj) {
                                if (item != null) {
                                    if (textBuilder.length() > 0) textBuilder.append('\n');
                                    textBuilder.append(item.toString());
                                }
                            }
                        } else if (valObj != null) {
                            textBuilder.append(valObj.toString());
                        }
                        break;
                    case "EditableText":
                        if (valObj != null && textBuilder.length() == 0) {
                            textBuilder.append(valObj.toString());
                        }
                        break;
                    case "ContentDescription":
                        if (valObj instanceof List<?>) {
                            StringBuilder cd = new StringBuilder();
                            for (Object item : (List<?>) valObj) {
                                if (item != null) {
                                    if (cd.length() > 0) cd.append(", ");
                                    cd.append(item.toString());
                                }
                            }
                            contentDesc = cd.toString();
                        } else if (valObj != null) {
                            contentDesc = valObj.toString();
                        }
                        break;
                    case "Role":
                        if (valObj != null) {
                            explicitRole = normalizeComposeRole(valObj.toString());
                        }
                        break;
                    case "Heading":
                        isHeading = true;
                        break;
                    case "Disabled":
                        enabled = false;
                        break;
                    case "OnClick":
                        if (!actions.contains("click")) actions.add("click");
                        break;
                    case "SetText":
                        if (!actions.contains("set_text")) actions.add("set_text");
                        break;
                    case "ScrollBy":
                    case "ScrollToIndex":
                        if (!actions.contains("scroll")) actions.add("scroll");
                        break;
                    case "Dismiss":
                        if (!actions.contains("dismiss")) actions.add("dismiss");
                        break;
                    default:
                        break;
                }
            }
        }

        String text = textBuilder.length() > 0 ? textBuilder.toString() : contentDesc;
        String role;
        if (!explicitRole.isEmpty()) {
            role = explicitRole;
        } else if (isHeading) {
            role = "heading";
        } else if (actions.contains("set_text")) {
            role = "edit_text";
        } else if (actions.contains("click")) {
            role = "button";
        } else if (!text.isEmpty()) {
            role = "text";
        } else {
            role = "compose_node";
        }

        boolean meaningful = !testTag.isEmpty() || !text.isEmpty() || !actions.isEmpty()
                || !explicitRole.isEmpty() || isHeading;
        if (meaningful && right > left && bottom > top) {
            String nodeId = "compose:" + windowIndex + ":" + id;
            emitNode(sb, emittedCount, nodeId, testTag, role, text, left, top, right, bottom,
                    enabled, actions);
        }

        // Recurse into children.
        Object childrenObj = null;
        if (unmerged) {
            try {
                childrenObj = nodeCls.getMethod("getChildren").invoke(node);
            } catch (Throwable ignored) {
                // Fall through.
            }
        }
        if (childrenObj == null) {
            childrenObj = nodeCls.getMethod("getChildren").invoke(node);
        }
        if (childrenObj instanceof List<?>) {
            for (Object child : (List<?>) childrenObj) {
                if (child != null) {
                    walkComposeNode(child, hostOffsetX, hostOffsetY, windowIndex,
                            unmerged, emittedCount, sb);
                }
            }
        }
    }

    private static String normalizeComposeRole(String raw) {
        String lower = raw.toLowerCase();
        if (lower.contains("button")) return "button";
        if (lower.contains("checkbox")) return "checkbox";
        if (lower.contains("switch")) return "switch";
        if (lower.contains("radio")) return "radio_button";
        if (lower.contains("tab")) return "tab";
        if (lower.contains("image")) return "image";
        if (lower.contains("dropdown")) return "dropdown";
        return lower;
    }

    private static void emitNode(StringBuilder sb,
                                 int[] emittedCount,
                                 String nodeId,
                                 String testTag,
                                 String role,
                                 String text,
                                 int left,
                                 int top,
                                 int right,
                                 int bottom,
                                 boolean enabled,
                                 List<String> actions) {
        if (emittedCount[0]++ > 0) {
            sb.append(',');
        }
        sb.append('{');
        sb.append("\"nodeId\":");
        appendJsonString(sb, nodeId);
        sb.append(",\"testTag\":");
        appendJsonString(sb, testTag);
        sb.append(",\"role\":");
        appendJsonString(sb, role);
        sb.append(",\"text\":");
        appendJsonString(sb, text);
        sb.append(",\"bounds\":{\"left\":").append(left)
                .append(",\"top\":").append(top)
                .append(",\"right\":").append(right)
                .append(",\"bottom\":").append(bottom)
                .append("},\"enabled\":").append(enabled ? "true" : "false")
                .append(",\"actions\":[");
        for (int i = 0; i < actions.size(); i++) {
            if (i > 0) sb.append(',');
            appendJsonString(sb, actions.get(i));
        }
        sb.append("]}");
    }

    private static String resolveTestTag(View view) {
        Object tag = view.getTag();
        if (tag instanceof String && !((String) tag).isEmpty()) {
            return (String) tag;
        }
        CharSequence desc = view.getContentDescription();
        if (desc != null && desc.length() > 0) {
            return desc.toString();
        }
        int id = view.getId();
        // View.generateViewId() allocates the low 24 bits only. These IDs
        // never refer to packaged resources; probing them logs on every frame.
        if (id != View.NO_ID && (id & 0xff000000) != 0 && view.getResources() != null) {
            try {
                return view.getResources().getResourceEntryName(id);
            } catch (Resources.NotFoundException ignored) {
                // Fall through to empty testTag.
            }
        }
        return "";
    }

    private static String resolveRole(View view) {
        if (view instanceof CheckBox) return "checkbox";
        if (view instanceof CompoundButton) return "switch";
        if (view instanceof Button) return "button";
        if (view instanceof EditText) return "edit_text";
        if (view instanceof TextView) return "text";
        if (view instanceof ImageView) return "image";
        if (view instanceof ViewGroup) return "container";
        return "view";
    }

    private static String resolveText(View view) {
        if (view instanceof TextView) {
            CharSequence cs = ((TextView) view).getText();
            if (cs != null) {
                return cs.toString();
            }
        }
        CharSequence desc = view.getContentDescription();
        return desc != null ? desc.toString() : "";
    }

    private static void appendJsonString(StringBuilder sb, String s) {
        sb.append('"');
        if (s != null) {
            for (int i = 0; i < s.length(); i++) {
                char c = s.charAt(i);
                switch (c) {
                    case '"': sb.append("\\\""); break;
                    case '\\': sb.append("\\\\"); break;
                    case '\n': sb.append("\\n"); break;
                    case '\r': sb.append("\\r"); break;
                    case '\t': sb.append("\\t"); break;
                    default:
                        if (c < 0x20) {
                            sb.append(String.format("\\u%04x", (int) c));
                        } else {
                            sb.append(c);
                        }
                        break;
                }
            }
        }
        sb.append('"');
    }
}
