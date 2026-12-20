package dev.artlet.services;

import android.app.PendingIntent;
import android.content.ComponentName;
import android.content.IIntentReceiver;
import android.content.IIntentSender;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;
import android.os.RemoteException;

import com.android.internal.os.IResultReceiver;

import dev.artlet.services.HostServiceRegistry.ActivityManagerBridge;
import dev.artlet.window.HostContext;

import java.lang.ref.WeakReference;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.WeakHashMap;

/** Process-local PendingIntent controller. Use the framework Binder stub so parcel round trips
 * preserve both token identity and type. No system-server process or cross-APK execution. */
final class HostPendingIntents {
    // ActivityManager.INTENT_SENDER_* and START_CANCELED in the pinned Android 17 framework.
    private static final int BROADCAST = 1, ACTIVITY = 2, RESULT = 3, SERVICE = 4, FOREGROUND = 5;
    private static final int CANCELED = -96;
    private static final int CONTROL_FLAGS = PendingIntent.FLAG_NO_CREATE
            | PendingIntent.FLAG_CANCEL_CURRENT | PendingIntent.FLAG_UPDATE_CURRENT;
    private static final int URI_GRANTS = Intent.FLAG_GRANT_READ_URI_PERMISSION
            | Intent.FLAG_GRANT_WRITE_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION
            | Intent.FLAG_GRANT_PREFIX_URI_PERMISSION;

    private final DeviceState state;
    // A live Binder retains its key. Once the last holder goes away neither map side pins extras.
    private final Map<Key, WeakReference<Sender>> active = new WeakHashMap<>();

    HostPendingIntents(DeviceState state) {
        this.state = state;
    }

    private static final class Key {
        final int kind, request, flags, user;
        final String feature, who, type;
        final IBinder token;
        final Intent.FilterComparison filter;

        Key(int kind, String feature, IBinder token, String who, int request, Intent last,
            String type, int flags, int user) {
            this.kind = kind;
            this.feature = feature;
            this.token = token;
            this.who = who;
            this.request = request;
            filter = new Intent.FilterComparison(last.cloneFilter());
            this.type = type;
            this.flags = flags & ~CONTROL_FLAGS;
            this.user = user;
        }

        boolean immutable() {
            return (flags & PendingIntent.FLAG_IMMUTABLE) != 0;
        }

        @Override public int hashCode() {
            return Objects.hash(kind, feature, token, who, request, filter, type, flags, user);
        }

        @Override public boolean equals(Object o) {
            if (!(o instanceof Key)) return false;
            Key k = (Key) o;
            return kind == k.kind && request == k.request && flags == k.flags && user == k.user
                    && token == k.token && Objects.equals(who, k.who) && Objects.equals(type, k.type)
                    && Objects.equals(feature, k.feature) && filter.equals(k.filter);
        }
    }

    private final class Sender extends IIntentSender.Stub {
        final Key key;
        final Map<IBinder, IResultReceiver> listeners = new LinkedHashMap<>();
        volatile Intent[] intents;
        boolean canceled;

        Sender(Key key, Intent[] intents) {
            this.key = key;
            this.intents = intents;
        }

        @Override public void send(int code, Intent fillIn, String type, IBinder token,
                                   IIntentReceiver finished, String permission, Bundle options) {
            deliver(this, code, fillIn, finished, null, null, -1, 0, 0);
        }

        Intent last() {
            Intent[] snapshot = intents;
            return snapshot[snapshot.length - 1];
        }
    }

    Object invoke(Method method, Object[] args) throws ReflectiveOperationException {
        String name = method.getName();
        switch (name) {
            case "getIntentSender":
            case "getIntentSenderWithFeature":
                return obtain(args, name.equals("getIntentSender") ? 0 : 1);
            case "sendIntentSender":
                return deliver(args[1], (int) args[3], (Intent) args[4], (IIntentReceiver) args[6],
                        null, null, -1, 0, 0);
            case "startActivityIntentSender":
                return deliver(args[1], 0, (Intent) args[3], null, (IBinder) args[5],
                        (String) args[6], (int) args[7], (int) args[8], (int) args[9]);
        }
        if (!(args[0] instanceof Sender)) return HostServiceRegistry.UNHANDLED;
        Sender sender = (Sender) args[0];
        Key key = sender.key;
        switch (name) {
            case "getInfoForIntentSender":
                return method.getReturnType().getConstructor(String.class, int.class, boolean.class, int.class)
                        .newInstance(state.packageName, state.logicalUid, key.immutable(), key.kind);
            case "cancelIntentSender":
                synchronized (active) { cancelLocked(sender); }
                return null;
            case "registerIntentSenderCancelListenerEx":
            case "unregisterIntentSenderCancelListener":
                IResultReceiver receiver = (IResultReceiver) args[1];
                synchronized (active) {
                    if (name.startsWith("unregister")) {
                        sender.listeners.remove(receiver.asBinder());
                        return null;
                    }
                    if (sender.canceled) return false;
                    sender.listeners.put(receiver.asBinder(), receiver);
                    return true;
                }
            case "isIntentSenderAnActivity":
                return key.kind == ACTIVITY;
            case "isIntentSenderTargetedToPackage":
                synchronized (active) {
                    for (Intent intent : sender.intents) {
                        if (intent.getComponent() == null && intent.getPackage() == null) return false;
                    }
                }
                return true;
            case "getIntentForIntentSender":
                return snapshot(sender.last());
            case "getTagForIntentSender":
                return (args[1] == null ? "" : (String) args[1]) + Objects.toString(sender.last().getAction(), state.packageName);
            case "queryIntentComponentsForIntentSender":
                return method.getReturnType().getConstructor(List.class)
                        .newInstance(query(sender, (int) args[1]));
            default:
                return HostServiceRegistry.UNHANDLED;
        }
    }

    private Sender obtain(Object[] args, int extra) {
        if (!state.packageName.equals(args[1])) throw new SecurityException("Invalid PendingIntent creator");
        int kind = (int) args[0], flags = (int) args[7 + extra], user = (int) args[9 + extra];
        Intent[] source = (Intent[]) args[5 + extra];
        if (source == null || source.length == 0 || kind < BROADCAST || kind > FOREGROUND) return null;
        String[] types = (String[]) args[6 + extra];
        Intent[] intents = new Intent[source.length];
        for (int i = 0; i < source.length; ++i) intents[i] = snapshot(source[i]);
        int last = intents.length - 1;
        Key key = new Key(kind, extra == 0 ? null : (String) args[2], (IBinder) args[2 + extra],
                (String) args[3 + extra], (int) args[4 + extra], intents[last],
                types == null ? null : types[last], flags, user);
        synchronized (active) {
            WeakReference<Sender> ref = active.get(key);
            Sender previous = ref == null ? null : ref.get();
            if (previous != null) {
                if ((flags & PendingIntent.FLAG_CANCEL_CURRENT) != 0) {
                    cancelLocked(previous);
                } else {
                    if ((flags & PendingIntent.FLAG_UPDATE_CURRENT) != 0) {
                        Intent updated = new Intent(previous.last());
                        updated.replaceExtras(intents[last]);
                        intents[last] = updated;
                        previous.intents = intents;
                    }
                    return previous;
                }
            }
            if ((flags & PendingIntent.FLAG_NO_CREATE) != 0) return null;
            Sender created = new Sender(key, intents);
            if (ref != null) active.remove(key);
            active.put(key, new WeakReference<>(created));
            return created;
        }
    }

    private void cancelLocked(Sender sender) {
        if (sender.canceled) return;
        sender.canceled = true;
        active.remove(sender.key);
        if (sender.listeners.isEmpty()) return;
        List<IResultReceiver> callbacks = new ArrayList<>(sender.listeners.values());
        sender.listeners.clear();
        new Handler(Looper.getMainLooper()).post(() -> {
            for (IResultReceiver receiver : callbacks) {
                try {
                    receiver.send(0, null);
                } catch (RemoteException ignored) {}
            }
        });
    }

    void releaseActivity(IBinder token) {
        synchronized (active) {
            for (WeakReference<Sender> ref : new ArrayList<>(active.values())) {
                Sender s = ref.get();
                if (s != null && s.key.token == token && s.key.kind == RESULT) cancelLocked(s);
            }
        }
    }

    void clear() {
        synchronized (active) { active.clear(); }
    }

    private static List<ResolveInfo> query(Sender sender, int flags) {
        ActivityManagerBridge am = HostServiceRegistry.getActivityManagerBridge();
        if (am == null) return Collections.emptyList();
        PackageManager pm = am.applicationContext().getPackageManager();
        Intent last = sender.last();
        switch (sender.key.kind) {
            case ACTIVITY: return pm.queryIntentActivities(last, flags);
            case BROADCAST: return pm.queryBroadcastReceivers(last, flags);
            case SERVICE:
            case FOREGROUND: return pm.queryIntentServices(last, flags);
            default: return Collections.emptyList();
        }
    }

    private static Intent snapshot(Intent source) {
        Parcel parcel = Parcel.obtain();
        try {
            source.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            Intent copy = Intent.CREATOR.createFromParcel(parcel);
            ActivityManagerBridge am = HostServiceRegistry.getActivityManagerBridge();
            if (am != null) copy.setExtrasClassLoader(am.applicationContext().getClassLoader());
            return copy;
        } finally {
            parcel.recycle();
        }
    }

    int start(Object target, Intent fillIn, int mask, int values) {
        return deliver(target, 0, fillIn, null, null, null, -1, mask, values);
    }

    private int deliver(Object target, int code, Intent fillIn, IIntentReceiver finished,
                        IBinder resultTo, String who, int request, int flagsMask, int flagsValues) {
        ActivityManagerBridge am = HostServiceRegistry.getActivityManagerBridge();
        if (!(target instanceof Sender) || am == null) return CANCELED;
        Sender sender = (Sender) target;
        Key key = sender.key;
        Intent[] stack;
        synchronized (active) {
            if (sender.canceled) return CANCELED;
            if ((key.flags & PendingIntent.FLAG_ONE_SHOT) != 0) cancelLocked(sender);
            stack = sender.intents.clone();
        }
        // Parceling, resolver queries and guest callbacks can reenter the controller.
        for (int i = 0; i < stack.length; ++i) stack[i] = snapshot(stack[i]);
        Intent intent = stack[stack.length - 1];
        if (!key.immutable()) {
            int grants = intent.getFlags() & URI_GRANTS;
            if (fillIn != null) intent.fillIn(snapshot(fillIn), key.flags);
            flagsMask &= ~URI_GRANTS;
            intent.setFlags((intent.getFlags() & ~(flagsMask | URI_GRANTS)) | grants
                    | (flagsValues & flagsMask));
        }
        HostContext context = am.applicationContext();
        Runnable complete = finished == null ? null : () -> {
            try {
                finished.performReceive(new Intent(intent), key.kind == BROADCAST ? code : 0,
                        null, null, key.kind == BROADCAST, false, key.user);
            } catch (RemoteException ignored) {}
        };
        int result = 0;
        switch (key.kind) {
            case ACTIVITY:
                // Resolve the full stack before posting any launches. A catalog APK is not
                // executable, and an explicit component cannot target an undeclared class.
                for (Intent entry : stack) {
                    ResolveInfo match = context.getHostPackageManager().resolveLocalActivity(entry);
                    if (match == null) return CANCELED;
                    ActivityInfo activity = match.activityInfo;
                    entry.setComponent(new ComponentName(activity.packageName, activity.name));
                }
                for (Intent entry : stack) {
                    boolean last = entry == intent;
                    result = am.startActivity(last ? resultTo : null, last ? who : null,
                            entry, last ? request : -1);
                    if (result < 0) return result;
                }
                break;
            case RESULT:
                if (!am.sendActivityResult(key.token, key.who, key.request, code, intent)) return CANCELED;
                break;
            case BROADCAST:
                context.dispatchBroadcast(intent, complete);
                return 0;
            case SERVICE:
            case FOREGROUND:
                ResolveInfo match = context.getHostPackageManager().resolveLocalService(intent);
                if (match == null) return CANCELED;
                intent.setClassName(match.serviceInfo.packageName, match.serviceInfo.name);
                ComponentName started = key.kind == FOREGROUND
                        ? context.startForegroundService(intent) : context.startService(intent);
                if (started == null) return CANCELED;
                break;
            default:
                return CANCELED;
        }
        if (complete != null) new Handler(context.getMainLooper()).post(complete);
        return result;
    }
}
