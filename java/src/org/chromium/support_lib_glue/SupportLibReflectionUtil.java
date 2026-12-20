package org.chromium.support_lib_glue;

import android.webkit.WebSettings;
import android.webkit.WebView;
import dev.artlet.webview.WebMessageBoundary;

import java.lang.reflect.InvocationHandler;

/**
 * AndroidX WebKit looks up this entry point through WebView.getWebViewClassLoader().
 * The APK owns the boundary interfaces. Only exchange JDK/Android types across loaders.
 */
@SuppressWarnings("deprecation")
public final class SupportLibReflectionUtil {
    private SupportLibReflectionUtil() {}

    public static InvocationHandler createWebViewProviderFactory() {
        return (proxy, method, args) -> {
            switch (method.getName()) {
                case "getSupportedFeatures":
                    return new String[]{"ALGORITHMIC_DARKENING", "FORCE_DARK",
                            "OFF_SCREEN_PRERASTER", "DISABLED_ACTION_MODE_MENU_ITEMS",
                            "CREATE_WEB_MESSAGE_CHANNEL", "POST_WEB_MESSAGE", "WEB_MESSAGE_PORT_POST_MESSAGE",
                            "WEB_MESSAGE_PORT_CLOSE", "WEB_MESSAGE_PORT_SET_MESSAGE_CALLBACK",
                            "WEB_MESSAGE_CALLBACK_ON_MESSAGE", "WEB_MESSAGE_LISTENER",
                            "WEB_MESSAGE_ARRAY_BUFFER", "DOCUMENT_START_SCRIPT:1",
                            "JS_INJECTION_IN_FRAME_AND_WORLD"};
                case "createWebView":
                    return WebMessageBoundary.provider((WebView) args[0]);
                case "getWebkitToCompatConverter":
                    return (InvocationHandler) (converter, conversion, values) -> {
                        if ("convertWebMessagePort".equals(conversion.getName())) {
                            return WebMessageBoundary.convertPort(values[0]);
                        }
                        if ("convertSettings".equals(conversion.getName())) {
                            return settingsAdapter((WebSettings) values[0]);
                        }
                        throw new UnsupportedOperationException(conversion.getName());
                    };
                default: throw new UnsupportedOperationException(method.getName());
            }
        };
    }

    private static InvocationHandler settingsAdapter(WebSettings settings) {
        return (proxy, method, args) -> {
            switch (method.getName()) {
                case "setAlgorithmicDarkeningAllowed": settings.setAlgorithmicDarkeningAllowed((boolean) args[0]); break;
                case "isAlgorithmicDarkeningAllowed": return settings.isAlgorithmicDarkeningAllowed();
                case "setForceDark": settings.setForceDark((int) args[0]); break;
                case "getForceDark": return settings.getForceDark();
                case "setOffscreenPreRaster": settings.setOffscreenPreRaster((boolean) args[0]); break;
                case "getOffscreenPreRaster": return settings.getOffscreenPreRaster();
                case "setDisabledActionModeMenuItems": settings.setDisabledActionModeMenuItems((int) args[0]); break;
                case "getDisabledActionModeMenuItems": return settings.getDisabledActionModeMenuItems();
                default: throw new UnsupportedOperationException(method.getName());
            }
            return null;
        };
    }
}
