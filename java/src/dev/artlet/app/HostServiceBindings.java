package dev.artlet.app;

import android.app.Service;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.os.Binder;
import android.os.IBinder;

import dev.artlet.bootstrap.ArtletBootstrap;
import dev.artlet.services.TelemetryLog;
import dev.artlet.window.HostContext;
import dev.artlet.window.HostWindowManager;

import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.Executor;

/**
 * Explicit, in-process started and bound services. Requests may come from worker threads.
 * Queue them in order, and touch Services only on the Android main thread.
 */
public final class HostServiceBindings {
    private final ArtletProcess process;
    private final List<Client> clients = new ArrayList<>(); // guarded by this
    // Android registers a dispatcher before resolving a service. A failed bind still
    // requires a matching unbind, but must not participate in service lifetimes.
    private final Map<HostContext, IdentityHashMap<ServiceConnection, Boolean>> failedBinds =
            new IdentityHashMap<>();
    private final Map<ComponentName, Record> running = new HashMap<>(); // main thread
    // A stop can race queued starts from other threads. Reserve IDs before
    // returning to the caller and serialize all actual callbacks on the Looper.
    private final Map<ComponentName, Requests> requests = new HashMap<>(); // guarded by this
    private volatile boolean closed;

    private static final class Requests {
        IBinder token;
        int lastId;
        boolean started;
    }

    private static final class Client {
        final HostContext owner;
        final ServiceConnection connection;
        final Intent.FilterComparison filter;
        final Executor executor;
        volatile boolean cancelled;
        Binding binding;

        Client(HostContext owner, ServiceConnection connection, Intent intent, Executor executor) {
            this.owner = owner;
            this.connection = connection;
            this.filter = new Intent.FilterComparison(new Intent(intent));
            this.executor = executor;
        }
    }

    private static final class Binding {
        final Intent intent;
        final IBinder binder;
        int clients;
        boolean rebind;

        Binding(Intent intent, IBinder binder) {
            this.intent = intent;
            this.binder = binder;
        }
    }

    private static final class Record {
        final Service service;
        final HostContext context;
        final Map<Intent.FilterComparison, Binding> bindings = new HashMap<>();
        int clients;
        boolean started;

        Record(Service service, HostContext context) {
            this.service = service;
            this.context = context;
        }
    }

    HostServiceBindings(ArtletProcess process) {
        this.process = process;
    }

    private ComponentName resolve(Intent intent) {
        ComponentName name = intent.getComponent();
        if (name == null || !process.deviceState.packageName.equals(name.getPackageName())) return null;
        ServiceInfo info;
        try {
            info = process.packageManager.getServiceInfo(name, 0);
        } catch (PackageManager.NameNotFoundException e) {
            return null;
        }
        if (!info.enabled || !info.applicationInfo.enabled
                || !Objects.equals(info.processName, info.applicationInfo.processName)
                || (info.flags & (ServiceInfo.FLAG_ISOLATED_PROCESS | ServiceInfo.FLAG_EXTERNAL_SERVICE)) != 0) {
            return null;
        }
        return name;
    }

    public ComponentName start(Intent intent) {
        ComponentName name = resolve(intent);
        TelemetryLog.record(name == null ? TelemetryLog.Tier.MISSING_SERVICE : TelemetryLog.Tier.HANDLED,
                "HostServiceBindings", "resolve");
        if (name == null) return null;
        Intent copy = new Intent(intent);
        synchronized (this) {
            if (closed) return null;
            Requests state = requests.computeIfAbsent(name, key -> new Requests());
            int next = state.lastId + 1;
            int id = next > 0 ? next : 1;
            if (!process.mainHandler.post(() -> deliverStart(name, copy, id))) return null;
            state.lastId = id;
            state.started = true;
        }
        return name;
    }

    private void deliverStart(ComponentName name, Intent intent, int id) {
        if (closed) return;
        Record record = running.get(name);
        try {
            if (record == null) record = create(name, intent);
            record.started = true;
            record.service.onStartCommand(intent, 0, id);
        } catch (Throwable t) {
            ArtletBootstrap.reportUncaughtError("startService:" + name, t);
            synchronized (this) {
                Requests state = requests.get(name);
                if (state != null && state.lastId == id) state.started = false;
            }
            if (record != null) finishStart(name, record);
        }
    }

    public boolean stop(Intent intent) {
        return stop(intent.getComponent(), null, -1);
    }

    synchronized boolean stop(ComponentName name, IBinder token, int id) {
        Requests state = requests.get(name);
        if (closed || state == null || !state.started || (token != null && state.token != token)
                || (id >= 0 && id != state.lastId)) return false;
        if (!process.mainHandler.post(() -> {
            Record record = running.get(name);
            if (record != null) finishStart(name, record);
        })) return false;
        // A bound service survives a stop. Never recycle its previous start IDs.
        state.started = false;
        return true;
    }

    private void finishStart(ComponentName name, Record record) {
        record.started = false;
        if (record.clients == 0) destroy(name, record);
    }

    public boolean bind(HostContext owner, Intent intent, ServiceConnection connection,
                        long flags, Executor executor) {
        Objects.requireNonNull(connection);
        Objects.requireNonNull(executor);
        ComponentName name = resolve(intent);
        TelemetryLog.record(name == null ? TelemetryLog.Tier.MISSING_SERVICE : TelemetryLog.Tier.HANDLED,
                "HostServiceBindings", "resolve");
        synchronized (this) {
            if (closed) return false;
            if (name == null) return failedBind(owner, connection);
            Client client = new Client(owner, connection, intent, executor);
            Requests state = requests.get(name);
            boolean requested = state != null && state.started;
            for (Client existing : clients) {
                if (!name.equals(existing.filter.getIntent().getComponent())) continue;
                requested = true;
                if (existing.owner == owner && existing.connection == connection
                        && existing.filter.equals(client.filter)) return true;
            }
            if (!requested && (flags & Context.BIND_AUTO_CREATE) == 0) {
                return failedBind(owner, connection);
            }
            clients.add(client);
            if (process.mainHandler.post(() -> connect(client))) return true;
            clients.remove(client);
            return failedBind(owner, connection);
        }
    }

    private boolean failedBind(HostContext owner, ServiceConnection connection) {
        failedBinds.computeIfAbsent(owner, key -> new IdentityHashMap<>()).put(connection, true);
        return false;
    }

    private Record create(ComponentName name, Intent intent) throws ReflectiveOperationException {
        HostContext context = process.componentContext(new HostWindowManager(process.deviceState),
                process.manifest.effectiveThemeResId());
        Service service = process.appComponentFactory.instantiateService(
                process.appClassLoader, name.getClassName(), intent);
        Method attach = Service.class.getMethod("attach", Context.class,
                Class.forName("android.app.ActivityThread"), String.class, IBinder.class,
                android.app.Application.class, Object.class);
        Object manager = android.app.ActivityManager.class.getMethod("getService").invoke(null);
        IBinder token = new Binder();
        attach.invoke(service, context, process.activityThread, name.getClassName(), token,
                process.application, manager);
        synchronized (this) {
            requests.computeIfAbsent(name, key -> new Requests()).token = token;
        }
        try {
            service.onCreate();
        } catch (Throwable t) {
            synchronized (this) {
                requests.get(name).token = null;
            }
            release(context);
            throw t;
        }
        Record record = new Record(service, context);
        running.put(name, record);
        return record;
    }

    private void connect(Client client) {
        if (client.cancelled) return;
        Intent intent = client.filter.getIntent();
        ComponentName name = intent.getComponent();
        Record record = running.get(name);
        try {
            if (record == null) record = create(name, intent);
            Binding binding = record.bindings.get(client.filter);
            if (binding == null) {
                binding = new Binding(intent, record.service.onBind(new Intent(intent)));
                record.bindings.put(client.filter, binding);
            } else if (binding.clients == 0 && binding.rebind) {
                record.service.onRebind(new Intent(intent));
                binding.rebind = false;
            }
            binding.clients++;
            record.clients++;
            client.binding = binding;
            IBinder binder = binding.binder;
            client.executor.execute(() -> {
                if (client.cancelled) return;
                if (binder == null) client.connection.onNullBinding(name);
                else client.connection.onServiceConnected(name, binder);
            });
        } catch (Throwable t) {
            ArtletBootstrap.reportUncaughtError("bindService:" + name, t);
            synchronized (this) {
                client.cancelled = true;
                clients.remove(client);
            }
            if (client.binding != null) disconnect(client);
            else if (record != null && !record.started && record.clients == 0) destroy(name, record);
        }
    }

    public synchronized void unbind(HostContext owner, ServiceConnection connection) {
        if (!cancel(owner, Objects.requireNonNull(connection))) {
            throw new IllegalArgumentException("Service not registered for this context");
        }
    }

    synchronized void release(HostContext owner) {
        cancel(owner, null);
    }

    private boolean cancel(HostContext owner, ServiceConnection connection) {
        Map<ServiceConnection, Boolean> failed = failedBinds.get(owner);
        boolean rejected = failed != null && (connection == null || failed.remove(connection) != null);
        if (failed != null && (connection == null || failed.isEmpty())) failedBinds.remove(owner);
        return clients.removeIf(client -> {
            if (client.owner != owner || (connection != null && client.connection != connection)) {
                return false;
            }
            client.cancelled = true;
            process.mainHandler.post(() -> disconnect(client));
            return true;
        }) || rejected;
    }

    private void disconnect(Client client) {
        Binding binding = client.binding;
        if (binding == null) return;
        client.binding = null;
        ComponentName name = binding.intent.getComponent();
        Record record = running.get(name);
        if (record == null) return;
        record.clients--;
        if (--binding.clients == 0) unbind(record, binding);
        if (!record.started && record.clients == 0) destroy(name, record);
    }

    private void unbind(Record record, Binding binding) {
        try {
            binding.rebind = record.service.onUnbind(new Intent(binding.intent));
        } catch (Throwable t) {
            ArtletBootstrap.reportUncaughtError("service.onUnbind", t);
        }
    }

    private void destroy(ComponentName name, Record record) {
        running.remove(name);
        synchronized (this) {
            requests.get(name).token = null;
        }
        try {
            record.service.onDestroy();
        } catch (Throwable t) {
            ArtletBootstrap.reportUncaughtError("service.onDestroy", t);
        } finally {
            release(record.context);
        }
    }

    void shutdown() {
        synchronized (this) {
            closed = true;
            for (Client client : clients) client.cancelled = true;
            clients.clear();
            failedBinds.clear();
        }
        // The queue may quit before pending disconnect messages run.
        for (ComponentName name : new ArrayList<>(running.keySet())) {
            Record record = running.get(name);
            for (Binding binding : record.bindings.values()) {
                if (binding.clients > 0) unbind(record, binding);
            }
            destroy(name, record);
        }
        synchronized (this) {
            requests.clear();
        }
    }
}
