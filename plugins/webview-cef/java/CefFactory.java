package dev.artlet.cef;

import dev.artlet.webview.WebEngine;

import java.io.File;
import java.io.IOException;

/** Loaded lazily through the existing v1 plugin API. */
public final class CefFactory implements WebEngine.Factory {
    private File program;
    private SiteStorage storage;

    @Override public void initialize(File directory, File profile) throws IOException {
        program = new File(directory, "browser/ArtletWeb");
        if (!program.isFile()) program = new File(directory, "ArtletWeb.app/Contents/MacOS/ArtletWeb");
        if (!program.canExecute()) throw new IOException("WebView helper unavailable");
        System.load(new File(directory, "libartlet_cef_ipc.so").getAbsolutePath());
        Channel.configure(profile);
    }

    @Override public WebEngine.SiteStorage storage() {
        if (storage == null || storage.disconnected) storage = new SiteStorage(program);
        return storage;
    }

    @Override public void shutdown() { Channel.shutdown(); }

    @Override public WebEngine create(WebEngine.Host host, File directory) {
        return new CefEngine(host, program);
    }
}
