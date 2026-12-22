package dev.artlet.inspection;

import android.content.res.Resources;
import android.graphics.Rect;
import android.text.InputType;
import android.text.method.PasswordTransformationMethod;
import android.view.View;
import android.view.ViewGroup;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityNodeProvider;
import android.webkit.WebView;
import android.widget.AdapterView;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.Checkable;
import android.widget.CheckedTextView;
import android.widget.CompoundButton;
import android.widget.EditText;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.ProgressBar;
import android.widget.RadioButton;
import android.widget.ScrollView;
import android.widget.SeekBar;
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
        public final boolean touchable;
        public final boolean modal;

        public WindowLayer(View rootView, int offsetX, int offsetY, int windowIndex) {
            this(rootView, offsetX, offsetY, windowIndex, true, false);
        }

        public WindowLayer(View rootView,
                           int offsetX,
                           int offsetY,
                           int windowIndex,
                           boolean touchable,
                           boolean modal) {
            this.rootView = rootView;
            this.offsetX = offsetX;
            this.offsetY = offsetY;
            this.windowIndex = windowIndex;
            this.touchable = touchable;
            this.modal = modal;
        }
    }

    private static final class NodeAttrs {
        String nodeId = "";
        String parentId = "";
        String testTag = "";
        String resourceId = "";
        String contentDesc = "";
        String hint = "";
        String className = "";
        String role = "view";
        String text = "";
        int left;
        int top;
        int right;
        int bottom;
        int windowIndex;
        boolean windowTouchable = true;
        boolean windowModal;
        boolean enabled = true;
        boolean clickable;
        boolean longClickable;
        boolean scrollable;
        boolean focusable;
        boolean focused;
        boolean editable;
        boolean checkable;
        boolean checked;
        boolean selected;
        boolean password;
        List<String> actions = List.of();
    }

    private ViewTreeInspector() {}

    public static String dumpTreeJson(View rootView) {
        List<WindowLayer> layers = new ArrayList<>(1);
        if (rootView != null) {
            layers.add(new WindowLayer(rootView, 0, 0, 0));
        }
        return dumpTreeJson(layers, false);
    }

    private static final int UNBOUNDED_MIN = Integer.MIN_VALUE / 4;
    private static final int UNBOUNDED_MAX = Integer.MAX_VALUE / 4;

    public static String dumpTreeJson(List<WindowLayer> layers, boolean unmergedCompose) {
        StringBuilder sb = new StringBuilder(4096);
        sb.append('[');
        int[] emittedCount = new int[]{0};
        if (layers != null) {
            for (WindowLayer layer : layers) {
                if (layer != null && layer.rootView != null) {
                    walkView(layer.rootView, layer.offsetX, layer.offsetY,
                            layer.offsetX, layer.offsetY,
                            UNBOUNDED_MIN, UNBOUNDED_MIN, UNBOUNDED_MAX, UNBOUNDED_MAX,
                            layer.windowIndex, layer.touchable, layer.modal,
                            "", unmergedCompose, emittedCount, sb);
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
                                 int clipLeft,
                                 int clipTop,
                                 int clipRight,
                                 int clipBottom,
                                 int windowIndex,
                                 boolean windowTouchable,
                                 boolean windowModal,
                                 String parentId,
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

        int visLeft = Math.max(left, clipLeft);
        int visTop = Math.max(top, clipTop);
        int visRight = Math.min(right, clipRight);
        int visBottom = Math.min(bottom, clipBottom);
        boolean clippedOut = (right > left && bottom > top) && (visRight <= visLeft || visBottom <= visTop);
        if (clippedOut) {
            if (!(view instanceof ViewGroup) || ((ViewGroup) view).getClipChildren()) {
                return;
            }
            ViewGroup vg = (ViewGroup) view;
            int childOffsetX = left - view.getScrollX();
            int childOffsetY = top - view.getScrollY();
            for (int i = 0; i < vg.getChildCount(); i++) {
                View child = vg.getChildAt(i);
                if (child != null) {
                    walkView(child, childOffsetX, childOffsetY, windowOffsetX, windowOffsetY,
                            clipLeft, clipTop, clipRight, clipBottom,
                            windowIndex, windowTouchable, windowModal,
                            parentId, unmergedCompose, emittedCount, sb);
                }
            }
            return;
        }
        int emitLeft = (right > left && bottom > top) ? visLeft : left;
        int emitTop = (right > left && bottom > top) ? visTop : top;
        int emitRight = (right > left && bottom > top) ? visRight : right;
        int emitBottom = (right > left && bottom > top) ? visBottom : bottom;

        String resourceId = resolveResourceId(view);
        String resourceEntryName = extractResourceEntryName(resourceId);
        String contentDesc = resolveContentDesc(view);
        String testTag = resolveTestTag(view, contentDesc, resourceEntryName);
        String role = resolveRole(view);
        String text = resolveText(view, contentDesc);
        String hint = resolveHint(view);

        boolean clickable = view.isClickable() || view.hasOnClickListeners();
        boolean longClickable = view.isLongClickable();
        boolean editable = isEditableView(view);
        boolean scrollable = isScrollableView(view);
        boolean checkable = isCheckableView(view);
        boolean checked = checkable && ((Checkable) view).isChecked();

        List<String> actions = new ArrayList<>(4);
        if (clickable) actions.add("click");
        if (longClickable) actions.add("long_click");
        if (editable) actions.add("set_text");
        if (scrollable) actions.add("scroll");

        String nodeId = (windowIndex == 0 ? "view:" : ("win" + windowIndex + ":view:")) + emittedCount[0];
        NodeAttrs attrs = new NodeAttrs();
        attrs.nodeId = nodeId;
        attrs.parentId = parentId != null ? parentId : "";
        attrs.testTag = testTag;
        attrs.resourceId = resourceId;
        attrs.contentDesc = contentDesc;
        attrs.hint = hint;
        attrs.className = view.getClass().getName();
        attrs.role = role;
        attrs.text = text;
        attrs.left = emitLeft;
        attrs.top = emitTop;
        attrs.right = emitRight;
        attrs.bottom = emitBottom;
        attrs.windowIndex = windowIndex;
        attrs.windowTouchable = windowTouchable;
        attrs.windowModal = windowModal;
        attrs.enabled = view.isEnabled();
        attrs.clickable = clickable;
        attrs.longClickable = longClickable;
        attrs.scrollable = scrollable;
        attrs.focusable = view.isFocusable();
        attrs.focused = view.isFocused();
        attrs.editable = editable;
        attrs.checkable = checkable;
        attrs.checked = checked;
        attrs.selected = view.isSelected();
        attrs.password = isPasswordView(view);
        attrs.actions = actions;
        emitNode(sb, emittedCount, attrs);

        // ClassLoader-isolated Compose SemanticsOwner bridge: SemanticsNode.getBoundsInRoot()
        // is relative to AndroidComposeView's own (0, 0), so shifting by (left, top) yields
        // exact global screen coordinates for both base Activity and Dialog/Popup windows.
        // For R8-obfuscated release Compose APKs where SemanticsOwner methods are renamed,
        // fall back transparently to Android's public AccessibilityNodeProvider contract.
        boolean walkedCompose = false;
        Object semanticsOwner = tryGetComposeSemanticsOwner(view);
        if (semanticsOwner != null) {
            walkedCompose = walkComposeSemanticsOwner(semanticsOwner, left, top,
                    emitLeft, emitTop, emitRight, emitBottom, windowIndex,
                    windowTouchable, windowModal, nodeId, unmergedCompose, emittedCount, sb);
        }
        if (!walkedCompose) {
            walkAccessibilityNodeProvider(view, left, top,
                    emitLeft, emitTop, emitRight, emitBottom, windowIndex,
                    windowTouchable, windowModal, nodeId, emittedCount, sb);
        }

        if (view instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) view;
            int childClipLeft = clipLeft;
            int childClipTop = clipTop;
            int childClipRight = clipRight;
            int childClipBottom = clipBottom;
            if (vg.getClipChildren() && right > left && bottom > top) {
                int cL = left;
                int cT = top;
                int cR = right;
                int cB = bottom;
                if (vg.getClipToPadding()) {
                    cL += view.getPaddingLeft();
                    cT += view.getPaddingTop();
                    cR -= view.getPaddingRight();
                    cB -= view.getPaddingBottom();
                }
                childClipLeft = Math.max(childClipLeft, cL);
                childClipTop = Math.max(childClipTop, cT);
                childClipRight = Math.min(childClipRight, cR);
                childClipBottom = Math.min(childClipBottom, cB);
                if (childClipRight <= childClipLeft || childClipBottom <= childClipTop) {
                    return;
                }
            }
            int childOffsetX = left - view.getScrollX();
            int childOffsetY = top - view.getScrollY();
            for (int i = 0; i < vg.getChildCount(); i++) {
                View child = vg.getChildAt(i);
                if (child != null) {
                    walkView(child, childOffsetX, childOffsetY, windowOffsetX, windowOffsetY,
                            childClipLeft, childClipTop, childClipRight, childClipBottom,
                            windowIndex, windowTouchable, windowModal,
                            nodeId, unmergedCompose, emittedCount, sb);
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
                                                     int clipLeft,
                                                     int clipTop,
                                                     int clipRight,
                                                     int clipBottom,
                                                     int windowIndex,
                                                     boolean windowTouchable,
                                                     boolean windowModal,
                                                     String hostNodeId,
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
                walkComposeNode(rootNode, hostOffsetX, hostOffsetY,
                        clipLeft, clipTop, clipRight, clipBottom, windowIndex,
                        windowTouchable, windowModal, hostNodeId,
                        unmerged, emittedCount, sb);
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
                                                      int clipLeft,
                                                      int clipTop,
                                                      int clipRight,
                                                      int clipBottom,
                                                      int windowIndex,
                                                      boolean windowTouchable,
                                                      boolean windowModal,
                                                      String hostNodeId,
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
                    clipLeft, clipTop, clipRight, clipBottom,
                    windowIndex, windowTouchable, windowModal, hostNodeId, hostNodeId, 0,
                    visited, emittedCount, sb);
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
                                                int clipLeft,
                                                int clipTop,
                                                int clipRight,
                                                int clipBottom,
                                                int windowIndex,
                                                boolean windowTouchable,
                                                boolean windowModal,
                                                String hostNodeId,
                                                String parentId,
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
            int visLeft = Math.max(rect.left, clipLeft);
            int visTop = Math.max(rect.top, clipTop);
            int visRight = Math.min(rect.right, clipRight);
            int visBottom = Math.min(rect.bottom, clipBottom);

            String resourceId = sanitizeResourceName(child.getViewIdResourceName());
            CharSequence txt = child.getText();
            CharSequence desc = child.getContentDescription();
            CharSequence hintCs = child.getHintText();
            CharSequence cls = child.getClassName();
            String contentDesc = desc != null ? desc.toString() : "";
            String text = (txt != null)
                    ? txt.toString()
                    : (child.isEditable() ? "" : contentDesc);
            String hint = hintCs != null ? hintCs.toString() : "";
            String className = cls != null ? cls.toString() : "";

            List<String> actions = new ArrayList<>();
            boolean clickable = child.isClickable();
            boolean longClickable = child.isLongClickable();
            boolean scrollable = child.isScrollable();
            boolean editable = child.isEditable();
            for (AccessibilityNodeInfo.AccessibilityAction act : child.getActionList()) {
                int aid = act.getId();
                if (aid == AccessibilityNodeInfo.ACTION_CLICK) clickable = true;
                else if (aid == AccessibilityNodeInfo.ACTION_LONG_CLICK) longClickable = true;
                else if (aid == AccessibilityNodeInfo.ACTION_SET_TEXT) editable = true;
                else if (aid == AccessibilityNodeInfo.ACTION_SCROLL_FORWARD
                        || aid == AccessibilityNodeInfo.ACTION_SCROLL_BACKWARD) scrollable = true;
            }
            if (clickable) actions.add("click");
            if (longClickable) actions.add("long_click");
            if (editable) actions.add("set_text");
            if (scrollable) actions.add("scroll");

            boolean checkable = child.isCheckable();
            boolean checked = child.isChecked();
            boolean selected = child.isSelected();
            boolean focusable = child.isFocusable();
            boolean focused = child.isFocused();
            boolean password = child.isPassword();

            String role = resolveA11yRole(child, clickable, editable, text);
            boolean meaningful = !resourceId.isEmpty() || !text.isEmpty() || !contentDesc.isEmpty()
                    || !hint.isEmpty() || !actions.isEmpty() || child.isHeading()
                    || checkable || selected || focused;
            String childParentId = parentId;
            if (meaningful && visRight > visLeft && visBottom > visTop
                    && child.isVisibleToUser()) {
                String nodeId = "a11y:" + hostNodeId + ":" + virtualId;
                NodeAttrs attrs = new NodeAttrs();
                attrs.nodeId = nodeId;
                attrs.parentId = parentId != null ? parentId : "";
                attrs.testTag = !resourceId.isEmpty() ? resourceId : contentDesc;
                attrs.resourceId = resourceId;
                attrs.contentDesc = contentDesc;
                attrs.hint = hint;
                attrs.className = className;
                attrs.role = role;
                attrs.text = text;
                attrs.left = visLeft;
                attrs.top = visTop;
                attrs.right = visRight;
                attrs.bottom = visBottom;
                attrs.windowIndex = windowIndex;
                attrs.windowTouchable = windowTouchable;
                attrs.windowModal = windowModal;
                attrs.enabled = child.isEnabled();
                attrs.clickable = clickable;
                attrs.longClickable = longClickable;
                attrs.scrollable = scrollable;
                attrs.focusable = focusable;
                attrs.focused = focused;
                attrs.editable = editable;
                attrs.checkable = checkable;
                attrs.checked = checked;
                attrs.selected = selected;
                attrs.password = password;
                attrs.actions = actions;
                emitNode(sb, emittedCount, attrs);
                childParentId = nodeId;
            }

            walkA11yVirtualChildren(provider, child, hostOffsetX, hostOffsetY, shiftX, shiftY,
                    clipLeft, clipTop, clipRight, clipBottom,
                    windowIndex, windowTouchable, windowModal, hostNodeId, childParentId,
                    depth + 1, visited, emittedCount, sb);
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
                                        int clipLeft,
                                        int clipTop,
                                        int clipRight,
                                        int clipBottom,
                                        int windowIndex,
                                        boolean windowTouchable,
                                        boolean windowModal,
                                        String parentId,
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
        String hint = "";
        String explicitRole = "";
        boolean isHeading = false;
        boolean enabled = true;
        boolean clickable = false;
        boolean longClickable = false;
        boolean scrollable = false;
        boolean focusable = false;
        boolean focused = false;
        boolean editable = false;
        boolean checkable = false;
        boolean checked = false;
        boolean selected = false;
        boolean password = false;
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
                        editable = true;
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
                    case "Placeholder":
                    case "Hint":
                        if (valObj != null) hint = valObj.toString();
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
                    case "ToggleableState":
                        checkable = true;
                        if (valObj != null) {
                            checked = "On".equalsIgnoreCase(valObj.toString());
                        }
                        break;
                    case "Selected":
                        selected = Boolean.TRUE.equals(valObj);
                        break;
                    case "Focused":
                        focusable = true;
                        focused = Boolean.TRUE.equals(valObj);
                        break;
                    case "RequestFocus":
                        focusable = true;
                        break;
                    case "Password":
                        password = true;
                        break;
                    case "OnClick":
                        clickable = true;
                        if (!actions.contains("click")) actions.add("click");
                        break;
                    case "OnLongClick":
                        longClickable = true;
                        if (!actions.contains("long_click")) actions.add("long_click");
                        break;
                    case "SetText":
                        editable = true;
                        if (!actions.contains("set_text")) actions.add("set_text");
                        break;
                    case "ScrollBy":
                    case "ScrollToIndex":
                        scrollable = true;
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

        String text = editable ? textBuilder.toString()
                : (textBuilder.length() > 0 ? textBuilder.toString() : contentDesc);
        String role;
        if (!explicitRole.isEmpty()) {
            role = explicitRole;
        } else if (isHeading) {
            role = "heading";
        } else if (editable || actions.contains("set_text")) {
            role = "edit_text";
        } else if (checkable) {
            role = "checkbox";
        } else if (clickable || actions.contains("click")) {
            role = "button";
        } else if (!text.isEmpty()) {
            role = "text";
        } else {
            role = "compose_node";
        }

        int visLeft = Math.max(left, clipLeft);
        int visTop = Math.max(top, clipTop);
        int visRight = Math.min(right, clipRight);
        int visBottom = Math.min(bottom, clipBottom);

        boolean meaningful = !testTag.isEmpty() || !text.isEmpty() || !contentDesc.isEmpty()
                || !hint.isEmpty() || !actions.isEmpty() || !explicitRole.isEmpty() || isHeading
                || checkable || selected || focused || editable;
        String childParentId = parentId;
        if (meaningful && visRight > visLeft && visBottom > visTop) {
            String nodeId = "compose:" + windowIndex + ":" + id;
            NodeAttrs attrs = new NodeAttrs();
            attrs.nodeId = nodeId;
            attrs.parentId = parentId != null ? parentId : "";
            attrs.testTag = testTag;
            attrs.contentDesc = contentDesc;
            attrs.hint = hint;
            attrs.className = "androidx.compose.ui.semantics.SemanticsNode";
            attrs.role = role;
            attrs.text = text;
            attrs.left = visLeft;
            attrs.top = visTop;
            attrs.right = visRight;
            attrs.bottom = visBottom;
            attrs.windowIndex = windowIndex;
            attrs.windowTouchable = windowTouchable;
            attrs.windowModal = windowModal;
            attrs.enabled = enabled;
            attrs.clickable = clickable;
            attrs.longClickable = longClickable;
            attrs.scrollable = scrollable;
            attrs.focusable = focusable || editable;
            attrs.focused = focused;
            attrs.editable = editable;
            attrs.checkable = checkable;
            attrs.checked = checked;
            attrs.selected = selected;
            attrs.password = password;
            attrs.actions = actions;
            emitNode(sb, emittedCount, attrs);
            childParentId = nodeId;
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
                    walkComposeNode(child, hostOffsetX, hostOffsetY,
                            clipLeft, clipTop, clipRight, clipBottom, windowIndex,
                            windowTouchable, windowModal, childParentId,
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
                                 NodeAttrs a) {
        if (emittedCount[0]++ > 0) {
            sb.append(',');
        }
        sb.append('{');
        sb.append("\"nodeId\":");
        appendJsonString(sb, a.nodeId);
        if (a.parentId != null && !a.parentId.isEmpty()) {
            sb.append(",\"parentId\":");
            appendJsonString(sb, a.parentId);
        }
        sb.append(",\"testTag\":");
        appendJsonString(sb, a.testTag);
        if (a.resourceId != null && !a.resourceId.isEmpty()) {
            sb.append(",\"resourceId\":");
            appendJsonString(sb, a.resourceId);
        }
        if (a.contentDesc != null && !a.contentDesc.isEmpty()) {
            sb.append(",\"contentDesc\":");
            appendJsonString(sb, a.contentDesc);
        }
        if (a.hint != null && !a.hint.isEmpty()) {
            sb.append(",\"hint\":");
            appendJsonString(sb, a.hint);
        }
        if (a.className != null && !a.className.isEmpty()) {
            sb.append(",\"className\":");
            appendJsonString(sb, a.className);
        }
        sb.append(",\"role\":");
        appendJsonString(sb, a.role);
        sb.append(",\"text\":");
        appendJsonString(sb, a.text);
        sb.append(",\"bounds\":{\"left\":").append(a.left)
                .append(",\"top\":").append(a.top)
                .append(",\"right\":").append(a.right)
                .append(",\"bottom\":").append(a.bottom)
                .append("},\"enabled\":").append(a.enabled ? "true" : "false");
        if (a.windowIndex > 0) {
            sb.append(",\"windowIndex\":").append(a.windowIndex);
        }
        if (!a.windowTouchable) {
            sb.append(",\"windowTouchable\":false");
        }
        if (a.windowModal && a.windowIndex > 0) {
            sb.append(",\"windowModal\":true");
        }
        if (a.clickable) sb.append(",\"clickable\":true");
        if (a.longClickable) sb.append(",\"longClickable\":true");
        if (a.scrollable) sb.append(",\"scrollable\":true");
        if (a.focusable) sb.append(",\"focusable\":true");
        if (a.focused) sb.append(",\"focused\":true");
        if (a.editable) sb.append(",\"editable\":true");
        if (a.checkable) {
            sb.append(",\"checkable\":true,\"checked\":").append(a.checked ? "true" : "false");
        } else if (a.checked) {
            sb.append(",\"checked\":true");
        }
        if (a.selected) sb.append(",\"selected\":true");
        if (a.password) sb.append(",\"password\":true");
        sb.append(",\"actions\":[");
        for (int i = 0; i < a.actions.size(); i++) {
            if (i > 0) sb.append(',');
            appendJsonString(sb, a.actions.get(i));
        }
        sb.append("]}");
    }

    private static String sanitizeResourceName(String name) {
        if (name == null || name.isEmpty()) return "";
        if ("0_resource_name_obfuscated".equals(name) || name.endsWith("/0_resource_name_obfuscated")) {
            return "";
        }
        return name;
    }

    private static String extractResourceEntryName(String qualifiedName) {
        if (qualifiedName == null || qualifiedName.isEmpty()) return "";
        int slash = qualifiedName.lastIndexOf('/');
        return slash >= 0 && slash + 1 < qualifiedName.length()
                ? qualifiedName.substring(slash + 1)
                : qualifiedName;
    }

    private static String resolveResourceId(View view) {
        int id = view.getId();
        // View.generateViewId() allocates the low 24 bits only. These IDs
        // never refer to packaged resources; probing them logs on every frame.
        if (id != View.NO_ID && (id & 0xff000000) != 0 && view.getResources() != null) {
            try {
                return sanitizeResourceName(view.getResources().getResourceName(id));
            } catch (Resources.NotFoundException ignored) {
                // Fall through to empty resourceId.
            }
        }
        return "";
    }

    private static String resolveContentDesc(View view) {
        CharSequence desc = view.getContentDescription();
        return desc != null ? desc.toString() : "";
    }

    private static String resolveHint(View view) {
        if (view instanceof TextView) {
            CharSequence hint = ((TextView) view).getHint();
            if (hint != null) {
                return hint.toString();
            }
        }
        return "";
    }

    private static String resolveTestTag(View view, String contentDesc, String resourceId) {
        Object tag = view.getTag();
        if (tag instanceof String && !((String) tag).isEmpty()) {
            return (String) tag;
        }
        if (contentDesc != null && !contentDesc.isEmpty()) {
            return contentDesc;
        }
        return resourceId != null ? resourceId : "";
    }

    private static boolean isCheckableView(View view) {
        if (!(view instanceof Checkable)) return false;
        if (view instanceof CompoundButton || view instanceof CheckedTextView) return true;
        if (view instanceof Button) {
            // MaterialButton implements Checkable even when checkable=false (e.g. Dialog OK/Cancel).
            try {
                Method m = view.getClass().getMethod("isCheckable");
                Object res = m.invoke(view);
                if (res instanceof Boolean) return (Boolean) res;
            } catch (Throwable ignored) {
                return ((Checkable) view).isChecked();
            }
        }
        return true;
    }

    private static boolean isEditableView(View view) {
        if (view instanceof EditText) return true;
        try {
            return view.onCheckIsTextEditor();
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static boolean isScrollableView(View view) {
        try {
            return view.canScrollVertically(1) || view.canScrollVertically(-1)
                    || view.canScrollHorizontally(1) || view.canScrollHorizontally(-1);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static boolean isPasswordView(View view) {
        if (!(view instanceof TextView)) return false;
        TextView tv = (TextView) view;
        if (tv.getTransformationMethod() instanceof PasswordTransformationMethod) {
            return true;
        }
        int inputType = tv.getInputType();
        int cls = inputType & InputType.TYPE_MASK_CLASS;
        int variation = inputType & InputType.TYPE_MASK_VARIATION;
        if (cls == InputType.TYPE_CLASS_TEXT) {
            return variation == InputType.TYPE_TEXT_VARIATION_PASSWORD
                    || variation == InputType.TYPE_TEXT_VARIATION_WEB_PASSWORD
                    || variation == InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD;
        }
        if (cls == InputType.TYPE_CLASS_NUMBER) {
            return variation == InputType.TYPE_NUMBER_VARIATION_PASSWORD;
        }
        return false;
    }

    private static String resolveRole(View view) {
        if (view instanceof CheckBox) return "checkbox";
        if (view instanceof RadioButton) return "radio_button";
        if (view instanceof CompoundButton) return "switch";
        if (view instanceof Button) return "button";
        if (view instanceof EditText) return "edit_text";
        if (view instanceof TextView) return "text";
        if (view instanceof ImageView) return "image";
        if (view instanceof SeekBar) return "slider";
        if (view instanceof ProgressBar) return "progress";
        if (view instanceof WebView) return "web_view";
        if (view instanceof ScrollView || view instanceof HorizontalScrollView) return "scroll_view";
        if (view instanceof AdapterView) return "list";
        String simpleName = view.getClass().getSimpleName();
        if (simpleName.contains("RecyclerView") || simpleName.contains("ListView")) return "list";
        if (simpleName.contains("NestedScrollView") || simpleName.contains("ScrollView")) return "scroll_view";
        if (simpleName.contains("TabView") || simpleName.equals("Tab")) return "tab";
        if (view instanceof ViewGroup) return "container";
        return "view";
    }

    private static String resolveText(View view, String contentDesc) {
        if (view instanceof TextView) {
            CharSequence cs = ((TextView) view).getText();
            if (cs != null) {
                return cs.toString();
            }
        }
        return contentDesc != null ? contentDesc : "";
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
