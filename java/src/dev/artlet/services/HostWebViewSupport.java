package dev.artlet.services;

import android.content.pm.PackageManager;
import android.net.Uri;
import android.webkit.CookieManager;
import android.webkit.ValueCallback;
import android.webkit.WebView;

import java.lang.reflect.Field;
import java.lang.reflect.Proxy;

import dev.artlet.webview.HostCookieManager;
import dev.artlet.webview.WebEngineLoader;

/** Process-level Android services. Installing the provider never starts a browser. */
public final class HostWebViewSupport {
    public static final String DEFAULT_UA =
            "Mozilla/5.0 (Linux; Android 17; Artlet) AppleWebKit/537.36 "
            + "(KHTML, like Gecko) Chrome/134.0.0.0 Mobile Safari/537.36";

    private HostWebViewSupport() {}

    // Avoid resolving browser-only classes when an APK just queries the UA.
    private static final class Cookies {
        static final CookieManager INSTANCE = new HostCookieManager();
    }

    private static final class Services {
        static final WebViewServices INSTANCE = new WebViewServices(installed);
    }

    private static volatile WebEngineLoader installed;

    public static void shutdown() {
        WebEngineLoader loader = installed;
        if (loader != null) loader.shutdown();
    }

    public static void seedPackageInfo(PackageManager pm) {
        SystemWebView.seedPackageInfo(pm);
    }

    public static void install(DeviceState state) {
        try {
            Class<?> factoryCls = Class.forName("android.webkit.WebViewFactory");
            Field providerField = factoryCls.getDeclaredField("sProviderInstance");
            providerField.setAccessible(true);
            if (providerField.get(null) != null) {
                return;
            }

            Class<?> providerIface = Class.forName("android.webkit.WebViewFactoryProvider");
            Class<?> staticsIface = Class.forName("android.webkit.WebViewFactoryProvider$Statics");
            ClassLoader cl = providerIface.getClassLoader();

            if (SystemWebView.configured()) {
                SystemWebView.install(factoryCls, providerField, providerIface);
                return;
            }

            final Object staticsProxy = Proxy.newProxyInstance(cl, new Class<?>[]{staticsIface},
                    (proxy, method, args) -> {
                        String name = method.getName();
                        if ("getDefaultUserAgent".equals(name)) {
                            return DEFAULT_UA;
                        }
                        if ("getSafeBrowsingPrivacyPolicyUrl".equals(name)) {
                            return Uri.parse("https://policies.google.com/privacy");
                        }
                        if ("initSafeBrowsing".equals(name) || "setSafeBrowsingWhitelist".equals(name)) {
                            if (args != null && args.length >= 2 && args[1] instanceof ValueCallback) {
                                @SuppressWarnings("unchecked")
                                ValueCallback<Boolean> cb = (ValueCallback<Boolean>) args[1];
                                cb.onReceiveValue(Boolean.FALSE);
                            }
                            return null;
                        }
                        if ("clearClientCertPreferences".equals(name)) {
                            if (args != null && args.length >= 1 && args[0] instanceof Runnable) {
                                ((Runnable) args[0]).run();
                            }
                            return null;
                        }
                        TelemetryLog.invocation(TelemetryLog.Tier.STUB_DEFAULT, "webview", method);
                        return defaultReturn(method.getReturnType());
                    });

            final WebEngineLoader loader = new WebEngineLoader(state.hostWebViewDir(), state.logicalUid, state.packageName);
            installed = loader;

            Object factoryProvider = Proxy.newProxyInstance(cl, new Class<?>[]{providerIface},
                    (proxy, method, args) -> {
                        String name = method.getName();
                        if ("getStatics".equals(name)) {
                            return staticsProxy;
                        }
                        if ("getCookieManager".equals(name)) {
                            return Cookies.INSTANCE;
                        }
                        if ("getWebViewClassLoader".equals(name)) {
                            return HostWebViewSupport.class.getClassLoader();
                        }
                        if ("createWebView".equals(name)) {
                            return loader.createProvider(cl, (WebView) args[0], args[1]);
                        }
                        Object service = Services.INSTANCE.get(name);
                        if (service != null) return service;
                        TelemetryLog.invocation(TelemetryLog.Tier.STUB_DEFAULT, "webview", method);
                        return defaultReturn(method.getReturnType());
                    });

            providerField.set(null, factoryProvider);
        } catch (Throwable t) {
            System.err.println("[Artlet][WebView] Warning installing WebView provider: " + t);
        }
    }

    private static Object defaultReturn(Class<?> rt) {
        if (rt == void.class || rt == Void.class) return null;
        if (rt == boolean.class || rt == Boolean.class) return Boolean.FALSE;
        if (rt == int.class || rt == Integer.class) return 0;
        if (rt == long.class || rt == Long.class) return 0L;
        if (rt == float.class || rt == Float.class) return 0.0f;
        if (rt == double.class || rt == Double.class) return 0.0;
        if (rt == String.class) return "";
        return null;
    }
}
