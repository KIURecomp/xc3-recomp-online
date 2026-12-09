// Shared BSD socket operations for the two native network backends.
typedef union {
    PlatUdpAddress storage;
    struct sockaddr address;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
} UdpEndpoint;

_Static_assert(sizeof(UdpEndpoint) == sizeof(PlatUdpAddress), "UDP endpoint must fit");

PlatSock plat_udp_listen(uint16_t port) {
    return udp_ready(bind_socket(port, SOCK_DGRAM));
}

PlatSock plat_udp_peer(PlatSock tcp) {
    UdpEndpoint endpoint;
    UdpLength size = sizeof endpoint;
    if (getpeername((UdpSocket)tcp, &endpoint.address, &size)) return PLAT_SOCK_NONE;
    PlatSock s = (PlatSock)net_socket(endpoint.address.sa_family, SOCK_DGRAM, IPPROTO_UDP);
    if (s != PLAT_SOCK_NONE && connect((UdpSocket)s, &endpoint.address, size)) {
        plat_tcp_close(s);
        return PLAT_SOCK_NONE;
    }
    return udp_ready(s);
}

int plat_udp_same_address(const PlatUdpAddress *a, const PlatUdpAddress *b) {
    UdpEndpoint first, second;
    memcpy(&first, a, sizeof first);
    memcpy(&second, b, sizeof second);
    if (first.address.sa_family != second.address.sa_family) return 0;
    if (first.address.sa_family == AF_INET) {
        return first.v4.sin_port == second.v4.sin_port && first.v4.sin_addr.s_addr == second.v4.sin_addr.s_addr;
    }
    return first.address.sa_family == AF_INET6 && first.v6.sin6_port == second.v6.sin6_port &&
           first.v6.sin6_scope_id == second.v6.sin6_scope_id && !memcmp(&first.v6.sin6_addr, &second.v6.sin6_addr, sizeof first.v6.sin6_addr);
}

int plat_udp_send(PlatSock s, const PlatUdpAddress *to, const void *data, size_t n) {
    if (!n || n > 65507) return 0;
    if (!to) return send((UdpSocket)s, data, (int)n, 0) == (int)n;
    UdpEndpoint endpoint;
    memcpy(&endpoint, to, sizeof endpoint);
    UdpLength size = endpoint.address.sa_family == AF_INET ? sizeof endpoint.v4 : sizeof endpoint.v6;
    return sendto((UdpSocket)s, data, (int)n, 0, &endpoint.address, size) == (int)n;
}

long plat_udp_recv(PlatSock s, PlatUdpAddress *from, void *data, size_t cap) {
    UdpEndpoint endpoint = {0};
    UdpLength size = sizeof endpoint;
    int got = udp_read(s, data, cap > 65535 ? 65535 : (int)cap, from ? &endpoint.address : NULL, from ? &size : NULL);
    if (got > 0 && from) memcpy(from, &endpoint, sizeof *from);
    return got;
}
