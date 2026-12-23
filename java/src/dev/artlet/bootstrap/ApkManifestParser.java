package dev.artlet.bootstrap;

import android.content.Intent;
import android.content.IntentFilter;
import android.content.res.AssetManager;
import android.content.res.XmlResourceParser;

import org.xmlpull.v1.XmlPullParser;

import java.util.ArrayList;
import java.util.List;

/**
 * Reads the launcher, theme and GLES requirements needed before the package catalog exists.
 * Runtime intent matching uses the platform archive parser in HostPackageCatalog.
 */
public final class ApkManifestParser {
    private static final String ANDROID_NS = "http://schemas.android.com/apk/res/android";

    public static final class ParsedActivity {
        public String className = "";
        public String componentName = "";
        public int themeResId = 0;
        public boolean enabled = true;
    }

    public static final class ParsedManifest {
        public String packageName = "dev.artlet.app";
        public String launcherActivityClassName = "";
        public String launcherComponentName = "";
        public String firstActivityClassName = "";
        public int applicationThemeResId = 0;
        public int requiredGlEsVersion;
        public int activityThemeResId = 0;
        public final List<ParsedActivity> activities = new ArrayList<>();

        public String resolveActivityClass(String overrideEntry) {
            if (overrideEntry != null && !overrideEntry.isEmpty()) {
                return resolveClassName(packageName, overrideEntry);
            }
            if (launcherActivityClassName != null && !launcherActivityClassName.isEmpty()) {
                return resolveClassName(packageName, launcherActivityClassName);
            }
            if (firstActivityClassName != null && !firstActivityClassName.isEmpty()) {
                return resolveClassName(packageName, firstActivityClassName);
            }
            return "";
        }

        public ParsedActivity findActivity(String className) {
            if (className == null || className.isEmpty()) return null;
            String resolved = resolveClassName(packageName, className);
            for (ParsedActivity act : activities) {
                if (resolved.equals(act.className)) {
                    return act;
                }
            }
            return null;
        }

        public int effectiveThemeResId() {
            if (activityThemeResId != 0) return activityThemeResId;
            return applicationThemeResId;
        }

        public int effectiveThemeResIdFor(String className) {
            ParsedActivity act = findActivity(className);
            if (act != null && act.themeResId != 0) {
                return act.themeResId;
            }
            return applicationThemeResId != 0 ? applicationThemeResId : activityThemeResId;
        }
    }

    private ApkManifestParser() {}

    public static ParsedManifest parse(AssetManager assets, int cookie) {
        ParsedManifest out = new ParsedManifest();
        if (assets == null || cookie <= 0) {
            return out;
        }

        try (XmlResourceParser parser = assets.openXmlResourceParser(cookie, "AndroidManifest.xml")) {
            ParsedActivity currentActivity = null;
            IntentFilter currentFilter = null;

            int event = parser.getEventType();
            while (event != XmlPullParser.END_DOCUMENT) {
                if (event == XmlPullParser.START_TAG) {
                    String tag = parser.getName();
                    if ("manifest".equals(tag)) {
                        String pkg = parser.getAttributeValue(null, "package");
                        if (pkg != null && !pkg.isEmpty()) {
                            out.packageName = pkg;
                        }
                    } else if ("uses-feature".equals(tag)
                            && parser.getAttributeBooleanValue(ANDROID_NS, "required", true)) {
                        out.requiredGlEsVersion = Math.max(out.requiredGlEsVersion,
                                parser.getAttributeIntValue(ANDROID_NS, "glEsVersion", 0));
                    } else if ("application".equals(tag)) {
                        out.applicationThemeResId = parser.getAttributeResourceValue(ANDROID_NS, "theme", 0);
                    } else if ("activity".equals(tag) || "activity-alias".equals(tag)) {
                        String rawName = parser.getAttributeValue(ANDROID_NS, "name");
                        String targetActivity = "activity-alias".equals(tag)
                                ? parser.getAttributeValue(ANDROID_NS, "targetActivity")
                                : null;
                        String resolved = resolveClassName(
                                out.packageName,
                                (targetActivity != null && !targetActivity.isEmpty())
                                        ? targetActivity
                                        : (rawName != null ? rawName : ""));
                        String resolvedName = resolveClassName(
                                out.packageName, rawName != null ? rawName : "");
                        ParsedActivity act = new ParsedActivity();
                        act.className = resolved;
                        act.componentName = !resolvedName.isEmpty() ? resolvedName : resolved;
                        act.themeResId = parser.getAttributeResourceValue(ANDROID_NS, "theme", 0);
                        act.enabled = parser.getAttributeBooleanValue(ANDROID_NS, "enabled", true);
                        currentActivity = act;
                        if (!resolved.isEmpty()) {
                            out.activities.add(act);
                            if (out.firstActivityClassName.isEmpty()) {
                                out.firstActivityClassName = resolved;
                                if (out.activityThemeResId == 0) {
                                    out.activityThemeResId = act.themeResId;
                                }
                            }
                        }
                    } else if ("intent-filter".equals(tag) && currentActivity != null) {
                        currentFilter = new IntentFilter();
                    } else if (currentFilter != null && "action".equals(tag)) {
                        String action = parser.getAttributeValue(ANDROID_NS, "name");
                        if (action != null && !action.isEmpty()) {
                            currentFilter.addAction(action);
                        }
                    } else if (currentFilter != null && "category".equals(tag)) {
                        String cat = parser.getAttributeValue(ANDROID_NS, "name");
                        if (cat != null && !cat.isEmpty()) {
                            currentFilter.addCategory(cat);
                        }
                    }
                } else if (event == XmlPullParser.END_TAG) {
                    String tag = parser.getName();
                    if ("intent-filter".equals(tag) && currentFilter != null) {
                        if (currentActivity != null && currentActivity.enabled
                                && currentFilter.hasAction(Intent.ACTION_MAIN)
                                && currentFilter.hasCategory(Intent.CATEGORY_LAUNCHER)
                                && out.launcherActivityClassName.isEmpty()
                                && !currentActivity.className.isEmpty()) {
                            out.launcherActivityClassName = currentActivity.className;
                            out.launcherComponentName = currentActivity.componentName;
                            out.activityThemeResId = currentActivity.themeResId;
                        }
                        currentFilter = null;
                    } else if ("activity".equals(tag) || "activity-alias".equals(tag)) {
                        currentActivity = null;
                    }
                }
                event = parser.next();
            }
        } catch (Exception e) {
            System.err.println("[Artlet][Manifest] Warning: could not parse AndroidManifest.xml: " + e);
        }
        return out;
    }

    public static String resolveClassName(String pkg, String name) {
        if (name == null || name.isEmpty()) return "";
        if (name.startsWith(".")) {
            return pkg + name;
        }
        if (name.indexOf('.') < 0 && pkg != null && !pkg.isEmpty()) {
            return pkg + "." + name;
        }
        return name;
    }
}
