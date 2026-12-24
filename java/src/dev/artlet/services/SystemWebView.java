package dev.artlet.services;

import android.app.Application;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.os.Build;
import android.view.View;
import android.webkit.WebView;
import dalvik.system.InMemoryDexClassLoader;
import dev.artlet.bootstrap.NativeBridge;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/** Loads the standalone Android WebView provider on the first WebView API call. */
final class SystemWebView implements InvocationHandler {
    static final File ARCHIVE = new File("/system/app/WebView/WebView.apk");
    private final Class<?> factory;
    private Object provider;
    private boolean loading;
    private Throwable failed;

    private static final boolean ENABLED = available();
    private static volatile PackageInfo sPackageInfo;
    private static volatile boolean sPackageInfoFailed;

    private static boolean available() {
        if (!"system".equals(System.getProperty("artlet.webview"))) return false;
        // The system alias exists only if the VFS accepted the launcher's plugin
        // root. Never load a provider from a writable application directory.
        if (!ARCHIVE.isFile()) {
            return unavailable("missing WebView APK in the trusted plugin directory");
        }
        if (Build.SUPPORTED_64_BIT_ABIS.length == 0) return unavailable("64-bit ABI required");
        String lib = "lib/" + Build.SUPPORTED_64_BIT_ABIS[0] + "/";
        if (!new File(ARCHIVE.getParentFile(), lib + "libwebviewchromium_plat_support.so").isFile())
            return unavailable("missing WebView drawing library for " + Build.SUPPORTED_64_BIT_ABIS[0]);
        try (ZipFile zip = new ZipFile(ARCHIVE)) {
            if (zip.getEntry(lib + "libwebviewchromium.so") == null)
                return unavailable("expected a standalone WebView APK for " + Build.SUPPORTED_64_BIT_ABIS[0]);
            Class<?> type = Class.forName("android.webkit.WebViewDelegate");
            Object delegate = type.getConstructor().newInstance();
            if ((Boolean) type.getMethod("isMultiProcessEnabled").invoke(delegate))
                return unavailable("Runtime Pack lacks single-process WebView support");
            return true;
        } catch (IOException | ReflectiveOperationException | LinkageError failure) {
            return unavailable(failure.getClass().getSimpleName());
        }
    }

    private static boolean unavailable(String reason) {
        System.err.println("[Artlet][WebView] " + reason + ", using the no-op provider");
        return false;
    }

    static boolean configured() { return ENABLED; }

    static boolean hasFeature() { return ENABLED && !sPackageInfoFailed; }

    static PackageInfo currentPackageInfo() { return sPackageInfo; }

    /**
     * Populates WebViewFactory.sPackageInfo from the already-indexed HostPackageManager
     * before app code runs. Early WebView.getCurrentWebViewPackage() calls then return
     * the provider metadata directly instead of falling through to WebViewUpdateManager
     * and SystemServiceRegistry, while Chromium DEX and native loading stays lazy.
     */
    static void seedPackageInfo(PackageManager pm) {
        if (!ENABLED || pm == null) return;
        try {
            PackageInfo info = resolvePackageInfo(pm);
            Class<?> factoryCls = Class.forName("android.webkit.WebViewFactory");
            setFactoryPackageInfo(factoryCls, info);
            sPackageInfo = info;
            sPackageInfoFailed = false;
        } catch (Throwable t) {
            sPackageInfoFailed = true;
            System.err.println("[Artlet][WebView] Warning seeding WebView package metadata: " + t);
        }
    }

    static void install(Class<?> factory, Field slot, Class<?> providerInterface) throws Exception {
        slot.set(null, Proxy.newProxyInstance(providerInterface.getClassLoader(),
                new Class<?>[]{providerInterface}, new SystemWebView(factory)));
    }

    private SystemWebView(Class<?> factory) {
        this.factory = factory;
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        try {
            Object result = method.invoke(get(), args);
            if ("createWebView".equals(method.getName()) && args[0] instanceof WebView) {
                WebView view = (WebView) args[0];
                // The framework assigns mProvider only after createWebView returns.
                // At attach time setLayerType can safely notify the real provider.
                // Fall back independently of the rest of the window on old packs
                // and drawing libraries without the RenderThread callback bridge.
                view.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
                    @Override public void onViewAttachedToWindow(View v) {
                        v.removeOnAttachStateChangeListener(this);
                        boolean eligible = v.isHardwareAccelerated()
                                && v.getLayerType() != View.LAYER_TYPE_SOFTWARE;
                        boolean hardware = eligible && NativeBridge.nativeWebViewDrawAvailable()
                                && !"software".equals(System.getenv("ARTLET_WEBVIEW_DRAW"));
                        if (eligible && !hardware) v.setLayerType(View.LAYER_TYPE_SOFTWARE, null);
                        if ("1".equals(System.getenv("ARTLET_TRACE_WEBVIEW")))
                            System.err.println("[Artlet][WebView] drawing=" +
                                    (hardware ? "DrawFunctor" : "software"));
                    }
                    @Override public void onViewDetachedFromWindow(View v) {}
                });
            }
            return result;
        } catch (InvocationTargetException error) {
            throw error.getCause();
        }
    }

    private synchronized Object get() throws Throwable {
        if (provider != null) return provider;
        if (failed != null) throw new IllegalStateException("WebView startup failed", failed);
        if (loading) throw new IllegalStateException("Recursive system WebView initialization");
        loading = true;
        try {
            provider = load();
            return provider;
        } catch (Throwable error) {
            failed = error instanceof InvocationTargetException ? error.getCause() : error;
            System.err.println("[Artlet][WebView] Android provider initialization failed");
            failed.printStackTrace();
            throw failed;
        } finally {
            loading = false;
        }
    }

    private Object load() throws Exception {
        Class<?> delegateClass = Class.forName("android.webkit.WebViewDelegate");
        Object delegate = delegateClass.getConstructor().newInstance();
        if ((Boolean) delegateClass.getMethod("isMultiProcessEnabled").invoke(delegate))
            throw new UnsupportedOperationException("This Runtime Pack requires multiprocess WebView");
        Application app = (Application) delegateClass.getMethod("getApplication").invoke(delegate);
        String apk = ARCHIVE.getAbsolutePath();
        PackageInfo info = resolvePackageInfo(app.getPackageManager());
        String abi = Build.SUPPORTED_64_BIT_ABIS[0];
        String libs = info.applicationInfo.nativeLibraryDir + File.pathSeparator
                + new File(ARCHIVE.getParentFile(), "lib/" + abi);
        ClassLoader loader = providerLoader(libs);
        setFactoryPackageInfo(factory, info);
        sPackageInfo = info;
        Method add = AssetManager.class.getDeclaredMethod("addAssetPathAsSharedLibrary", String.class);
        add.setAccessible(true);
        int cookie = (Integer) add.invoke(app.getAssets(), apk);
        if (cookie == 0) throw new IllegalArgumentException("Cannot add WebView resources");
        Class<?> entry = (Class<?>) factory.getMethod("getWebViewProviderClass", ClassLoader.class)
                .invoke(null, loader);
        Method create = entry.getDeclaredMethod("create", delegateClass);
        create.setAccessible(true);
        System.err.println("[Artlet][WebView] Loading " + info.packageName + " " + info.versionName
                + " for " + abi + " (single process)");
        return create.invoke(null, delegate);
    }

    private static PackageInfo resolvePackageInfo(PackageManager pm) throws PackageManager.NameNotFoundException {
        String apk = ARCHIVE.getAbsolutePath();
        PackageInfo info = null;
        List<PackageInfo> systemPackages = pm.getInstalledPackages(
                PackageManager.MATCH_SYSTEM_ONLY | PackageManager.GET_META_DATA);
        if (systemPackages != null) {
            for (PackageInfo candidate : systemPackages) {
                if (candidate != null && candidate.applicationInfo != null
                        && apk.equals(candidate.applicationInfo.sourceDir)) {
                    info = candidate;
                    break;
                }
            }
        }
        if (info == null) {
            PackageInfo archiveInfo = pm.getPackageArchiveInfo(apk, PackageManager.GET_META_DATA);
            if (archiveInfo == null || archiveInfo.applicationInfo == null
                    || archiveInfo.applicationInfo.metaData == null) {
                throw new IllegalArgumentException("Invalid standalone WebView APK");
            }
            info = pm.getPackageInfo(archiveInfo.packageName, PackageManager.GET_META_DATA);
        }
        ApplicationInfo ai = info.applicationInfo;
        if (ai == null || !apk.equals(ai.sourceDir) || (ai.flags & ApplicationInfo.FLAG_SYSTEM) == 0
                || ai.metaData == null || !"libwebviewchromium.so".equals(
                        ai.metaData.getString("com.android.webview.WebViewLibrary"))) {
            throw new IllegalArgumentException("Invalid WebView provider metadata or package conflict");
        }
        ai.nativeLibraryDir = apk + "!/lib/" + Build.SUPPORTED_64_BIT_ABIS[0];
        return info;
    }

    private static void setFactoryPackageInfo(Class<?> factoryCls, PackageInfo info)
            throws ReflectiveOperationException {
        Field pkg = factoryCls.getDeclaredField("sPackageInfo");
        pkg.setAccessible(true);
        Object lock = null;
        try {
            Field lockField = factoryCls.getDeclaredField("sProviderLock");
            lockField.setAccessible(true);
            lock = lockField.get(null);
        } catch (NoSuchFieldException ignored) {
            // Fall through without lock if a framework build renamed sProviderLock.
        }
        if (lock != null) {
            synchronized (lock) {
                pkg.set(null, info);
            }
        } else {
            pkg.set(null, info);
        }
    }

    // Host ART opens a PathClassLoader's dex path outside the guest VFS.
    // Read only the provider's dex entries through the virtual APK instead.
    private static ClassLoader providerLoader(String libs) throws IOException {
        ArrayList<ByteBuffer> dex = new ArrayList<>();
        try (ZipFile zip = new ZipFile(ARCHIVE)) {
            for (int index = 1; ; index++) {
                ZipEntry entry = zip.getEntry(index == 1 ? "classes.dex" : "classes" + index + ".dex");
                if (entry == null) break;
                try (InputStream in = zip.getInputStream(entry)) {
                    dex.add(ByteBuffer.wrap(in.readAllBytes()));
                }
            }
        }
        if (dex.isEmpty()) throw new IOException("WebView provider has no classes.dex");
        return new InMemoryDexClassLoader(dex.toArray(new ByteBuffer[0]), libs,
                SystemWebView.class.getClassLoader());
    }
}
