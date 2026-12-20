// All DNS traffic here is synthetic, so the probe can run offline.
#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <errno.h>
#include <net/ethernet.h>
#include <netdb.h>
#include <netinet/ether.h>
#include <resolv.h>
#include <string.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) return "net: " #expr;                                                         \
    } while (0)

const char* probe_bionic_net(void) {
    unsigned char packet[512], wire[256];
    char text[512], service[32];
    ns_msg msg;
    ns_rr rr;
    CHECK(res_init() == 0);
    // The buffer size is argument 9 and must be read from the guest stack.
    int n = res_mkquery(ns_o_query, "example.test.", ns_c_in, ns_t_a, NULL, 0, NULL, packet,
                        sizeof(packet));
    CHECK(n > 12 && n < sizeof(packet) - 16);
    CHECK(ns_initparse(packet, n, &msg) == 0 && ns_msg_count(msg, ns_s_qd) == 1);
    CHECK(ns_msg_getflag(msg, ns_f_qr) == 0);
    ns_put16(0x8180, packet + 2);
    ns_put16(1, packet + 6);
    unsigned char* answer = packet + n;
    ns_put16(0xc00c, answer);
    ns_put16(ns_t_a, answer + 2);
    ns_put16(ns_c_in, answer + 4);
    ns_put32(3600, answer + 6);
    ns_put16(4, answer + 10);
    ns_put32(0xc0000201, answer + 12);
    n += 16;
    CHECK(ns_initparse(packet, n, &msg) == 0 && ns_msg_getflag(msg, ns_f_qr) == 1);
    CHECK(ns_skiprr(answer, packet + n, ns_s_an, 1) == 16);
    CHECK(ns_parserr(&msg, ns_s_an, 0, &rr) == 0);
    CHECK(!strcmp(ns_rr_name(rr), "example.test") && ns_rr_type(rr) == ns_t_a);
    CHECK(ns_rr_ttl(rr) == 3600 && ns_get16(answer + 10) == 4 &&
          ns_get32(ns_rr_rdata(rr)) == 0xc0000201);
    CHECK(ns_sprintrrf(packet, n, ns_rr_name(rr), ns_c_in, ns_t_a, 3600, ns_rr_rdata(rr), 4, NULL,
                       NULL, text, sizeof(text)) > 0);
    CHECK(strstr(text, "192.0.2.1"));
    CHECK(dn_expand(packet, packet + n, answer, text, sizeof(text)) == 2 &&
          !strcmp(text, "example.test"));
    CHECK(dn_comp("example.test", wire, sizeof(wire), NULL, NULL) > 0);
    CHECK(ns_name_pton("Example.TEST.", wire, sizeof(wire)) == 1);
    CHECK(ns_name_ntop(wire, text, sizeof(text)) > 0 && ns_samename(text, "example.test") == 1);
    CHECK(ns_initparse(packet, n - 1, &msg) == -1 && errno == EMSGSIZE);

    struct addrinfo hints = {
        .ai_family = AF_INET6, .ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICHOST};
    struct addrinfo* list = NULL;
    CHECK(!getaddrinfo("::1", "https", &hints, &list));
    CHECK(list && list->ai_family == AF_INET6 && list->ai_addr->sa_family == AF_INET6);
    CHECK(list->ai_addrlen == sizeof(struct sockaddr_in6));
    CHECK(!getnameinfo(list->ai_addr, list->ai_addrlen, text, sizeof(text), service,
                       sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV));
    CHECK(!strcmp(text, "::1") && !strcmp(service, "443"));
    CHECK(!getnameinfo(list->ai_addr, list->ai_addrlen, NULL, 0, service, sizeof(service), 0));
    CHECK(!strcmp(service, "https"));
    freeaddrinfo(list);
    hints.ai_flags |= AI_NUMERICSERV;
    CHECK(getaddrinfo("::1", "https", &hints, &list) == EAI_NONAME && !list);
    CHECK(getaddrinfo("::1", "65536", &hints, &list) == EAI_SERVICE && !list);
    hints.ai_addrlen = 1;
    CHECK(getaddrinfo("::1", NULL, &hints, &list) == EAI_BADHINTS && !list);
    hints.ai_addrlen = 0;
    hints.ai_flags = AI_V4MAPPED;
    CHECK(getaddrinfo("::1", NULL, &hints, &list) == EAI_BADFLAGS && !list);
    hints.ai_flags = 0;
    hints.ai_family = 1234;
    CHECK(getaddrinfo("::1", NULL, &hints, &list) == EAI_FAMILY);

    struct hostent entry, *host = gethostbyname2("::1", AF_INET6);
    CHECK(host && host->h_addrtype == AF_INET6 && host->h_length == 16 && !h_errno);
    CHECK(!memcmp(host->h_addr_list[0], &in6addr_loopback, 16));
    char buffer[2049];
    int err = 0;
    CHECK(gethostbyname_r("127.0.0.1", &entry, buffer, 3, &host, &err) == ERANGE && !host);
    CHECK(!gethostbyname2_r("::1", AF_INET6, &entry, buffer + 1, sizeof(buffer) - 1, &host, &err));
    CHECK(host == &entry && !err && gethostbyname("127.0.0.1") != NULL);
    CHECK(!memcmp(host->h_addr_list[0], &in6addr_loopback, 16));
    struct in_addr local = {.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(!gethostbyaddr_r(&local, sizeof(local), AF_INET, &entry, buffer, sizeof(buffer), &host,
                           &err));
    CHECK(host == &entry && host->h_addrtype == AF_INET &&
          !memcmp(host->h_addr_list[0], &local, 4));

    struct servent* s = getservbyname("www", "tcp");
    CHECK(s && !strcmp(s->s_name, "http") && s->s_port == htons(80));
    s = getservbyport(htons(53), "udp");
    CHECK(s && !strcmp(s->s_name, "domain") && !strcmp(s->s_proto, "udp"));
    setservent(0);
    CHECK(getservent() != NULL);
    endservent();
    CHECK(!getprotobyname("tcp") && !getnetbyname("loopback"));
    struct ether_addr mac;
    CHECK(ether_aton_r("a:00:1:2:3:ff", &mac) == &mac);
    CHECK(!strcmp(ether_ntoa(&mac), "0a:00:01:02:03:ff"));
    CHECK(!ether_aton("00:00:00:00:00:100") && !ether_aton("01:02:03:04:05:06x"));
    return NULL;
}
