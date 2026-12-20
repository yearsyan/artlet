package dev.artlet.services;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ShortcutInfo;
import android.content.pm.ShortcutManager;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** Publisher-side shortcuts shared by the contexts of one running application. */
final class HostShortcutService implements InvocationHandler {
    static final String INTERFACE = "android.content.pm.IShortcutService";
    private static final int MAX_PER_ACTIVITY = 15;
    private final DeviceState state;
    private final Map<String, ShortcutInfo> dynamic = new LinkedHashMap<>();

    HostShortcutService(DeviceState state) {
        this.state = state;
    }

    @Override
    public synchronized Object invoke(Object proxy, Method method, Object[] args) throws Exception {
        String op = method.getName();
        if (args == null || args.length < 2 || !(args[0] instanceof String)) {
            return HostServiceRegistry.UNHANDLED;
        }
        int userIndex = op.equals("isRequestPinItemSupported") ? 1 : args.length - 1;
        if (!state.packageName.equals(args[0]) || !Integer.valueOf(0).equals(args[userIndex])) {
            throw new HostServiceRegistry.AccessDenied("Shortcut publisher outside this application");
        }
        switch (op) {
            case "getMaxShortcutCountPerActivity": return MAX_PER_ACTIVITY;
            case "getIconMaxDimensions": return (int) (96 * state.density);
            case "getRemainingCallCount": return HostServiceRegistry.partial(10);
            case "getRateLimitResetTime": return HostServiceRegistry.partial(0L);
            case "reportShortcutUsed": return HostServiceRegistry.NO_OP;
            // No external launcher is available to accept pin requests.
            case "isRequestPinItemSupported":
            case "requestPinShortcut":
            case "hasShareTargets": return false;
            case "createShortcutResultIntent": return null;
            case "getShareTargets": return HostServiceRegistry.partial(slice(Collections.emptyList()));
            case "getShortcuts": {
                List<ShortcutInfo> results = new ArrayList<>();
                if (((int) args[1] & ShortcutManager.FLAG_MATCH_DYNAMIC) != 0) {
                    for (ShortcutInfo shortcut : dynamic.values()) results.add(copy(shortcut));
                }
                return HostServiceRegistry.partial(slice(results));
            }
            case "setDynamicShortcuts":
            case "addDynamicShortcuts":
            case "updateShortcuts":
                publish(op, (List<?>) args[1].getClass().getMethod("getList").invoke(args[1]));
                return HostServiceRegistry.partial(true);
            case "pushDynamicShortcut":
                publish(op, Collections.singletonList(args[1]));
                return HostServiceRegistry.partial(null);
            case "removeAllDynamicShortcuts":
                dynamic.clear();
                return null;
            case "disableShortcuts":
            case "removeLongLivedShortcuts":
            case "removeDynamicShortcuts":
                // Without pinned or cached copies, disabled entries cease to exist.
                for (Object id : (List<?>) args[1]) dynamic.remove(id);
                rankShortcuts(new ArrayList<>(dynamic.values()), false);
                return null;
            case "enableShortcuts": return HostServiceRegistry.NO_OP;
            default: return HostServiceRegistry.UNHANDLED;
        }
    }

    private static Object slice(List<?> items) throws ReflectiveOperationException {
        return Class.forName("android.content.pm.ParceledListSlice")
                .getConstructor(List.class).newInstance(items);
    }

    // A local Binder call does not parcel its arguments. Use the framework's publisher
    // copy to detach objects and avoid retaining application-owned bitmap icons.
    private static ShortcutInfo copy(ShortcutInfo info) throws ReflectiveOperationException {
        int flags = ShortcutInfo.class.getField("CLONE_REMOVE_FOR_CREATOR").getInt(null);
        return (ShortcutInfo) ShortcutInfo.class.getMethod("clone", int.class).invoke(info, flags);
    }

    private void publish(String op, List<?> items) throws ReflectiveOperationException {
        Map<String, ShortcutInfo> next = new LinkedHashMap<>();
        if (!op.equals("setDynamicShortcuts")) {
            for (ShortcutInfo info : dynamic.values()) next.put(info.getId(), copy(info));
        }
        boolean push = op.equals("pushDynamicShortcut");
        for (Object item : items) {
            ShortcutInfo info = copy((ShortcutInfo) item);
            if (!state.packageName.equals(info.getPackage())
                    || !android.os.Process.myUserHandle().equals(info.getUserHandle())
                    || (info.getActivity() != null
                        && !state.packageName.equals(info.getActivity().getPackageName()))) {
                throw new HostServiceRegistry.AccessDenied("Invalid shortcut owner");
            }
            if (op.equals("updateShortcuts")) {
                ShortcutInfo existing = next.get(info.getId());
                if (existing == null) continue;
                ShortcutInfo.class.getMethod("copyNonNullFieldsFrom", ShortcutInfo.class)
                        .invoke(existing, info);
                info = existing;
            } else {
                if (info.getActivity() == null) {
                    HostServiceRegistry.ActivityManagerBridge bridge = HostServiceRegistry.getActivityManagerBridge();
                    Context context = bridge == null ? null : bridge.applicationContext();
                    Intent launch = context == null ? null
                            : context.getPackageManager().getLaunchIntentForPackage(state.packageName);
                    if (launch == null) throw new IllegalArgumentException("No launcher activity");
                    ShortcutInfo.class.getMethod("setActivity", ComponentName.class)
                            .invoke(info, launch.getComponent());
                }
                if (info.getShortLabel() == null || info.getIntent() == null) {
                    throw new IllegalArgumentException("Shortcut requires a short label and intent");
                }
                int flag = ShortcutInfo.class.getField("FLAG_DYNAMIC").getInt(null);
                ShortcutInfo.class.getMethod("addFlags", int.class).invoke(info, flag);
            }
            ShortcutInfo.class.getMethod("updateTimestamp").invoke(info);
            next.put(info.getId(), info);
        }
        // Validate the whole batch before replacing any existing shortcuts.
        List<ShortcutInfo> ordered = new ArrayList<>(next.values());
        if (push) {
            ShortcutInfo pushed = next.get(((ShortcutInfo) items.get(0)).getId());
            if (!(boolean) ShortcutInfo.class.getMethod("hasRank").invoke(pushed)) {
                ShortcutInfo.class.getMethod("setRank", int.class).invoke(pushed, 0);
            }
            ordered.remove(pushed);
            ordered.add(0, pushed);
        }
        rankShortcuts(ordered, push);
    }

    private void rankShortcuts(List<ShortcutInfo> ordered, boolean push) throws ReflectiveOperationException {
        ordered.sort(Comparator.comparingInt(ShortcutInfo::getRank));
        Map<ComponentName, Integer> ranks = new HashMap<>();
        Map<String, ShortcutInfo> next = new LinkedHashMap<>();
        Method setRank = ShortcutInfo.class.getMethod("setRank", int.class);
        for (ShortcutInfo info : ordered) {
            int rank = ranks.merge(info.getActivity(), 1, Integer::sum) - 1;
            if (rank >= MAX_PER_ACTIVITY) {
                if (push) continue;
                throw new IllegalArgumentException("Too many shortcuts for activity");
            }
            setRank.invoke(info, rank);
            next.put(info.getId(), info);
        }
        dynamic.clear();
        dynamic.putAll(next);
    }
}
