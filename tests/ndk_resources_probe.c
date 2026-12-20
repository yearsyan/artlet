// Built for the guest ABI by verify_app_component_factory.py.
#include <android/asset_manager_jni.h>
#include <android/configuration.h>
#include <dlfcn.h>
#include <jni.h>
#include <string.h>
#include <unistd.h>

static const char* const resources[] = {
#include "resource_exports.inc"
};

static const char* check_qualifiers(void* lib, AConfiguration* c) {
    // The fixture targets API 30. Use the guest loader for the API 34 additions.
    void (*set_gender)(AConfiguration*, int32_t) = dlsym(lib, "AConfiguration_setGrammaticalGender");
    int32_t (*get_gender)(AConfiguration*) = dlsym(lib, "AConfiguration_getGrammaticalGender");
    if (!set_gender || !get_gender) return "NDK_GENDER_API";
    set_gender(c, 2);
    if (get_gender(c) != 2) return "NDK_GENDER";

    // Several qualifiers occupy different bits of the same byte. Write
    // them all before reading back to detect clobbered neighbors.
    AConfiguration_setMcc(c, 310);
    AConfiguration_setMnc(c, 260);
    AConfiguration_setDensity(c, 420);
    AConfiguration_setSdkVersion(c, 33);
    AConfiguration_setScreenWidthDp(c, 720);
    AConfiguration_setScreenHeightDp(c, 480);
    AConfiguration_setSmallestScreenWidthDp(c, 460);
    AConfiguration_setScreenSize(c, ACONFIGURATION_SCREENSIZE_LARGE);
    AConfiguration_setScreenLong(c, ACONFIGURATION_SCREENLONG_YES);
    AConfiguration_setLayoutDirection(c, ACONFIGURATION_LAYOUTDIR_RTL);
    AConfiguration_setTouchscreen(c, ACONFIGURATION_TOUCHSCREEN_FINGER);
    AConfiguration_setKeyboard(c, ACONFIGURATION_KEYBOARD_QWERTY);
    AConfiguration_setKeysHidden(c, ACONFIGURATION_KEYSHIDDEN_SOFT);
    AConfiguration_setNavigation(c, ACONFIGURATION_NAVIGATION_DPAD);
    AConfiguration_setNavHidden(c, ACONFIGURATION_NAVHIDDEN_YES);
    if (AConfiguration_getMcc(c) != 310 || AConfiguration_getMnc(c) != 260 ||
        AConfiguration_getDensity(c) != 420 || AConfiguration_getSdkVersion(c) != 33 ||
        AConfiguration_getScreenWidthDp(c) != 720 || AConfiguration_getScreenHeightDp(c) != 480 ||
        AConfiguration_getSmallestScreenWidthDp(c) != 460 ||
        AConfiguration_getScreenSize(c) != ACONFIGURATION_SCREENSIZE_LARGE ||
        AConfiguration_getScreenLong(c) != ACONFIGURATION_SCREENLONG_YES ||
        AConfiguration_getLayoutDirection(c) != ACONFIGURATION_LAYOUTDIR_RTL) return "NDK_SCREEN";
    if (AConfiguration_getTouchscreen(c) != ACONFIGURATION_TOUCHSCREEN_FINGER ||
        AConfiguration_getKeyboard(c) != ACONFIGURATION_KEYBOARD_QWERTY ||
        AConfiguration_getKeysHidden(c) != ACONFIGURATION_KEYSHIDDEN_SOFT ||
        AConfiguration_getNavigation(c) != ACONFIGURATION_NAVIGATION_DPAD ||
        AConfiguration_getNavHidden(c) != ACONFIGURATION_NAVHIDDEN_YES) return "NDK_INPUT";
    return NULL;
}

static const char* check_configuration(void* lib, AAssetManager* am, int dpi, int orientation, int w, int h) {
    AConfiguration* cfg = AConfiguration_new();
    AConfiguration* other = AConfiguration_new();
    const char* error = NULL;
    AConfiguration_fromAssetManager(cfg, am);
    if (dpi <= 0 || w <= 0 || h <= 0 || AConfiguration_getDensity(cfg) != dpi ||
        AConfiguration_getOrientation(cfg) != orientation ||
        AConfiguration_getScreenWidthDp(cfg) != w || AConfiguration_getScreenHeightDp(cfg) != h) {
        error = "NDK_JAVA_CONFIGURATION";
        goto done;
    }
    // A generic resource matches, but an exact configuration must win.
    if (!AConfiguration_match(other, cfg) || !AConfiguration_isBetterThan(cfg, other, cfg)) {
        error = "NDK_RESOURCE_SELECTION";
        goto done;
    }
    AConfiguration_copy(other, cfg);
    if (AConfiguration_diff(cfg, other) ||
        AConfiguration_getScreenRound(cfg) != AConfiguration_getScreenRound(other)) {
        error = "NDK_COPY";
        goto done;
    }
    AConfiguration_setOrientation(other, orientation == ACONFIGURATION_ORIENTATION_PORT
            ? ACONFIGURATION_ORIENTATION_LAND : ACONFIGURATION_ORIENTATION_PORT);
    if (AConfiguration_match(other, cfg) ||
        !(AConfiguration_diff(cfg, other) & ACONFIGURATION_ORIENTATION)) {
        error = "NDK_DIFF";
        goto done;
    }
    char lang[2], country[2];
    AConfiguration_setLanguage(other, "fr");
    AConfiguration_setCountry(other, "CA");
    AConfiguration_getLanguage(other, lang);
    AConfiguration_getCountry(other, country);
    AConfiguration_setUiModeType(other, ACONFIGURATION_UI_MODE_TYPE_CAR);
    AConfiguration_setUiModeNight(other, ACONFIGURATION_UI_MODE_NIGHT_YES);
    if (memcmp(lang, "fr", 2) || memcmp(country, "CA", 2) ||
        AConfiguration_getUiModeType(other) != ACONFIGURATION_UI_MODE_TYPE_CAR ||
        AConfiguration_getUiModeNight(other) != ACONFIGURATION_UI_MODE_NIGHT_YES ||
        AConfiguration_getOrientation(cfg) != orientation) error = "NDK_QUALIFIERS";
    if (!error) error = check_qualifiers(lib, other);
done:
    AConfiguration_delete(other);
    AConfiguration_delete(cfg);
    return error;
}

static const char* check_assets(AAssetManager* am) {
    AAssetDir* dir = AAssetManager_openDir(am, "probe");
    if (!dir) return "NDK_DIR";
    const char* first = AAssetDir_getNextFileName(dir);
    int ok = first && !strcmp(first, "plain");
    const char* second = AAssetDir_getNextFileName(dir);
    ok = ok && second && !strcmp(second, "zipped") && !AAssetDir_getNextFileName(dir);
    AAssetDir_rewind(dir);
    first = AAssetDir_getNextFileName(dir);
    ok = ok && first && !strcmp(first, "plain");
    AAssetDir_close(dir);
    if (!ok) return "NDK_DIR_CONTENTS";

    AAsset* a = AAssetManager_open(am, "probe/plain", AASSET_MODE_RANDOM);
    if (!a) return "NDK_OPEN";
    char buf[16];
    ok = AAsset_getLength(a) == 10 && AAsset_seek64(a, -3, SEEK_END) == 7 &&
         AAsset_getRemainingLength64(a) == 3 && AAsset_read(a, buf, 3) == 3 &&
         !memcmp(buf, "ndk", 3) && AAsset_seek(a, 0, SEEK_SET) == 0 &&
         AAsset_getRemainingLength(a) == 10;
    off64_t start, length;
    int fd = AAsset_openFileDescriptor64(a, &start, &length);
    off_t plain_start, plain_length;
    int plain_fd = AAsset_openFileDescriptor(a, &plain_start, &plain_length);
    AAsset_close(a);
    // The descriptor names the archive with a nonzero offset, not a temp copy.
    ok = ok && fd >= 0 && plain_fd >= 0 && plain_start == start && plain_length == length;
    if (plain_fd >= 0) close(plain_fd);
    if (fd < 0) return "NDK_FD";
    ok = ok && start > 0 && length == 10 && pread(fd, buf, 10, start) == 10 &&
         !memcmp(buf, "artlet-ndk", 10);
    close(fd);
    if (!ok) return "NDK_SEEK_OR_FD";

    a = AAssetManager_open(am, "probe/zipped", AASSET_MODE_BUFFER);
    if (!a) return "NDK_ZIPPED_OPEN";
    const void* bytes = AAsset_getBuffer(a);
    ok = AAsset_getLength64(a) == 16 && bytes && !memcmp(bytes, "compressed-asset", 16) &&
         AAsset_isAllocated(a) && AAsset_openFileDescriptor64(a, &start, &length) < 0;
    AAsset_close(a);
    return ok ? NULL : "NDK_ZIPPED_CONTENTS";
}

JNIEXPORT jstring JNICALL Java_dev_artlet_factorytest_MainActivity_nativeResources(
        JNIEnv* env, jclass cls, jobject assets, jint dpi, jint orientation, jint w, jint h) {
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (!lib) return (*env)->NewStringUTF(env, "NDK_DLOPEN");
    const char* error = NULL;
    for (size_t i = 0; i < sizeof(resources) / sizeof(*resources); ++i) {
        if (!dlsym(lib, resources[i])) {
            error = resources[i];
            break;
        }
    }
    AAssetManager* am = AAssetManager_fromJava(env, assets);
    if (!am) error = "NDK_FROM_JAVA";
    if (!error) error = check_configuration(lib, am, dpi, orientation, w, h);
    if (!error) error = check_assets(am);
    dlclose(lib);
    return error ? (*env)->NewStringUTF(env, error) : NULL;
}
