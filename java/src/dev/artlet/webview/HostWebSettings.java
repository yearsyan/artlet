package dev.artlet.webview;

import static dev.artlet.services.HostWebViewSupport.DEFAULT_UA;

import android.webkit.WebSettings;

/** Per-view preferences. Capabilities such as Safe Browsing are reported separately. */
@SuppressWarnings("deprecation")
final class HostWebSettings extends WebSettings {
    private volatile Runnable listener;
    private boolean javaScriptEnabled;
    private boolean javaScriptCanOpenWindowsAutomatically;
    private boolean domStorageEnabled;
    private boolean databaseEnabled;
    private String databasePath;
    private boolean geolocationEnabled = true;
    private String userAgentString = DEFAULT_UA;
    private String defaultTextEncodingName = "UTF-8";
    private int cacheMode = LOAD_DEFAULT;
    private int mixedContentMode = MIXED_CONTENT_NEVER_ALLOW;
    private boolean allowContentAccess = true;
    private boolean allowFileAccess;
    private boolean allowFileAccessFromFileURLs;
    private boolean allowUniversalAccessFromFileURLs;
    private boolean blockNetworkLoads;
    private boolean blockNetworkImage;
    private boolean loadsImagesAutomatically = true;
    private boolean mediaPlaybackRequiresUserGesture = true;
    private boolean safeBrowsingEnabled;
    private boolean offscreenPreRaster;
    private boolean supportZoom = true;
    private boolean builtInZoomControls;
    private boolean displayZoomControls = true;
    private boolean loadWithOverviewMode;
    private boolean useWideViewPort;
    private boolean supportMultipleWindows;
    private LayoutAlgorithm layoutAlgorithm = LayoutAlgorithm.NARROW_COLUMNS;
    private int textZoom = 100;
    private String standardFontFamily = "sans-serif";
    private String fixedFontFamily = "monospace";
    private String sansSerifFontFamily = "sans-serif";
    private String serifFontFamily = "serif";
    private String cursiveFontFamily = "cursive";
    private String fantasyFontFamily = "fantasy";
    private int minimumFontSize = 8;
    private int minimumLogicalFontSize = 8;
    private int defaultFontSize = 16;
    private int defaultFixedFontSize = 13;
    private int disabledActionModeMenuItems = MENU_ITEM_NONE;
    private int forceDark = FORCE_DARK_AUTO;
    private boolean algorithmicDarkeningAllowed;
    private boolean needInitialFocus = true;
    private PluginState pluginState = PluginState.OFF;
    private ZoomDensity defaultZoom = ZoomDensity.MEDIUM;
    private boolean lightTouchEnabled;
    private boolean enableSmoothTransition;
    private boolean savePassword;
    private boolean saveFormData;
    private boolean acceptThirdPartyCookies;
    private boolean navDump;
    private boolean useWebViewBackgroundForOverscrollBackground;
    private boolean videoOverlayForEmbeddedEncryptedVideoEnabled;
    private int userAgent;

    HostWebSettings(int targetSdk) {
        allowFileAccess = targetSdk < 30;
        acceptThirdPartyCookies = targetSdk < 21;
        if (targetSdk < 21) mixedContentMode = MIXED_CONTENT_ALWAYS_ALLOW;
    }

    void setListener(Runnable listener) {
        this.listener = listener;
    }

    private void changed() {
        Runnable current = listener;
        if (current != null) current.run();
    }

    @Override public void setJavaScriptEnabled(boolean value) { javaScriptEnabled = value; changed(); }
    @Override public boolean getJavaScriptEnabled() { return javaScriptEnabled; }

    @Override public void setJavaScriptCanOpenWindowsAutomatically(boolean value) { javaScriptCanOpenWindowsAutomatically = value; changed(); }
    @Override public boolean getJavaScriptCanOpenWindowsAutomatically() { return javaScriptCanOpenWindowsAutomatically; }

    @Override public void setDomStorageEnabled(boolean value) { domStorageEnabled = value; changed(); }
    @Override public boolean getDomStorageEnabled() { return domStorageEnabled; }

    @Override public void setDatabaseEnabled(boolean value) { databaseEnabled = value; changed(); }
    @Override public boolean getDatabaseEnabled() { return databaseEnabled; }

    @Override public void setDatabasePath(String value) { databasePath = value; changed(); }
    @Override public String getDatabasePath() { return databasePath; }

    @Override public void setGeolocationEnabled(boolean value) { geolocationEnabled = value; changed(); }
    public boolean getGeolocationEnabled() { return geolocationEnabled; }

    @Override public void setUserAgentString(String value) { userAgentString = value == null || value.isEmpty() ? DEFAULT_UA : value; changed(); }
    @Override public String getUserAgentString() { return userAgentString; }

    @Override public void setDefaultTextEncodingName(String value) { defaultTextEncodingName = value; changed(); }
    @Override public String getDefaultTextEncodingName() { return defaultTextEncodingName; }

    @Override public void setCacheMode(int value) { cacheMode = value; changed(); }
    @Override public int getCacheMode() { return cacheMode; }

    @Override public void setMixedContentMode(int value) { mixedContentMode = value; changed(); }
    @Override public int getMixedContentMode() { return mixedContentMode; }

    @Override public void setAllowContentAccess(boolean value) { allowContentAccess = value; changed(); }
    @Override public boolean getAllowContentAccess() { return allowContentAccess; }

    @Override public void setAllowFileAccess(boolean value) { allowFileAccess = value; changed(); }
    @Override public boolean getAllowFileAccess() { return allowFileAccess; }

    @Override public void setAllowFileAccessFromFileURLs(boolean value) { allowFileAccessFromFileURLs = value; changed(); }
    @Override public boolean getAllowFileAccessFromFileURLs() { return allowFileAccessFromFileURLs; }

    @Override public void setAllowUniversalAccessFromFileURLs(boolean value) { allowUniversalAccessFromFileURLs = value; changed(); }
    @Override public boolean getAllowUniversalAccessFromFileURLs() { return allowUniversalAccessFromFileURLs; }

    @Override public void setBlockNetworkLoads(boolean value) { blockNetworkLoads = value; changed(); }
    @Override public boolean getBlockNetworkLoads() { return blockNetworkLoads; }

    @Override public void setBlockNetworkImage(boolean value) { blockNetworkImage = value; changed(); }
    @Override public boolean getBlockNetworkImage() { return blockNetworkImage; }

    @Override public void setLoadsImagesAutomatically(boolean value) { loadsImagesAutomatically = value; changed(); }
    @Override public boolean getLoadsImagesAutomatically() { return loadsImagesAutomatically; }

    @Override public void setMediaPlaybackRequiresUserGesture(boolean value) { mediaPlaybackRequiresUserGesture = value; changed(); }
    @Override public boolean getMediaPlaybackRequiresUserGesture() { return mediaPlaybackRequiresUserGesture; }

    @Override public void setSafeBrowsingEnabled(boolean value) { safeBrowsingEnabled = value; changed(); }
    @Override public boolean getSafeBrowsingEnabled() { return safeBrowsingEnabled; }

    @Override public void setOffscreenPreRaster(boolean value) { offscreenPreRaster = value; changed(); }
    @Override public boolean getOffscreenPreRaster() { return offscreenPreRaster; }

    @Override public void setSupportZoom(boolean value) { supportZoom = value; changed(); }
    @Override public boolean supportZoom() { return supportZoom; }

    @Override public void setBuiltInZoomControls(boolean value) { builtInZoomControls = value; changed(); }
    @Override public boolean getBuiltInZoomControls() { return builtInZoomControls; }

    @Override public void setDisplayZoomControls(boolean value) { displayZoomControls = value; changed(); }
    @Override public boolean getDisplayZoomControls() { return displayZoomControls; }

    @Override public void setLoadWithOverviewMode(boolean value) { loadWithOverviewMode = value; changed(); }
    @Override public boolean getLoadWithOverviewMode() { return loadWithOverviewMode; }

    @Override public void setUseWideViewPort(boolean value) { useWideViewPort = value; changed(); }
    @Override public boolean getUseWideViewPort() { return useWideViewPort; }

    @Override public void setSupportMultipleWindows(boolean value) { supportMultipleWindows = value; changed(); }
    @Override public boolean supportMultipleWindows() { return supportMultipleWindows; }

    @Override public void setLayoutAlgorithm(LayoutAlgorithm value) { layoutAlgorithm = value; changed(); }
    @Override public LayoutAlgorithm getLayoutAlgorithm() { return layoutAlgorithm; }

    @Override public void setTextZoom(int value) { textZoom = value; changed(); }
    @Override public int getTextZoom() { return textZoom; }

    @Override public void setStandardFontFamily(String value) { standardFontFamily = value; changed(); }
    @Override public String getStandardFontFamily() { return standardFontFamily; }

    @Override public void setFixedFontFamily(String value) { fixedFontFamily = value; changed(); }
    @Override public String getFixedFontFamily() { return fixedFontFamily; }

    @Override public void setSansSerifFontFamily(String value) { sansSerifFontFamily = value; changed(); }
    @Override public String getSansSerifFontFamily() { return sansSerifFontFamily; }

    @Override public void setSerifFontFamily(String value) { serifFontFamily = value; changed(); }
    @Override public String getSerifFontFamily() { return serifFontFamily; }

    @Override public void setCursiveFontFamily(String value) { cursiveFontFamily = value; changed(); }
    @Override public String getCursiveFontFamily() { return cursiveFontFamily; }

    @Override public void setFantasyFontFamily(String value) { fantasyFontFamily = value; changed(); }
    @Override public String getFantasyFontFamily() { return fantasyFontFamily; }

    @Override public void setMinimumFontSize(int value) { minimumFontSize = Math.max(1, Math.min(72, value)); changed(); }
    @Override public int getMinimumFontSize() { return minimumFontSize; }

    @Override public void setMinimumLogicalFontSize(int value) { minimumLogicalFontSize = Math.max(1, Math.min(72, value)); changed(); }
    @Override public int getMinimumLogicalFontSize() { return minimumLogicalFontSize; }

    @Override public void setDefaultFontSize(int value) { defaultFontSize = Math.max(1, Math.min(72, value)); changed(); }
    @Override public int getDefaultFontSize() { return defaultFontSize; }

    @Override public void setDefaultFixedFontSize(int value) { defaultFixedFontSize = Math.max(1, Math.min(72, value)); changed(); }
    @Override public int getDefaultFixedFontSize() { return defaultFixedFontSize; }

    @Override public void setDisabledActionModeMenuItems(int value) { disabledActionModeMenuItems = value; changed(); }
    @Override public int getDisabledActionModeMenuItems() { return disabledActionModeMenuItems; }

    @Override public void setForceDark(int value) { forceDark = value; changed(); }
    @Override public int getForceDark() { return forceDark; }

    @Override public void setAlgorithmicDarkeningAllowed(boolean value) { algorithmicDarkeningAllowed = value; changed(); }
    @Override public boolean isAlgorithmicDarkeningAllowed() { return algorithmicDarkeningAllowed; }

    @Override public void setNeedInitialFocus(boolean value) { needInitialFocus = value; changed(); }
    public boolean getNeedInitialFocus() { return needInitialFocus; }

    @Override public void setPluginState(PluginState value) { pluginState = value; changed(); }
    @Override public PluginState getPluginState() { return pluginState; }

    @Override public void setDefaultZoom(ZoomDensity value) { defaultZoom = value; changed(); }
    @Override public ZoomDensity getDefaultZoom() { return defaultZoom; }

    @Override public void setLightTouchEnabled(boolean value) { lightTouchEnabled = value; changed(); }
    @Override public boolean getLightTouchEnabled() { return lightTouchEnabled; }

    @Override public void setEnableSmoothTransition(boolean value) { enableSmoothTransition = value; changed(); }
    @Override public boolean enableSmoothTransition() { return enableSmoothTransition; }

    @Override public void setSavePassword(boolean value) { savePassword = value; changed(); }
    @Override public boolean getSavePassword() { return savePassword; }

    @Override public void setSaveFormData(boolean value) { saveFormData = value; changed(); }
    @Override public boolean getSaveFormData() { return saveFormData; }

    // @SystemApi methods present in the boot framework but absent from android.jar.
    public void setAcceptThirdPartyCookies(boolean value) { acceptThirdPartyCookies = value; changed(); }
    public boolean getAcceptThirdPartyCookies() { return acceptThirdPartyCookies; }

    public void setNavDump(boolean value) { navDump = value; changed(); }
    public boolean getNavDump() { return navDump; }

    public void setUseWebViewBackgroundForOverscrollBackground(boolean value) { useWebViewBackgroundForOverscrollBackground = value; changed(); }
    public boolean getUseWebViewBackgroundForOverscrollBackground() { return useWebViewBackgroundForOverscrollBackground; }

    public void setVideoOverlayForEmbeddedEncryptedVideoEnabled(boolean value) { videoOverlayForEmbeddedEncryptedVideoEnabled = value; changed(); }
    public boolean getVideoOverlayForEmbeddedEncryptedVideoEnabled() { return videoOverlayForEmbeddedEncryptedVideoEnabled; }

    public void setUserAgent(int value) { userAgent = value; changed(); }
    public int getUserAgent() { return userAgent; }

    public void setPluginsEnabled(boolean enabled) {
        setPluginState(enabled ? PluginState.ON : PluginState.OFF);
    }

    public boolean getPluginsEnabled() { return pluginState == PluginState.ON; }

    @Override public void setGeolocationDatabasePath(String path) {}
    @Override public void setRenderPriority(RenderPriority priority) {}
}
