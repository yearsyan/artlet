package dev.artlet.app;

import android.app.Activity;
import android.app.AppComponentFactory;
import android.app.Application;
import android.app.Instrumentation;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.os.Handler;
import android.os.Looper;

import dev.artlet.bootstrap.ApkManifestParser;
import dev.artlet.services.DeviceState;
import dev.artlet.services.HostPackageManager;
import dev.artlet.window.HostContext;
import dev.artlet.window.HostViewRoot;
import dev.artlet.window.HostWindowManager;

import java.lang.reflect.Field;

/**
 * Single-APK host process container holding Application, DeviceState, PackageManager,
 * ActivityThread, and the single-Task HostActivityManager.
 */
public final class ArtletProcess {
    private static final Field sActivityThreadInstrumentationField = resolveInstrumentationField();

    private static Field resolveInstrumentationField() {
        try {
            Class<?> atCls = Class.forName("android.app.ActivityThread");
            Field f = atCls.getDeclaredField("mInstrumentation");
            f.setAccessible(true);
            return f;
        } catch (Throwable ignored) {
            return null;
        }
    }
    public final DeviceState deviceState;
    public final ApkManifestParser.ParsedManifest manifest;
    public final Application application;
    public final HostContext applicationContext;
    public final Resources resources;
    public final Configuration configuration;
    public final ClassLoader appClassLoader;
    public final AppComponentFactory appComponentFactory;
    public final HostPackageManager packageManager;
    public final Instrumentation instrumentation;
    public final Object activityThread;
    public final Looper mainLooper;
    public final Handler mainHandler;
    public final HostActivityManager activityManager;
    final HostServiceBindings serviceBindings;

    public ArtletProcess(DeviceState deviceState,
                           ApkManifestParser.ParsedManifest manifest,
                           Application application,
                           HostContext applicationContext,
                           Resources resources,
                           Configuration configuration,
                           ClassLoader appClassLoader,
                           AppComponentFactory appComponentFactory,
                           HostPackageManager packageManager,
                           Instrumentation instrumentation,
                           Object activityThread,
                           Looper mainLooper,
                           Handler mainHandler) {
        this.deviceState = deviceState;
        this.manifest = manifest;
        this.application = application;
        this.applicationContext = applicationContext;
        this.resources = resources;
        this.configuration = configuration;
        this.appClassLoader = appClassLoader;
        this.appComponentFactory = appComponentFactory != null
                ? appComponentFactory
                : new AppComponentFactory();
        this.packageManager = packageManager;
        this.instrumentation = instrumentation;
        this.activityThread = activityThread;
        this.mainLooper = mainLooper;
        this.mainHandler = mainHandler;
        this.activityManager = new HostActivityManager(this);
        serviceBindings = new HostServiceBindings(this);
        applicationContext.setServiceBindings(serviceBindings);
        dev.artlet.services.HostContentResolver.installBuiltinProviders(deviceState, applicationContext);
    }

    HostContext componentContext(HostWindowManager windows, int themeResId) {
        HostContext context = new HostContext(deviceState, resources, appClassLoader,
                mainLooper, windows, packageManager, themeResId);
        context.setApplicationContext(application);
        context.setAppComponentFactory(appComponentFactory);
        context.setLoadedApk(applicationContext.getLoadedApk());
        context.setServiceBindings(serviceBindings);
        return context;
    }

    /**
     * Returns the current ActivityThread.mInstrumentation, honoring any Instrumentation proxy
     * installed by the app or an SDK during attachBaseContext()/onCreate()/runtime.
     */
    public Instrumentation getLiveInstrumentation() {
        if (activityThread != null && sActivityThreadInstrumentationField != null) {
            try {
                Object current = sActivityThreadInstrumentationField.get(activityThread);
                if (current instanceof Instrumentation) {
                    return (Instrumentation) current;
                }
            } catch (Throwable ignored) {
            }
        }
        return instrumentation;
    }

    public Activity getActiveActivity() {
        ActivityRecord top = activityManager.getTopRecord();
        return top != null ? top.activity : null;
    }

    public HostViewRoot getActiveViewRoot() {
        ActivityRecord top = activityManager.getTopRecord();
        return top != null ? top.viewRoot : null;
    }

    public void shutdown() {
        try {
            activityManager.shutdownAll();
        } finally {
            serviceBindings.shutdown();
        }
    }
}
