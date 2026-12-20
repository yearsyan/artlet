package dev.artlet.services;

import android.os.FileObserver;
import android.system.ErrnoException;
import android.system.OsConstants;

import java.io.FileDescriptor;
import java.io.InterruptedIOException;
import java.nio.ByteBuffer;

import libcore.io.ForwardingOs;
import libcore.io.Libcore;
import libcore.io.Os;

/** Darwin operations missing from the Android 17 host libcore port. */
final class DarwinOs extends ForwardingOs {
    // Hidden in the public SDK. Android's BlockGuardOs checks this before accept().
    private static final int SO_DOMAIN = 39;

    private DarwinOs(Os delegate) {
        super(delegate);
    }

    private static void install() {
        Libcore.os = new DarwinOs(Libcore.os);
    }

    // PlainDatagramSocketImpl disables Linux's system-wide multicast membership
    // at creation. Darwin has no such option. Validate the socket even here.
    private static final int IP_MULTICAST_ALL = 49;

    @Override public void setsockoptInt(FileDescriptor fd, int level, int option, int value)
            throws ErrnoException {
        if (level == OsConstants.IPPROTO_IP && option == IP_MULTICAST_ALL && value == 0
                && super.getsockoptInt(fd, OsConstants.SOL_SOCKET, OsConstants.SO_TYPE)
                        == OsConstants.SOCK_DGRAM) return;
        super.setsockoptInt(fd, level, option, value);
    }

    @Override public int getsockoptInt(FileDescriptor fd, int level, int option) throws ErrnoException {
        if (level == OsConstants.SOL_SOCKET && option == SO_DOMAIN && fd != null) {
            int domain = socketDomain(fd);
            if (domain >= 0) return domain;
            if (domain < -1) throw new ErrnoException("getsockopt", -domain);
        }
        return super.getsockoptInt(fd, level, option);
    }

    // kqueue has no NOTE_OPEN, NOTE_READ or NOTE_CLOSE. The JNI observer updates
    // this field so apps without interested watches skip the native call entirely.
    private static volatile int observedEvents;
    private static final int CLOSE = FileObserver.CLOSE_WRITE | FileObserver.CLOSE_NOWRITE;

    @Override public FileDescriptor open(String path, int flags, int mode) throws ErrnoException {
        FileDescriptor fd = super.open(path, flags, mode);
        if ((observedEvents & FileObserver.OPEN) != 0) fileEvent(fd, FileObserver.OPEN);
        return fd;
    }

    private static int accessed(FileDescriptor fd, int count) {
        if (count > 0 && (observedEvents & FileObserver.ACCESS) != 0) fileEvent(fd, FileObserver.ACCESS);
        return count;
    }

    @Override public int read(FileDescriptor fd, byte[] bytes, int offset, int count)
            throws ErrnoException, InterruptedIOException {
        return accessed(fd, super.read(fd, bytes, offset, count));
    }

    @Override public int read(FileDescriptor fd, ByteBuffer buffer)
            throws ErrnoException, InterruptedIOException {
        return accessed(fd, super.read(fd, buffer));
    }

    @Override public int pread(FileDescriptor fd, byte[] bytes, int offset, int count, long position)
            throws ErrnoException, InterruptedIOException {
        return accessed(fd, super.pread(fd, bytes, offset, count, position));
    }

    @Override public int pread(FileDescriptor fd, ByteBuffer buffer, long position)
            throws ErrnoException, InterruptedIOException {
        return accessed(fd, super.pread(fd, buffer, position));
    }

    @Override public void close(FileDescriptor fd) throws ErrnoException {
        // Resolve the inode before the descriptor can be reused, dispatch only on success.
        boolean observed = (observedEvents & CLOSE) != 0 && fd != null && fileEvent(fd, CLOSE);
        super.close(fd);
        if (observed) fileClosed();
    }

    private static native boolean fileEvent(FileDescriptor fd, int mask);
    private static native void fileClosed();
    @Override public void posix_fallocate(FileDescriptor fd, long offset, long length)
            throws ErrnoException {
        allocate(fd, offset, length);
    }

    private static native void allocate(FileDescriptor fd, long offset, long length) throws ErrnoException;

    private static final int F_GET_SEALS = 1034;
    @Override public int fcntlInt(FileDescriptor fd, int cmd, int arg) throws ErrnoException {
        if (cmd == F_GET_SEALS) return sharedSeals(fd);
        return super.fcntlInt(fd, cmd, arg);
    }

    private static native int sharedSeals(FileDescriptor fd) throws ErrnoException;

    private static native int socketDomain(FileDescriptor fd);
}
