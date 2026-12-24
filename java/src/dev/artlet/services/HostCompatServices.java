package dev.artlet.services;

import android.app.usage.UsageEvents;
import android.content.Context;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Process;
import android.system.OsConstants;
import android.view.inputmethod.InputMethodManager;

import java.lang.reflect.Array;
import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Minimal in-process stubs for standard Android system services commonly queried by apps and
 * framework libraries (Flutter, ExoPlayer/Media3, Jetpack, Material). Every stub reports honest
 * no-hardware / empty / disabled state so apps degrade gracefully instead of hitting null-service
 * NPEs or probing missing Binder daemons.
 */
public final class HostCompatServices {
    private static final int BIOMETRIC_ERROR_NO_HARDWARE = 12;
    private static final int STANDBY_BUCKET_ACTIVE = 10;
    private static final int ENCRYPTION_STATUS_UNSUPPORTED = 0;
    private static final int GAME_MODE_UNSUPPORTED = 0;
    private static final int GRAMMATICAL_GENDER_NOT_SPECIFIED = 0;
    private static final int CALL_STATE_IDLE = 0;

    private static final String AUTH_BINDER = "auth";
    private static final String POWERSTATS_BINDER = "powerstats";

    private static final Map<String, String> CLASS_TO_SERVICE = buildClassMap();
    private static final Map<String, IBinder> BINDERS = new ConcurrentHashMap<>();
    private static final AtomicLong sMetricsSessionSeq = new AtomicLong(1);

    private HostCompatServices() {}

    private static Map<String, String> buildClassMap() {
        Map<String, String> map = new HashMap<>();
        map.put("android.view.textservice.TextServicesManager", Context.TEXT_SERVICES_MANAGER_SERVICE);
        map.put("android.hardware.biometrics.BiometricManager", "biometric");
        map.put("android.view.accessibility.CaptioningManager", Context.CAPTIONING_SERVICE);
        map.put("android.view.textclassifier.TextClassificationManager", Context.TEXT_CLASSIFICATION_SERVICE);
        map.put("android.app.admin.DevicePolicyManager", Context.DEVICE_POLICY_SERVICE);
        map.put("android.app.SearchManager", Context.SEARCH_SERVICE);
        map.put("android.telecom.TelecomManager", Context.TELECOM_SERVICE);
        map.put("android.app.usage.UsageStatsManager", Context.USAGE_STATS_SERVICE);
        map.put("android.media.metrics.MediaMetricsManager", "media_metrics");
        map.put("android.media.projection.MediaProjectionManager", Context.MEDIA_PROJECTION_SERVICE);
        map.put("android.print.PrintManager", Context.PRINT_SERVICE);
        map.put("android.content.pm.LauncherApps", Context.LAUNCHER_APPS_SERVICE);
        map.put("android.content.pm.CrossProfileApps", "crossprofileapps");
        map.put("android.credentials.CredentialManager", "credential");
        map.put("android.content.pm.verify.domain.DomainVerificationManager", "domain_verification");
        map.put("android.companion.CompanionDeviceManager", "companiondevice");
        map.put("android.os.PerformanceHintManager", "performance_hint");
        map.put("android.app.GameManager", "game");
        map.put("android.os.DropBoxManager", Context.DROPBOX_SERVICE);
        map.put("android.app.GrammaticalInflectionManager", "grammatical_inflection");
        map.put("android.security.FileIntegrityManager", "file_integrity");
        map.put("android.app.people.PeopleManager", "people");
        map.put("android.app.usage.NetworkStatsManager", Context.NETWORK_STATS_SERVICE);
        map.put("android.net.VpnManager", "vpn_management");
        map.put("android.net.IpSecManager", "ipsec");
        map.put("android.net.ConnectivityDiagnosticsManager", "connectivity_diagnostics");
        map.put("android.os.health.SystemHealthManager", Context.SYSTEM_HEALTH_SERVICE);
        map.put("android.app.StatusBarManager", "statusbar");
        map.put("android.hardware.devicestate.DeviceStateManager", "device_state");
        map.put("android.webkit.WebViewUpdateManager", "webviewupdate");
        return Collections.unmodifiableMap(map);
    }

    public static boolean supports(String name) {
        return name != null && CLASS_TO_SERVICE.containsValue(name);
    }

    public static String serviceNameFor(Class<?> serviceClass) {
        return serviceClass == null ? null : CLASS_TO_SERVICE.get(serviceClass.getName());
    }

    static void clear() {
        BINDERS.clear();
    }

    static void install() {
        registerOptional("webviewupdate",
                "android.webkit.IWebViewUpdateService",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getCurrentWebViewPackage":
                            return SystemWebView.currentPackageInfo();
                        case "getCurrentWebViewPackageName": {
                            android.content.pm.PackageInfo info = SystemWebView.currentPackageInfo();
                            return info != null ? info.packageName : null;
                        }
                        case "waitForAndGetProvider":
                            return createWebViewProviderResponse(SystemWebView.currentPackageInfo());
                        case "getValidWebViewPackages":
                        case "getAllWebViewPackages":
                            return emptyArray(m.getReturnType());
                        case "getDefaultWebViewPackage":
                            return null;
                        case "changeProviderAndSetting": {
                            android.content.pm.PackageInfo info = SystemWebView.currentPackageInfo();
                            return info != null ? info.packageName : null;
                        }
                        case "notifyRelroCreationCompleted":
                            return HostServiceRegistry.NO_OP;
                        default:
                            return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional(Context.TEXT_SERVICES_MANAGER_SERVICE,
                "com.android.internal.textservice.ITextServicesManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "isSpellCheckerEnabled": return false;
                        case "getEnabledSpellCheckers": return emptyArray(m.getReturnType());
                        case "getCurrentSpellChecker":
                        case "getCurrentSpellCheckerSubtype": return null;
                        case "getSpellCheckerService":
                        case "finishSpellCheckerService": return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional(AUTH_BINDER,
                "android.hardware.biometrics.IAuthService",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "canAuthenticate": return BIOMETRIC_ERROR_NO_HARDWARE;
                        case "hasEnrolledBiometrics": return false;
                        case "getAuthenticatorIds": return new long[0];
                        case "getSensorProperties":
                        case "getBiometricSensorStrengths":
                        case "getEnrollmentStatusList": return Collections.emptyList();
                        case "getLastAuthenticationTime":
                        case "getCurrentAuthenticationRequestId": return -1L;
                        case "getButtonLabel":
                        case "getPromptMessage":
                        case "getSettingName":
                        case "getUiPackage":
                        case "createTestSession": return null;
                        case "cancelAuthentication":
                        case "registerEnabledOnKeyguardCallback":
                        case "registerAuthenticationStateListener":
                        case "registerIdentityCheckStateListener":
                        case "invalidateAuthenticatorIds":
                        case "resetLockout":
                        case "resetLockoutTimeBound":
                            return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional(Context.DEVICE_POLICY_SERVICE,
                "android.app.admin.IDevicePolicyManager",
                (p, m, a) -> {
                    String name = m.getName();
                    switch (name) {
                        case "getStorageEncryptionStatus": return ENCRYPTION_STATUS_UNSUPPORTED;
                        case "getKeyguardDisabledFeatures":
                        case "getPasswordQuality":
                        case "getMaximumFailedPasswordsForWipe":
                        case "getAutoTimeRequired":
                        case "getPermissionPolicy":
                        case "getSystemUpdatePolicy": return defaultTypedZeroOrNull(m.getReturnType());
                        case "isDeviceOwnerApp":
                        case "isProfileOwnerApp":
                        case "isAdminActive":
                        case "isAdminActiveWithPolicy":
                        case "getCameraDisabled":
                        case "getScreenCaptureDisabled":
                        case "isDeviceProvisioned":
                        case "isDeviceManaged":
                        case "hasDeviceOwner":
                        case "isOrganizationOwnedDeviceWithManagedProfile":
                        case "isUniqueDeviceAttestationSupported":
                        case "isComplianceAcknowledgementRequired":
                        case "isUsbDataSignalingEnabled":
                            return false;
                        case "getActiveAdmins":
                        case "getActiveAdminsForLocktask":
                        case "getCrossProfilePackages":
                        case "getKeepUninstalledPackages":
                            return Collections.emptyList();
                        case "getPermittedAccessibilityServices":
                        case "getPermittedInputMethods":
                        case "getDeviceOwnerComponentOnCallingUser":
                        case "getDeviceOwnerComponentOnAnyUser":
                        case "getProfileOwnerAsUser":
                        case "getProfileOwnerNameAsUser":
                        case "getDeviceOwnerName":
                        case "getDeviceOwnerOrganizationName":
                            return null;
                        default:
                            return emptyOrUnhandled(m);
                    }
                });

        registerOptional(Context.SEARCH_SERVICE,
                "android.app.ISearchManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getSearchableInfo":
                        case "getGlobalSearchActivity":
                        case "getWebSearchActivity":
                        case "getUserSetupSearchEngineRoleHolder": return null;
                        case "getGlobalSearchActivities":
                        case "getSearchablesInGlobalSearch": return Collections.emptyList();
                        case "isSearchEngineRoleAvailable": return false;
                        case "launchAssist":
                        case "addOnSearchEngineRoleAvailabilityChangedListener":
                        case "removeOnSearchEngineRoleAvailabilityChangedListener":
                            return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional(Context.TELECOM_SERVICE,
                "com.android.internal.telecom.ITelecomService",
                (p, m, a) -> {
                    String name = m.getName();
                    switch (name) {
                        case "isInCall":
                        case "isInManagedCall":
                        case "isInEmergencyCall":
                        case "isRinging":
                        case "isOutgoingCallPermitted":
                        case "isIncomingCallPermitted":
                        case "isVoiceMailNumber":
                        case "isTtySupported":
                        case "endCall": return false;
                        case "getCallState":
                        case "getCallStateUsingPackage":
                        case "getAllPhoneAccountsCount":
                        case "getCurrentTtyMode": return CALL_STATE_IDLE;
                        case "getDefaultDialerPackage":
                        case "getDefaultDialerPackageForUser":
                        case "getSystemDialerPackage":
                        case "getDefaultOutgoingPhoneAccount":
                        case "getPhoneAccount":
                        case "getVoiceMailNumber":
                        case "getLine1Number": return null;
                        case "registerPhoneAccount":
                        case "unregisterPhoneAccount":
                        case "clearAccounts":
                        case "cancelMissedCallsNotification":
                        case "silenceRinger":
                            return HostServiceRegistry.NO_OP;
                        default:
                            return emptyOrUnhandled(m);
                    }
                });

        registerOptional(Context.USAGE_STATS_SERVICE,
                "android.app.usage.IUsageStatsManager",
                (p, m, a) -> {
                    String name = m.getName();
                    switch (name) {
                        case "getAppStandbyBucket":
                        case "getAppMinStandbyBucket": return STANDBY_BUCKET_ACTIVE;
                        case "isAppInactive":
                        case "isAppStandbyEnabled":
                        case "isPackageExemptedFromBroadcastResponseStats": return false;
                        case "getLastTimeAnyComponentUsed": return 0L;
                        case "queryEvents":
                        case "queryEventsForPackage":
                        case "queryEventsForPackageForUser":
                        case "queryEventsForUser":
                        case "queryEventsWithFilter": return emptyUsageEvents();
                        case "registerAppUsageObserver":
                        case "unregisterAppUsageObserver":
                        case "registerUsageSessionObserver":
                        case "unregisterUsageSessionObserver":
                        case "registerAppUsageLimitObserver":
                        case "unregisterAppUsageLimitObserver":
                        case "reportChooserSelection":
                        case "reportPastUsageStart":
                        case "clearBroadcastEvents":
                        case "clearBroadcastResponseStats":
                            return HostServiceRegistry.NO_OP;
                        default:
                            return emptyOrUnhandled(m);
                    }
                });

        registerOptional("media_metrics",
                "android.media.metrics.IMediaMetricsManager",
                (p, m, a) -> {
                    String name = m.getName();
                    if (name.startsWith("get") && name.endsWith("SessionId")) {
                        return "artlet-mm-" + sMetricsSessionSeq.getAndIncrement();
                    }
                    if (name.startsWith("report") || "releaseSessionId".equals(name)) {
                        return HostServiceRegistry.NO_OP;
                    }
                    if ("checkPermission".equals(name)) return false;
                    return HostServiceRegistry.UNHANDLED;
                });

        registerOptional(Context.MEDIA_PROJECTION_SERVICE,
                "android.media.projection.IMediaProjectionManager",
                (p, m, a) -> {
                    String name = m.getName();
                    switch (name) {
                        case "hasProjectionPermission":
                        case "isCurrentProjection":
                        case "setContentRecordingSession": return false;
                        case "getActiveProjectionInfo":
                        case "getProjection":
                        case "createProjection":
                        case "createProjectionForAppContent":
                        case "addCallback": return null;
                        case "removeCallback":
                        case "stopActiveProjection":
                            return HostServiceRegistry.NO_OP;
                        default:
                            return name.startsWith("notify") ? HostServiceRegistry.NO_OP
                                    : HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional(Context.PRINT_SERVICE,
                "android.print.IPrintManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getPrintJobInfos":
                        case "getPrintServices":
                        case "getPrintServiceRecommendations": return Collections.emptyList();
                        case "getPrintJobInfo":
                        case "getCustomPrinterIcon":
                        case "print": return null;
                        case "isPrintServiceEnabled":
                        case "getBindInstantServiceAllowed": return false;
                        case "addPrintJobStateChangeListener":
                        case "removePrintJobStateChangeListener":
                        case "addPrintServicesChangeListener":
                        case "removePrintServicesChangeListener":
                        case "addPrintServiceRecommendationsChangeListener":
                        case "removePrintServiceRecommendationsChangeListener":
                        case "createPrinterDiscoverySession":
                        case "destroyPrinterDiscoverySession":
                        case "startPrinterDiscovery":
                        case "stopPrinterDiscovery":
                        case "validatePrinters":
                        case "startPrinterStateTracking":
                        case "stopPrinterStateTracking":
                        case "cancelPrintJob":
                        case "restartPrintJob":
                            return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional(Context.LAUNCHER_APPS_SERVICE,
                "android.content.pm.ILauncherApps",
                (p, m, a) -> {
                    String name = m.getName();
                    switch (name) {
                        case "getUserProfiles": return Collections.singletonList(Process.myUserHandle());
                        case "getPreInstalledSystemPackages": return Collections.emptyList();
                        case "getActivityOverrides": return Collections.emptyMap();
                        case "hasShortcutHostPermission":
                        case "isActivityEnabled":
                        case "isPackageEnabled": return false;
                        case "addOnAppsChangedListener":
                        case "removeOnAppsChangedListener":
                        case "cacheShortcuts":
                        case "pinShortcuts":
                        case "registerDumpCallback":
                            return HostServiceRegistry.NO_OP;
                        default:
                            return emptyOrUnhandled(m);
                    }
                });

        registerOptional("crossprofileapps",
                "android.content.pm.ICrossProfileApps",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getTargetUserProfiles": return Collections.emptyList();
                        case "canInteractAcrossProfiles":
                        case "canRequestInteractAcrossProfiles":
                        case "canConfigureInteractAcrossProfiles":
                        case "canUserAttemptToConfigureInteractAcrossProfiles": return false;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("credential",
                "android.credentials.ICredentialManager",
                (p, m, a) -> {
                    String name = m.getName();
                    switch (name) {
                        case "isServiceEnabled":
                        case "isEnabledCredentialProviderService": return false;
                        case "getCredentialProviderServices":
                        case "getCredentialProviderServicesForTesting": return Collections.emptyList();
                        case "registerCredentialDescription":
                        case "unregisterCredentialDescription":
                            return HostServiceRegistry.NO_OP;
                        case "executeGetCredential":
                            notifyCredentialError(a, 1,
                                    "android.credentials.GetCredentialException.TYPE_NO_CREDENTIAL",
                                    "No credential provider available");
                            return null;
                        case "executeCreateCredential":
                            notifyCredentialError(a, 1,
                                    "android.credentials.CreateCredentialException.TYPE_NO_CREATE_OPTIONS",
                                    "No credential provider available");
                            return null;
                        case "clearCredentialState":
                            notifyCredentialError(a, 1,
                                    "android.credentials.ClearCredentialStateException.TYPE_UNKNOWN",
                                    "No credential provider available");
                            return null;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("domain_verification",
                "android.content.pm.verify.domain.IDomainVerificationManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getDomainVerificationInfo":
                        case "getDomainVerificationUserState": return null;
                        case "getOwnersForDomain":
                        case "queryValidVerificationPackageNames": return Collections.emptyList();
                        case "getUriRelativeFilterGroups": return new Bundle();
                        case "setDomainVerificationStatus":
                        case "setDomainVerificationUserSelection": return 0;
                        case "setDomainVerificationLinkHandlingAllowed":
                        case "setUriRelativeFilterGroups": return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("companiondevice",
                "android.companion.ICompanionDeviceManager",
                (p, m, a) -> {
                    String name = m.getName();
                    switch (name) {
                        case "getAssociations":
                        case "getAllAssociationsForUser":
                        case "getAllAssociationsWithTransports":
                        case "getTrustedAssociationsForUser": return Collections.emptyList();
                        case "hasNotificationAccess":
                        case "canPairWithoutPrompt": return false;
                        case "getAssociationByAssociationToken":
                        case "getAssociationByDeviceId":
                        case "buildAssociationCancellationIntent":
                        case "buildPermissionTransferUserConsentIntent":
                        case "getLocalMetadata":
                        case "getPermissionSyncRequest": return null;
                        case "disassociate":
                        case "addOnAssociationsChangedListener":
                        case "removeOnAssociationsChangedListener":
                        case "addOnMessageReceivedListener":
                        case "removeOnMessageReceivedListener":
                        case "addOnTransportEventListener":
                        case "removeOnTransportEventListener":
                        case "addOnTransportsChangedListener":
                        case "removeOnTransportsChangedListener":
                        case "clearOnActionResultListener":
                            return HostServiceRegistry.NO_OP;
                        default:
                            return emptyOrUnhandled(m);
                    }
                });

        registerOptional("performance_hint",
                "android.os.IHintManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getHintSessionThreadIds": return new int[0];
                        case "getCpuHeadroomMinIntervalMillis":
                        case "getGpuHeadroomMinIntervalMillis": return -1L;
                        case "getCpuHeadroom":
                        case "getGpuHeadroom":
                        case "getClientData":
                        case "registerClient":
                        case "createHintSessionWithConfig":
                        case "getSessionChannel": return null;
                        case "closeSessionChannel":
                        case "passSessionManagerBinder":
                        case "setHintSessionThreads": return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("game",
                "android.app.IGameManagerService",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getGameMode": return GAME_MODE_UNSUPPORTED;
                        case "getAvailableGameModes": return new int[0];
                        case "getGameModeInfo": return null;
                        case "getResolutionScalingFactor": return 1.0f;
                        case "isAngleEnabled": return false;
                        case "setGameState":
                        case "setGameMode":
                        case "notifyGraphicsEnvironmentSetup":
                        case "addGameModeListener":
                        case "removeGameModeListener":
                        case "addGameStateListener":
                        case "removeGameStateListener":
                            return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional(Context.DROPBOX_SERVICE,
                "com.android.internal.os.IDropBoxManagerService",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "isTagEnabled":
                        case "isTagEnabledWithException": return false;
                        case "getNextEntry":
                        case "getNextEntryWithAttribution": return null;
                        case "addData":
                        case "addFile": return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("grammatical_inflection",
                "android.app.IGrammaticalInflectionManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getSystemGrammaticalGender":
                        case "peekSystemGrammaticalGenderByUserId": return GRAMMATICAL_GENDER_NOT_SPECIFIED;
                        case "setRequestedApplicationGrammaticalGender":
                        case "setSystemWideGrammaticalGender": return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("file_integrity",
                "android.security.IFileIntegrityService",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "createAuthToken": return null;
                        case "setupFsverity": return OsConstants.EOPNOTSUPP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("people",
                "android.app.people.IPeopleManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "isConversation": return false;
                        case "getConversation": return null;
                        case "getLastInteraction": return 0L;
                        case "addOrUpdateStatus":
                        case "clearStatus":
                        case "clearStatuses":
                        case "removeRecentConversation":
                        case "removeAllRecentConversations":
                        case "registerConversationListener":
                        case "unregisterConversationListener":
                            return HostServiceRegistry.NO_OP;
                        default:
                            return emptyOrUnhandled(m);
                    }
                });

        registerOptional(Context.NETWORK_STATS_SERVICE,
                "android.net.INetworkStatsService",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getMobileIfaces": return new String[0];
                        case "openSession":
                        case "openSessionForUsageStats":
                            return createNetworkStatsSession(m.getReturnType().getName());
                        case "forceUpdate":
                        case "advisePersistThreshold":
                        case "incrementOperationCount":
                        case "noteUidForeground":
                        case "notifyNetworkStatus":
                        case "unregisterUsageRequest":
                            return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("vpn_management",
                "android.net.IVpnManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getProvisionedVpnProfileState":
                        case "getVpnConfig":
                        case "getLegacyVpnInfo":
                        case "getAlwaysOnVpnPackage":
                        case "establishVpn":
                        case "startVpnProfile":
                        case "getFromVpnProfileStore": return null;
                        case "isAlwaysOnVpnPackageSupported":
                        case "isVpnLockdownEnabled":
                        case "isCallerCurrentAlwaysOnVpnApp":
                        case "isCallerCurrentAlwaysOnVpnLockdownApp":
                        case "prepareVpn":
                        case "provisionVpnProfile":
                        case "setAlwaysOnVpnPackage":
                        case "setAppExclusionList":
                        case "setUnderlyingNetworksForVpn":
                        case "addVpnAddress":
                        case "removeVpnAddress":
                        case "putIntoVpnProfileStore":
                        case "removeFromVpnProfileStore": return false;
                        case "getAppExclusionList":
                        case "getVpnLockdownAllowlist": return Collections.emptyList();
                        case "listFromVpnProfileStore": return new String[0];
                        case "deleteVpnProfile":
                        case "stopVpnProfile":
                        case "setVpnPackageAuthorization":
                        case "factoryReset": return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional("ipsec",
                "android.net.IIpSecService",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "releaseSecurityParameterIndex":
                        case "closeUdpEncapsulationSocket":
                        case "deleteTransform":
                        case "deleteTunnelInterface":
                        case "removeTransportModeTransforms":
                        case "applyTransportModeTransform":
                        case "applyTunnelModeTransform":
                        case "addAddressToTunnelInterface":
                        case "removeAddressFromTunnelInterface":
                        case "setNetworkForTunnelInterface":
                            return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        registerOptional(POWERSTATS_BINDER,
                "android.os.IPowerStatsService",
                (p, m, a) -> HostServiceRegistry.UNHANDLED);

        registerOptional("statusbar",
                "com.android.internal.statusbar.IStatusBarService",
                (p, m, a) -> {
                    String name = m.getName();
                    switch (name) {
                        case "getDisableFlags": return new int[]{0, 0};
                        case "isTracing":
                        case "isAgentTaskFeatureSupported":
                        case "canSetAgentTask":
                        case "doesAgentTaskSupportLaunching": return false;
                        case "getNavBarMode":
                        case "getIcon":
                        case "getLastSystemKey": return 0;
                        case "expandNotificationsPanel":
                        case "expandSettingsPanel":
                        case "collapsePanels":
                        case "disable":
                        case "disable2":
                        case "disableForUser":
                        case "disable2ForUser":
                        case "addTile":
                        case "cancelRequestAddTile":
                        case "clickTile":
                            return HostServiceRegistry.NO_OP;
                        default: return HostServiceRegistry.UNHANDLED;
                    }
                });

        final Object defaultDeviceStateInfo = createDefaultDeviceStateInfo();
        registerOptional("device_state",
                "android.hardware.devicestate.IDeviceStateManager",
                (p, m, a) -> {
                    switch (m.getName()) {
                        case "getDeviceStateInfo":
                        case "registerCallback":
                            return defaultDeviceStateInfo;
                        case "requestState":
                        case "cancelStateRequest":
                        case "requestBaseStateOverride":
                        case "cancelBaseStateOverride":
                        case "onStateRequestOverlayDismissed":
                            return HostServiceRegistry.NO_OP;
                        default:
                            return HostServiceRegistry.UNHANDLED;
                    }
                });
    }

    public static Object create(Context context, String service) {
        try {
            switch (service) {
                case Context.TEXT_SERVICES_MANAGER_SERVICE: {
                    InputMethodManager imm = (InputMethodManager) context.getSystemService(
                            Context.INPUT_METHOD_SERVICE);
                    return construct("android.view.textservice.TextServicesManager",
                            new Class<?>[]{int.class, InputMethodManager.class}, 0, imm);
                }
                case "biometric":
                    return createWithBinder(context, AUTH_BINDER,
                            "android.hardware.biometrics.BiometricManager",
                            "android.hardware.biometrics.IAuthService", false);
                case Context.CAPTIONING_SERVICE:
                    return construct("android.view.accessibility.CaptioningManager",
                            new Class<?>[]{Context.class}, context);
                case Context.TEXT_CLASSIFICATION_SERVICE:
                    return construct("android.view.textclassifier.TextClassificationManager",
                            new Class<?>[]{Context.class}, context);
                case Context.DEVICE_POLICY_SERVICE:
                    return createWithBinder(context, service,
                            "android.app.admin.DevicePolicyManager",
                            "android.app.admin.IDevicePolicyManager", false);
                case Context.SEARCH_SERVICE:
                    return construct("android.app.SearchManager",
                            new Class<?>[]{Context.class, Handler.class},
                            context, new Handler(context.getMainLooper()));
                case Context.TELECOM_SERVICE:
                    return createWithBinder(context, service,
                            "android.telecom.TelecomManager",
                            "com.android.internal.telecom.ITelecomService", false);
                case Context.USAGE_STATS_SERVICE:
                    return createWithBinder(context, service,
                            "android.app.usage.UsageStatsManager",
                            "android.app.usage.IUsageStatsManager", false);
                case "media_metrics": {
                    Class<?> iface = Class.forName("android.media.metrics.IMediaMetricsManager");
                    return construct("android.media.metrics.MediaMetricsManager",
                            new Class<?>[]{iface, int.class},
                            localInterface(service, "android.media.metrics.IMediaMetricsManager"), 0);
                }
                case Context.MEDIA_PROJECTION_SERVICE:
                    return construct("android.media.projection.MediaProjectionManager",
                            new Class<?>[]{Context.class}, context);
                case Context.PRINT_SERVICE: {
                    Class<?> iface = Class.forName("android.print.IPrintManager");
                    return construct("android.print.PrintManager",
                            new Class<?>[]{Context.class, iface, int.class, int.class},
                            context, localInterface(service, "android.print.IPrintManager"),
                            0, Process.myUid());
                }
                case Context.LAUNCHER_APPS_SERVICE:
                    return createWithBinder(context, service,
                            "android.content.pm.LauncherApps",
                            "android.content.pm.ILauncherApps", false);
                case "crossprofileapps":
                    return createWithBinder(context, service,
                            "android.content.pm.CrossProfileApps",
                            "android.content.pm.ICrossProfileApps", false);
                case "credential":
                    return createWithBinder(context, service,
                            "android.credentials.CredentialManager",
                            "android.credentials.ICredentialManager", false);
                case "domain_verification":
                    return createWithBinder(context, service,
                            "android.content.pm.verify.domain.DomainVerificationManager",
                            "android.content.pm.verify.domain.IDomainVerificationManager", false);
                case "companiondevice":
                    return createWithBinder(context, service,
                            "android.companion.CompanionDeviceManager",
                            "android.companion.ICompanionDeviceManager", true);
                case "performance_hint":
                    return Class.forName("android.os.PerformanceHintManager")
                            .getMethod("create").invoke(null);
                case "game":
                    return createWithBinder(context, service,
                            "android.app.GameManager",
                            "android.app.IGameManagerService", false);
                case Context.DROPBOX_SERVICE:
                    return createWithBinder(context, service,
                            "android.os.DropBoxManager",
                            "com.android.internal.os.IDropBoxManagerService", false);
                case "grammatical_inflection":
                    return createWithBinder(context, service,
                            "android.app.GrammaticalInflectionManager",
                            "android.app.IGrammaticalInflectionManager", false);
                case "file_integrity":
                    return createWithBinder(context, service,
                            "android.security.FileIntegrityManager",
                            "android.security.IFileIntegrityService", false);
                case "people":
                    return createWithBinder(context, service,
                            "android.app.people.PeopleManager",
                            "android.app.people.IPeopleManager", false);
                case Context.NETWORK_STATS_SERVICE:
                    return createWithBinder(context, service,
                            "android.app.usage.NetworkStatsManager",
                            "android.net.INetworkStatsService", false);
                case "vpn_management":
                    return createWithBinder(context, service,
                            "android.net.VpnManager",
                            "android.net.IVpnManager", false);
                case "ipsec":
                    return createWithBinder(context, service,
                            "android.net.IpSecManager",
                            "android.net.IIpSecService", false);
                case "connectivity_diagnostics":
                    return HostServiceRegistry.createManager(context, Context.CONNECTIVITY_SERVICE,
                            Class.forName("android.net.ConnectivityDiagnosticsManager"),
                            "android.net.IConnectivityManager");
                case Context.SYSTEM_HEALTH_SERVICE:
                    return construct("android.os.health.SystemHealthManager", new Class<?>[0]);
                case "statusbar":
                    return construct("android.app.StatusBarManager",
                            new Class<?>[]{Context.class}, context);
                case "device_state":
                    return construct("android.hardware.devicestate.DeviceStateManager",
                            new Class<?>[0]);
                case "webviewupdate": {
                    Class<?> iface = Class.forName("android.webkit.IWebViewUpdateService");
                    return construct("android.webkit.WebViewUpdateManager",
                            new Class<?>[]{iface},
                            localInterface("webviewupdate", "android.webkit.IWebViewUpdateService"));
                }
                default:
                    return null;
            }
        } catch (Throwable t) {
            System.err.println("[Artlet][CompatServices] Failed to create " + service + ": " + t);
            return null;
        }
    }

    private static void registerOptional(String serviceName, String ifaceName, InvocationHandler handler) {
        try {
            IBinder binder = HostServiceRegistry.registerLocalAidlService(serviceName, ifaceName, handler);
            BINDERS.put(serviceName, binder);
        } catch (ClassNotFoundException ignored) {
            // Optional on bare libcore probes or older Runtime Packs lacking this framework class.
        } catch (Throwable t) {
            System.err.println("[Artlet][CompatServices] Failed to register " + serviceName + ": " + t);
        }
    }

    private static IInterface localInterface(String serviceName, String ifaceName) {
        IBinder binder = BINDERS.get(serviceName);
        if (binder == null) {
            throw new IllegalStateException("Missing compat service binder " + serviceName);
        }
        IInterface iface = binder.queryLocalInterface(ifaceName);
        if (iface == null) {
            throw new IllegalStateException("Missing local interface " + ifaceName);
        }
        return iface;
    }

    private static Object createWithBinder(Context context, String binderKey,
                                           String managerClass, String ifaceName,
                                           boolean serviceFirst) throws Exception {
        Class<?> iface = Class.forName(ifaceName);
        IInterface local = localInterface(binderKey, ifaceName);
        if (serviceFirst) {
            return construct(managerClass, new Class<?>[]{iface, Context.class}, local, context);
        }
        return construct(managerClass, new Class<?>[]{Context.class, iface}, context, local);
    }

    private static Object construct(String className, Class<?>[] signature, Object... args) throws Exception {
        Class<?> type = Class.forName(className);
        Constructor<?> ctor = type.getDeclaredConstructor(signature);
        ctor.setAccessible(true);
        return ctor.newInstance(args);
    }

    private static Object emptyArray(Class<?> returnType) {
        return returnType.isArray() ? Array.newInstance(returnType.getComponentType(), 0) : null;
    }

    private static Object defaultTypedZeroOrNull(Class<?> rt) {
        return HostServiceRegistry.defaultValueFor(rt);
    }

    static Object emptyOrUnhandled(Method method) {
        Class<?> rt = method.getReturnType();
        if (rt == List.class) return Collections.emptyList();
        if (rt == Map.class) return Collections.emptyMap();
        if (rt.getName().endsWith("ParceledListSlice")) {
            return emptyParceledListSlice(rt);
        }
        return HostServiceRegistry.UNHANDLED;
    }

    private static Object emptyParceledListSlice(Class<?> sliceCls) {
        try {
            return sliceCls.getMethod("emptyList").invoke(null);
        } catch (ReflectiveOperationException ignored) {
            try {
                Constructor<?> ctor = sliceCls.getConstructor(List.class);
                return ctor.newInstance(Collections.emptyList());
            } catch (ReflectiveOperationException e) {
                return null;
            }
        }
    }

    private static UsageEvents emptyUsageEvents() {
        try {
            Constructor<UsageEvents> ctor = UsageEvents.class.getDeclaredConstructor();
            ctor.setAccessible(true);
            return ctor.newInstance();
        } catch (ReflectiveOperationException e) {
            return null;
        }
    }

    private static void notifyCredentialError(Object[] args, int cbIndex, String type, String msg) {
        if (args == null || args.length <= cbIndex || args[cbIndex] == null) return;
        Object cb = args[cbIndex];
        try {
            Method onError = cb.getClass().getMethod("onError", String.class, String.class);
            onError.setAccessible(true);
            onError.invoke(cb, type, msg);
        } catch (Throwable ignored) {
            // Best-effort callback when no credential provider is configured.
        }
    }

    private static Object createDefaultDeviceStateInfo() {
        try {
            Class<?> cfgCls = Class.forName("android.hardware.devicestate.DeviceState$Configuration");
            Constructor<?> cfgCtor = cfgCls.getDeclaredConstructor(
                    int.class, String.class, android.util.ArraySet.class, android.util.ArraySet.class);
            cfgCtor.setAccessible(true);
            Object cfg = cfgCtor.newInstance(
                    0, "DEFAULT", new android.util.ArraySet<>(), new android.util.ArraySet<>());
            Class<?> stateCls = Class.forName("android.hardware.devicestate.DeviceState");
            Constructor<?> stateCtor = stateCls.getDeclaredConstructor(cfgCls);
            stateCtor.setAccessible(true);
            Object state = stateCtor.newInstance(cfg);
            java.util.ArrayList<Object> supported = new java.util.ArrayList<>(1);
            supported.add(state);
            Class<?> infoCls = Class.forName("android.hardware.devicestate.DeviceStateInfo");
            Constructor<?> infoCtor = infoCls.getDeclaredConstructor(
                    java.util.ArrayList.class, stateCls, stateCls);
            infoCtor.setAccessible(true);
            return infoCtor.newInstance(supported, state, state);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Object createWebViewProviderResponse(android.content.pm.PackageInfo info) {
        try {
            int status = info != null ? 0 /* STATUS_SUCCESS */ : 4 /* STATUS_FAILED_LISTING_WEBVIEW_PACKAGES */;
            return construct("android.webkit.WebViewProviderResponse",
                    new Class<?>[]{android.content.pm.PackageInfo.class, int.class}, info, status);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Object createNetworkStatsSession(String sessionIface) {
        try {
            return HostServiceRegistry.createLocalAidlInterface(sessionIface, (p, m, a) -> {
                switch (m.getName()) {
                    case "close": return HostServiceRegistry.NO_OP;
                    case "getRelevantUids": return new int[0];
                    default: return HostServiceRegistry.UNHANDLED;
                }
            });
        } catch (Throwable t) {
            return null;
        }
    }
}
