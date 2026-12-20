package com.android.internal.pm.parsing;

import android.content.pm.ApplicationInfo;
import android.util.DisplayMetrics;
import com.android.internal.pm.parsing.pkg.ParsedPackage;

import java.io.File;
import java.util.Set;

public class PackageParser2 implements AutoCloseable {
    public abstract static class Callback {
        public abstract boolean hasFeature(String feature);
        public abstract Set<String> getHiddenApiWhitelistedApps();
        public abstract Set<String> getInstallConstraintsAllowlist();
        public abstract boolean isChangeEnabled(long id, ApplicationInfo app);
    }

    public PackageParser2(String[] processes, DisplayMetrics metrics, IPackageCacher cache,
                          Callback callback) { throw new UnsupportedOperationException(); }

    public ParsedPackage parsePackage(File file, int flags, boolean useCaches)
            throws PackageParserException { throw new UnsupportedOperationException(); }

    @Override public void close() { throw new UnsupportedOperationException(); }
}
