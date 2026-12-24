package dev.artlet.webview;

import android.webkit.WebView;

import dalvik.system.PathClassLoader;

import org.json.JSONObject;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.Comparator;

/** Capture host configuration at installation. Only inspect the plugin tree on first use. */
public final class WebEngineLoader {
    private final String selection = System.getProperty("artlet.webview", "auto");
    private final File profile;
    private boolean searched, closed;
    private WebEngine.Factory factory;
    private File directory;

    public WebEngineLoader(File webviewRoot, int uid, String packageName) throws java.io.IOException {
        if (packageName == null || !packageName.matches("[A-Za-z0-9_.]+"))
            throw new IllegalArgumentException("Invalid WebView package");
        profile = new File(webviewRoot.getCanonicalFile(), uid + "-" + packageName);
    }

    public Object createProvider(ClassLoader loader, WebView view, Object access)
            throws ReflectiveOperationException {
        return new HostWebViewProvider(this, view, access).proxy(loader);
    }

    private void initialize() {
        if (!searched && !closed) {
            searched = true;
            // The system provider is installed directly in WebViewFactory.
            // Load third-party Java engine plugins only by explicit ID.
            if (!"none".equals(selection) && !"auto".equals(selection) && !"system".equals(selection)) {
                try {
                    if (!discoverTrusted())
                        System.err.println("[Artlet][WebView] Trusted plugin directory unavailable");
                } catch (SecurityException failure) {
                    report("discover", failure);
                }
            }
        }
    }

    public synchronized WebEngine.SiteStorage storage() {
        if (!searched && !profile.isDirectory()) return null;
        initialize();
        if (factory == null) return null;
        try {
            return factory.storage();
        } catch (RuntimeException | LinkageError failure) {
            report("storage", failure);
            return null;
        }
    }

    public synchronized void shutdown() {
        closed = true;
        if (factory == null) return;
        try {
            factory.shutdown();
        } catch (RuntimeException | LinkageError failure) {
            report("shutdown", failure);
        } finally {
            factory = null;
        }
    }

    synchronized WebEngine open(WebEngine.Host host) {
        initialize();
        if (factory != null) {
            try {
                WebEngine engine = factory.create(host, directory);
                if (engine != null) return engine;
            } catch (Exception | LinkageError failure) {
                report("create", failure);
            }
        }
        return NullEngine.INSTANCE;
    }

    private native boolean discoverTrusted();

    // Called synchronously by discoverTrusted, with a read-only scope on this thread.
    private void discover(String root) {
        File parent = new File(root);
        File[] dirs = parent.listFiles(f -> f.getName().matches("webview-[a-z0-9][a-z0-9_-]{0,63}")
                && f.getName().equals("webview-" + selection) && f.isDirectory());
        if (dirs == null)
            System.err.println("[Artlet][WebView] Cannot enumerate trusted plugin directory");
        if (dirs != null) {
            Arrays.sort(dirs, Comparator.comparing(File::getName));
            for (File dir : dirs) {
                try {
                    File manifest = new File(dir, "manifest.json");
                    File jar = new File(dir, "engine.jar");
                    File resolved = dir.getCanonicalFile();
                    if (!parent.getCanonicalFile().equals(resolved.getParentFile())
                            || !resolved.equals(jar.getCanonicalFile().getParentFile())
                            || !resolved.equals(manifest.getCanonicalFile().getParentFile())
                            || !manifest.isFile() || manifest.length() > 16384 || !jar.isFile()) {
                        throw new IllegalArgumentException("invalid plugin layout");
                    }
                    JSONObject spec = new JSONObject(new String(
                            Files.readAllBytes(manifest.toPath()), StandardCharsets.UTF_8));
                    if (spec.getInt("apiVersion") != WebEngine.API_VERSION) {
                        throw new IllegalArgumentException("incompatible plugin API");
                    }
                    PathClassLoader loader = new PathClassLoader(jar.getAbsolutePath(),
                            WebEngine.class.getClassLoader());
                    Class<?> type = loader.loadClass(spec.getString("factoryClass"));
                    if (type.getClassLoader() != loader) throw new ClassNotFoundException();
                    WebEngine.Factory candidate = type.asSubclass(WebEngine.Factory.class).getConstructor().newInstance();
                    candidate.initialize(dir, profile);
                    factory = candidate;
                    directory = dir;
                    System.err.println("[Artlet][WebView] Loaded " + dir.getName());
                    return;
                } catch (Exception | LinkageError failure) {
                    report(dir.getName(), failure);
                }
            }
        }
        System.err.println("[Artlet][WebView] Requested plugin unavailable");
    }

    static void report(String operation, Throwable failure) {
        // Plugin messages can contain full request URLs, headers or script bodies.
        System.err.println("[Artlet][WebView] " + operation + " failed (" +
                failure.getClass().getSimpleName() + ")");
    }
}
