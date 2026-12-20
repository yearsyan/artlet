package dev.artlet.services;

import android.content.Context;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Build;
import android.telephony.ServiceState;
import android.telephony.SubscriptionManager;
import android.telephony.TelephonyManager;

import java.lang.reflect.Method;
import java.util.Collections;

/** Local AIDL endpoints for a device without a modem, SIM or active subscriptions. */
final class HostTelephony {
    private static final String INTERNAL = "com.android.internal.telephony.";
    private static final int NO_SUB = SubscriptionManager.INVALID_SUBSCRIPTION_ID;

    private HostTelephony() {}

    static void install() throws Exception {
        // Proxy resolves *all* ITelephony method signatures. Earlier runtime packs
        // lack framework-telecom.jar, but can still provide the subscription services.
        try {
            Class.forName("android.telecom.PhoneAccountHandle", false, null);
            HostServiceRegistry.registerLocalAidlService(Context.TELEPHONY_SERVICE,
                    INTERNAL + "ITelephony", (p, m, a) -> phone(m.getName()));
        } catch (ClassNotFoundException missing) {
            System.err.println("[Artlet][Telephony] Update the runtime pack for ITelephony: " + missing);
        }
        HostServiceRegistry.registerLocalAidlService("isub", INTERNAL + "ISub",
                (p, m, a) -> subscriptions(m.getName()));
        HostServiceRegistry.registerLocalAidlService("iphonesubinfo", INTERNAL + "IPhoneSubInfo",
                (p, m, a) -> subscriber(m.getName()));
        HostServiceRegistry.registerLocalAidlService("telephony.registry",
                INTERNAL + "ITelephonyRegistry", HostTelephony::registry);
        HostServiceRegistry.registerLocalAidlService("device_identifiers",
                "android.os.IDeviceIdentifiersPolicyService", (p, m, a) -> {
                    if ("getSerial".equals(m.getName()) || "getSerialForPackage".equals(m.getName()))
                        return protectedIdentifier(Build.UNKNOWN);
                    return HostServiceRegistry.UNHANDLED;
                });
    }

    // Ordinary apps targeting Android 10+ cannot read non-resettable device IDs.
    // For legacy callers with READ_PHONE_STATE use the platform's unavailable value.
    private static String protectedIdentifier(String legacy) {
        HostServiceRegistry.ActivityManagerBridge bridge = HostServiceRegistry.getActivityManagerBridge();
        Context context = bridge == null ? null : bridge.applicationContext();
        if (context != null && context.getApplicationInfo().targetSdkVersion < 29) return legacy;
        throw new HostServiceRegistry.AccessDenied("Device identifiers require privileged access");
    }

    static MatrixCursor query(Uri uri, String[] projection) {
        if (!"telephony".equals(uri.getAuthority())) throw new HostServiceRegistry.AccessDenied("Cross-user telephony");
        if (!"/siminfo".equals(uri.getPath())) throw new HostServiceRegistry.AccessDenied("Restricted telephony table");
        return new MatrixCursor(projection == null
                ? new String[]{"_id", "icc_id", "sim_id", "display_name", "carrier_name", "number"}
                : projection.clone(), 0);
    }

    private static Object subscriptions(String name) {
        switch (name) {
            case "getAllSubInfoList":
            case "getActiveSubscriptionInfoList":
            case "getAvailableSubscriptionInfoList":
            case "getAccessibleSubscriptionInfoList":
            case "getOpportunisticSubscriptions":
            case "getSubscriptionsInGroup": return Collections.emptyList();
            case "getActiveSubIdList": return new int[0];
            case "getActiveSubscriptionInfo":
            case "getActiveSubscriptionInfoForIccId":
            case "getActiveSubscriptionInfoForSimSlotIndex":
            case "getSubscriptionProperty": return null;
            case "getActiveSubInfoCount":
            case "getActiveSubInfoCountMax": return 0;
            case "isActiveSubId":
            case "isSubscriptionEnabled":
            case "canDisablePhysicalSubscription": return false;
            case "getDefaultSubId":
            case "getDefaultSubIdAsUser":
            case "getDefaultDataSubId":
            case "getDefaultVoiceSubId":
            case "getDefaultVoiceSubIdAsUser":
            case "getDefaultSmsSubId":
            case "getDefaultSmsSubIdAsUser":
            case "getPreferredDataSubscriptionId":
            case "getEnabledSubscriptionId":
            case "getActiveDataSubscriptionId":
            case "getSubId": return NO_SUB;
            case "getPhoneId":
            case "getSlotIndex": return -1;
            case "getPhoneNumber":
            case "getPhoneNumberFromFirstAvailableSource": return "";
            case "setDefaultDataSubId":
            case "setDefaultVoiceSubId":
            case "setDefaultSmsSubId":
            case "setSubscriptionEnabled": throw new HostServiceRegistry.AccessDenied("MODIFY_PHONE_STATE required");
            default: return HostServiceRegistry.UNHANDLED;
        }
    }

    private static Object phone(String name) {
        switch (name) {
            case "getSimStateForSlotIndex": return TelephonyManager.SIM_STATE_ABSENT;
            case "getActivePhoneTypeForSlot":
            case "getActivePhoneType": return TelephonyManager.PHONE_TYPE_NONE;
            case "getDataState":
            case "getDataStateForSubId": return TelephonyManager.DATA_DISCONNECTED;
            case "getDataActivity":
            case "getDataActivityForSubId": return TelephonyManager.DATA_ACTIVITY_NONE;
            case "getCallState":
            case "getCallStateForSubscription": return TelephonyManager.CALL_STATE_IDLE;
            case "getNetworkType":
            case "getNetworkTypeForSubscriber":
            case "getVoiceNetworkTypeForSubscriber":
            case "getDataNetworkType":
            case "getDataNetworkTypeForSubscriber": return TelephonyManager.NETWORK_TYPE_UNKNOWN;
            case "hasIccCard":
            case "hasIccCardUsingSlotIndex":
            case "isDataEnabled":
            case "isDataEnabledForReason":
            case "isDataConnectionAllowed":
            case "isUserDataEnabled":
            case "isDataConnectivityPossible":
            case "isRadioOn":
            case "isRadioOnForSubscriber":
            case "isRadioOnWithFeature":
            case "isRadioOnForSubscriberWithFeature":
            case "isNetworkRoaming":
            case "isDataRoamingEnabled":
            case "isImsRegistered": return false;
            case "getNetworkCountryIsoForPhone": return "";
            case "getAllCellInfo":
            case "getPackagesWithCarrierPrivileges":
            case "getPackagesWithCarrierPrivilegesForAllPhones": return Collections.emptyList();
            case "getCellLocation":
            case "getDeviceSoftwareVersionForSlot":
            case "getServiceStateForSlot":
            case "getSignalStrength":
            case "getLine1NumberForDisplay": return null;
            case "getCarrierPrivilegeStatus":
            case "getCarrierPrivilegeStatusForUid":
            case "checkCarrierPrivilegesForPackage":
            case "checkCarrierPrivilegesForPackageAnyPhone": return 0;
            case "getImeiForSlot":
            case "getPrimaryImei":
            case "getMeidForSlot":
            case "getDeviceIdWithFeature":
            case "getDeviceId": return protectedIdentifier(null);
            case "setRadio":
            case "setRadioForSubscriber":
            case "setDataEnabledForReason": throw new HostServiceRegistry.AccessDenied("MODIFY_PHONE_STATE required");
            default: return HostServiceRegistry.UNHANDLED;
        }
    }

    private static Object subscriber(String name) {
        switch (name) {
            case "getDeviceId":
            case "getDeviceIdWithFeature":
            case "getDeviceIdForPhone": return protectedIdentifier(null);
            case "getSubscriberId":
            case "getSubscriberIdWithFeature":
            case "getSubscriberIdForSubscriber":
            case "getIccSerialNumber":
            case "getIccSerialNumberForSubscriber":
            case "getLine1Number":
            case "getLine1NumberForSubscriber":
            case "getLine1AlphaTagForSubscriber":
            case "getVoiceMailNumberForSubscriber": return null;
            default: return HostServiceRegistry.UNHANDLED;
        }
    }

    // No transitions can occur in this profile. Deliver the initial snapshot via the
    // framework callback stubs (which dispatch to the app's requested executor).
    private static Object registry(Object proxy, Method method, Object[] args) throws Exception {
        switch (method.getName()) {
            case "addOnSubscriptionsChangedListener":
            case "addOnOpportunisticSubscriptionsChangedListener":
                method.getParameterTypes()[2].getMethod("onSubscriptionsChanged").invoke(args[2]);
                return null;
            case "removeOnSubscriptionsChangedListener": return null;
            case "listenWithEventList":
                if (!(boolean) args[7] || args[6] == null) return null;
                Class<?> listener = method.getParameterTypes()[5];
                Object callback = args[5];
                boolean partial = false;
                for (int event : (int[]) args[6]) {
                    // android.telephony.TelephonyCallback.EVENT_* (hidden API)
                    switch (event) {
                        case 1:
                            listener.getMethod("onServiceStateChanged", ServiceState.class)
                                    .invoke(callback, new ServiceState());
                            break;
                        case 6:
                            listener.getMethod("onCallStateChanged", int.class)
                                    .invoke(callback, TelephonyManager.CALL_STATE_IDLE);
                            break;
                        case 7:
                            listener.getMethod("onDataConnectionStateChanged", int.class, int.class)
                                    .invoke(callback, TelephonyManager.DATA_DISCONNECTED,
                                            TelephonyManager.NETWORK_TYPE_UNKNOWN);
                            break;
                        case 8:
                            listener.getMethod("onDataActivity", int.class)
                                    .invoke(callback, TelephonyManager.DATA_ACTIVITY_NONE);
                            break;
                        case 23:
                            listener.getMethod("onActiveDataSubIdChanged", int.class).invoke(callback, NO_SUB);
                            break;
                        case 36:
                            listener.getMethod("onLegacyCallStateChanged", int.class, String.class)
                                    .invoke(callback, TelephonyManager.CALL_STATE_IDLE, "");
                            break;
                        default: partial = true;
                    }
                }
                return partial ? HostServiceRegistry.partial(null) : null;
            default: return HostServiceRegistry.UNHANDLED;
        }
    }
}
