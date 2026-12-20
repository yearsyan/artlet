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

public interface Os {
    StructStat stat(String path) throws ErrnoException;
    StructStat lstat(String path) throws ErrnoException;
    StructStat fstat(FileDescriptor fd) throws ErrnoException;
    String readlink(String path) throws ErrnoException;
    void close(FileDescriptor fd) throws ErrnoException;
    int read(FileDescriptor fd, ByteBuffer buffer)
            throws ErrnoException, InterruptedIOException;
    int read(FileDescriptor fd, byte[] bytes, int offset, int count)
            throws ErrnoException, InterruptedIOException;
    int pread(FileDescriptor fd, ByteBuffer buffer, long position)
            throws ErrnoException, InterruptedIOException;
    int pread(FileDescriptor fd, byte[] bytes, int offset, int count, long position)
            throws ErrnoException, InterruptedIOException;
    void posix_fallocate(FileDescriptor fd, long offset, long length) throws ErrnoException;
    int fcntlInt(FileDescriptor fd, int cmd, int arg) throws ErrnoException;
    long mmap(long address, long count, int prot, int flags, FileDescriptor fd, long offset) throws ErrnoException;
    int getsockoptInt(FileDescriptor fd, int level, int option) throws ErrnoException;
    void setsockoptInt(FileDescriptor fd, int level, int option, int value) throws ErrnoException;
    int getuid();
    int geteuid();
    boolean access(String path, int mode) throws ErrnoException;
    FileDescriptor open(String path, int flags, int mode) throws ErrnoException;
    InetAddress[] android_getaddrinfo(String node, StructAddrinfo hints, int netId) throws GaiException;
    void connect(FileDescriptor fd, InetAddress address, int port) throws ErrnoException, SocketException;
    void connect(FileDescriptor fd, SocketAddress address) throws ErrnoException, SocketException;
    int recvfrom(FileDescriptor fd, ByteBuffer buffer, int flags, InetSocketAddress srcAddress)
            throws ErrnoException, SocketException;
    int recvfrom(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
                 InetSocketAddress srcAddress) throws ErrnoException, SocketException;
    int sendto(FileDescriptor fd, ByteBuffer buffer, int flags, InetAddress inetAddress, int port)
            throws ErrnoException, SocketException;
    int sendto(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
               InetAddress inetAddress, int port) throws ErrnoException, SocketException;
    int sendto(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, int flags,
               SocketAddress address) throws ErrnoException, SocketException;
    void mkdir(String path, int mode) throws ErrnoException;
    void chmod(String path, int mode) throws ErrnoException;
    void rename(String from, String to) throws ErrnoException;
    void remove(String path) throws ErrnoException;
    void unlink(String path) throws ErrnoException;
    String realpath(String path) throws ErrnoException;
    android.system.StructStatVfs statvfs(String path) throws ErrnoException;
    byte[] getxattr(String path, String name) throws ErrnoException;
    String[] listxattr(String path) throws ErrnoException;
    void setxattr(String path, String name, byte[] value, int flags) throws ErrnoException;
    void removexattr(String path, String name) throws ErrnoException;
    void chown(String path, int uid, int gid) throws ErrnoException;
    void lchown(String path, int uid, int gid) throws ErrnoException;
    void mkfifo(String path, int mode) throws ErrnoException;
    void link(String from, String to) throws ErrnoException;
    void symlink(String from, String to) throws ErrnoException;
    void execv(String file, String[] args) throws ErrnoException;
    void execve(String file, String[] args, String[] env) throws ErrnoException;
}
