package dev.artlet.services;

import android.content.ComponentName;
import android.content.ContentResolver;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ComponentInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.content.pm.ResolveInfo;
import android.content.pm.ServiceInfo;

import com.android.internal.pm.pkg.component.ParsedComponent;
import com.android.internal.pm.pkg.component.ParsedIntentInfo;
import com.android.server.pm.pkg.AndroidPackage;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** Resolve against the same parsed manifests used for PackageInfo, including catalog APKs. */
final class HostIntentResolver {
    private static final Comparator<ResolveInfo> ORDER =
            Comparator.comparingInt((ResolveInfo r) -> r.priority).reversed()
                    .thenComparing(r -> !r.isDefault)
                    .thenComparing(Comparator.comparingInt((ResolveInfo r) -> r.match).reversed());

    private final HostPackageCatalog catalog;
    private final String caller;

    HostIntentResolver(HostPackageCatalog catalog, String caller) {
        this.catalog = catalog;
        this.caller = caller;
    }

    private static List<? extends ParsedComponent> components(AndroidPackage pkg, int kind) {
        switch (kind) {
            case PackageManager.GET_ACTIVITIES: return pkg.getActivities();
            case PackageManager.GET_RECEIVERS: return pkg.getReceivers();
            case PackageManager.GET_SERVICES: return pkg.getServices();
            case PackageManager.GET_PROVIDERS: return pkg.getProviders();
            default: throw new IllegalArgumentException("Unknown component type");
        }
    }

    private static ComponentInfo[] components(PackageInfo pkg, int kind) {
        switch (kind) {
            case PackageManager.GET_ACTIVITIES: return pkg.activities;
            case PackageManager.GET_RECEIVERS: return pkg.receivers;
            case PackageManager.GET_SERVICES: return pkg.services;
            case PackageManager.GET_PROVIDERS: return pkg.providers;
            default: throw new IllegalArgumentException("Unknown component type");
        }
    }

    static boolean enabled(ComponentInfo info, int flags) {
        return (flags & PackageManager.MATCH_DISABLED_COMPONENTS) != 0
                || (info.enabled && info.applicationInfo.enabled);
    }

    List<ResolveInfo> query(String api, ContentResolver resolver, Intent input, int flags, int kind) {
        TelemetryLog.record(TelemetryLog.Tier.HANDLED, "PackageManager", api);
        List<ResolveInfo> result = new ArrayList<>();
        if (input == null || (flags & PackageManager.MATCH_SYSTEM_ONLY) != 0) return result;
        Intent intent = input.getComponent() == null && input.getSelector() != null
                ? input.getSelector() : input;
        ComponentName explicit = intent.getComponent();
        String target = explicit != null ? explicit.getPackageName() : intent.getPackage();
        String type = explicit == null ? intent.resolveType(resolver) : null;
        for (AndroidPackage pkg : catalog.manifests()) {
            String name = pkg.getPackageName();
            if (target != null && !name.equals(target)) continue;
            Map<String, ResolveInfo> matches = new LinkedHashMap<>();
            if (explicit != null) {
                matches.put(explicit.getClassName(), new ResolveInfo());
            } else {
                for (ParsedComponent component : components(pkg, kind)) {
                    ResolveInfo best = null;
                    for (ParsedIntentInfo parsed : component.getIntents()) {
                        IntentFilter filter = parsed.getIntentFilter();
                        boolean isDefault = filter.hasCategory(Intent.CATEGORY_DEFAULT);
                        if (!isDefault && (flags & PackageManager.MATCH_DEFAULT_ONLY) != 0) continue;
                        int score = filter.match(intent.getAction(), type, intent.getScheme(),
                                intent.getData(), intent.getCategories(), "Artlet");
                        if (score < 0) continue;
                        ResolveInfo r = new ResolveInfo();
                        r.match = score;
                        r.priority = filter.getPriority();
                        r.isDefault = isDefault;
                        r.labelRes = parsed.getLabelRes();
                        r.nonLocalizedLabel = parsed.getNonLocalizedLabel();
                        r.icon = parsed.getIcon();
                        if ((flags & PackageManager.GET_RESOLVED_FILTER) != 0) {
                            r.filter = new IntentFilter(filter);
                        }
                        if (best == null || ORDER.compare(r, best) < 0) best = r;
                    }
                    if (best != null) matches.put(component.getName(), best);
                }
            }
            if (matches.isEmpty()) continue;
            // Only project matched packages. Catalog entries and their filters must never
            // escape to callers, who can freely mutate a ResolveInfo or its nested metadata.
            ComponentInfo[] infos;
            try {
                infos = components(catalog.get(name, Integer.toUnsignedLong(
                        (flags & ~PackageManager.GET_RESOLVED_FILTER) | kind)), kind);
            } catch (PackageManager.NameNotFoundException missing) {
                continue;
            }
            if (infos == null) continue;
            for (ComponentInfo info : infos) {
                ResolveInfo r = matches.get(info.name);
                if (r == null || !enabled(info, flags) || (!info.exported && !name.equals(caller))) continue;
                if (info instanceof ActivityInfo) r.activityInfo = (ActivityInfo) info;
                if (info instanceof ServiceInfo) r.serviceInfo = (ServiceInfo) info;
                if (info instanceof ProviderInfo) r.providerInfo = (ProviderInfo) info;
                result.add(r);
            }
        }
        result.sort(ORDER);
        return result;
    }
}
