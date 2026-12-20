package dev.artlet.services;

import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.os.ParcelFileDescriptor;
import android.security.NetworkSecurityPolicy;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.Arrays;
import java.util.concurrent.TimeUnit;

import dev.artlet.window.HostContext;

/** Fetch a finite HTTP source on the OpenSL worker using the app's network stack. */
final class HostAudioSource {
    private static final int LIMIT = 32 * 1024 * 1024;

    private HostAudioSource() {}

    // Only this method transfers ownership of the returned descriptor to native code.
    static int fetch(String address) throws IOException, PackageManager.NameNotFoundException {
        HostServiceRegistry.ActivityManagerBridge bridge = HostServiceRegistry.getActivityManagerBridge();
        HostContext app = bridge == null ? null : bridge.applicationContext();
        if (app == null) return -2;
        PackageInfo info = app.getHostPackageManager().getPackageInfo(
                app.getPackageName(), PackageManager.GET_PERMISSIONS);
        if (info.requestedPermissions == null ||
                !Arrays.asList(info.requestedPermissions).contains("android.permission.INTERNET"))
            return -2;

        URL url = new URL(address);
        long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(12);
        for (int hop = 0; hop <= 4; ++hop) {
            if (!"http".equalsIgnoreCase(url.getProtocol()) || url.getHost().isEmpty() ||
                    url.getUserInfo() != null ||
                    !NetworkSecurityPolicy.getInstance().isCleartextTrafficPermitted(url.getHost()))
                return -2;
            HttpURLConnection http = (HttpURLConnection) url.openConnection();
            try {
                http.setConnectTimeout(3000);
                http.setReadTimeout(3000);
                http.setUseCaches(false);
                http.setInstanceFollowRedirects(false);
                int status = http.getResponseCode();
                if (System.nanoTime() >= deadline) return -1;
                if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                    String location = http.getHeaderField("Location");
                    if (location == null) return -1;
                    url = new URL(url, location);
                    continue;
                }
                if (status != 200 || http.getContentLengthLong() > LIMIT) return -1;
                try (InputStream in = http.getInputStream()) {
                    File tmp = File.createTempFile("opensl-", ".tmp", app.getCacheDir());
                    boolean unlinked = false;
                    try (RandomAccessFile file = new RandomAccessFile(tmp, "rw")) {
                        unlinked = tmp.delete();
                        if (!unlinked) return -1;
                        byte[] bytes = new byte[32768];
                        int total = 0;
                        for (int n; (n = in.read(bytes)) != -1; ) {
                            total += n;
                            if (total > LIMIT || System.nanoTime() >= deadline) return -1;
                            file.write(bytes, 0, n);
                        }
                        if (total == 0) return -1;
                        return ParcelFileDescriptor.dup(file.getFD()).detachFd();
                    } finally {
                        if (!unlinked) tmp.delete();
                    }
                }
            } finally {
                http.disconnect();
            }
        }
        return -1;
    }
}
