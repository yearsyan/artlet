package dev.artlet.services;

import android.os.Build;
import android.system.ErrnoException;
import android.system.OsConstants;
import android.system.StructStat;

import java.io.FileDescriptor;

import libcore.io.ForwardingOs;
import libcore.io.Libcore;
import libcore.io.Os;

/** Android pseudo-files use the same process view as the native ABI and shell. */
public final class HostProcfs extends ForwardingOs {
    private final int uid;

    private final String dataDir;

    private HostProcfs(Os delegate, DeviceState state) {
        super(delegate);
        this.uid = state.logicalUid;
        this.dataDir = state.dataDir.getAbsolutePath();
    }

    public static void install(DeviceState state) {
        // Resolve private host state before installing the guest filesystem.
        // The wrapping key directory must never become an application mount.
        dev.artlet.security.AppSecrets.install(state);
        String abi = Build.SUPPORTED_ABIS.length > 0 ? Build.SUPPORTED_ABIS[0] : Build.CPU_ABI;
        String props = "ro.build.version.sdk=" + Build.VERSION.SDK_INT
                + "\nro.build.version.release=" + Build.VERSION.RELEASE
                + "\nro.build.fingerprint=" + Build.FINGERPRINT
                + "\nro.build.type=" + Build.TYPE + "\nro.build.tags=" + Build.TAGS
                + "\nro.product.model=" + Build.MODEL + "\nro.product.brand=" + Build.BRAND
                + "\nro.product.manufacturer=" + Build.MANUFACTURER
                + "\nro.product.device=" + Build.DEVICE + "\nro.product.cpu.abi=" + abi + "\n";
        configure(state.packageName, state.apkPath, state.containerDir.getAbsolutePath(),
                System.getProperty("artlet.runtime_pack", ""), System.getProperty("artlet.packages_dir", ""),
                "none".equals(System.getProperty("artlet.webview")) ? "" : System.getProperty("artlet.webview.plugins", ""),
                state.logicalUid, abi, props,
                !"off".equals(System.getProperty("artlet.compat")));
        Libcore.os = new HostProcfs(Libcore.os, state);
    }

    @Override public int getuid() { return uid; }
    @Override public int geteuid() { return uid; }

    private static String readPath(String path) throws ErrnoException {
        return resolvePath(path, false, false);
    }

    private static String writePath(String path) throws ErrnoException {
        return resolvePath(path, true, false);
    }

    private static String entryPath(String path) throws ErrnoException {
        return resolvePath(path, true, true);
    }

    @Override public boolean access(String path, int mode) throws ErrnoException {
        return isVirtual(path) ? accessVirtual(path, mode)
                : super.access(resolvePath(path, (mode & OsConstants.W_OK) != 0, false), mode);
    }

    @Override public FileDescriptor open(String path, int flags, int mode) throws ErrnoException {
        if (isVirtual(path)) return openVirtual(path, flags);
        boolean write = (flags & (OsConstants.O_WRONLY | OsConstants.O_RDWR
                | OsConstants.O_TRUNC | OsConstants.O_CREAT)) != 0;
        if ("/dev/null".equals(path) || "/dev/zero".equals(path)) write = false;
        int exclusive = OsConstants.O_CREAT | OsConstants.O_EXCL;
        boolean keep = (flags & OsConstants.O_NOFOLLOW) != 0 || (flags & exclusive) == exclusive;
        return super.open(resolvePath(path, write, keep), flags | OsConstants.O_NOFOLLOW, mode);
    }

    @Override public StructStat stat(String path) throws ErrnoException {
        return isVirtual(path) ? statVirtual(path, false) : super.stat(readPath(path));
    }

    @Override public StructStat lstat(String path) throws ErrnoException {
        return statVirtual(path, true);
    }

    @Override public StructStat fstat(FileDescriptor fd) throws ErrnoException {
        StructStat st = super.fstat(fd);
        if (st.st_nlink != 0 && !OsConstants.S_ISDIR(st.st_mode)) return st;
        StructStat virtual = descriptorStat(fd);
        return virtual == null ? st : virtual;
    }

    @Override public String readlink(String path) throws ErrnoException {
        return readlinkVirtual(path);
    }

    @Override public void mkdir(String path, int mode) throws ErrnoException {
        super.mkdir(entryPath(path), mode);
    }

    @Override public void chmod(String path, int mode) throws ErrnoException {
        super.chmod(writePath(path), mode);
    }

    @Override public void rename(String from, String to) throws ErrnoException {
        super.rename(entryPath(from), entryPath(to));
    }

    @Override public void remove(String path) throws ErrnoException {
        super.remove(entryPath(path));
    }

    @Override public void unlink(String path) throws ErrnoException {
        super.unlink(entryPath(path));
    }

    @Override public String realpath(String path) throws ErrnoException {
        return super.realpath(readPath(path));
    }

    @Override public android.system.StructStatVfs statvfs(String path) throws ErrnoException {
        // SQLite uses StatFs("/data") for the data volume's block size.
        // Only this statistics query is mapped to the app's own volume.
        return super.statvfs(readPath("/data".equals(path) || "/data/".equals(path) ? dataDir : path));
    }

    @Override public byte[] getxattr(String path, String name) throws ErrnoException {
        return super.getxattr(readPath(path), name);
    }

    @Override public String[] listxattr(String path) throws ErrnoException {
        return super.listxattr(readPath(path));
    }

    @Override public void setxattr(String path, String name, byte[] value, int flags) throws ErrnoException {
        super.setxattr(writePath(path), name, value, flags);
    }

    @Override public void removexattr(String path, String name) throws ErrnoException {
        super.removexattr(writePath(path), name);
    }

    @Override public void chown(String path, int uid, int gid) throws ErrnoException {
        throw new ErrnoException("chown", OsConstants.EACCES);
    }

    @Override public void lchown(String path, int uid, int gid) throws ErrnoException {
        throw new ErrnoException("lchown", OsConstants.EACCES);
    }

    @Override public void mkfifo(String path, int mode) throws ErrnoException {
        throw new ErrnoException("mkfifo", OsConstants.EACCES);
    }

    @Override public void link(String from, String to) throws ErrnoException {
        throw new ErrnoException("link", OsConstants.EACCES);
    }

    @Override public void symlink(String from, String to) throws ErrnoException {
        createSymlink(from, to);
    }

    @Override public void execv(String file, String[] args) throws ErrnoException {
        throw new ErrnoException("execv", OsConstants.EACCES);
    }

    @Override public void execve(String file, String[] args, String[] env) throws ErrnoException {
        throw new ErrnoException("execve", OsConstants.EACCES);
    }

    // SharedMemory.map goes through Os.mmap, including for duplicated descriptors.
    @Override public long mmap(long address, long count, int prot, int flags, FileDescriptor fd, long offset)
            throws ErrnoException {
        if (fd != null && (flags & OsConstants.MAP_SHARED) != 0) {
            checkSharedMapping(fd, prot, offset, count);
        }
        return super.mmap(address, count, prot, flags, fd, offset);
    }

    private static native void checkSharedMapping(FileDescriptor fd, int prot, long offset, long count)
            throws ErrnoException;

    private static native String resolvePath(String path, boolean write, boolean noFollow) throws ErrnoException;
    private static native void createSymlink(String target, String link) throws ErrnoException;
    private static native void configure(String pkg, String apk, String data, String pack, String catalog,
            String plugins, int uid, String abi, String properties, boolean report);
    public static native void setProcessName(String process);
    private static native boolean isVirtual(String path);
    private static native boolean accessVirtual(String path, int mode) throws ErrnoException;
    private static native FileDescriptor openVirtual(String path, int flags) throws ErrnoException;
    private static native StructStat statVirtual(String path, boolean noFollow) throws ErrnoException;
    private static native StructStat descriptorStat(FileDescriptor fd);
    private static native String readlinkVirtual(String path) throws ErrnoException;
    static native String[] fileMisses();
}
