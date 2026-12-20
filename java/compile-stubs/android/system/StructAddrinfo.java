package android.system;

import java.net.InetAddress;

public final class StructAddrinfo {
    public int ai_flags;
    public int ai_family;
    public int ai_socktype;
    public int ai_protocol;
    public InetAddress ai_addr;
    public StructAddrinfo ai_next;
}
