package dev.artlet.services;

import android.content.Context;
import android.content.Intent;
import android.location.Criteria;
import android.location.GnssCapabilities;
import android.location.Location;
import android.location.LocationManager;
import android.location.provider.ProviderProperties;
import android.os.Handler;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Looper;
import android.os.SystemClock;

import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;

import static dev.artlet.services.HostServiceRegistry.NO_OP;
import static dev.artlet.services.HostServiceRegistry.UNHANDLED;

/**
 * In-process android.location.ILocationManager backed exclusively by VirtualDeviceConfig.
 * Never touches host GPS or geolocation hardware; defaults to enabled providers with no fix.
 */
public final class HostLocationService {
    private static final class ListenerEntry {
        final String provider;
        final Object listener;

        ListenerEntry(String provider, Object listener) {
            this.provider = provider;
            this.listener = listener;
        }
    }

    private static volatile Boolean sEnabledOverride = null;
    private static final ConcurrentHashMap<Object, ListenerEntry> sListeners = new ConcurrentHashMap<>();

    private HostLocationService() {}

    public static void install(DeviceState state) throws Exception {
        sEnabledOverride = null;
        sListeners.clear();
        HostServiceRegistry.registerLocalAidlService(
                Context.LOCATION_SERVICE, "android.location.ILocationManager", HostLocationService::invoke);
        VirtualDeviceConfig.addReloadListener(HostLocationService::onConfigReloaded);
    }

    public static void clear() {
        sEnabledOverride = null;
        sListeners.clear();
    }

    private static VirtualDeviceConfig.LocationConfig cfg() {
        return VirtualDeviceConfig.get().location;
    }

    private static boolean isEffectivelyEnabled(VirtualDeviceConfig.LocationConfig c) {
        if (!c.supported) return false;
        Boolean ov = sEnabledOverride;
        return ov != null ? ov : c.enabled;
    }

    private static boolean hasProvider(VirtualDeviceConfig.LocationConfig c, String provider) {
        return c.supported && provider != null && c.providers.contains(provider);
    }

    private static boolean isProviderEnabled(VirtualDeviceConfig.LocationConfig c, String provider) {
        return isEffectivelyEnabled(c) && hasProvider(c, provider);
    }

    private static void onConfigReloaded(VirtualDeviceConfig.Snapshot prev,
                                         VirtualDeviceConfig.Snapshot next) {
        boolean wasEnabled = isEffectivelyEnabled(prev.location);
        sEnabledOverride = null;
        VirtualDeviceConfig.LocationConfig nc = next.location;
        boolean nowEnabled = isEffectivelyEnabled(nc);

        if (wasEnabled != nowEnabled) {
            broadcastLocationModeChanged(nowEnabled);
            notifyProviderEnabledChanged(nowEnabled);
        }
        if (nowEnabled && nc.hasFix && !sListeners.isEmpty()) {
            deliverFixToAllListeners(nc);
        }
    }

    static Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        VirtualDeviceConfig.LocationConfig c = cfg();

        switch (name) {
            case "getAllProviders":
                return c.supported ? new ArrayList<>(c.providers) : Collections.emptyList();

            case "getProviders": {
                boolean enabledOnly = args != null && args.length >= 2 && Boolean.TRUE.equals(args[1]);
                if (!c.supported || (enabledOnly && !isEffectivelyEnabled(c))) {
                    return Collections.emptyList();
                }
                return new ArrayList<>(c.providers);
            }

            case "hasProvider": {
                String provider = (args != null && args.length >= 1 && args[0] instanceof String)
                        ? (String) args[0] : null;
                return hasProvider(c, provider);
            }

            case "getBestProvider": {
                boolean enabledOnly = args != null && args.length >= 2 && Boolean.TRUE.equals(args[1]);
                if (!c.supported || (enabledOnly && !isEffectivelyEnabled(c))) {
                    return null;
                }
                Criteria criteria = (args != null && args.length >= 1 && args[0] instanceof Criteria)
                        ? (Criteria) args[0] : null;
                return chooseBestProvider(c, criteria);
            }

            case "getProviderProperties": {
                String provider = (args != null && args.length >= 1 && args[0] instanceof String)
                        ? (String) args[0] : null;
                return buildProviderProperties(c, provider);
            }

            case "isLocationEnabledForUser":
                return isEffectivelyEnabled(c);

            case "setLocationEnabledForUser": {
                boolean target = args != null && args.length >= 1 && Boolean.TRUE.equals(args[0]);
                boolean prev = isEffectivelyEnabled(c);
                sEnabledOverride = target;
                if (prev != target) {
                    broadcastLocationModeChanged(target);
                    notifyProviderEnabledChanged(target);
                }
                return null;
            }

            case "isProviderEnabledForUser": {
                String provider = (args != null && args.length >= 1 && args[0] instanceof String)
                        ? (String) args[0] : null;
                return isProviderEnabled(c, provider);
            }

            case "getLastLocation": {
                String provider = (args != null && args.length >= 1 && args[0] instanceof String)
                        ? (String) args[0] : null;
                if (!isProviderEnabled(c, provider) || !c.hasFix) {
                    return null;
                }
                return buildLocation(c, provider);
            }

            case "getCurrentLocation": {
                String provider = (args != null && args.length >= 1 && args[0] instanceof String)
                        ? (String) args[0] : null;
                Object callback = (args != null && args.length >= 3) ? args[2] : null;
                return handleGetCurrentLocation(c, provider, callback);
            }

            case "registerLocationListener": {
                String provider = (args != null && args.length >= 1 && args[0] instanceof String)
                        ? (String) args[0] : LocationManager.GPS_PROVIDER;
                Object listener = (args != null && args.length >= 3) ? args[2] : null;
                if (listener != null) {
                    sListeners.put(listenerKey(listener), new ListenerEntry(provider, listener));
                    if (isProviderEnabled(c, provider) && c.hasFix) {
                        Location loc = buildLocation(c, provider);
                        postOnMain(() -> deliverLocationToListener(listener, loc));
                    }
                }
                return null;
            }

            case "unregisterLocationListener": {
                Object listener = (args != null && args.length >= 1) ? args[0] : null;
                if (listener != null) {
                    sListeners.remove(listenerKey(listener));
                }
                return null;
            }

            case "requestListenerFlush": {
                Object listener = (args != null && args.length >= 2) ? args[1] : null;
                int reqCode = (args != null && args.length >= 3 && args[2] instanceof Integer)
                        ? (Integer) args[2] : 0;
                if (listener != null) {
                    postOnMain(() -> deliverFlushComplete(listener, reqCode));
                }
                return null;
            }

            case "getGnssYearOfHardware":
                return c.supported ? 2024 : 0;

            case "getGnssHardwareModelName":
                return c.supported ? "Artlet Virtual GNSS" : null;

            case "getGnssCapabilities":
                return new GnssCapabilities.Builder().build();

            case "getGnssBatchSize":
                return 0;

            case "isGeocodeAvailable":
                return Boolean.FALSE;

            case "getProviderPackages":
                return Collections.emptyList();

            case "isProviderPackage":
            case "isAdasGnssLocationEnabledForUser":
            case "isAutomotiveGnssSuspended":
            case "isExtraLocationControllerPackageEnabled":
                return Boolean.FALSE;

            case "registerGnssStatusCallback":
            case "unregisterGnssStatusCallback":
            case "registerGnssNmeaCallback":
            case "unregisterGnssNmeaCallback":
            case "addGnssMeasurementsListener":
            case "removeGnssMeasurementsListener":
            case "addGnssNavigationMessageListener":
            case "removeGnssNavigationMessageListener":
            case "addGnssAntennaInfoListener":
            case "removeGnssAntennaInfoListener":
            case "registerLocationPendingIntent":
            case "unregisterLocationPendingIntent":
            case "requestGeofence":
            case "removeGeofence":
            case "sendExtraCommand":
            case "flushGnssBatch":
            case "stopGnssBatch":
                return NO_OP;

            default:
                return UNHANDLED;
        }
    }

    private static String chooseBestProvider(VirtualDeviceConfig.LocationConfig c, Criteria criteria) {
        if (c.providers.isEmpty()) return null;
        if (criteria != null && criteria.getAccuracy() == Criteria.ACCURACY_FINE
                && c.providers.contains(LocationManager.GPS_PROVIDER)) {
            return LocationManager.GPS_PROVIDER;
        }
        if (c.providers.contains(LocationManager.FUSED_PROVIDER)) return LocationManager.FUSED_PROVIDER;
        if (c.providers.contains(LocationManager.GPS_PROVIDER)) return LocationManager.GPS_PROVIDER;
        if (c.providers.contains(LocationManager.NETWORK_PROVIDER)) return LocationManager.NETWORK_PROVIDER;
        return c.providers.get(0);
    }

    private static ProviderProperties buildProviderProperties(VirtualDeviceConfig.LocationConfig c,
                                                              String provider) {
        if (!hasProvider(c, provider)) return null;
        ProviderProperties.Builder b = new ProviderProperties.Builder();
        if (LocationManager.GPS_PROVIDER.equals(provider)) {
            b.setHasSatelliteRequirement(true)
                    .setHasAltitudeSupport(true)
                    .setHasSpeedSupport(true)
                    .setHasBearingSupport(true)
                    .setPowerUsage(ProviderProperties.POWER_USAGE_HIGH)
                    .setAccuracy(ProviderProperties.ACCURACY_FINE);
        } else if (LocationManager.NETWORK_PROVIDER.equals(provider)) {
            b.setHasNetworkRequirement(true)
                    .setPowerUsage(ProviderProperties.POWER_USAGE_LOW)
                    .setAccuracy(ProviderProperties.ACCURACY_COARSE);
        } else if (LocationManager.PASSIVE_PROVIDER.equals(provider)) {
            b.setPowerUsage(ProviderProperties.POWER_USAGE_LOW)
                    .setAccuracy(ProviderProperties.ACCURACY_COARSE);
        } else {
            b.setHasAltitudeSupport(true)
                    .setHasSpeedSupport(true)
                    .setHasBearingSupport(true)
                    .setPowerUsage(ProviderProperties.POWER_USAGE_MEDIUM)
                    .setAccuracy(ProviderProperties.ACCURACY_FINE);
        }
        return b.build();
    }

    private static Location buildLocation(VirtualDeviceConfig.LocationConfig c, String requestedProvider) {
        String provider = (requestedProvider != null && !requestedProvider.isEmpty())
                ? requestedProvider : c.provider;
        Location loc = new Location(provider);
        loc.setLatitude(c.latitude);
        loc.setLongitude(c.longitude);
        loc.setAccuracy(c.accuracy);
        if (c.hasAltitude) loc.setAltitude(c.altitude);
        if (c.hasSpeed) loc.setSpeed(c.speed);
        if (c.hasBearing) loc.setBearing(c.bearing);
        loc.setTime(System.currentTimeMillis());
        loc.setElapsedRealtimeNanos(SystemClock.elapsedRealtimeNanos());
        return loc;
    }

    private static Object handleGetCurrentLocation(VirtualDeviceConfig.LocationConfig c,
                                                   String provider,
                                                   Object callback) throws Exception {
        final AtomicBoolean cancelled = new AtomicBoolean(false);
        Object signal = HostServiceRegistry.createLocalAidlInterface(
                "android.os.ICancellationSignal",
                (p, m, a) -> {
                    if ("cancel".equals(m.getName())) {
                        cancelled.set(true);
                        return null;
                    }
                    return UNHANDLED;
                });

        final Location loc = (isProviderEnabled(c, provider) && c.hasFix)
                ? buildLocation(c, provider) : null;
        if (callback != null) {
            postOnMain(() -> {
                if (cancelled.get()) return;
                try {
                    Method onLoc = callback.getClass().getMethod("onLocation", Location.class);
                    onLoc.setAccessible(true);
                    onLoc.invoke(callback, loc);
                } catch (Throwable t) {
                    System.err.println("[Artlet][Location] getCurrentLocation callback failed: " + t);
                }
            });
        }
        return signal;
    }

    private static void deliverFixToAllListeners(VirtualDeviceConfig.LocationConfig c) {
        for (Map.Entry<Object, ListenerEntry> e : sListeners.entrySet()) {
            ListenerEntry entry = e.getValue();
            if (!hasProvider(c, entry.provider)) continue;
            Location loc = buildLocation(c, entry.provider);
            postOnMain(() -> deliverLocationToListener(entry.listener, loc));
        }
    }

    private static void deliverLocationToListener(Object listener, Location loc) {
        try {
            Class<?> remoteCbCls = Class.forName("android.os.IRemoteCallback");
            Method m = listener.getClass().getMethod("onLocationChanged", List.class, remoteCbCls);
            m.setAccessible(true);
            m.invoke(listener, Collections.singletonList(loc), null);
        } catch (Throwable t) {
            System.err.println("[Artlet][Location] onLocationChanged delivery failed: " + t);
        }
    }

    private static void deliverFlushComplete(Object listener, int reqCode) {
        try {
            Method m = listener.getClass().getMethod("onFlushComplete", int.class);
            m.setAccessible(true);
            m.invoke(listener, reqCode);
        } catch (Throwable ignored) {
            // Best-effort flush completion.
        }
    }

    private static void notifyProviderEnabledChanged(boolean enabled) {
        for (ListenerEntry entry : sListeners.values()) {
            postOnMain(() -> {
                try {
                    Method m = entry.listener.getClass().getMethod(
                            "onProviderEnabledChanged", String.class, boolean.class);
                    m.setAccessible(true);
                    m.invoke(entry.listener, entry.provider, enabled);
                } catch (Throwable ignored) {
                    // Best-effort state notification.
                }
            });
        }
    }

    private static Object listenerKey(Object listener) {
        if (listener instanceof IInterface) {
            IBinder b = ((IInterface) listener).asBinder();
            if (b != null) return b;
        }
        return System.identityHashCode(listener);
    }

    private static void postOnMain(Runnable task) {
        Looper main = Looper.getMainLooper();
        if (main != null) {
            new Handler(main).post(task);
        } else {
            task.run();
        }
    }

    private static void broadcastLocationModeChanged(boolean enabled) {
        HostServiceRegistry.ActivityManagerBridge am = HostServiceRegistry.getActivityManagerBridge();
        Context ctx = am != null ? am.applicationContext() : null;
        if (ctx == null) return;
        Intent modeIntent = new Intent(LocationManager.MODE_CHANGED_ACTION);
        modeIntent.putExtra(LocationManager.EXTRA_LOCATION_ENABLED, enabled);
        ctx.sendBroadcast(modeIntent);
        ctx.sendBroadcast(new Intent(LocationManager.PROVIDERS_CHANGED_ACTION));
    }
}
