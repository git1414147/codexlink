
#include <ifaddrs.h>

/* 1: loopback, 2: setup hotspot, 3: wlan0, 4: USB LAN. */
int codexlink_local_interface(const struct mg_connection *conn) {
    struct sockaddr_storage actual;
    socklen_t length = sizeof(actual);
    if (getsockname(conn->client.sock, (struct sockaddr *)&actual, &length) != 0) return 0;
    sa_family_t family = actual.ss_family;
    struct in_addr v4;
    const void *addr = NULL;
    size_t size = 0;
    if (family == AF_INET6) {
        struct in6_addr *ipv6 = &((struct sockaddr_in6 *)&actual)->sin6_addr;
        if (IN6_IS_ADDR_LOOPBACK(ipv6)) return 1;
        if (IN6_IS_ADDR_V4MAPPED(ipv6)) {
            memcpy(&v4, &ipv6->s6_addr[12], sizeof(v4));
            family = AF_INET;
        } else {
            addr = ipv6;
            size = sizeof(*ipv6);
        }
    } else if (family == AF_INET) v4 = ((struct sockaddr_in *)&actual)->sin_addr;
    if (family == AF_INET) {
        if ((ntohl(v4.s_addr) >> 24) == 127) return 1;
        if (ntohl(v4.s_addr) == 0xc0a84901u) return 2;
        addr = &v4;
        size = sizeof(v4);
    }
    if (!addr) return 0;
    struct ifaddrs *list;
    if (getifaddrs(&list) < 0) return 0;
    int result = 0;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != family) continue;
        if (family == AF_INET && !strcmp(i->ifa_name, "cxusb0") &&
            ntohl(v4.s_addr) == 0xc0a84a01u &&
            !memcmp(addr,&((struct sockaddr_in *)i->ifa_addr)->sin_addr,size)) {
            char *remote = conn->request_info.remote_addr;
            if (!strncmp(remote,"::ffff:",7)) remote += 7;
            struct in_addr peer;
            if (inet_pton(AF_INET,remote,&peer) == 1 &&
                (ntohl(peer.s_addr) & 0xffffff00u) == 0xc0a84a00u) {
                result = 4;
                break;
            }
        }
        if (strcmp(i->ifa_name, "wlan0")) continue;
        const void *candidate = family == AF_INET ? (const void *)&((struct sockaddr_in *)i->ifa_addr)->sin_addr :
            (const void *)&((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr;
        if (memcmp(addr, candidate, size) == 0) { result = 3; break; }
    }
    freeifaddrs(list);
    return result;
}
