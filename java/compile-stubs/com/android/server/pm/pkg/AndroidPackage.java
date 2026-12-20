package com.android.server.pm.pkg;

import com.android.internal.pm.pkg.component.ParsedComponent;
import com.android.internal.pm.pkg.component.ParsedPermissionGroup;
import java.util.List;

// Compile-only subset of the API 37 framework. See HostPackageCatalog.
public interface AndroidPackage {
    String getPackageName();
    java.util.Map<String, android.content.pm.PackageManager.Property> getProperties();
    List<ParsedPermissionGroup> getPermissionGroups();
    List<? extends ParsedComponent> getActivities();
    List<? extends ParsedComponent> getReceivers();
    List<? extends ParsedComponent> getServices();
    List<? extends ParsedComponent> getProviders();
}
