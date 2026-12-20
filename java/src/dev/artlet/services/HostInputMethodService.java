package dev.artlet.services;

import android.os.IBinder;
import android.os.IInterface;
import android.os.RemoteException;

import com.android.internal.inputmethod.IInputMethodClient;
import com.android.internal.inputmethod.InputBindResult;

import java.lang.reflect.Method;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** Local IME clients. Text editing itself goes through SDL and HostViewRoot's InputConnection. */
final class HostInputMethodService {
    private static final Map<IBinder, Client> clients = new HashMap<>();
    private static Client focused;

    private HostInputMethodService() {}

    private static final class Client implements IBinder.DeathRecipient {
        final IInputMethodClient callback;
        final IInterface fallback;
        final int displayId;

        Client(IInputMethodClient callback, IInterface fallback, int displayId) {
            this.callback = callback;
            this.fallback = fallback;
            this.displayId = displayId;
        }

        @Override public void binderDied() {
            synchronized (clients) {
                clients.remove(callback.asBinder(), this);
                if (focused == this) focused = null;
            }
        }
    }

    static Object invoke(Object proxy, Method method, Object[] args) throws ReflectiveOperationException,
            RemoteException {
        switch (method.getName()) {
            case "addClient":
                add((IInputMethodClient) args[0], (IInterface) args[1], (int) args[2]);
                return null;
            case "startInputOrWindowGainedFocus":
                // Android 17 uses a sequenced, asynchronous reply even with no Android IME.
                start((IInputMethodClient) args[1], args[6] != null, (int) args[args.length - 1]);
                return null;
            case "getEnabledInputMethodList":
            case "getInputMethodList":
            case "getEnabledInputMethodSubtypeList":
                return method.getReturnType().getMethod("create", List.class)
                        .invoke(null, Collections.emptyList());
            case "getLastInputMethodSubtype":
            case "getCurrentInputMethodSubtype":
            case "getCurrentInputMethodInfoAsUser":
                return null;
            case "isImeTraceEnabled":
            case "isStylusHandwritingAvailableAsUser":
                return false;
            default:
                return HostServiceRegistry.UNHANDLED;
        }
    }

    private static void add(IInputMethodClient callback, IInterface fallback, int displayId)
            throws RemoteException {
        IBinder token = callback.asBinder();
        synchronized (clients) {
            Client previous = clients.get(token);
            if (previous != null && previous.displayId == displayId && previous.fallback == fallback) return;
            for (Client other : clients.values()) {
                if (other != previous && other.displayId == displayId) {
                    throw new SecurityException("Input method client already registered on display " + displayId);
                }
            }
            Client next = new Client(callback, fallback, displayId);
            token.linkToDeath(next, 0);
            clients.put(token, next);
            if (previous != null) {
                token.unlinkToDeath(previous, 0);
                if (focused == previous) focused = null;
            }
        }
    }

    private static void start(IInputMethodClient callback, boolean hasEditor, int sequence)
            throws RemoteException {
        Client current, previous;
        synchronized (clients) {
            current = clients.get(callback.asBinder());
            if (current == null) throw new IllegalArgumentException("Unregistered input method client");
            previous = focused;
            focused = current;
        }
        // The actual InputMethodManager client posts these callbacks to its own Handler.
        if (previous != current) {
            if (previous != null) {
                try {
                    previous.callback.setActive(false, false);
                } catch (RemoteException dead) {
                    previous.binderDied();
                }
            }
            current.callback.setActive(true, false);
        }
        current.callback.onStartInputResult(hasEditor ? InputBindResult.NO_IME : InputBindResult.NO_EDITOR,
                sequence);
    }

    static void clear() {
        synchronized (clients) {
            clients.forEach((token, client) -> token.unlinkToDeath(client, 0));
            clients.clear();
            focused = null;
        }
    }
}
