package dev.artlet.services;

import android.content.Context;
import android.content.Intent;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkInfo;
import android.net.NetworkRequest;
import android.os.Bundle;
import android.os.Message;
import android.os.Messenger;
import android.system.ErrnoException;
import android.system.GaiException;
import android.system.OsConstants;
import android.system.StructAddrinfo;

import libcore.io.ForwardingOs;
import libcore.io.Libcore;
import libcore.io.Os;

import java.io.FileDescriptor;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.SocketAddress;
import java.net.SocketException;
import java.nio.ByteBuffer;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

/**
 * In-process Android ConnectivityManager service facade + Libcore.os network interceptor.
 *
 * Provides:
 *   1. Authentic ConnectivityManager / NetworkCapabilities / LinkProperties / NetworkInfo /
 *      NetworkCallback delivery via Messenger (supporting Coil RealNetworkObserver and apps).
 *   2. Deterministic Agent network control (`ctl network offline|online|latency <ms>`) that
 *      updates ConnectivityManager state, dispatches onLost/onAvailable callbacks + broadcasts,
 *      and enforces real offline failure (EAI_NODATA / ENETUNREACH) and simulated latency on
 *      IPv4/IPv6 sockets without requiring root, iptables, or AOSP patches.
 */
public final class HostNetworkController {
    // Matches ConnectivityManager.CALLBACK_* in Android 17.
    private static final int CALLBACK_AVAILABLE = 2;
    private static final int CALLBACK_LOST = 4;

    private static final class Registration {
        final NetworkRequest request;
        final Messenger messenger;
        boolean deliveredAvailable;

        Registration(NetworkRequest request, Messenger messenger) {
            this.request = request;
            this.messenger = messenger;
        }
    }

    // Serialize request registration, removal, network transitions and enqueueing
    // of Messenger callbacks. A request must observe each transition exactly once.
    private static int sNextNetId = 100;
    private static volatile int sActiveNetId = 100;
    private static int sNextRequestId = 1;
    private static final Map<Integer, Registration> sRegistrations = new HashMap<>();
    private static boolean sInstalled;
    private static volatile boolean sOnline = true;
    private static volatile int sLatencyMs = 0;
    private static volatile Network sActiveNetwork;
    private static volatile NetworkCapabilities sActiveCapabilities;
    private static volatile Context sBroadcastContext;

    private HostNetworkController() {}

    public static synchronized void install() {
        if (sInstalled) {
            return;
        }
        sActiveNetId = sNextNetId;
        sActiveNetwork = createNetwork(sActiveNetId);
        sActiveCapabilities = createDefaultWifiCapabilities();
        installNetworkOsInterceptor();
        sInstalled = true;
    }

    public static void setBroadcastContext(Context ctx) {
        sBroadcastContext = ctx;
    }

    public static boolean isOnline() {
        return sOnline;
    }

    public static int getLatencyMs() {
        return sLatencyMs;
    }

    public static int getActiveNetId() {
        return sOnline ? sActiveNetId : -1;
    }

    public static String getTransport() {
        return sOnline ? "wifi" : "none";
    }

    /**
     * Reconfigures live network state from C++ ControlServer (`ctl network ...`).
     * onlineMode: -1 = unchanged, 0 = offline, 1 = online.
     * latencyMs:  -1 = unchanged, >= 0 = simulated RTT latency in milliseconds.
     */
    public static synchronized String configure(int onlineMode, int latencyMs) {
        if (!sInstalled) install();
        if (latencyMs >= 0) sLatencyMs = Math.min(latencyMs, 30_000);
        if (onlineMode == 0 && sOnline) {
            Network lost = sActiveNetwork;
            sActiveNetwork = null;
            sOnline = false;
            for (Registration reg : sRegistrations.values()) {
                if (reg.deliveredAvailable) {
                    reg.deliveredAvailable = false;
                    sendLost(reg, lost);
                }
            }
            dispatchConnectivityBroadcast();
        } else if (onlineMode == 1 && !sOnline) {
            sActiveNetId = ++sNextNetId;
            sActiveNetwork = createNetwork(sActiveNetId);
            sOnline = true;
            for (Registration reg : sRegistrations.values()) notifyIfAvailable(reg);
            dispatchConnectivityBroadcast();
        }
        return (sOnline ? "1" : "0") + ":" + sLatencyMs + ":" + getTransport();
    }

    private static void notifyIfAvailable(Registration reg) {
        if (sOnline && reg.request.canBeSatisfiedBy(sActiveCapabilities)) {
            reg.deliveredAvailable = true;
            sendAvailable(reg, sActiveNetwork, sActiveCapabilities, createDefaultLinkProperties());
        }
    }

    /**
     * AIDL handler for ServiceManager "connectivity" (android.net.IConnectivityManager).
     */
    public static synchronized Object handleConnectivityServiceCall(Object proxy, Method method, Object[] args) {
        String name = method.getName();
        if ("getActiveNetwork".equals(name) || "getActiveNetworkForUid".equals(name)) {
            return sOnline ? sActiveNetwork : null;
        }
        if ("getAllNetworks".equals(name)) {
            Network net = sOnline ? sActiveNetwork : null;
            return net != null ? new Network[]{net} : new Network[0];
        }
        if ("getNetworkCapabilities".equals(name)) {
            return sOnline && sActiveNetwork.equals(args[0])
                    ? new NetworkCapabilities(sActiveCapabilities) : null;
        }
        if ("getLinkProperties".equals(name) || "getLinkPropertiesForType".equals(name)) {
            // Never return the properties of a replacement network for a stale handle.
            boolean match = "getLinkProperties".equals(name)
                    ? sOnline && sActiveNetwork.equals(args[0])
                    : sOnline && (int) args[0] == ConnectivityManager.TYPE_WIFI;
            return match ? createDefaultLinkProperties() : null;
        }
        if ("getActiveLinkProperties".equals(name)) {
            return sOnline ? createDefaultLinkProperties() : null;
        }
        if ("getNetworkInfo".equals(name)) {
            return (int) args[0] == ConnectivityManager.TYPE_WIFI ? createNetworkInfo(sOnline) : null;
        }
        if ("getNetworkInfoForUid".equals(name)) {
            return sOnline && sActiveNetwork.equals(args[0]) ? createNetworkInfo(true) : null;
        }
        if ("getActiveNetworkInfo".equals(name) || "getActiveNetworkInfoForUid".equals(name)) {
            return sOnline ? createNetworkInfo(true) : null;
        }
        if ("getAllNetworkInfo".equals(name)) {
            return sOnline ? new NetworkInfo[]{createNetworkInfo(true)} : new NetworkInfo[0];
        }
        if ("isActiveNetworkMetered".equals(name)) {
            return Boolean.FALSE;
        }
        if ("listenForNetwork".equals(name)) {
            return handleRegisterCallback(args, true);
        }
        if ("requestNetwork".equals(name)) {
            return handleRegisterCallback(args, false);
        }
        if ("releaseNetworkRequest".equals(name)) {
            if (args != null && args.length > 0 && args[0] instanceof NetworkRequest) {
                int rid = extractRequestId((NetworkRequest) args[0]);
                if (rid >= 0) {
                    sRegistrations.remove(rid);
                }
            }
            return null;
        }
        return HostServiceRegistry.UNHANDLED;
    }

    private static NetworkRequest handleRegisterCallback(Object[] args, boolean isListen) {
        NetworkCapabilities need = null;
        Messenger messenger = null;
        int legacyType = -1;  // ConnectivityManager.TYPE_NONE
        int reqTypeOrdinal = -1;

        if (args != null) {
            for (int i = 0; i < args.length; i++) {
                Object a = args[i];
                if (need == null && a instanceof NetworkCapabilities) {
                    need = (NetworkCapabilities) a;
                } else if (messenger == null && a instanceof Messenger) {
                    messenger = (Messenger) a;
                }
            }
            if (!isListen && args.length >= 7) {
                if (args[2] instanceof Integer) reqTypeOrdinal = (Integer) args[2];
                if (args[6] instanceof Integer) legacyType = (Integer) args[6];
            }
        }

        int rid = sNextRequestId++;
        NetworkCapabilities reqCaps = need != null ? new NetworkCapabilities(need) : new NetworkCapabilities();
        NetworkRequest req = createNetworkRequest(reqCaps, legacyType, rid, isListen, reqTypeOrdinal);
        if (req == null) {
            return null;
        }

        if (messenger != null) {
            Registration reg = new Registration(req, messenger);
            sRegistrations.put(rid, reg);
            notifyIfAvailable(reg);
        }
        return req;
    }

    private static void sendAvailable(Registration reg,
                                      Network net,
                                      NetworkCapabilities caps,
                                      LinkProperties lp) {
        try {
            Message msg = Message.obtain(null, CALLBACK_AVAILABLE, 0, 0);
            Bundle data = new Bundle();
            data.putParcelable(NetworkRequest.class.getSimpleName(), reg.request);
            data.putParcelable(Network.class.getSimpleName(), net);
            data.putParcelable(NetworkCapabilities.class.getSimpleName(), new NetworkCapabilities(caps));
            data.putParcelable(LinkProperties.class.getSimpleName(), lp);
            msg.setData(data);
            reg.messenger.send(msg);
        } catch (Throwable t) {
            System.err.println("[Artlet][Connectivity] Failed to deliver onAvailable: " + t);
        }
    }

    private static void sendLost(Registration reg, Network net) {
        try {
            Message msg = Message.obtain(null, CALLBACK_LOST, 0, 0);
            Bundle data = new Bundle();
            data.putParcelable(NetworkRequest.class.getSimpleName(), reg.request);
            data.putParcelable(Network.class.getSimpleName(), net);
            msg.setData(data);
            reg.messenger.send(msg);
        } catch (Throwable t) {
            System.err.println("[Artlet][Connectivity] Failed to deliver onLost: " + t);
        }
    }

    @SuppressWarnings("deprecation")
    private static void dispatchConnectivityBroadcast() {
        Context ctx = sBroadcastContext;
        if (ctx == null) return;
        try {
            Intent intent = new Intent(ConnectivityManager.CONNECTIVITY_ACTION);
            intent.putExtra(ConnectivityManager.EXTRA_NO_CONNECTIVITY, !sOnline);
            ctx.sendBroadcast(intent);
        } catch (Throwable ignored) {
            // Best-effort legacy broadcast.
        }
    }

    private static Network createNetwork(int netId) {
        try {
            Constructor<Network> ctor = Network.class.getDeclaredConstructor(int.class);
            ctor.setAccessible(true);
            return ctor.newInstance(netId);
        } catch (Throwable t) {
            throw new RuntimeException("Failed to instantiate android.net.Network", t);
        }
    }

    private static NetworkCapabilities createDefaultWifiCapabilities() {
        NetworkCapabilities nc = new NetworkCapabilities();
        try {
            Method addTransport = NetworkCapabilities.class.getDeclaredMethod("addTransportType", int.class);
            addTransport.setAccessible(true);
            addTransport.invoke(nc, NetworkCapabilities.TRANSPORT_WIFI);

            Method addCap = NetworkCapabilities.class.getDeclaredMethod("addCapability", int.class);
            addCap.setAccessible(true);
            int[] caps = {
                    NetworkCapabilities.NET_CAPABILITY_INTERNET,
                    NetworkCapabilities.NET_CAPABILITY_VALIDATED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_METERED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_RESTRICTED,
                    NetworkCapabilities.NET_CAPABILITY_TRUSTED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_VPN,
                    NetworkCapabilities.NET_CAPABILITY_FOREGROUND,
                    NetworkCapabilities.NET_CAPABILITY_NOT_CONGESTED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED,
            };
            for (int c : caps) {
                addCap.invoke(nc, c);
            }

            Method setDown = NetworkCapabilities.class.getDeclaredMethod(
                    "setLinkDownstreamBandwidthKbps", int.class);
            setDown.setAccessible(true);
            setDown.invoke(nc, 100_000);

            Method setUp = NetworkCapabilities.class.getDeclaredMethod(
                    "setLinkUpstreamBandwidthKbps", int.class);
            setUp.setAccessible(true);
            setUp.invoke(nc, 50_000);
        } catch (Throwable t) {
            System.err.println("[Artlet][Connectivity] Warning building NetworkCapabilities: " + t);
        }
        return nc;
    }

    private static LinkProperties createDefaultLinkProperties() {
        LinkProperties lp = new LinkProperties();
        lp.setInterfaceName("wlan0");
        try {
            Constructor<LinkAddress> laCtor = LinkAddress.class.getDeclaredConstructor(
                    InetAddress.class, int.class);
            laCtor.setAccessible(true);
            lp.setLinkAddresses(java.util.Collections.singletonList(
                    laCtor.newInstance(InetAddress.getByAddress(new byte[]{10, 0, 2, 15}), 24)));
            lp.setDnsServers(java.util.Collections.singletonList(
                    InetAddress.getByAddress(new byte[]{8, 8, 8, 8})));
        } catch (Throwable ignored) {
            // Optional fields.
        }
        return lp;
    }

    @SuppressWarnings("deprecation")
    private static NetworkInfo createNetworkInfo(boolean online) {
        try {
            Constructor<NetworkInfo> ctor = NetworkInfo.class.getDeclaredConstructor(
                    int.class, int.class, String.class, String.class);
            ctor.setAccessible(true);
            NetworkInfo info = ctor.newInstance(ConnectivityManager.TYPE_WIFI, 0, "WIFI", "");
            Method setAvail = NetworkInfo.class.getDeclaredMethod("setIsAvailable", boolean.class);
            setAvail.setAccessible(true);
            setAvail.invoke(info, online);

            Method setState = NetworkInfo.class.getDeclaredMethod(
                    "setDetailedState", NetworkInfo.DetailedState.class, String.class, String.class);
            setState.setAccessible(true);
            setState.invoke(
                    info,
                    online ? NetworkInfo.DetailedState.CONNECTED : NetworkInfo.DetailedState.DISCONNECTED,
                    online ? null : "offline",
                    online ? "\"ArtletWiFi\"" : null);
            return info;
        } catch (Throwable t) {
            return null;
        }
    }

    private static NetworkRequest createNetworkRequest(NetworkCapabilities nc,
                                                       int legacyType,
                                                       int requestId,
                                                       boolean isListen,
                                                       int reqTypeOrdinal) {
        try {
            Class<?> typeCls = Class.forName("android.net.NetworkRequest$Type");
            Object[] constants = typeCls.getEnumConstants();
            Object reqType = null;
            if (isListen) {
                for (Object c : constants) {
                    if ("LISTEN".equals(c.toString())) {
                        reqType = c;
                        break;
                    }
                }
            } else if (reqTypeOrdinal >= 0 && constants != null && reqTypeOrdinal < constants.length) {
                reqType = constants[reqTypeOrdinal];
            } else if (constants != null) {
                for (Object c : constants) {
                    if ("TRACK_DEFAULT".equals(c.toString())) {
                        reqType = c;
                        break;
                    }
                }
            }
            if (reqType == null && constants != null && constants.length > 0) {
                reqType = constants[0];
            }
            Constructor<NetworkRequest> ctor = NetworkRequest.class.getDeclaredConstructor(
                    NetworkCapabilities.class, int.class, int.class, typeCls);
            ctor.setAccessible(true);
            return ctor.newInstance(nc, legacyType, requestId, reqType);
        } catch (Throwable t) {
            System.err.println("[Artlet][Connectivity] Failed to construct NetworkRequest: " + t);
            return null;
        }
    }

    private static int extractRequestId(NetworkRequest req) {
        try {
            Field f = NetworkRequest.class.getDeclaredField("requestId");
            f.setAccessible(true);
            return f.getInt(req);
        } catch (Throwable t) {
            return -1;
        }
    }

    private static void installNetworkOsInterceptor() {
        try {
            Os current = Libcore.os;
            if (current != null && !(current instanceof HostNetworkOs)) {
                Libcore.os = new HostNetworkOs(current);
            }
        } catch (Throwable t) {
            System.err.println("[Artlet][Connectivity] Warning installing HostNetworkOs: " + t);
        }
    }

    /**
     * Lightweight ForwardingOs wrapper installed on Libcore.os to enforce Agent-controlled
     * offline mode and simulated latency exclusively on IPv4/IPv6 network traffic while leaving
     * file I/O, SQLite, and AF_UNIX sockets completely untouched.
     */
    private static final class HostNetworkOs extends ForwardingOs {
        private static final long BURST_WINDOW_NS = 40_000_000L;
        private final ConcurrentHashMap<Integer, Long> mLastDelayNsByFd = new ConcurrentHashMap<>();

        HostNetworkOs(Os delegate) {
            super(delegate);
        }

        private void sleepLatencyIfNeeded(FileDescriptor fd, boolean alwaysSleep) {
            int delayMs = sLatencyMs;
            if (delayMs <= 0) return;
            long now = System.nanoTime();
            int key = System.identityHashCode(fd);
            if (!alwaysSleep) {
                Long prev = mLastDelayNsByFd.get(key);
                if (prev != null && (now - prev) < BURST_WINDOW_NS) {
                    return;
                }
            }
            if (mLastDelayNsByFd.size() > 256) {
                mLastDelayNsByFd.clear();
            }
            mLastDelayNsByFd.put(key, now);
            try {
                Thread.sleep(delayMs);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }

        @Override
        public InetAddress[] android_getaddrinfo(String node, StructAddrinfo hints, int netId)
                throws GaiException {
            boolean numericOnly = hints != null && (hints.ai_flags & OsConstants.AI_NUMERICHOST) != 0;
            if (!numericOnly && !sOnline) {
                throw new GaiException("android_getaddrinfo", OsConstants.EAI_NODATA);
            }
            try {
                return super.android_getaddrinfo(node, hints, netId);
            } catch (GaiException failure) {
                // Darwin can attach EPERM to EAI_NONAME when the host is offline.
                // libcore interprets that errno as a missing Android INTERNET grant.
                Context context = sBroadcastContext;
                if (!numericOnly && failure.error == OsConstants.EAI_NONAME
                        && failure.getCause() instanceof ErrnoException
                        && ((ErrnoException) failure.getCause()).errno == OsConstants.EPERM
                        && context != null
                        && context.checkSelfPermission(android.Manifest.permission.INTERNET)
                                == android.content.pm.PackageManager.PERMISSION_GRANTED) {
                    throw new GaiException("android_getaddrinfo", OsConstants.EAI_NONAME);
                }
                throw failure;
            }
        }

        @Override
        public void connect(FileDescriptor fd, InetAddress address, int port)
                throws ErrnoException, SocketException {
            if (!sOnline) {
                throw new ErrnoException("connect", OsConstants.ENETUNREACH);
            }
            sleepLatencyIfNeeded(fd, true);
            if (!sOnline) throw new ErrnoException("connect", OsConstants.ENETUNREACH);
            super.connect(fd, address, port);
        }

        @Override
        public void connect(FileDescriptor fd, SocketAddress address)
                throws ErrnoException, SocketException {
            if (address instanceof InetSocketAddress) {
                if (!sOnline) {
                    throw new ErrnoException("connect", OsConstants.ENETUNREACH);
                }
                sleepLatencyIfNeeded(fd, true);
                if (!sOnline) throw new ErrnoException("connect", OsConstants.ENETUNREACH);
            }
            super.connect(fd, address);
        }

        @Override
        public int sendto(FileDescriptor fd, ByteBuffer buffer, int flags, InetAddress inetAddress, int port)
                throws ErrnoException, SocketException {
            if (!sOnline) {
                throw new ErrnoException("sendto", OsConstants.ENETUNREACH);
            }
            sleepLatencyIfNeeded(fd, false);
            return super.sendto(fd, buffer, flags, inetAddress, port);
        }

        @Override
        public int sendto(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
                          InetAddress inetAddress, int port) throws ErrnoException, SocketException {
            if (!sOnline) {
                throw new ErrnoException("sendto", OsConstants.ENETUNREACH);
            }
            sleepLatencyIfNeeded(fd, false);
            return super.sendto(fd, bytes, byteOffset, byteCount, flags, inetAddress, port);
        }

        @Override
        public int sendto(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
                          SocketAddress address) throws ErrnoException, SocketException {
            if (address == null || address instanceof InetSocketAddress) {
                if (!sOnline) {
                    throw new ErrnoException("sendto", OsConstants.ENETUNREACH);
                }
                sleepLatencyIfNeeded(fd, false);
            }
            return super.sendto(fd, bytes, byteOffset, byteCount, flags, address);
        }

        @Override
        public int recvfrom(FileDescriptor fd, ByteBuffer buffer, int flags, InetSocketAddress srcAddress)
                throws ErrnoException, SocketException {
            if (!sOnline) {
                throw new ErrnoException("recvfrom", OsConstants.ENETUNREACH);
            }
            return super.recvfrom(fd, buffer, flags, srcAddress);
        }

        @Override
        public int recvfrom(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
                            InetSocketAddress srcAddress) throws ErrnoException, SocketException {
            if (!sOnline) {
                throw new ErrnoException("recvfrom", OsConstants.ENETUNREACH);
            }
            return super.recvfrom(fd, bytes, byteOffset, byteCount, flags, srcAddress);
        }
    }
}
