#!/usr/bin/env python3
"""End-to-end verification for Android 9+ AppComponentFactory (all 6 hooks:
instantiateClassLoader, instantiateApplication, instantiateProvider including fallback
for an absent dynamic plugin provider class, instantiateActivity, instantiateService,
instantiateReceiver) plus shared ARM64 ABI families (libz exports, callbacks, gzip/VFS, dictionaries,
POSIX sigismember/sigismember64, libm sincosf/fmaf, FORTIFY __FD_CLR_chk).
"""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import platform
import re
import shutil
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
import zipfile


MANIFEST_XML = """<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="dev.artlet.factorytest"
    android:versionCode="1"
    android:versionName="1.0">
    <uses-sdk android:minSdkVersion="28" android:targetSdkVersion="35" />
    <application
        android:name=".TestApp"
        android:appComponentFactory=".TestComponentFactory"
        android:label="FactoryTest">
        <provider
            android:name="com.example.missing.DynamicPluginProvider"
            android:authorities="dev.artlet.factorytest.dynamic"
            android:exported="false" />
        <service
            android:name=".EchoService"
            android:exported="false" />
        <receiver
            android:name=".PingReceiver"
            android:exported="false">
            <intent-filter>
                <action android:name="dev.artlet.factorytest.PING" />
            </intent-filter>
        </receiver>
        <activity
            android:name=".MainActivity"
            android:exported="true">
            <intent-filter>
                <action android:name="android.intent.action.MAIN" />
                <category android:name="android.intent.category.LAUNCHER" />
            </intent-filter>
        </activity>
    </application>
</manifest>
"""

TEST_FACTORY_JAVA = """package dev.artlet.factorytest;

import android.app.Activity;
import android.app.AppComponentFactory;
import android.app.Application;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.database.Cursor;
import android.net.Uri;

import java.util.concurrent.CopyOnWriteArrayList;

public final class TestComponentFactory extends AppComponentFactory {
    public static final CopyOnWriteArrayList<String> HOOKS = new CopyOnWriteArrayList<>();

    public static final class FallbackProvider extends ContentProvider {
        @Override public boolean onCreate() { HOOKS.add("fallbackProvider.onCreate"); return true; }
        @Override public Cursor query(Uri u, String[] p, String s, String[] a, String o) { return null; }
        @Override public String getType(Uri u) { return null; }
        @Override public Uri insert(Uri u, ContentValues v) { return null; }
        @Override public int delete(Uri u, String s, String[] a) { return 0; }
        @Override public int update(Uri u, ContentValues v, String s, String[] a) { return 0; }
    }

    public static final class WrappingClassLoader extends ClassLoader {
        WrappingClassLoader(ClassLoader parent) { super(parent); }

        @Override public Class<?> loadClass(String name) throws ClassNotFoundException {
            if (name.equals(ProbeDrawable.class.getName())) HOOKS.add("loadDrawable");
            return super.loadClass(name);
        }
    }

    public static final class ProbeDrawable extends android.graphics.drawable.ColorDrawable {
        // The in-memory XML has no compiled style attributes to resolve.
        @Override public void inflate(android.content.res.Resources res, org.xmlpull.v1.XmlPullParser xml,
                android.util.AttributeSet attrs, android.content.res.Resources.Theme theme) {}
    }

    @Override
    public ClassLoader instantiateClassLoader(ClassLoader cl, ApplicationInfo aInfo) {
        HOOKS.add("classLoader");
        return new WrappingClassLoader(cl);
    }

    @Override
    public Application instantiateApplication(ClassLoader cl, String className)
            throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        HOOKS.add("application:" + className);
        return super.instantiateApplication(cl, className);
    }

    @Override
    public ContentProvider instantiateProvider(ClassLoader cl, String className)
            throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        HOOKS.add("provider:" + className);
        if ("com.example.missing.DynamicPluginProvider".equals(className)) {
            return new FallbackProvider();
        }
        return super.instantiateProvider(cl, className);
    }

    @Override
    public Activity instantiateActivity(ClassLoader cl, String className, Intent intent)
            throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        HOOKS.add("activity:" + className);
        return super.instantiateActivity(cl, className, intent);
    }

    @Override
    public Service instantiateService(ClassLoader cl, String className, Intent intent)
            throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        HOOKS.add("service:" + className);
        return super.instantiateService(cl, className, intent);
    }

    @Override
    public BroadcastReceiver instantiateReceiver(ClassLoader cl, String className, Intent intent)
            throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        HOOKS.add("receiver:" + className);
        return super.instantiateReceiver(cl, className, intent);
    }
}
"""

TEST_APP_JAVA = """package dev.artlet.factorytest;

import android.app.Application;

public final class TestApp extends Application {
    @Override
    public void onCreate() {
        super.onCreate();
        TestComponentFactory.HOOKS.add("app.onCreate");
    }
}
"""

ECHO_SERVICE_JAVA = """package dev.artlet.factorytest;

import android.app.Service;
import android.content.Intent;
import android.os.IBinder;

public final class EchoService extends Service {
    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        TestComponentFactory.HOOKS.add("service.onStartCommand");
        MainActivity.maybeWriteReport(this);
        stopSelf(startId);
        return START_NOT_STICKY;
    }
    @Override public IBinder onBind(Intent intent) { return null; }
}
"""

PING_RECEIVER_JAVA = """package dev.artlet.factorytest;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

public final class PingReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        TestComponentFactory.HOOKS.add("receiver.onReceive");
        MainActivity.maybeWriteReport(context);
    }
}
"""

MAIN_ACTIVITY_JAVA = """package dev.artlet.factorytest;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.os.Bundle;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;

public final class MainActivity extends Activity {
    private static native String nativeRunAbiFamiliesProbe();
    private static native void nativeQuickExitProbe(String path);
    private static native boolean nativeWideStdin();
    private static native String nativeResources(android.content.res.AssetManager assets,
            int density, int orientation, int widthDp, int heightDp);
    private static volatile String sNdkResult = "SKIPPED";
    private static volatile String sMediaCodecResult = "SKIPPED";
    private static volatile boolean sClassLoaderWrapped = false;

    private static String probeMediaCodecZeroDevice() {
        try {
            MediaCodecList allList = new MediaCodecList(MediaCodecList.ALL_CODECS);
            MediaCodecInfo[] infos = allList.getCodecInfos();
            if (infos == null || infos.length != 0) return "CODEC_INFOS_NONEMPTY";
            if (MediaCodecList.getCodecCount() != 0) return "CODEC_COUNT_NONZERO";
            MediaFormat fmt = MediaFormat.createVideoFormat("video/avc", 1280, 720);
            if (allList.findDecoderForFormat(fmt) != null) return "FIND_DECODER_NONNULL";
            try {
                MediaCodec codec = MediaCodec.createDecoderByType("video/avc");
                codec.release();
                return "CREATE_DECODER_UNEXPECTED_OK";
            } catch (IOException expected) {
                return "MEDIA_CODEC_ZERO_OK";
            }
        } catch (Throwable t) {
            return "MEDIA_CODEC_ERR:" + t.getClass().getSimpleName() + ":" + t.getMessage();
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        try {
            org.xmlpull.v1.XmlPullParser xml = android.util.Xml.newPullParser();
            xml.setInput(new java.io.StringReader("<drawable class='"
                    + TestComponentFactory.ProbeDrawable.class.getName() + "'/>"));
            android.graphics.drawable.Drawable drawable =
                    android.graphics.drawable.Drawable.createFromXml(getResources(), xml);
            if (!(drawable instanceof TestComponentFactory.ProbeDrawable)
                    || !TestComponentFactory.HOOKS.contains("loadDrawable")) {
                throw new AssertionError("DrawableInflater bypassed the factory class loader");
            }
        } catch (java.io.IOException | org.xmlpull.v1.XmlPullParserException e) {
            throw new AssertionError(e);
        }
        sClassLoaderWrapped = getClassLoader() instanceof TestComponentFactory.WrappingClassLoader;
        sMediaCodecResult = probeMediaCodecZeroDevice();
        try {
            System.loadLibrary("abi_family_probe");
            java.io.File marker = new java.io.File(getFilesDir(), "quick-exit");
            if (marker.isFile()) {
                if (!nativeWideStdin()) throw new AssertionError("wide stdin");
                nativeQuickExitProbe(marker.getAbsolutePath());
            }
            sNdkResult = nativeRunAbiFamiliesProbe();
            // The libdl fixture supplies a different probe library in this same APK.
            if ("ABI_FAMILIES_OK".equals(sNdkResult)) {
                android.content.res.Configuration cfg = getResources().getConfiguration();
                String failure = nativeResources(getAssets(), cfg.densityDpi, cfg.orientation,
                        cfg.screenWidthDp, cfg.screenHeightDp);
                if (failure != null) sNdkResult = failure;
            }
        } catch (UnsatisfiedLinkError ignored) {
            sNdkResult = "NO_NDK";
        }
        TextView tv = new TextView(this);
        tv.setText("FACTORY_TEST");
        setContentView(tv);

        startService(new Intent(this, EchoService.class));
        sendBroadcast(new Intent("dev.artlet.factorytest.PING").setPackage(getPackageName()));
        maybeWriteReport(this);
    }

    static void maybeWriteReport(Context ctx) {
        try {
            JSONObject obj = new JSONObject();
            obj.put("hooks", new JSONArray(TestComponentFactory.HOOKS));
            obj.put("classLoaderWrapped", sClassLoaderWrapped);
            obj.put("mediaCodecResult", sMediaCodecResult);
            obj.put("ndkResult", sNdkResult);
            File out = new File(ctx.getFilesDir(), "factory_report.json");
            File tmp = new File(ctx.getFilesDir(), "factory_report.json.tmp");
            try (FileOutputStream fos = new FileOutputStream(tmp)) {
                fos.write(obj.toString(2).getBytes(StandardCharsets.UTF_8));
            }
            tmp.renameTo(out);
        } catch (Throwable t) {
            throw new RuntimeException(t);
        }
    }
}
"""

ABI_FAMILY_PROBE_C = r"""
#define _GNU_SOURCE
#include <android/dlext.h>
#include <android/fdsan.h>
#include <android/log.h>
#include <complex.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <ifaddrs.h>
#include <inttypes.h>
#include <jni.h>
#include <langinfo.h>
#include <locale.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <regex.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include <sys/system_properties.h>
#include <sys/times.h>
#include <threads.h>
#include <time.h>
#include <uchar.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>
#include <zlib.h>

extern const char* probe_libz(void);
extern const char* probe_bionic_system(JNIEnv* env);
extern const char* probe_bionic_files(void);
extern const char* probe_bionic_net(void);
extern const char* probe_bionic_timer(void);
extern const char* probe_bionic_vfs(void);
extern const char* probe_bionic_callbacks(void);
extern const char* probe_bionic_diagnostics(void);
extern const char* probe_bionic_stdio(void);
extern const char* probe_bionic_native(void);
extern const char* probe_bionic_transfer(void);
extern const char* probe_bionic_session(void);
extern int __b64_ntop(const unsigned char* src, size_t srclength, char* target, size_t targsize);
extern int __b64_pton(const char* src, unsigned char* target, size_t targsize);

typedef struct {
    mtx_t mtx;
    int shared_val;
    pthread_barrier_t barrier;
    int serial_count;
} C11SyncState;

static int g_once_runs = 0;
static void probe_once_fn(void) { g_once_runs += 1; }

static int c11_worker(void* arg) {
    C11SyncState* st = (C11SyncState*)arg;
    if (mtx_lock(&st->mtx) != thrd_success) return -1;
    st->shared_val += 41;
    if (mtx_unlock(&st->mtx) != thrd_success) return -2;
    int brc = pthread_barrier_wait(&st->barrier);
    if (brc == PTHREAD_BARRIER_SERIAL_THREAD) {
        __sync_fetch_and_add(&st->serial_count, 1);
    } else if (brc != 0) {
        return -3;
    }
    return 77;
}

JNIEXPORT jstring JNICALL
Java_dev_artlet_factorytest_MainActivity_nativeRunAbiFamiliesProbe(JNIEnv* env, jclass cls) {
    (void)cls;

    // 1. POSIX sigsetops + sigismember + Bionic 64-bit variants
    sigset_t set;
    if (sigemptyset(&set) != 0) return (*env)->NewStringUTF(env, "SIGEMPTY_FAIL");
    if (sigismember(&set, SIGUSR1) != 0) return (*env)->NewStringUTF(env, "SIGISMEM_INIT_FAIL");
    if (sigaddset(&set, SIGUSR1) != 0) return (*env)->NewStringUTF(env, "SIGADD_FAIL");
    if (sigismember(&set, SIGUSR1) != 1) return (*env)->NewStringUTF(env, "SIGISMEM_SET_FAIL");
    if (sigdelset(&set, SIGUSR1) != 0) return (*env)->NewStringUTF(env, "SIGDEL_FAIL");
    if (sigismember(&set, SIGUSR1) != 0) return (*env)->NewStringUTF(env, "SIGISMEM_CLR_FAIL");

    sigset64_t set64;
    if (sigemptyset64(&set64) != 0) return (*env)->NewStringUTF(env, "SIGEMPTY64_FAIL");
    if (sigaddset64(&set64, 42) != 0) return (*env)->NewStringUTF(env, "SIGADD64_FAIL");
    if (sigismember64(&set64, 42) != 1) return (*env)->NewStringUTF(env, "SIGISMEM64_FAIL");

    const char* system_failure = probe_bionic_system(env);
    if (system_failure) return (*env)->NewStringUTF(env, system_failure);
    const char* files_failure = probe_bionic_files();
    if (files_failure) return (*env)->NewStringUTF(env, files_failure);
    const char* net_failure = probe_bionic_net();
    if (net_failure) return (*env)->NewStringUTF(env, net_failure);
    const char* timer_failure = probe_bionic_timer();
    if (timer_failure) return (*env)->NewStringUTF(env, timer_failure);
    const char* vfs_failure = probe_bionic_vfs();
    if (vfs_failure) return (*env)->NewStringUTF(env, vfs_failure);
    const char* callbacks_failure = probe_bionic_callbacks();
    if (callbacks_failure) return (*env)->NewStringUTF(env, callbacks_failure);
    const char* diagnostics_failure = probe_bionic_diagnostics();
    if (diagnostics_failure) return (*env)->NewStringUTF(env, diagnostics_failure);
    const char* stdio_failure = probe_bionic_stdio();
    if (stdio_failure) return (*env)->NewStringUTF(env, stdio_failure);
    const char* native_failure = probe_bionic_native();
    if (native_failure) return (*env)->NewStringUTF(env, native_failure);
    const char* transfer_failure = probe_bionic_transfer();
    if (transfer_failure) return (*env)->NewStringUTF(env, transfer_failure);

    // 2. zlib deflateSetDictionary + inflateSetDictionary round-trip
    const char* zlib_failure = probe_libz();
    if (zlib_failure) return (*env)->NewStringUTF(env, zlib_failure);
    const Bytef dict[] = "artlet-shared-dictionary-payload-2026";
    const Bytef plain[] = "artlet-shared-dictionary-payload-2026 hello world artlet-shared-dictionary-payload-2026";
    Bytef comp[256];
    Bytef decomp[256];

    z_stream ds;
    memset(&ds, 0, sizeof(ds));
    if (deflateInit(&ds, Z_DEFAULT_COMPRESSION) != Z_OK) return (*env)->NewStringUTF(env, "DEFLATE_INIT_FAIL");
    if (deflateSetDictionary(&ds, dict, (uInt)(sizeof(dict) - 1)) != Z_OK) return (*env)->NewStringUTF(env, "DEFLATE_SETDICT_FAIL");
    ds.next_in = (Bytef*)plain;
    ds.avail_in = (uInt)(sizeof(plain) - 1);
    ds.next_out = comp;
    ds.avail_out = sizeof(comp);
    if (deflate(&ds, Z_FINISH) != Z_STREAM_END) return (*env)->NewStringUTF(env, "DEFLATE_FAIL");
    uInt comp_len = (uInt)(sizeof(comp) - ds.avail_out);
    deflateEnd(&ds);

    z_stream is;
    memset(&is, 0, sizeof(is));
    if (inflateInit(&is) != Z_OK) return (*env)->NewStringUTF(env, "INFLATE_INIT_FAIL");
    is.next_in = comp;
    is.avail_in = comp_len;
    is.next_out = decomp;
    is.avail_out = sizeof(decomp);
    int rc = inflate(&is, Z_FINISH);
    if (rc == Z_NEED_DICT) {
        if (inflateSetDictionary(&is, dict, (uInt)(sizeof(dict) - 1)) != Z_OK) {
            inflateEnd(&is);
            return (*env)->NewStringUTF(env, "INFLATE_SETDICT_FAIL");
        }
        rc = inflate(&is, Z_FINISH);
    }
    uInt decomp_len = (uInt)(sizeof(decomp) - is.avail_out);
    inflateEnd(&is);
    if (rc != Z_STREAM_END || decomp_len != (sizeof(plain) - 1) || memcmp(decomp, plain, decomp_len) != 0) {
        return (*env)->NewStringUTF(env, "ZLIB_DICT_MISMATCH");
    }

    // 3. libm shared family (fmaf, copysignf, log2f, nan)
    float fm = fmaf(2.0f, 3.0f, 4.0f);
    if (fabsf(fm - 10.0f) > 1e-4f) return (*env)->NewStringUTF(env, "FMAF_FAIL");
    if (fabsf(log2f(8.0f) - 3.0f) > 1e-4f) return (*env)->NewStringUTF(env, "LOG2F_FAIL");
    if (!isnan(nan(""))) return (*env)->NewStringUTF(env, "NAN_FAIL");

    // 4. FORTIFY FD_SET / FD_CLR / FD_ISSET + stpcpy
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(7, &fds);
    if (!FD_ISSET(7, &fds)) return (*env)->NewStringUTF(env, "FD_SET_FAIL");
    FD_CLR(7, &fds);
    if (FD_ISSET(7, &fds)) return (*env)->NewStringUTF(env, "FD_CLR_FAIL");

    char buf[32];
    char* end = stpcpy(buf, "artlet");
    if ((end - buf) != 6 || strcmp(buf, "artlet") != 0) return (*env)->NewStringUTF(env, "STPCPY_FAIL");

    // 5. POSIX regex (specifically tests REG_NEWLINE vs REG_NOSUB flag mapping and 64-bit regmatch_t!)
    regex_t re;
    regmatch_t pm[2];
    if (regcomp(&re, "^art(let)$", REG_EXTENDED | REG_ICASE | REG_NEWLINE) != 0) {
        return (*env)->NewStringUTF(env, "REGCOMP_FAIL");
    }
    if (regexec(&re, "line1\nARTLET\nline3", 2, pm, 0) != 0 || pm[0].rm_so != 6 || pm[0].rm_eo != 12 ||
        pm[1].rm_so != 9 || pm[1].rm_eo != 12) {
        regfree(&re);
        return (*env)->NewStringUTF(env, "REGEXEC_FAIL");
    }
    regfree(&re);

    // 6. POSIX *_l locale family (both explicit locale_t and LC_GLOBAL_LOCALE)
    locale_t loc = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    if (!islower_l('a', loc) || islower_l('A', loc)) return (*env)->NewStringUTF(env, "ISLOWER_L_FAIL");
    if (toupper_l('z', LC_GLOBAL_LOCALE) != 'Z') return (*env)->NewStringUTF(env, "TOUPPER_L_FAIL");
    if (!iswalpha_l(L'K', loc) || strcoll_l("abc", "abd", loc) >= 0) return (*env)->NewStringUTF(env, "WLOCALE_L_FAIL");
    if (loc) freelocale(loc);

    // 7. Time (timegm + strptime + times)
    struct tm tm_val;
    memset(&tm_val, 0, sizeof(tm_val));
    if (!strptime("2026-12-20 03:04:05", "%Y-%m-%d %H:%M:%S", &tm_val)) {
        return (*env)->NewStringUTF(env, "STRPTIME_FAIL");
    }
    if (timegm(&tm_val) != 1797735845L) return (*env)->NewStringUTF(env, "TIMEGM_FAIL");
    struct tms tms_val;
    if (times(&tms_val) == (clock_t)-1) return (*env)->NewStringUTF(env, "TIMES_FAIL");

    // 8. liblog complete family (__android_log_buf_write, __android_log_buf_print, is_loggable_len)
    if (__android_log_buf_write(LOG_ID_MAIN, ANDROID_LOG_INFO, "AbiProbe", "buf_write_ok") < 0) {
        return (*env)->NewStringUTF(env, "LOG_BUF_WRITE_FAIL");
    }
    if (__android_log_buf_print(LOG_ID_MAIN, ANDROID_LOG_INFO, "AbiProbe", "val=%d", 42) < 0) {
        return (*env)->NewStringUTF(env, "LOG_BUF_PRINT_FAIL");
    }
    if (!__android_log_is_loggable_len(ANDROID_LOG_INFO, "AbiProbe", 8, ANDROID_LOG_DEBUG)) {
        return (*env)->NewStringUTF(env, "LOG_LOGGABLE_LEN_FAIL");
    }

    // 9. Socket sendmsg / recvmsg + SCM_RIGHTS + __cmsg_nxthdr round-trip
    int sv[2] = {-1, -1};
    int pipe_fds[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || pipe(pipe_fds) != 0) {
        return (*env)->NewStringUTF(env, "SOCKETPAIR_FAIL");
    }
    char tx_byte = 'Q';
    struct iovec tx_iov = { .iov_base = &tx_byte, .iov_len = 1 };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } tx_ctrl;
    memset(&tx_ctrl, 0, sizeof(tx_ctrl));
    struct msghdr tx_msg;
    memset(&tx_msg, 0, sizeof(tx_msg));
    tx_msg.msg_iov = &tx_iov;
    tx_msg.msg_iovlen = 1;
    tx_msg.msg_control = tx_ctrl.buf;
    tx_msg.msg_controllen = sizeof(tx_ctrl.buf);
    struct cmsghdr* tx_cmsg = CMSG_FIRSTHDR(&tx_msg);
    tx_cmsg->cmsg_level = SOL_SOCKET;
    tx_cmsg->cmsg_type = SCM_RIGHTS;
    tx_cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(tx_cmsg), &pipe_fds[0], sizeof(int));
    if (CMSG_NXTHDR(&tx_msg, tx_cmsg) != NULL) return (*env)->NewStringUTF(env, "CMSG_NXTHDR_FAIL");
    if (sendmsg(sv[0], &tx_msg, 0) != 1) return (*env)->NewStringUTF(env, "SENDMSG_FAIL");

    char rx_byte = 0;
    struct iovec rx_iov = { .iov_base = &rx_byte, .iov_len = 1 };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } rx_ctrl;
    memset(&rx_ctrl, 0, sizeof(rx_ctrl));
    struct msghdr rx_msg;
    memset(&rx_msg, 0, sizeof(rx_msg));
    rx_msg.msg_iov = &rx_iov;
    rx_msg.msg_iovlen = 1;
    rx_msg.msg_control = rx_ctrl.buf;
    rx_msg.msg_controllen = sizeof(rx_ctrl.buf);
    if (recvmsg(sv[1], &rx_msg, 0) != 1 || rx_byte != 'Q') return (*env)->NewStringUTF(env, "RECVMSG_FAIL");
    struct cmsghdr* rx_cmsg = CMSG_FIRSTHDR(&rx_msg);
    int recv_fd = -1;
    if (!rx_cmsg || rx_cmsg->cmsg_level != SOL_SOCKET || rx_cmsg->cmsg_type != SCM_RIGHTS) {
        return (*env)->NewStringUTF(env, "RECVMSG_CMSG_FAIL");
    }
    memcpy(&recv_fd, CMSG_DATA(rx_cmsg), sizeof(int));
    // Verify received fd really reads from pipe_fds[1] using __write_chk
    volatile size_t wlen = 4;
    if (write(pipe_fds[1], "PING", wlen) != 4) return (*env)->NewStringUTF(env, "WRITE_CHK_FAIL");
    char pbuf[8] = {0};
    if (read(recv_fd, pbuf, 4) != 4 || memcmp(pbuf, "PING", 4) != 0) {
        return (*env)->NewStringUTF(env, "SCM_RIGHTS_READ_FAIL");
    }
    close(recv_fd);
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    close(sv[0]);
    close(sv[1]);

    // 10. pthread_rwlock_try* + pthread_attr_getstacksize + mallinfo + swprintf + posix_fallocate + __fread_chk + system_property_find
    pthread_rwlock_t rw;
    if (pthread_rwlock_init(&rw, NULL) != 0) return (*env)->NewStringUTF(env, "RWLOCK_INIT_FAIL");
    if (pthread_rwlock_trywrlock(&rw) != 0) return (*env)->NewStringUTF(env, "RWLOCK_TRYWR_FAIL");
    if (pthread_rwlock_unlock(&rw) != 0) return (*env)->NewStringUTF(env, "RWLOCK_UNLK1_FAIL");
    if (pthread_rwlock_tryrdlock(&rw) != 0) return (*env)->NewStringUTF(env, "RWLOCK_TRYRD_FAIL");
    pthread_rwlock_unlock(&rw);
    pthread_rwlock_destroy(&rw);

    pthread_attr_t pattr;
    pthread_attr_init(&pattr);
    pthread_attr_setstacksize(&pattr, 2u << 20);
    size_t got_stack = 0;
    if (pthread_attr_getstacksize(&pattr, &got_stack) != 0 || got_stack < (2u << 20)) {
        pthread_attr_destroy(&pattr);
        return (*env)->NewStringUTF(env, "ATTR_STACKSZ_FAIL");
    }
    pthread_attr_destroy(&pattr);

    struct mallinfo mi = mallinfo();
    (void)mi.arena;

    wchar_t wout[32];
    if (swprintf(wout, 32, L"ok=%d", 7) != 4 || wout[3] != L'7') {
        return (*env)->NewStringUTF(env, "SWPRINTF_FAIL");
    }

    FILE* tf = tmpfile();
    if (!tf) return (*env)->NewStringUTF(env, "TMPFILE_FAIL");
    if (posix_fallocate(fileno(tf), 0, 128) != 0) { fclose(tf); return (*env)->NewStringUTF(env, "FALLOC_FAIL"); }
    putc('X', tf);
    rewind(tf);
    volatile size_t rcnt = 1;
    char rb[4] = {0};
    if (fread(rb, 1, rcnt, tf) != 1 || rb[0] != 'X') { fclose(tf); return (*env)->NewStringUTF(env, "FREAD_CHK_FAIL"); }
    fclose(tf);

    const prop_info* pi = __system_property_find("ro.product.cpu.abi");
    if (!pi) return (*env)->NewStringUTF(env, "SYSPROP_FIND_FAIL");
    char pname[PROP_NAME_MAX] = {0};
    char pval[PROP_VALUE_MAX] = {0};
    if (__system_property_read(pi, pname, pval) <= 0 || pval[0] == '\0') {
        return (*env)->NewStringUTF(env, "SYSPROP_READ_FAIL");
    }

    void* dlh = android_dlopen_ext("libc.so", RTLD_NOW, NULL);
    if (!dlh || !dlvsym(dlh, "strlen", NULL)) return (*env)->NewStringUTF(env, "DLOPEN_EXT_FAIL");

    // 11. Complete libm.so: 128-bit long double (*l), C99 <complex.h> HFA, AArch64 <fenv.h>, Bessel & BSD
    volatile long double ld12 = 12.0L;
    volatile long double ld2 = 2.0L;
    volatile long double ld10 = 10.0L;
    volatile long double ld144 = 144.0L;
    volatile long double ldneg = -7.5L;
    volatile long double ld325 = 3.25L;
    int ld_exp = 0;
    long double ld_m = frexpl(ld12, &ld_exp);
    if (ld_exp != 4 || fabsl(ld_m - 0.75L) > 1e-9L) return (*env)->NewStringUTF(env, "FREXPL_FAIL");
    if (fabsl(ldexpl(ld_m, ld_exp) - 12.0L) > 1e-9L) return (*env)->NewStringUTF(env, "LDEXPL_FAIL");
    if (fabsl(powl(ld2, ld10) - 1024.0L) > 1e-6L) return (*env)->NewStringUTF(env, "POWL_FAIL");
    if (fabsl(sqrtl(ld144) - 12.0L) > 1e-9L) return (*env)->NewStringUTF(env, "SQRTL_FAIL");
    if (fabsl(fmal(ld2, 3.0L, 4.0L) - 10.0L) > 1e-9L) return (*env)->NewStringUTF(env, "FMAL_FAIL");
    if (fabsl(fabsl(ldneg) - 7.5L) > 1e-9L) return (*env)->NewStringUTF(env, "FABSL_FAIL");
    if (copysignl(5.0L, ldneg) != -5.0L) return (*env)->NewStringUTF(env, "COPYSIGNL_FAIL");
    if (!signbit(ldneg)) return (*env)->NewStringUTF(env, "SIGNBITL_FAIL");
    long double ld_ip = 0.0L;
    long double ld_fr = modfl(ld325, &ld_ip);
    if (fabsl(ld_ip - 3.0L) > 1e-9L || fabsl(ld_fr - 0.25L) > 1e-9L) return (*env)->NewStringUTF(env, "MODFL_FAIL");
    long double sl = 1.0L, cl = 0.0L;
    volatile long double ld0 = 0.0L;
    sincosl(ld0, &sl, &cl);
    if (fabsl(sl) > 1e-9L || fabsl(cl - 1.0L) > 1e-9L) return (*env)->NewStringUTF(env, "SINCOSL_FAIL");
    volatile double d1 = 1.0;
    volatile float f1 = 1.0f;
    if (!(nexttoward(d1, ld2) > 1.0) || !(nexttowardf(f1, ld2) > 1.0f)) {
        return (*env)->NewStringUTF(env, "NEXTTOWARD_FAIL");
    }

    // C99 <complex.h> HFA (float, double, long double)
    volatile double cr = 3.0, ci = 4.0;
    volatile float cfr = 3.0f, cfi = 4.0f;
    volatile long double clr = 3.0L, cli = 4.0L;
    if (fabs(cabs(cr + ci * I) - 5.0) > 1e-9) return (*env)->NewStringUTF(env, "CABS_FAIL");
    if (fabsf(cabsf(cfr + cfi * I) - 5.0f) > 1e-5f) return (*env)->NewStringUTF(env, "CABSF_FAIL");
    if (fabsl(cabsl(clr + cli * I) - 5.0L) > 1e-9L) return (*env)->NewStringUTF(env, "CABSL_FAIL");
    volatile double m4 = -4.0, z0 = 0.0;
    double complex csq = csqrt(m4 + z0 * I);
    if (fabs(creal(csq)) > 1e-9 || fabs(cimag(csq) - 2.0) > 1e-9) return (*env)->NewStringUTF(env, "CSQRT_FAIL");
    volatile long double cp_base = 2.0L, cp_exp = 3.0L;
    long double complex cpl = cpowl(cp_base + ld0 * I, cp_exp + ld0 * I);
    if (fabsl(creall(cpl) - 8.0L) > 1e-6L || fabsl(cimagl(cpl)) > 1e-6L) return (*env)->NewStringUTF(env, "CPOWL_FAIL");

    // <fenv.h> + FE_DFL_ENV (verifies live FPCR/FPSR updates across guest/host boundary!)
    fenv_t saved_env;
    if (fegetenv(&saved_env) != 0) return (*env)->NewStringUTF(env, "FEGETENV_FAIL");
    if (fesetround(FE_TOWARDZERO) != 0 || fegetround() != FE_TOWARDZERO) {
        fesetenv(&saved_env);
        return (*env)->NewStringUTF(env, "FESETROUND_FAIL");
    }
    feclearexcept(FE_ALL_EXCEPT);
    if (fetestexcept(FE_INEXACT) != 0) { fesetenv(&saved_env); return (*env)->NewStringUTF(env, "FECLEAR_FAIL"); }
    feraiseexcept(FE_INEXACT);
    if ((fetestexcept(FE_INEXACT) & FE_INEXACT) == 0) { fesetenv(&saved_env); return (*env)->NewStringUTF(env, "FERAISE_FAIL"); }
    if (fesetenv(FE_DFL_ENV) != 0 || fegetround() != FE_TONEAREST || fetestexcept(FE_INEXACT) != 0) {
        fesetenv(&saved_env);
        return (*env)->NewStringUTF(env, "FESETENV_DFL_FAIL");
    }
    fesetenv(&saved_env);

    // POSIX Bessel + Legacy BSD
    volatile double d0 = 0.0, d6 = 6.0, d3 = 3.0, d2 = 2.0, dm05 = -0.5;
    volatile float f0 = 0.0f, fm15 = -1.5f;
    if (fabs(j0(d0) - 1.0) > 1e-6 || fabsf(j0f(f0) - 1.0f) > 1e-5f) return (*env)->NewStringUTF(env, "BESSEL_FAIL");
    int sg1 = 0, sg2 = 0, sg3 = 0;
    (void)lgamma_r(dm05, &sg1);
    (void)lgammaf_r(fm15, &sg2);
    (void)lgammal_r(-0.5L + ld0, &sg3);
    if (sg1 != -1 || sg2 != 1 || sg3 != -1) return (*env)->NewStringUTF(env, "LGAMMA_R_FAIL");
    if (fabs(significand(d6) - 1.5) > 1e-6 || fabs(scalb(d3, d2) - 12.0) > 1e-6) {
        return (*env)->NewStringUTF(env, "BSD_LIBM_FAIL");
    }

    // 12. Engineering-complete libc.so: C11 <threads.h>, pthread_spin/barrier, fdsan,
    //     stdio_ext/fmemopen/open_memstream/dprintf, FORTIFY, getifaddrs, getrandom, b64, uchar, container degrade
    C11SyncState sync_st;
    memset(&sync_st, 0, sizeof(sync_st));
    sync_st.shared_val = 1;
    if (mtx_init(&sync_st.mtx, mtx_plain) != thrd_success) return (*env)->NewStringUTF(env, "MTX_INIT_FAIL");
    if (pthread_barrier_init(&sync_st.barrier, NULL, 2) != 0) return (*env)->NewStringUTF(env, "BARRIER_INIT_FAIL");
    thrd_t thr;
    if (thrd_create(&thr, c11_worker, &sync_st) != thrd_success) return (*env)->NewStringUTF(env, "THRD_CREATE_FAIL");
    int main_brc = pthread_barrier_wait(&sync_st.barrier);
    if (main_brc == PTHREAD_BARRIER_SERIAL_THREAD) {
        __sync_fetch_and_add(&sync_st.serial_count, 1);
    } else if (main_brc != 0) {
        return (*env)->NewStringUTF(env, "BARRIER_MAIN_FAIL");
    }
    int thr_rc = 0;
    if (thrd_join(thr, &thr_rc) != thrd_success || thr_rc != 77 || sync_st.shared_val != 42 ||
        sync_st.serial_count != 1) {
        return (*env)->NewStringUTF(env, "THRD_JOIN_FAIL");
    }
    pthread_barrier_destroy(&sync_st.barrier);
    mtx_destroy(&sync_st.mtx);

    once_flag of = ONCE_FLAG_INIT;
    g_once_runs = 0;
    call_once(&of, probe_once_fn);
    call_once(&of, probe_once_fn);
    if (g_once_runs != 1) return (*env)->NewStringUTF(env, "CALL_ONCE_FAIL");

    tss_t tkey;
    if (tss_create(&tkey, NULL) != thrd_success) return (*env)->NewStringUTF(env, "TSS_CREATE_FAIL");
    if (tss_set(tkey, (void*)0x1234) != thrd_success || tss_get(tkey) != (void*)0x1234) {
        tss_delete(tkey);
        return (*env)->NewStringUTF(env, "TSS_GETSET_FAIL");
    }
    tss_delete(tkey);

    pthread_spinlock_t spin;
    if (pthread_spin_init(&spin, PTHREAD_PROCESS_PRIVATE) != 0) return (*env)->NewStringUTF(env, "SPIN_INIT_FAIL");
    if (pthread_spin_trylock(&spin) != 0 || pthread_spin_trylock(&spin) != EBUSY) {
        return (*env)->NewStringUTF(env, "SPIN_TRY_FAIL");
    }
    pthread_spin_unlock(&spin);
    pthread_spin_destroy(&spin);

    int fdp[2] = {-1, -1};
    if (pipe(fdp) != 0) return (*env)->NewStringUTF(env, "FDSAN_PIPE_FAIL");
    uint64_t ftag = android_fdsan_create_owner_tag(ANDROID_FDSAN_OWNER_TYPE_UNIQUE_FD, 0xCAFEBABEull);
    android_fdsan_exchange_owner_tag(fdp[0], 0, ftag);
    if (android_fdsan_get_owner_tag(fdp[0]) != ftag) return (*env)->NewStringUTF(env, "FDSAN_TAG_FAIL");
    if (dprintf(fdp[1], "dp=%d", 99) != 5) return (*env)->NewStringUTF(env, "DPRINTF_FAIL");
    char dpbuf[8] = {0};
    if (read(fdp[0], dpbuf, 5) != 5 || memcmp(dpbuf, "dp=99", 5) != 0) return (*env)->NewStringUTF(env, "DPRINTF_READ_FAIL");
    if (android_fdsan_close_with_tag(fdp[0], ftag) != 0) return (*env)->NewStringUTF(env, "FDSAN_CLOSE_FAIL");
    close(fdp[1]);

    const char* mem_src = "alpha\nbeta\n";
    FILE* mf = fmemopen((void*)mem_src, strlen(mem_src), "r");
    if (!mf) return (*env)->NewStringUTF(env, "FMEMOPEN_FAIL");
    char* line = NULL;
    size_t lcap = 0;
    ssize_t llen = getline(&line, &lcap, mf);
    if (llen != 6 || strcmp(line, "alpha\n") != 0) { free(line); fclose(mf); return (*env)->NewStringUTF(env, "GETLINE_FAIL"); }
    free(line);
    fclose(mf);

    char* ms_buf = NULL;
    size_t ms_sz = 0;
    FILE* ms = open_memstream(&ms_buf, &ms_sz);
    if (!ms) return (*env)->NewStringUTF(env, "MEMSTREAM_FAIL");
    fputs("art", ms);
    fpos_t fpos;
    if (fgetpos(ms, &fpos) != 0) { fclose(ms); free(ms_buf); return (*env)->NewStringUTF(env, "FGETPOS_FAIL"); }
    fputs("let", ms);
    fclose(ms);
    if (ms_sz != 6 || strcmp(ms_buf, "artlet") != 0) { free(ms_buf); return (*env)->NewStringUTF(env, "MEMSTREAM_VAL_FAIL"); }
    free(ms_buf);

    char fbuf[32] = "hi-";
    volatile int sval = 123;
    char spbuf[32];
    if (sprintf(spbuf, "v=%d", sval) != 5 || strcmp(spbuf, "v=123") != 0) return (*env)->NewStringUTF(env, "SPRINTF_CHK_FAIL");
    if (strlcat(fbuf, "ndk", sizeof(fbuf)) != 6 || strcmp(fbuf, "hi-ndk") != 0) return (*env)->NewStringUTF(env, "STRLCAT_CHK_FAIL");
    char cwdbuf[256];
    if (!getcwd(cwdbuf, sizeof(cwdbuf)) || cwdbuf[0] != '/') return (*env)->NewStringUTF(env, "GETCWD_CHK_FAIL");

    struct ifaddrs* ifa = NULL;
    if (getifaddrs(&ifa) != 0) return (*env)->NewStringUTF(env, "GETIFADDRS_FAIL");
    freeifaddrs(ifa);

    unsigned char rnd[16] = {0};
    if (getrandom(rnd, sizeof(rnd), 0) != (ssize_t)sizeof(rnd)) return (*env)->NewStringUTF(env, "GETRANDOM_FAIL");
    if (getentropy(rnd, sizeof(rnd)) != 0) return (*env)->NewStringUTF(env, "GETENTROPY_FAIL");

    char b64_enc[32] = {0};
    unsigned char b64_dec[32] = {0};
    if (__b64_ntop((const unsigned char*)"artlet", 6, b64_enc, sizeof(b64_enc)) != 8 ||
        strcmp(b64_enc, "YXJ0bGV0") != 0 ||
        __b64_pton(b64_enc, b64_dec, sizeof(b64_dec)) != 6 ||
        memcmp(b64_dec, "artlet", 6) != 0) {
        return (*env)->NewStringUTF(env, "B64_FAIL");
    }

    char u8[8] = {0};
    mbstate_t mbs;
    memset(&mbs, 0, sizeof(mbs));
    size_t u8n = c32rtomb(u8, (char32_t)0x4E2Du, &mbs);
    char32_t c32_back = 0;
    memset(&mbs, 0, sizeof(mbs));
    size_t c32n = mbrtoc32(&c32_back, u8, u8n, &mbs);
    if (u8n != 3 || c32n != 3 || c32_back != (char32_t)0x4E2Du) return (*env)->NewStringUTF(env, "UCHAR_FAIL");

    struct timespec tspec;
    if (timespec_get(&tspec, TIME_UTC) != TIME_UTC || tspec.tv_sec <= 0) return (*env)->NewStringUTF(env, "TIMESPEC_GET_FAIL");
    volatile long lnum = 17, lden = 5;
    ldiv_t ldv = ldiv(lnum, lden);
    imaxdiv_t imdv = imaxdiv(23, 4);
    if (ldv.quot != 3 || ldv.rem != 2 || imdv.quot != 5 || imdv.rem != 3) return (*env)->NewStringUTF(env, "LDIV_FAIL");
    if (get_nprocs() < 1 || strcmp(nl_langinfo(CODESET), "UTF-8") != 0) return (*env)->NewStringUTF(env, "NPROCS_LANG_FAIL");

    errno = 0;
    if (mount("none", "/nonexistent", "tmpfs", 0, NULL) != -1 || errno != EPERM) {
        return (*env)->NewStringUTF(env, "CONTAINER_DEGRADE_FAIL");
    }

    const char* session_failure = probe_bionic_session();
    if (session_failure) return (*env)->NewStringUTF(env, session_failure);
    return (*env)->NewStringUTF(env, "ABI_FAMILIES_OK");
}
"""


def find_sdk_tools() -> tuple[Path, Path, Path]:
    sdk = Path(os.environ.get("ANDROID_SDK_ROOT") or os.environ.get("ANDROID_HOME") or Path.home() / "Android/Sdk")
    if not sdk.is_dir():
        sdk = Path.home() / "android-sdk"
    android_jar = sorted((sdk / "platforms").glob("android-*/android.jar"))[-1]
    bt = sorted((sdk / "build-tools").iterdir())[-1]
    return android_jar, bt / "aapt2", bt / "d8"


def build_factory_apk(work: Path, ndk: Path | None, arm64: bool, *, manifest: str = MANIFEST_XML,
                      main_activity: str = MAIN_ACTIVITY_JAVA) -> Path:
    android_jar, aapt2, d8 = find_sdk_tools()
    src_dir = work / "src/dev/artlet/factorytest"
    src_dir.mkdir(parents=True)
    (work / "AndroidManifest.xml").write_text(manifest, encoding="utf-8")
    (src_dir / "TestComponentFactory.java").write_text(TEST_FACTORY_JAVA, encoding="utf-8")
    (src_dir / "TestApp.java").write_text(TEST_APP_JAVA, encoding="utf-8")
    (src_dir / "EchoService.java").write_text(ECHO_SERVICE_JAVA, encoding="utf-8")
    (src_dir / "PingReceiver.java").write_text(PING_RECEIVER_JAVA, encoding="utf-8")
    (src_dir / "MainActivity.java").write_text(main_activity, encoding="utf-8")

    classes_dir = work / "classes"
    classes_dir.mkdir()
    java_files = [str(p) for p in sorted(src_dir.glob("*.java"))]
    subprocess.run(
        ["javac", "-source", "11", "-target", "11", "-cp", str(android_jar), "-d", str(classes_dir), *java_files],
        check=True,
    )
    dex_dir = work / "dex"
    dex_dir.mkdir()
    class_files = [str(p) for p in sorted(classes_dir.rglob("*.class"))]
    subprocess.run(
        [str(d8), "--min-api", "28", "--lib", str(android_jar), "--output", str(dex_dir), *class_files],
        check=True,
    )
    apk = work / "factory-test.apk"
    subprocess.run(
        [str(aapt2), "link", "-o", str(apk), "-I", str(android_jar), "--manifest", str(work / "AndroidManifest.xml")],
        check=True,
    )
    with zipfile.ZipFile(apk, "a", compression=zipfile.ZIP_STORED) as zf:
        zf.write(dex_dir / "classes.dex", "classes.dex")
        if ndk is not None:
            zf.writestr("assets/probe/plain", b"artlet-ndk")
            zf.writestr("assets/probe/zipped", b"compressed-asset", compress_type=zipfile.ZIP_DEFLATED)
            darwin = platform.system() == "Darwin"
            use_arm64 = arm64 or darwin
            host = "darwin-x86_64" if darwin else "linux-x86_64"
            abi, target = ("arm64-v8a", "aarch64") if use_arm64 else ("x86_64", "x86_64")
            clang = ndk / "toolchains/llvm/prebuilt" / host / "bin" / f"{target}-linux-android30-clang"
            # Derive the expected names from the NDK independently of the source auditor.
            lib_dir = clang.parents[1] / "sysroot/usr/lib" / f"{target}-linux-android"
            stub = lib_dir / "35/libz.so"
            if not stub.exists():
                stub = lib_dir / "30/libz.so"
            names = subprocess.check_output(
                [str(clang.with_name("llvm-nm")), "-D", "--defined-only", "-j", str(stub)], text=True,
            )
            exports = sorted({n.split("@")[0] for n in names.splitlines() if not n.startswith("_")})
            if len(exports) != 85:
                raise AssertionError(f"Unexpected NDK libz export count {len(exports)} in {stub}")
            (work / "libz_exports.inc").write_text(
                "".join(f'"{name}",\n' for name in exports), encoding="utf-8",
            )
            # Cross-check the actual guest libc handle, including symbols
            # whose direct imports could be satisfied by a host fallback.
            names = subprocess.check_output(
                [str(clang.with_name("llvm-nm")), "-D", "--defined-only", "-j",
                 str(stub.with_name("libc.so"))], text=True,
            )
            libc = {n.split("@")[0] for n in names.splitlines()}
            include = clang.parents[1] / "sysroot/usr/include"
            stdio = set()
            for header in ("stdio.h", "stdio_ext.h", "wchar.h", "wctype.h",
                           "bits/wctype.h", "bits/fortify/stdio.h"):
                declarations = (include / header).read_text(encoding="utf-8")
                declarations = re.sub(r"/\*.*?\*/|//[^\n]*", "", declarations, flags=re.S)
                stdio.update(libc.intersection(re.findall(r"\b(\w+)\s*\(", declarations)))
            if not {"funopen64", "fgetln", "wscanf", "iswalpha", "__fgets_chk"} <= stdio:
                raise AssertionError("Incomplete NDK stdio declarations")
            (work / "stdio_exports.inc").write_text(
                "".join(f'"{name}",\n' for name in sorted(stdio)), encoding="utf-8",
            )
            leaf = work / "libtrace_leaf.so"
            subprocess.run(
                [str(clang), "-std=c11", "-O2", "-shared", "-fPIC", "-fno-omit-frame-pointer",
                 "-Wl,-z,max-page-size=16384", "-Wl,-soname,libtrace_leaf.so",
                 str(Path(__file__).with_name("bionic_trace_leaf.c")), "-o", str(leaf)],
                check=True,
            )
            zf.write(leaf, f"lib/{abi}/{leaf.name}")
            so_out = work / "libabi_family_probe.so"
            names = subprocess.check_output(
                [str(clang.with_name("llvm-nm")), "-D", "--defined-only", "-j",
                 str(stub.with_name("libandroid.so"))], text=True,
            )
            resources = sorted({n.split("@")[0] for n in names.splitlines()
                                if n.startswith(("AAsset", "AConfiguration_"))})
            if len(resources) != 68:
                raise AssertionError(f"Unexpected NDK resource API count {len(resources)}")
            (work / "resource_exports.inc").write_text(
                "".join(f'"{name}",\n' for name in resources), encoding="utf-8",
            )
            subprocess.run(
                [
                    str(clang),
                    "-x", "c",
                    "-std=c11",
                    "-fno-omit-frame-pointer",
                    "-O2",
                    "-D_FORTIFY_SOURCE=2",
                    "-shared",
                    "-fPIC",
                    "-Wl,-z,max-page-size=16384",
                    "-I", str(work),
                    str(Path(__file__).with_name("libz_probe.c")),
                    str(Path(__file__).with_name("ndk_resources_probe.c")),
                    "-landroid",
                    str(Path(__file__).with_name("bionic_system_probe.c")),
                    str(Path(__file__).with_name("bionic_files_probe.c")),
                    str(Path(__file__).with_name("bionic_net_probe.c")),
                    str(Path(__file__).with_name("bionic_timer_probe.c")),
                    str(Path(__file__).with_name("bionic_vfs_probe.c")),
                    str(Path(__file__).with_name("bionic_callbacks_probe.c")),
                    str(Path(__file__).with_name("bionic_diagnostics_probe.c")),
                    str(Path(__file__).with_name("bionic_stdio_probe.c")),
                    str(Path(__file__).with_name("bionic_native_probe.c")),
                    str(Path(__file__).with_name("bionic_transfer_probe.c")),
                    str(Path(__file__).with_name("bionic_session_probe.c")),
                    "-L", str(work), "-ltrace_leaf",
                    "-lz",
                    "-lm",
                    "-llog",
                    "-ldl",
                    "-o", str(so_out),
                    "-",
                ],
                input=ABI_FAMILY_PROBE_C,
                text=True,
                check=True,
            )
            zf.write(so_out, f"lib/{abi}/libabi_family_probe.so")
    return apk


def run_ctl(artlet_bin: str, data_dir: Path, *args: str) -> dict:
    p = subprocess.run(
        [str(artlet_bin), "ctl", "--data-dir", str(data_dir), *args],
        capture_output=True,
        text=True,
        timeout=30,
    )
    if p.returncode != 0:
        raise RuntimeError(f"ctl {' '.join(args)} failed (rc={p.returncode}): {p.stdout} {p.stderr}")
    return json.loads(p.stdout)


def wait_for_socket(data_dir: Path, proc: subprocess.Popen, timeout_s: float = 20.0) -> None:
    sock = data_dir / "artlet.sock"
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        if sock.exists():
            return
        if proc.poll() is not None:
            out, _ = proc.communicate(timeout=5)
            raise RuntimeError(f"artlet exited early (rc={proc.returncode}):\n{out}")
        time.sleep(0.03)
    raise RuntimeError(f"Timed out waiting for control socket {sock}")


class ProbeDNS(socketserver.BaseRequestHandler):
    """Reply only to the probe's single-question A lookups on loopback."""

    def handle(self):
        packet, sock = self.request
        end = packet.find(b"\0", 12)
        if end < 0 or packet[12:end] not in (b"\x04unit\x04test", b"\x04none\x04test"):
            return
        if packet[end + 1:end + 5] != b"\0\1\0\1":
            return
        missing = packet[13:17] == b"none"
        flags = b"\x81\x83" if missing else b"\x81\x80"
        counts = b"\0\1" + (b"\0\0" if missing else b"\0\1") + bytes(4)
        answer = b"" if missing else b"\xc0\x0c\0\1\0\1\0\0\0\x1e\0\4\xc0\0\2\7"
        sock.sendto(packet[:2] + flags + counts + packet[12:end + 5] + answer, self.client_address)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--runtime-pack", required=True)
    ap.add_argument("--ndk", type=Path, default=None)
    ap.add_argument("--arm64", action="store_true")
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="artlet-factory-") as td, ExitStack() as cleanup:
        work = Path(td)
        apk = build_factory_apk(work, args.ndk, args.arm64)
        data_dir = work / "data"
        data_dir.mkdir()
        # Only use a disposable PTY. Keep stdin a pipe for the scanf tests.
        env = os.environ.copy()
        pass_fds = ()
        if args.ndk is not None:
            master, slave = os.openpty()
            cleanup.callback(os.close, master)
            cleanup.callback(os.close, slave)
            env["ARTLET_PROBE_PTY"] = str(slave)
            dns = cleanup.enter_context(socketserver.UDPServer(("127.0.0.1", 0), ProbeDNS))
            worker = threading.Thread(target=dns.serve_forever, args=(0.05,), daemon=True)
            worker.start()
            cleanup.callback(worker.join)
            cleanup.callback(dns.shutdown)
            env["ARTLET_PROBE_DNS"] = str(dns.server_address[1])
            pass_fds = (slave,)
        proc = subprocess.Popen(
            [
                args.bin,
                "--headless",
                "--apk", str(apk),
                "--runtime-pack", args.runtime_pack,
                "--data-dir", str(data_dir),
                "--compat", "counts",
            ],
            env=env,
            pass_fds=pass_fds,
            stdin=subprocess.PIPE if args.ndk is not None else None,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        if proc.stdin is not None:
            proc.stdin.write("13 57 tail\n")
            proc.stdin.close()
            proc.stdin = None
        sock = data_dir / "artlet.sock"
        rep_path = data_dir / "app/files/factory_report.json"
        required_hooks = {
            "classLoader",
            "application:dev.artlet.factorytest.TestApp",
            "provider:com.example.missing.DynamicPluginProvider",
            "fallbackProvider.onCreate",
            "app.onCreate",
            "activity:dev.artlet.factorytest.MainActivity",
            "service:dev.artlet.factorytest.EchoService",
            "service.onStartCommand",
            "receiver:dev.artlet.factorytest.PingReceiver",
            "receiver.onReceive",
        }
        try:
            deadline = time.time() + 25.0
            rep = None
            while time.time() < deadline:
                if proc.poll() is not None:
                    out, _ = proc.communicate(timeout=5)
                    raise AssertionError(f"artlet exited early rc={proc.returncode}:\n{out}")
                if sock.exists() and rep_path.is_file():
                    try:
                        cur = json.loads(rep_path.read_text(encoding="utf-8"))
                        if required_hooks.issubset(set(cur.get("hooks", []))):
                            rep = cur
                            break
                    except Exception:
                        pass
                time.sleep(0.05)
            assert rep is not None, f"missing hooks; got: {rep_path.read_text() if rep_path.is_file() else 'NONE'}"
            assert rep["classLoaderWrapped"] is True, f"instantiateClassLoader was not honored: {rep}"
            assert rep.get("mediaCodecResult") == "MEDIA_CODEC_ZERO_OK", f"MediaCodecList probe failed: {rep}"
            if args.ndk is not None:
                assert rep["ndkResult"] == "ABI_FAMILIES_OK", f"NDK ABI family probe failed: {rep}"
            print(f"[PASS] AppComponentFactory (all 6 hooks) + NDK ABI families ({rep['ndkResult']}) verified!")
        finally:
            try:
                subprocess.run(
                    [args.bin, "ctl", "--data-dir", str(data_dir), "stop"],
                    capture_output=True, text=True, timeout=15,
                )
            except Exception:
                proc.terminate()
            out, _ = proc.communicate(timeout=20)
            if proc.returncode != 0:
                raise AssertionError(f"artlet exited non-zero rc={proc.returncode}:\n{out}")
            if "[Artlet][APP_ERROR]" in out or "Uncaught" in out:
                raise AssertionError(f"unexpected app error:\n{out}")
        if args.ndk is not None:
            snapshot = (data_dir / "artlet-compat.json").read_text(encoding="utf-8")
            report = json.loads(snapshot)
            events = {(e["api"], e["tier"]) for e in report["entries"] if e["kind"] == "native"}
            cpu = "arm64" if args.arm64 else "x86_64"
            expected_events = {
                ("dlsym#artlet_missing_session_probe", "UNSUPPORTED"),
                (f"Linux.{cpu}.syscall#9999", "UNSUPPORTED"),
                ("libc#initgroups", "DENIED"),
                ("libc#process_madvise", "DENIED"),
                ("libc#mount", "DENIED"),
                ("libc#forkpty", "UNSUPPORTED"),
                ("libc#login_tty", "PARTIAL"),
            }
            assert expected_events <= events, f"Missing native events {expected_events - events}"
            assert "not-for-logs" not in snapshot
            renderer = Path(__file__).resolve().parents[1] / "scripts/compat_report.py"
            markdown = subprocess.check_output([sys.executable, renderer, data_dir, "--limit", "1000"], text=True)
            assert "## Native Compatibility" in markdown and "libc#forkpty" in markdown
            for expected in ("probe976: Bus error", "probe976: errno 110: Connection timed out",
                             "guest-2:unit.c:19: line test 123", "guest-6: hook 976"):
                assert expected in out, f"Missing diagnostic {expected!r} in:\n{out}"
            assert "suppressed976" not in out
            print("[PASS] Bionic diagnostics, signal data and timezone transitions verified!")
            assert "stdio977-3" in out and "vstdio977-4" in out
            # Use the same APK in a fresh process for wide stdin and quick_exit.
            quick_dir = work / "quick"
            marker = quick_dir / "app" / "files" / "quick-exit"
            marker.parent.mkdir(parents=True)
            marker.touch()
            result = subprocess.run(
                [args.bin, "--headless", "--apk", str(apk), "--runtime-pack", args.runtime_pack,
                 "--data-dir", str(quick_dir)], input="61 79\n", capture_output=True, text=True, timeout=25,
            )
            assert result.returncode == 37 and marker.read_bytes() == b"231", (
                f"quick_exit rc={result.returncode}, callbacks={marker.read_bytes()!r}\n"
                f"{result.stdout}\n{result.stderr}"
            )
            print("[PASS] quick_exit order, nested registration and exit status verified!")
            print("[PASS] Bionic stdio, wide formatting, scanning and cookie streams verified!")
            print("[PASS] Guest backtrace, terminal, time zones, catalogs and DNS verified!")
            print("[PASS] Guest pipe transfers, named semaphores and DNS resolver state verified!")
            print("[PASS] Virtual sessions, PTYs and native compatibility reporting verified!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
