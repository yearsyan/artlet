package dev.artlet.services;

import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.IBinder;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Deque;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicInteger;

import static dev.artlet.services.HostServiceRegistry.NO_OP;
import static dev.artlet.services.HostServiceRegistry.UNHANDLED;

/**
 * In-process android.media.IAudioService implementation backed by Proxy.newProxyInstance.
 *
 * Requires framework-bluetooth.jar on the boot classpath (so IAudioService method signatures
 * referencing android.bluetooth.BluetoothDevice resolve cleanly) and provides complete
 * single-device AudioManager semantics:
 *   - Per-stream volumes, min/max bounds, mute, master mute, and ringer mode
 *   - Stack-based AudioFocus arbitration with IAudioFocusDispatcher loss/regain callbacks
 *   - Audio mode, speakerphone, microphone mute, and built-in speaker device descriptors
 *   - PlayerBase lifecycle tracking driving isMusicActive()
 */
public final class HostAudioService {
    private static final int NUM_STREAMS = 12;
    private static final int PLAYER_STATE_RELEASED = 0;
    private static final int PLAYER_STATE_IDLE = 1;
    private static final int PLAYER_STATE_STARTED = 2;

    // Stream index order matches AudioSystem.STREAM_* (0..11).
    private static final int[] MIN_VOLUMES = {
            1, // STREAM_VOICE_CALL
            0, // STREAM_SYSTEM
            0, // STREAM_RING
            0, // STREAM_MUSIC
            0, // STREAM_ALARM
            0, // STREAM_NOTIFICATION
            1, // STREAM_BLUETOOTH_SCO
            0, // STREAM_SYSTEM_ENFORCED
            0, // STREAM_DTMF
            0, // STREAM_TTS
            1, // STREAM_ACCESSIBILITY
            0, // STREAM_ASSISTANT
    };

    private static final int[] MAX_VOLUMES = {
            7,  // STREAM_VOICE_CALL
            7,  // STREAM_SYSTEM
            7,  // STREAM_RING
            15, // STREAM_MUSIC
            7,  // STREAM_ALARM
            7,  // STREAM_NOTIFICATION
            15, // STREAM_BLUETOOTH_SCO
            7,  // STREAM_SYSTEM_ENFORCED
            15, // STREAM_DTMF
            15, // STREAM_TTS
            15, // STREAM_ACCESSIBILITY
            15, // STREAM_ASSISTANT
    };

    private static final int[] DEFAULT_VOLUMES = {
            5,  // STREAM_VOICE_CALL
            5,  // STREAM_SYSTEM
            5,  // STREAM_RING
            10, // STREAM_MUSIC
            5,  // STREAM_ALARM
            5,  // STREAM_NOTIFICATION
            10, // STREAM_BLUETOOTH_SCO
            5,  // STREAM_SYSTEM_ENFORCED
            10, // STREAM_DTMF
            10, // STREAM_TTS
            10, // STREAM_ACCESSIBILITY
            10, // STREAM_ASSISTANT
    };

    private static final Object LOCK = new Object();
    private static final int[] sVolumes = DEFAULT_VOLUMES.clone();
    private static final int[] sLastAudible = DEFAULT_VOLUMES.clone();
    private static final boolean[] sStreamMuted = new boolean[NUM_STREAMS];
    private static boolean sMasterMuted = false;
    private static int sRingerMode = AudioManager.RINGER_MODE_NORMAL;
    private static int sMode = AudioManager.MODE_NORMAL;
    private static boolean sSpeakerphoneOn = true;
    private static boolean sMicrophoneMuted = false;
    private static boolean sBluetoothScoOn = false;
    private static boolean sBluetoothA2dpOn = false;
    private static int sAllowedCapturePolicy = AudioAttributes.ALLOW_CAPTURE_BY_ALL;
    private static int sForcedVolumeStream = AudioManager.USE_DEFAULT_STREAM_TYPE;

    private static final AtomicInteger sNextPlayerIId = new AtomicInteger(0);
    private static final ConcurrentHashMap<Integer, PlayerRecord> sPlayers = new ConcurrentHashMap<>();
    private static final Deque<FocusEntry> sFocusStack = new ArrayDeque<>();
    private static final CopyOnWriteArrayList<Object> sModeDispatchers = new CopyOnWriteArrayList<>();
    private static final CopyOnWriteArrayList<Object> sPlaybackCallbacks = new CopyOnWriteArrayList<>();
    private static final CopyOnWriteArrayList<Object> sRecordingCallbacks = new CopyOnWriteArrayList<>();
    private static final CopyOnWriteArrayList<Object> sServerStateDispatchers = new CopyOnWriteArrayList<>();
    private static volatile Object sSpeakerDeviceAttrs;

    private HostAudioService() {}

    // Keep policy on the service side. SDL consumes just the effective linear
    // gain, including for buffers that were queued before a volume change.
    private static native void nativeSetStreamGain(int stream, float gain);

    private static void publishVolumeLocked(int s) {
        float gain = mutedLocked(s) ? 0f : (float) sVolumes[s] / MAX_VOLUMES[s];
        nativeSetStreamGain(s, gain);
    }

    static void publishVolumes() {
        synchronized (LOCK) {
            for (int s = 0; s < NUM_STREAMS; ++s) publishVolumeLocked(s);
        }
    }

    private static final class PlayerRecord {
        volatile int state = PLAYER_STATE_IDLE;
        volatile int sessionId = 0;
        volatile AudioAttributes attributes;
    }

    private static final class FocusEntry {
        final String clientId;
        final Object dispatcher;
        final int focusGain;
        final AudioAttributes attributes;
        int lastDeliveredLoss = AudioManager.AUDIOFOCUS_NONE;

        FocusEntry(String clientId, Object dispatcher, int focusGain, AudioAttributes attributes) {
            this.clientId = clientId;
            this.dispatcher = dispatcher;
            this.focusGain = focusGain;
            this.attributes = attributes;
        }
    }

    private static final class FocusDispatch {
        final Object dispatcher;
        final String clientId;
        final int change;

        FocusDispatch(Object dispatcher, String clientId, int change) {
            this.dispatcher = dispatcher;
            this.clientId = clientId;
            this.change = change;
        }
    }

    public static void clear() {
        synchronized (LOCK) {
            System.arraycopy(DEFAULT_VOLUMES, 0, sVolumes, 0, NUM_STREAMS);
            System.arraycopy(DEFAULT_VOLUMES, 0, sLastAudible, 0, NUM_STREAMS);
            for (int i = 0; i < NUM_STREAMS; i++) {
                sStreamMuted[i] = false;
            }
            sMasterMuted = false;
            sRingerMode = AudioManager.RINGER_MODE_NORMAL;
            sMode = AudioManager.MODE_NORMAL;
            sSpeakerphoneOn = true;
            sMicrophoneMuted = false;
            sBluetoothScoOn = false;
            sBluetoothA2dpOn = false;
            sAllowedCapturePolicy = AudioAttributes.ALLOW_CAPTURE_BY_ALL;
            sForcedVolumeStream = AudioManager.USE_DEFAULT_STREAM_TYPE;
            sFocusStack.clear();
            publishVolumes();
        }
        sPlayers.clear();
        sModeDispatchers.clear();
        sPlaybackCallbacks.clear();
        sRecordingCallbacks.clear();
        sServerStateDispatchers.clear();
    }

    // MediaRouter builds its local route from AudioRoutesInfo. The router service
    // only supplies additional global routes, of which this device has none.
    static Object route(Object proxy, Method method, Object[] args) throws ReflectiveOperationException {
        switch (method.getName()) {
            case "getState": return method.getReturnType().getConstructor().newInstance();
            case "isPlaybackActive": return hasStartedPlayer();
            case "registerClientAsUser":
            case "unregisterClient":
            case "registerClientGroupId":
            case "setDiscoveryRequest":
            case "setSelectedRoute": return NO_OP;
            default: return UNHANDLED;
        }
    }

    public static Object invoke(Object proxy, Method method, Object[] args) throws ReflectiveOperationException {
        String name = method.getName();
        switch (name) {
            // ---- PlayerBase lifecycle ----
            case "trackPlayer": {
                int piid = sNextPlayerIId.incrementAndGet();
                sPlayers.put(piid, new PlayerRecord());
                return piid;
            }
            case "playerAttributes": {
                int piid = intArg(args, 0, -1);
                PlayerRecord pr = sPlayers.get(piid);
                if (pr != null && args != null && args.length >= 2 && args[1] instanceof AudioAttributes) {
                    pr.attributes = (AudioAttributes) args[1];
                }
                return null;
            }
            case "playerEvent": {
                int piid = intArg(args, 0, -1);
                int event = intArg(args, 1, PLAYER_STATE_IDLE);
                PlayerRecord pr = sPlayers.get(piid);
                if (pr != null) {
                    pr.state = event;
                    if (event == PLAYER_STATE_RELEASED) {
                        sPlayers.remove(piid);
                    }
                }
                return null;
            }
            case "playerSessionId": {
                int piid = intArg(args, 0, -1);
                int sid = intArg(args, 1, 0);
                PlayerRecord pr = sPlayers.get(piid);
                if (pr != null) {
                    pr.sessionId = sid;
                }
                return null;
            }
            case "releasePlayer": {
                int piid = intArg(args, 0, -1);
                sPlayers.remove(piid);
                return null;
            }
            case "startWatchingRoutes":
                return HostServiceRegistry.partial(method.getReturnType().getConstructor().newInstance());
            case "isMusicActive": {
                boolean remotely = boolArg(args, 0, false);
                if (remotely) return Boolean.FALSE;
                return hasStartedPlayer();
            }
            case "isAudioServerRunning":
                return Boolean.TRUE;

            // ---- Stream volume & mute ----
            case "getStreamVolume":
                return getStreamVolume(intArg(args, 0, AudioManager.STREAM_MUSIC));
            case "getLastAudibleStreamVolume":
                return getLastAudibleVolume(intArg(args, 0, AudioManager.STREAM_MUSIC));
            case "getStreamMinVolume":
            case "getStreamMinVolumeInt":
                return MIN_VOLUMES[clampStream(intArg(args, 0, AudioManager.STREAM_MUSIC))];
            case "getStreamMaxVolume":
                return MAX_VOLUMES[clampStream(intArg(args, 0, AudioManager.STREAM_MUSIC))];
            case "setStreamVolume":
            case "setStreamVolumeForUid":
            case "setStreamVolumeWithAttribution":
                setStreamVolume(intArg(args, 0, AudioManager.STREAM_MUSIC), intArg(args, 1, 0));
                return null;
            case "adjustStreamVolume":
            case "adjustStreamVolumeForUid":
            case "adjustStreamVolumeWithAttribution":
                adjustStreamVolume(intArg(args, 0, AudioManager.STREAM_MUSIC), intArg(args, 1, AudioManager.ADJUST_SAME));
                return null;
            case "adjustSuggestedStreamVolume":
            case "adjustSuggestedStreamVolumeWithAttribution": {
                int direction = intArg(args, 0, AudioManager.ADJUST_SAME);
                int suggested = intArg(args, 1, AudioManager.USE_DEFAULT_STREAM_TYPE);
                int stream = resolveSuggestedStream(suggested);
                adjustStreamVolume(stream, direction);
                return null;
            }
            case "isStreamMute":
                return isStreamMute(intArg(args, 0, AudioManager.STREAM_MUSIC));
            case "isMasterMute":
                synchronized (LOCK) {
                    return sMasterMuted;
                }
            case "setMasterMute":
                synchronized (LOCK) {
                    sMasterMuted = boolArg(args, 0, false);
                    publishVolumes();
                }
                return null;
            case "isVolumeFixed":
                return Boolean.FALSE;
            case "isVolumeControlUsingVolumeGroups":
                return Boolean.FALSE;
            case "getUiSoundsStreamType":
                return AudioManager.STREAM_SYSTEM;
            case "forceVolumeControlStream":
                synchronized (LOCK) {
                    sForcedVolumeStream = intArg(args, 0, AudioManager.USE_DEFAULT_STREAM_TYPE);
                }
                return null;
            case "getAudioVolumeGroups":
                return Collections.emptyList();
            case "getVolumeGroupIdForAttributes": {
                AudioAttributes aa = (args != null && args.length > 0 && args[0] instanceof AudioAttributes)
                        ? (AudioAttributes) args[0] : null;
                return streamForAttributes(aa);
            }
            case "getVolumeGroupVolumeIndex":
                return getStreamVolume(intArg(args, 0, AudioManager.STREAM_MUSIC));
            case "getVolumeGroupMaxVolumeIndex":
                return MAX_VOLUMES[clampStream(intArg(args, 0, AudioManager.STREAM_MUSIC))];
            case "getVolumeGroupMinVolumeIndex":
                return MIN_VOLUMES[clampStream(intArg(args, 0, AudioManager.STREAM_MUSIC))];
            case "getLastAudibleVolumeForVolumeGroup":
                return getLastAudibleVolume(intArg(args, 0, AudioManager.STREAM_MUSIC));
            case "isVolumeGroupMuted":
                return isStreamMute(intArg(args, 0, AudioManager.STREAM_MUSIC));
            case "setVolumeGroupVolumeIndex":
                setStreamVolume(intArg(args, 0, AudioManager.STREAM_MUSIC), intArg(args, 1, 0));
                return null;
            case "adjustVolumeGroupVolume":
                adjustStreamVolume(intArg(args, 0, AudioManager.STREAM_MUSIC), intArg(args, 1, AudioManager.ADJUST_SAME));
                return null;

            // ---- Ringer mode ----
            case "getRingerModeExternal":
            case "getRingerModeInternal":
                synchronized (LOCK) {
                    return sRingerMode;
                }
            case "setRingerModeExternal":
            case "setRingerModeInternal": {
                int mode = intArg(args, 0, AudioManager.RINGER_MODE_NORMAL);
                if (isValidRingerMode(mode)) {
                    synchronized (LOCK) {
                        sRingerMode = mode;
                        publishVolumes();
                    }
                }
                return null;
            }
            case "isValidRingerMode":
                return isValidRingerMode(intArg(args, 0, -1));
            case "isStreamAffectedByRingerMode":
                return isStreamAffectedByRingerMode(intArg(args, 0, -1));
            case "getVibrateSetting":
                return AudioManager.VIBRATE_SETTING_OFF;

            // ---- Audio Focus arbitration ----
            case "requestAudioFocus":
                return handleRequestAudioFocus(args);
            case "abandonAudioFocus":
                return handleAbandonAudioFocus(args);
            case "unregisterAudioFocusClient":
                if (args != null && args.length > 0 && args[0] instanceof String) {
                    abandonByClientId((String) args[0]);
                }
                return null;
            case "getCurrentAudioFocus":
                synchronized (LOCK) {
                    FocusEntry top = sFocusStack.peekLast();
                    return top != null ? top.focusGain : AudioManager.AUDIOFOCUS_NONE;
                }

            // ---- Audio mode & routing ----
            case "getMode":
                synchronized (LOCK) {
                    return sMode;
                }
            case "setMode": {
                int mode = intArg(args, 0, AudioManager.MODE_NORMAL);
                boolean changed;
                synchronized (LOCK) {
                    changed = (sMode != mode);
                    sMode = mode;
                }
                if (changed) {
                    notifyModeDispatchers(mode);
                }
                return null;
            }
            case "registerAudioModeDispatcher":
                if (args != null && args.length > 0 && args[0] != null) {
                    sModeDispatchers.addIfAbsent(args[0]);
                }
                return null;
            case "unregisterAudioModeDispatcher":
                if (args != null && args.length > 0 && args[0] != null) {
                    sModeDispatchers.remove(args[0]);
                }
                return null;
            case "setSpeakerphoneOn":
                synchronized (LOCK) {
                    // IAudioService.setSpeakerphoneOn(IBinder cb, boolean on, AttributionSource src)
                    sSpeakerphoneOn = boolArg(args, 1, true);
                }
                return null;
            case "isSpeakerphoneOn":
                synchronized (LOCK) {
                    return sSpeakerphoneOn;
                }
            case "setMicrophoneMute":
            case "setMicrophoneMuteFromSwitch":
                synchronized (LOCK) {
                    sMicrophoneMuted = boolArg(args, 0, false);
                }
                return null;
            case "isMicrophoneMuted":
                synchronized (LOCK) {
                    return sMicrophoneMuted;
                }
            case "setBluetoothScoOn":
                synchronized (LOCK) {
                    sBluetoothScoOn = boolArg(args, 0, false);
                }
                return null;
            case "isBluetoothScoOn":
                synchronized (LOCK) {
                    return sBluetoothScoOn;
                }
            case "setBluetoothA2dpOn":
                synchronized (LOCK) {
                    sBluetoothA2dpOn = boolArg(args, 0, false);
                }
                return null;
            case "isBluetoothA2dpOn":
                synchronized (LOCK) {
                    return sBluetoothA2dpOn;
                }
            case "startBluetoothSco":
            case "startBluetoothScoVirtualCall":
            case "stopBluetoothSco":
            case "playSoundEffect":
            case "playSoundEffectVolume":
            case "loadSoundEffects":
            case "unloadSoundEffects":
                return NO_OP;

            // ---- Devices & active playback/recording queries ----
            case "getDevicesForAttributes":
            case "getDevicesForAttributesAndUid":
            case "getDevicesForAttributesUnprotected":
            case "getAvailableCommunicationDevices": {
                Object speaker = getBuiltInSpeakerDeviceAttributes();
                return speaker != null ? Collections.singletonList(speaker) : Collections.emptyList();
            }
            case "getCommunicationDevice":
                return getBuiltInSpeakerDeviceAttributes();
            case "setCommunicationDevice":
                return Boolean.TRUE;
            case "clearCommunicationDevice":
                return null;
            case "getActivePlaybackConfigurations":
            case "getActiveRecordingConfigurations":
                return Collections.emptyList();
            case "registerPlaybackCallback":
                if (args != null && args.length > 0 && args[0] != null) {
                    sPlaybackCallbacks.addIfAbsent(args[0]);
                }
                return null;
            case "unregisterPlaybackCallback":
                if (args != null && args.length > 0 && args[0] != null) {
                    sPlaybackCallbacks.remove(args[0]);
                }
                return null;
            case "registerRecordingCallback":
                if (args != null && args.length > 0 && args[0] != null) {
                    sRecordingCallbacks.addIfAbsent(args[0]);
                }
                return null;
            case "unregisterRecordingCallback":
                if (args != null && args.length > 0 && args[0] != null) {
                    sRecordingCallbacks.remove(args[0]);
                }
                return null;
            case "registerAudioServerStateDispatcher":
                if (args != null && args.length > 0 && args[0] != null) {
                    sServerStateDispatchers.addIfAbsent(args[0]);
                }
                return null;
            case "unregisterAudioServerStateDispatcher":
                if (args != null && args.length > 0 && args[0] != null) {
                    sServerStateDispatchers.remove(args[0]);
                }
                return null;
            case "getAllowedCapturePolicy":
                synchronized (LOCK) {
                    return sAllowedCapturePolicy;
                }
            case "setAllowedCapturePolicy":
                synchronized (LOCK) {
                    sAllowedCapturePolicy = intArg(args, 0, AudioAttributes.ALLOW_CAPTURE_BY_ALL);
                }
                return 0; // AudioSystem.SUCCESS
            default:
                return UNHANDLED;
        }
    }

    private static int clampStream(int stream) {
        if (stream < 0 || stream >= NUM_STREAMS) {
            return AudioManager.STREAM_MUSIC;
        }
        return stream;
    }

    private static int resolveSuggestedStream(int suggested) {
        if (suggested != AudioManager.USE_DEFAULT_STREAM_TYPE) {
            return clampStream(suggested);
        }
        synchronized (LOCK) {
            if (sForcedVolumeStream != AudioManager.USE_DEFAULT_STREAM_TYPE) {
                return clampStream(sForcedVolumeStream);
            }
        }
        return AudioManager.STREAM_MUSIC;
    }

    private static boolean isValidRingerMode(int mode) {
        return mode == AudioManager.RINGER_MODE_SILENT
                || mode == AudioManager.RINGER_MODE_VIBRATE
                || mode == AudioManager.RINGER_MODE_NORMAL;
    }

    private static boolean isStreamAffectedByRingerMode(int stream) {
        return stream == AudioManager.STREAM_RING
                || stream == AudioManager.STREAM_NOTIFICATION
                || stream == AudioManager.STREAM_SYSTEM;
    }

    private static boolean mutedLocked(int s) {
        return sMasterMuted || sStreamMuted[s] || sVolumes[s] == 0
                || (sRingerMode != AudioManager.RINGER_MODE_NORMAL && isStreamAffectedByRingerMode(s));
    }

    private static boolean isStreamMute(int streamType) {
        synchronized (LOCK) {
            return mutedLocked(clampStream(streamType));
        }
    }

    private static int getStreamVolume(int streamType) {
        int s = clampStream(streamType);
        synchronized (LOCK) {
            return mutedLocked(s) ? MIN_VOLUMES[s] : sVolumes[s];
        }
    }

    private static int getLastAudibleVolume(int streamType) {
        int s = clampStream(streamType);
        synchronized (LOCK) {
            return sLastAudible[s];
        }
    }

    private static void setStreamVolume(int streamType, int index) {
        int s = clampStream(streamType);
        int clamped = Math.max(MIN_VOLUMES[s], Math.min(MAX_VOLUMES[s], index));
        synchronized (LOCK) {
            sVolumes[s] = clamped;
            if (clamped > 0) {
                sLastAudible[s] = clamped;
                sStreamMuted[s] = false;
            } else {
                sStreamMuted[s] = true;
            }
            publishVolumeLocked(s);
        }
    }

    private static void adjustStreamVolume(int streamType, int direction) {
        int s = clampStream(streamType);
        synchronized (LOCK) {
            if (direction == AudioManager.ADJUST_TOGGLE_MUTE) {
                direction = sStreamMuted[s] || sVolumes[s] == 0
                        ? AudioManager.ADJUST_UNMUTE : AudioManager.ADJUST_MUTE;
            }
            switch (direction) {
                case AudioManager.ADJUST_RAISE:
                    sStreamMuted[s] = false;
                    sVolumes[s] = Math.min(MAX_VOLUMES[s], sVolumes[s] + 1);
                    if (sVolumes[s] > 0) sLastAudible[s] = sVolumes[s];
                    break;
                case AudioManager.ADJUST_LOWER:
                    sVolumes[s] = Math.max(MIN_VOLUMES[s], sVolumes[s] - 1);
                    if (sVolumes[s] > 0) sLastAudible[s] = sVolumes[s];
                    break;
                case AudioManager.ADJUST_MUTE:
                    sStreamMuted[s] = true;
                    break;
                case AudioManager.ADJUST_UNMUTE:
                    sStreamMuted[s] = false;
                    if (sVolumes[s] == 0 && sLastAudible[s] > 0) {
                        sVolumes[s] = sLastAudible[s];
                    }
                    break;
                case AudioManager.ADJUST_SAME:
                default:
                    return;
            }
            publishVolumeLocked(s);
        }
    }

    private static int streamForAttributes(AudioAttributes aa) {
        if (aa == null) return AudioManager.STREAM_MUSIC;
        switch (aa.getUsage()) {
            case AudioAttributes.USAGE_VOICE_COMMUNICATION:
                return AudioManager.STREAM_VOICE_CALL;
            case AudioAttributes.USAGE_VOICE_COMMUNICATION_SIGNALLING:
                return AudioManager.STREAM_DTMF;
            case AudioAttributes.USAGE_ALARM:
                return AudioManager.STREAM_ALARM;
            case AudioAttributes.USAGE_NOTIFICATION:
            case AudioAttributes.USAGE_NOTIFICATION_EVENT:
                return AudioManager.STREAM_NOTIFICATION;
            case AudioAttributes.USAGE_NOTIFICATION_RINGTONE:
                return AudioManager.STREAM_RING;
            case AudioAttributes.USAGE_ASSISTANCE_SONIFICATION:
                return AudioManager.STREAM_SYSTEM;
            case AudioAttributes.USAGE_ASSISTANCE_ACCESSIBILITY:
                return AudioManager.STREAM_ACCESSIBILITY;
            default:
                return AudioManager.STREAM_MUSIC;
        }
    }

    private static boolean hasStartedPlayer() {
        for (PlayerRecord pr : sPlayers.values()) {
            if (pr.state == PLAYER_STATE_STARTED) {
                return true;
            }
        }
        return false;
    }

    private static int handleRequestAudioFocus(Object[] args) {
        // IAudioService.requestAudioFocus(AudioAttributes aa, int focusReqType, IBinder cb,
        //   IAudioFocusDispatcher fd, String clientId, String callingPackageName, ...)
        if (args == null || args.length < 5) {
            return AudioManager.AUDIOFOCUS_REQUEST_FAILED;
        }
        AudioAttributes aa = (args[0] instanceof AudioAttributes) ? (AudioAttributes) args[0] : null;
        int focusGain = intArg(args, 1, AudioManager.AUDIOFOCUS_GAIN);
        Object dispatcher = args[3];
        String clientId = (args[4] instanceof String) ? (String) args[4] : "";

        List<FocusDispatch> pending = new ArrayList<>();
        synchronized (LOCK) {
            removeFocusEntryLocked(clientId);
            if (!sFocusStack.isEmpty()) {
                if (focusGain == AudioManager.AUDIOFOCUS_GAIN) {
                    while (!sFocusStack.isEmpty()) {
                        FocusEntry prev = sFocusStack.removeLast();
                        if (prev.dispatcher != null) {
                            pending.add(new FocusDispatch(
                                    prev.dispatcher, prev.clientId, AudioManager.AUDIOFOCUS_LOSS));
                        }
                    }
                } else {
                    FocusEntry prevTop = sFocusStack.peekLast();
                    int loss = (focusGain == AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_MAY_DUCK)
                            ? AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK
                            : AudioManager.AUDIOFOCUS_LOSS_TRANSIENT;
                    if (prevTop != null && prevTop.dispatcher != null) {
                        prevTop.lastDeliveredLoss = loss;
                        pending.add(new FocusDispatch(prevTop.dispatcher, prevTop.clientId, loss));
                    }
                }
            }
            sFocusStack.addLast(new FocusEntry(clientId, dispatcher, focusGain, aa));
        }
        for (FocusDispatch d : pending) {
            dispatchFocusChange(d.dispatcher, d.change, d.clientId);
        }
        return AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
    }

    private static int handleAbandonAudioFocus(Object[] args) {
        // IAudioService.abandonAudioFocus(IAudioFocusDispatcher fd, String clientId, ...)
        String clientId = (args != null && args.length >= 2 && args[1] instanceof String)
                ? (String) args[1] : null;
        if (clientId != null) {
            abandonByClientId(clientId);
        }
        return AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
    }

    private static void abandonByClientId(String clientId) {
        FocusDispatch regain = null;
        synchronized (LOCK) {
            FocusEntry topBefore = sFocusStack.peekLast();
            boolean wasTop = topBefore != null && clientId.equals(topBefore.clientId);
            removeFocusEntryLocked(clientId);
            if (wasTop) {
                FocusEntry newTop = sFocusStack.peekLast();
                if (newTop != null && newTop.dispatcher != null
                        && newTop.lastDeliveredLoss != AudioManager.AUDIOFOCUS_NONE) {
                    newTop.lastDeliveredLoss = AudioManager.AUDIOFOCUS_NONE;
                    regain = new FocusDispatch(
                            newTop.dispatcher, newTop.clientId, AudioManager.AUDIOFOCUS_GAIN);
                }
            }
        }
        if (regain != null) {
            dispatchFocusChange(regain.dispatcher, regain.change, regain.clientId);
        }
    }

    private static void removeFocusEntryLocked(String clientId) {
        Iterator<FocusEntry> it = sFocusStack.iterator();
        while (it.hasNext()) {
            if (clientId.equals(it.next().clientId)) {
                it.remove();
            }
        }
    }

    private static void dispatchFocusChange(Object dispatcher, int focusChange, String clientId) {
        if (dispatcher == null) return;
        try {
            Method m = dispatcher.getClass().getMethod("dispatchAudioFocusChange", int.class, String.class);
            m.setAccessible(true);
            m.invoke(dispatcher, focusChange, clientId);
        } catch (Throwable ignored) {
            // Best-effort focus notification.
        }
    }

    private static void notifyModeDispatchers(int mode) {
        for (Object disp : sModeDispatchers) {
            if (disp == null) continue;
            try {
                Method m = disp.getClass().getMethod("dispatchAudioModeChanged", int.class);
                m.setAccessible(true);
                m.invoke(disp, mode);
            } catch (Throwable ignored) {
                // Best-effort mode notification.
            }
        }
    }

    private static Object getBuiltInSpeakerDeviceAttributes() {
        Object cached = sSpeakerDeviceAttrs;
        if (cached != null) return cached;
        try {
            Class<?> cls = Class.forName("android.media.AudioDeviceAttributes");
            // AudioDeviceAttributes(int role, int type, String address)
            // ROLE_OUTPUT = 2, TYPE_BUILTIN_SPEAKER = AudioDeviceInfo.TYPE_BUILTIN_SPEAKER (2)
            Constructor<?> ctor = cls.getConstructor(int.class, int.class, String.class);
            Object instance = ctor.newInstance(2, AudioDeviceInfo.TYPE_BUILTIN_SPEAKER, "");
            sSpeakerDeviceAttrs = instance;
            return instance;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static int intArg(Object[] args, int idx, int fallback) {
        if (args != null && idx < args.length && args[idx] instanceof Integer) {
            return (Integer) args[idx];
        }
        return fallback;
    }

    private static boolean boolArg(Object[] args, int idx, boolean fallback) {
        if (args != null && idx < args.length && args[idx] instanceof Boolean) {
            return (Boolean) args[idx];
        }
        return fallback;
    }
}
