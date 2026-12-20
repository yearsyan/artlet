package dev.artlet.services;

import android.content.ContentResolver;
import android.database.IContentObserver;
import android.net.Uri;
import android.os.RemoteException;

import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.CopyOnWriteArrayList;

/** Local IContentService observer routing. ContentObserver.Transport owns thread dispatch. */
final class HostContentService {
    private static final int USER_ALL = -1;
    private static final int USER_CURRENT = -2;
    private static final CopyOnWriteArrayList<Registration> observers = new CopyOnWriteArrayList<>();

    private HostContentService() {}

    private static final class Registration {
        final String authority;
        final List<String> path;
        final boolean descendants;
        final IContentObserver observer;
        final int user;

        Registration(Uri uri, boolean descendants, IContentObserver observer, int user) {
            authority = Objects.requireNonNull(uri.getAuthority(), "Missing URI authority");
            path = uri.getPathSegments();
            this.descendants = descendants;
            this.observer = Objects.requireNonNull(observer);
            this.user = user;
        }

        boolean matches(Uri uri, int flags, int targetUser) {
            if (targetUser != USER_ALL && user != USER_ALL && user != targetUser) return false;
            if (!authority.equals(uri.getAuthority())) return false;
            List<String> changed = uri.getPathSegments();
            int common = Math.min(path.size(), changed.size());
            for (int i = 0; i < common; ++i) {
                if (!path.get(i).equals(changed.get(i))) return false;
            }
            if (changed.size() > path.size()) return descendants;
            // Changes to a parent invalidate more specific observers too.
            return !descendants || (flags & ContentResolver.NOTIFY_SKIP_NOTIFY_FOR_DESCENDANTS) == 0;
        }
    }

    static Object invoke(Object proxy, Method method, Object[] args) {
        switch (method.getName()) {
            case "registerContentObserver":
                observers.add(new Registration((Uri) args[0], (boolean) args[1],
                        (IContentObserver) args[2], user((int) args[3])));
                return null;
            case "unregisterContentObserver":
                unregister((IContentObserver) args[0]);
                return null;
            case "notifyChange":
                dispatch((Uri[]) args[0], (IContentObserver) args[1], (boolean) args[2],
                        (int) args[3], user((int) args[4]));
                return null;
            default:
                return HostServiceRegistry.UNHANDLED;
        }
    }

    private static int user(int id) {
        return id == USER_CURRENT ? 0 : id;
    }

    static void notifySettings(Uri uri) {
        dispatch(new Uri[]{uri}, null, false, 0, 0);
    }

    private static void unregister(IContentObserver observer) {
        observers.removeIf(r -> r.observer.asBinder() == observer.asBinder());
    }

    private static void dispatch(Uri[] uris, IContentObserver source, boolean notifySelf,
                                 int flags, int user) {
        Map<IContentObserver, List<Uri>> batches = new LinkedHashMap<>();
        for (Registration r : observers) {
            if (source != null && !notifySelf && source.asBinder() == r.observer.asBinder()) continue;
            for (Uri uri : uris) {
                if (r.matches(uri, flags, user)) {
                    batches.computeIfAbsent(r.observer, k -> new ArrayList<>()).add(uri);
                }
            }
        }
        // Never hold the registry lock while invoking observers. They may unregister or
        // notify another URI synchronously, or post to their own Handler.
        for (Map.Entry<IContentObserver, List<Uri>> batch : batches.entrySet()) {
            IContentObserver target = batch.getKey();
            boolean self = source != null && source.asBinder() == target.asBinder();
            try {
                target.onChangeEtc(self, batch.getValue().toArray(new Uri[0]), flags, user);
            } catch (RemoteException dead) {
                unregister(target);
            }
        }
    }

    static void clear() {
        observers.clear();
    }
}
