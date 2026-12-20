package libcore.io;

import android.system.ErrnoException;
import android.system.GaiException;
import android.system.StructAddrinfo;
import android.system.StructStat;

import java.io.FileDescriptor;
import java.io.InterruptedIOException;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.SocketAddress;
import java.net.SocketException;
import java.nio.ByteBuffer;

public abstract class ForwardingOs implements Os {
    protected ForwardingOs(Os os) {}

    @Override public StructStat stat(String path) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public StructStat lstat(String path) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public StructStat fstat(FileDescriptor fd) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public String readlink(String path) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void close(FileDescriptor fd) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public int read(FileDescriptor fd, ByteBuffer buffer)
            throws ErrnoException, InterruptedIOException {
        throw new RuntimeException("stub");
    }
    @Override public int read(FileDescriptor fd, byte[] bytes, int offset, int count)
            throws ErrnoException, InterruptedIOException {
        throw new RuntimeException("stub");
    }
    @Override public int pread(FileDescriptor fd, ByteBuffer buffer, long position)
            throws ErrnoException, InterruptedIOException {
        throw new RuntimeException("stub");
    }
    @Override public int pread(FileDescriptor fd, byte[] bytes, int offset, int count, long position)
            throws ErrnoException, InterruptedIOException {
        throw new RuntimeException("stub");
    }
    @Override public void setsockoptInt(FileDescriptor fd, int level, int option, int value) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void posix_fallocate(FileDescriptor fd, long offset, long length) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public int fcntlInt(FileDescriptor fd, int cmd, int arg) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public long mmap(long address, long count, int prot, int flags, FileDescriptor fd, long offset)
            throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public int getsockoptInt(FileDescriptor fd, int level, int option) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public int getuid() { throw new RuntimeException("stub"); }
    @Override public int geteuid() { throw new RuntimeException("stub"); }

    @Override
    public boolean access(String path, int mode) throws ErrnoException {
        throw new RuntimeException("stub");
    }

    @Override
    public FileDescriptor open(String path, int flags, int mode) throws ErrnoException {
        throw new RuntimeException("stub");
    }

    @Override
    public InetAddress[] android_getaddrinfo(String node, StructAddrinfo hints, int netId)
            throws GaiException {
        throw new RuntimeException("stub");
    }

    @Override
    public void connect(FileDescriptor fd, InetAddress address, int port)
            throws ErrnoException, SocketException {
        throw new RuntimeException("stub");
    }

    @Override
    public void connect(FileDescriptor fd, SocketAddress address)
            throws ErrnoException, SocketException {
        throw new RuntimeException("stub");
    }

    @Override
    public int recvfrom(FileDescriptor fd, ByteBuffer buffer, int flags, InetSocketAddress srcAddress)
            throws ErrnoException, SocketException {
        throw new RuntimeException("stub");
    }

    @Override
    public int recvfrom(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
                        InetSocketAddress srcAddress) throws ErrnoException, SocketException {
        throw new RuntimeException("stub");
    }

    @Override
    public int sendto(FileDescriptor fd, ByteBuffer buffer, int flags, InetAddress inetAddress, int port)
            throws ErrnoException, SocketException {
        throw new RuntimeException("stub");
    }

    @Override
    public int sendto(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
                      InetAddress inetAddress, int port) throws ErrnoException, SocketException {
        throw new RuntimeException("stub");
    }

    @Override
    public int sendto(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
                      SocketAddress address) throws ErrnoException, SocketException {
        throw new RuntimeException("stub");
    }
    @Override public void mkdir(String path, int mode) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void chmod(String path, int mode) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void rename(String from, String to) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void remove(String path) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void unlink(String path) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public String realpath(String path) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public android.system.StructStatVfs statvfs(String path) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public byte[] getxattr(String path, String name) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public String[] listxattr(String path) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void setxattr(String path, String name, byte[] value, int flags) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void removexattr(String path, String name) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void chown(String path, int uid, int gid) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void lchown(String path, int uid, int gid) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void mkfifo(String path, int mode) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void link(String from, String to) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void symlink(String from, String to) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void execv(String file, String[] args) throws ErrnoException {
        throw new RuntimeException("stub");
    }
    @Override public void execve(String file, String[] args, String[] env) throws ErrnoException {
        throw new RuntimeException("stub");
    }
}
