#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <iphlpapi.h>
#  include <windows.h>
#  ifndef SIO_UDP_CONNRESET
#    define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#  endif
#else
#  ifndef _DEFAULT_SOURCE
#    define _DEFAULT_SOURCE
#  endif
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  include <sys/types.h>
#  include <sys/socket.h>
#  include <sys/ioctl.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <errno.h>
#  include <ifaddrs.h>
#  include <net/if.h>
#  include <pthread.h>
#  include <time.h>
#  include <sys/time.h>
#  define SOCKET int
#  define INVALID_SOCKET (-1)
#  define SOCKET_ERROR (-1)
#endif

#include "xnet_hle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ============================================================================
 * Xbox XNet / WinSock2 / XOnline HLE Implementation
 * ============================================================================ */

#define XNET_MAX_SOCKETS   128
#define XNET_MAX_KEYS      32
#define XNET_MAX_PEERS     128
#define XNET_MAX_BCAST_IFS 16
#define XNET_HANDLE_BASE   0x0100u

/* Xbox XNet / WinSock constants (host-independent) */
#define XNET_IPPROTO_UDP   17
#define XNET_IPPROTO_TCP   6
#define XNET_IPPROTO_VDP   254

#define XNET_SOL_SOCKET    0xFFFF
#define XNET_SO_REUSEADDR  0x0004
#define XNET_SO_BROADCAST  0x0020
#define XNET_SO_SNDBUF     0x1001
#define XNET_SO_RCVBUF     0x1002
#define XNET_SO_SNDTIMEO   0x1005
#define XNET_SO_RCVTIMEO   0x1006
#define XNET_SO_ERROR      0x1007
#define XNET_SO_TYPE       0x1008

#define XNET_FIONBIO       0x8004667Eu
#define XNET_FIONREAD      0x4004667Fu

#define XNET_WSAEINTR      10004
#define XNET_WSAEACCES     10013
#define XNET_WSAEFAULT     10014
#define XNET_WSAEINVAL     10022
#define XNET_WSAEWOULDBLOCK 10035
#define XNET_WSAEMSGSIZE   10040
#define XNET_WSAEADDRINUSE 10048
#define XNET_WSAENOTSOCK   10038
#define XNET_WSAENOBUFS    10055
#define XNET_WSANOTINITIALISED 10093

#define XNET_CONNECT_IDLE      0
#define XNET_CONNECT_PENDING   1
#define XNET_CONNECT_CONNECTED 2
#define XNET_CONNECT_LOST      3

#define XNET_QOS_LISTEN_ENABLE   0x00000001u
#define XNET_QOS_LISTEN_DISABLE  0x00000002u
#define XNET_QOS_LISTEN_SET_DATA 0x00000004u
#define XNET_QOS_LISTEN_RELEASE  0x00000010u

#define XNET_GET_XNADDR_STATIC   0x0008u
#define XNET_GET_XNADDR_DHCP     0x0004u
#define XNET_GET_XNADDR_ETHERNET 0x0020u

/* Xbox XNet runs IPPROTO_VDP (254) in its own port namespace separate from UDP (17),
 * notably both SWBF2 VDP (0x4AA9CC) and UDP discovery (0x51AF1C) bind port 1001 (+offset).
 * Map explicit VDP ports [1..11999] onto [20001..31999], safely below OS ephemeral ranges. */
#define XNET_VDP_PORT_DELTA      20000u
#define XNET_VDP_PORT_MAX        25000u
/* Deterministic fallback offset when non-root POSIX forbids binding UDP < 1024 (1000/1001 -> 16000/16001). */
#define XNET_UNPRIV_PORT_OFFSET  15000u
#define XNET_UNPRIV_PORT_BAND    100u
#define XNET_GET_XNADDR_ONLINE   0x0040u

typedef struct {
    int      used;
    SOCKET   native;
    int32_t  af;
    int32_t  type;
    int32_t  protocol;
    int      is_vdp;
    int      nonblocking;
    int      broadcast;
    int      connected_bcast;
    uint16_t guest_bound_port; /* host order */
    uint16_t host_bound_port;  /* host order */
    uint16_t connected_port;   /* host order */
    uint32_t connected_ip;     /* net order */
} XNetSocketSlot;

typedef struct {
    int     used;
    uint8_t xnkid[8];
    uint8_t xnkey[16];
} XNetKeySlot;

typedef struct {
    int      used;
    uint32_t virtual_ip; /* net order */
    uint32_t real_ip;    /* net order */
    uint16_t port_offset;/* host order */
    uint8_t  xnaddr[36];
    uint8_t  xnkid[8];
    int32_t  connect_status;
} XNetPeerSlot;

static struct {
    int            initialized;
    int            wsa_started;
    uint32_t       local_ip;     /* net order LAN IP */
    uint32_t       virtual_ip;   /* net order virtual/loopback identity if set */
    uint16_t       port_offset;  /* RECOMP_NET_PORT_BASE (for same-PC multi-instance) */
    uint8_t        mac[6];
    uint32_t       bcast_ips[XNET_MAX_BCAST_IFS];
    int            bcast_count;
    int            last_error;

    XNetSocketSlot sockets[XNET_MAX_SOCKETS];
    XNetKeySlot    keys[XNET_MAX_KEYS];
    XNetPeerSlot   peers[XNET_MAX_PEERS];

    uint64_t       packets_sent;
    uint64_t       packets_recv;
    uint64_t       bytes_sent;
    uint64_t       bytes_recv;
    uint16_t       bound_game_port;
    uint16_t       bound_disc_port;
    int            unpriv_ports;

    int            qos_listening;
    uint8_t        qos_xnkid[8];
    uint8_t        qos_data[1024];
    uint32_t       qos_data_len;
    uint32_t       qos_bps;

    char           connect_target[64];
    char           player_name[64];
    char           session_name[64];
    uint32_t       connect_ip;
    uint16_t       connect_port;
    int            connect_port_explicit;
    uint16_t       connect_resolved_port;

    SOCKET         beacon_sock;
    uint16_t       beacon_port;

#ifdef _WIN32
    CRITICAL_SECTION lock;
    int              lock_ready;
#else
    pthread_mutex_t  lock;
    int              lock_ready;
#endif
} g_xnet;

/* Thread-safe locking helpers */
static uint16_t xnet_to_native_port(int is_vdp, uint16_t guest_or_host_port)
{
    if (is_vdp && guest_or_host_port > 0 && guest_or_host_port < XNET_VDP_PORT_MAX)
        return (uint16_t)(guest_or_host_port + XNET_VDP_PORT_DELTA);
    return guest_or_host_port;
}

static uint16_t xnet_from_native_port(int is_vdp, uint16_t native_port)
{
    if (is_vdp && native_port > XNET_VDP_PORT_DELTA && native_port < (uint16_t)(XNET_VDP_PORT_DELTA + XNET_VDP_PORT_MAX))
        return (uint16_t)(native_port - XNET_VDP_PORT_DELTA);
    return native_port;
}

static void xnet_lock_init(void)
{
    if (g_xnet.lock_ready) return;
#ifdef _WIN32
    InitializeCriticalSection(&g_xnet.lock);
#else
    pthread_mutex_init(&g_xnet.lock, NULL);
#endif
    g_xnet.lock_ready = 1;
}

static void xnet_lock(void)
{
    if (!g_xnet.lock_ready) xnet_lock_init();
#ifdef _WIN32
    EnterCriticalSection(&g_xnet.lock);
#else
    pthread_mutex_lock(&g_xnet.lock);
#endif
}

static void xnet_unlock(void)
{
#ifdef _WIN32
    LeaveCriticalSection(&g_xnet.lock);
#else
    pthread_mutex_unlock(&g_xnet.lock);
#endif
}

static int xnet_map_native_error(void)
{
#ifdef _WIN32
    int e = WSAGetLastError();
    if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS) return XNET_WSAEWOULDBLOCK;
    if (e == 0) return 0;
    return e;
#else
    int e = errno;
    switch (e) {
    case 0: return 0;
    case EINTR: return XNET_WSAEINTR;
    case EACCES:
    case EPERM: return XNET_WSAEACCES;
    case EFAULT: return XNET_WSAEFAULT;
    case EINVAL: return XNET_WSAEINVAL;
    case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
    case EINPROGRESS: return XNET_WSAEWOULDBLOCK;
    case EMSGSIZE: return XNET_WSAEMSGSIZE;
    case EADDRINUSE: return XNET_WSAEADDRINUSE;
    case ENOBUFS: return XNET_WSAENOBUFS;
    default: return 10050 + (e & 0xFF);
    }
#endif
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t read_u16_net(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint16_t xnet_htons(uint16_t v)
{
    return (uint16_t)(((v & 0x00FFu) << 8) | ((v & 0xFF00u) >> 8));
}

static uint32_t parse_ipv4_net(const char *ip_str)
{
    if (!ip_str || !*ip_str) return 0;
    struct in_addr a;
    if (inet_pton(AF_INET, ip_str, &a) == 1)
        return (uint32_t)a.s_addr;
    return 0;
}

static void format_ipv4_net(uint32_t ip_net, char *out, size_t out_sz)
{
    struct in_addr a;
    a.s_addr = ip_net;
    if (!inet_ntop(AF_INET, &a, out, (socklen_t)out_sz)) {
        snprintf(out, out_sz, "0.0.0.0");
    }
}

static void add_bcast_ip(uint32_t ip_net)
{
    if (ip_net == 0) return;
    for (int i = 0; i < g_xnet.bcast_count; i++) {
        if (g_xnet.bcast_ips[i] == ip_net) return;
    }
    if (g_xnet.bcast_count < XNET_MAX_BCAST_IFS) {
        g_xnet.bcast_ips[g_xnet.bcast_count++] = ip_net;
    }
}

static int is_private_lan_ip(uint32_t ip_host)
{
    uint32_t b0 = (ip_host >> 24) & 0xFFu;
    uint32_t b1 = (ip_host >> 16) & 0xFFu;
    if (b0 == 10u) return 1;
    if (b0 == 172u && b1 >= 16u && b1 <= 31u) return 1;
    if (b0 == 192u && b1 == 168u) return 1;
    return 0;
}

static void xnet_discover_interfaces(void)
{
    uint32_t best_ip = 0;
    uint8_t best_mac[6] = { 0x00, 0x50, 0xF2, 0xBF, 0x20, 0x01 };
    int have_mac = 0;

    g_xnet.bcast_count = 0;
    add_bcast_ip(htonl(INADDR_BROADCAST));
    add_bcast_ip(htonl(0x7F000001u)); /* 127.0.0.1 for local multi-instance */

#ifdef _WIN32
    ULONG buf_len = 16384;
    PIP_ADAPTER_ADDRESSES addrs = (PIP_ADAPTER_ADDRESSES)malloc(buf_len);
    if (addrs && GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, NULL, addrs, &buf_len) == ERROR_BUFFER_OVERFLOW) {
        free(addrs);
        addrs = (PIP_ADAPTER_ADDRESSES)malloc(buf_len);
    }
    if (addrs && GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, NULL, addrs, &buf_len) == NO_ERROR) {
        int best_score = -1;
        for (PIP_ADAPTER_ADDRESSES a = addrs; a != NULL; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (PIP_ADAPTER_UNICAST_ADDRESS ua = a->FirstUnicastAddress; ua != NULL; ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
                const struct sockaddr_in *sin = (const struct sockaddr_in *)ua->Address.lpSockaddr;
                uint32_t ip_net = (uint32_t)sin->sin_addr.s_addr;
                uint32_t ip_host = ntohl(ip_net);
                if (ip_host == 0 || (ip_host >> 24) == 169u) continue; /* skip APIPA 169.254.x.x */
                uint8_t plen = ua->OnLinkPrefixLength;
                if (plen > 0 && plen < 32) {
                    uint32_t mask = 0xFFFFFFFFu << (32u - plen);
                    add_bcast_ip(htonl((ip_host & mask) | ~mask));
                }
                int score = is_private_lan_ip(ip_host) ? 2 : 1;
                if (a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211) score += 1;
                if (score > best_score) {
                    best_score = score;
                    best_ip = ip_net;
                    if (a->PhysicalAddressLength >= 6) {
                        memcpy(best_mac, a->PhysicalAddress, 6);
                        have_mac = 1;
                    }
                }
            }
        }
    }
    if (addrs) free(addrs);
#else
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) == 0 && ifap) {
        int best_score = -1;
        for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
            const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
            uint32_t ip_net = (uint32_t)sin->sin_addr.s_addr;
            uint32_t ip_host = ntohl(ip_net);
            if (ip_host == 0 || (ip_host >> 24) == 169u) continue;
            if (ifa->ifa_netmask && ifa->ifa_netmask->sa_family == AF_INET) {
                uint32_t mask_net = ((const struct sockaddr_in *)ifa->ifa_netmask)->sin_addr.s_addr;
                add_bcast_ip(ip_net | ~mask_net);
            }
            int score = is_private_lan_ip(ip_host) ? 2 : 1;
            if (score > best_score) {
                best_score = score;
                best_ip = ip_net;
            }
        }
        freeifaddrs(ifap);
    }
#endif

    if (best_ip == 0) {
        /* Probe OS default outbound route without transmitting any packet. */
        SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (probe != INVALID_SOCKET) {
            struct sockaddr_in dst;
            memset(&dst, 0, sizeof dst);
            dst.sin_family = AF_INET;
            dst.sin_port = htons(53);
            dst.sin_addr.s_addr = htonl(0x08080808u);
            if (connect(probe, (const struct sockaddr *)&dst, sizeof dst) == 0) {
                struct sockaddr_in loc;
                socklen_t len = (socklen_t)sizeof loc;
                if (getsockname(probe, (struct sockaddr *)&loc, &len) == 0 && loc.sin_addr.s_addr != 0) {
                    best_ip = (uint32_t)loc.sin_addr.s_addr;
                }
            }
#ifdef _WIN32
            closesocket(probe);
#else
            close(probe);
#endif
        }
    }

    if (best_ip == 0)
        best_ip = htonl(0x7F000001u);

    g_xnet.local_ip = best_ip;
    if (!have_mac) {
        uint32_t h = ntohl(best_ip);
        best_mac[3] = (uint8_t)((h >> 16) & 0xFFu);
        best_mac[4] = (uint8_t)((h >> 8) & 0xFFu);
        best_mac[5] = (uint8_t)((h & 0xFFu) ^ (g_xnet.port_offset & 0xFFu));
    } else if (g_xnet.port_offset != 0) {
        best_mac[5] ^= (uint8_t)(g_xnet.port_offset & 0xFFu);
    }
    memcpy(g_xnet.mac, best_mac, 6);
}

static void configure_native_udp_socket(SOCKET s)
{
#ifdef _WIN32
    BOOL new_behavior = FALSE;
    DWORD bytes_ret = 0;
    /* Prevent ICMP Port Unreachable from producing spurious WSAECONNRESET on recvfrom. */
    WSAIoctl(s, SIO_UDP_CONNRESET, &new_behavior, sizeof new_behavior,
             NULL, 0, &bytes_ret, NULL, NULL);
#else
    (void)s;
#endif
}

static void xnet_poll_beacon_locked(void);

static uint16_t default_game_port_locked(void)
{
    if (g_xnet.bound_game_port != 0)
        return g_xnet.bound_game_port;
    if (g_xnet.port_offset == 0 && g_xnet.unpriv_ports)
        return (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET);
    return (uint16_t)(1000u + g_xnet.port_offset);
}

static int xnet_probe_unpriv_ports(void)
{
#ifdef _WIN32
    return 0;
#else
    SOCKET ps = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (ps == INVALID_SOCKET)
        return 0;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(1023u);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    int unpriv = 0;
    if (bind(ps, (const struct sockaddr *)&sa, sizeof sa) != 0 &&
        (errno == EACCES || errno == EPERM)) {
        unpriv = 1;
    }
    close(ps);
    return unpriv;
#endif
}

static void xnet_open_beacon_locked(void)
{
    if (g_xnet.beacon_sock != INVALID_SOCKET)
        return;

    uint16_t port = (uint16_t)(3658u + g_xnet.port_offset);
    SOCKET bs = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (bs == INVALID_SOCKET)
        return;

    int yes = 1;
    setsockopt(bs, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(bs, FIONBIO, &nb);
#else
    int flags = fcntl(bs, F_GETFL, 0);
    if (flags >= 0) fcntl(bs, F_SETFL, flags | O_NONBLOCK);
#endif
    configure_native_udp_socket(bs);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(bs, (const struct sockaddr *)&sa, sizeof sa) == 0) {
        g_xnet.beacon_sock = bs;
        g_xnet.beacon_port = port;
    } else {
#ifdef _WIN32
        closesocket(bs);
#else
        close(bs);
#endif
    }
}

static void xnet_close_beacon_locked(void)
{
    if (g_xnet.beacon_sock != INVALID_SOCKET) {
#ifdef _WIN32
        closesocket(g_xnet.beacon_sock);
#else
        close(g_xnet.beacon_sock);
#endif
        g_xnet.beacon_sock = INVALID_SOCKET;
        g_xnet.beacon_port = 0;
    }
}

/* Answer launcher "SWBF" UDP server-discovery probes with live host session info. */
static void xnet_poll_beacon_locked(void)
{
    if (g_xnet.beacon_sock == INVALID_SOCKET || !g_xnet.qos_listening)
        return;

    for (int iter = 0; iter < 8; iter++) {
        uint8_t buf[64];
        struct sockaddr_in from;
        socklen_t fromlen = (socklen_t)sizeof from;
        int r = recvfrom(g_xnet.beacon_sock, (char *)buf, (int)sizeof buf, 0,
                         (struct sockaddr *)&from, &fromlen);
        if (r <= 0) break;
        if (r >= 4 && memcmp(buf, "SWBF", 4) == 0) {
            char ip_s[32];
            format_ipv4_net(g_xnet.local_ip, ip_s, sizeof ip_s);
            uint16_t game_port = default_game_port_locked();
            const char *sname = g_xnet.session_name[0] ? g_xnet.session_name
                              : (g_xnet.player_name[0] ? g_xnet.player_name : "SWBF2 System Link");
            char escaped_name[192];
            {
                size_t si = 0, di = 0;
                while (sname[si] && di + 6 < sizeof(escaped_name)) {
                    unsigned char ch = (unsigned char)sname[si++];
                    if (ch == '"' || ch == '\\') {
                        escaped_name[di++] = '\\';
                        escaped_name[di++] = (char)ch;
                    } else if (ch < 0x20u) {
                        int wr = snprintf(escaped_name + di, sizeof(escaped_name) - di, "\\u%04x", (unsigned)ch);
                        if (wr > 0) di += (size_t)wr;
                    } else {
                        escaped_name[di++] = (char)ch;
                    }
                }
                escaped_name[di] = '\0';
            }
            char resp[512];
            int n = snprintf(resp, sizeof resp,
                "{\"v\":1,\"name\":\"%s\",\"ip\":\"%s\",\"port\":%u,"
                "\"map\":\"Live Lobby\",\"mode\":\"System Link\","
                "\"players\":1,\"max_players\":16,\"password\":false,\"qos_len\":%u}",
                escaped_name, ip_s, (unsigned)game_port, (unsigned)g_xnet.qos_data_len);
            if (n > 0 && n < (int)sizeof resp) {
                sendto(g_xnet.beacon_sock, resp, n, 0, (const struct sockaddr *)&from, fromlen);
            }
        }
    }
}

int xnet_hle_init(void)
{
    xnet_lock();
    if (g_xnet.initialized) {
        xnet_unlock();
        return 0;
    }

    xnet_lock_init();
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        g_xnet.last_error = WSAGetLastError();
        xnet_unlock();
        return -1;
    }
#endif

    for (int i = 0; i < XNET_MAX_SOCKETS; i++)
        g_xnet.sockets[i].native = INVALID_SOCKET;
    g_xnet.beacon_sock = INVALID_SOCKET;

    {
        const char *pb = getenv("RECOMP_NET_PORT_BASE");
        if (pb && *pb) {
            long v = strtol(pb, NULL, 10);
            if (v > 0 && v < 60000) g_xnet.port_offset = (uint16_t)v;
        }
    }

    g_xnet.unpriv_ports = xnet_probe_unpriv_ports();
    xnet_discover_interfaces();

    {
        const char *bip = getenv("RECOMP_BIND_IP");
        uint32_t parsed = parse_ipv4_net(bip);
        if (parsed != 0) g_xnet.local_ip = parsed;

        const char *vip = getenv("RECOMP_VIRTUAL_IP");
        uint32_t vparsed = parse_ipv4_net(vip);
        if (vparsed != 0) g_xnet.virtual_ip = vparsed;
        else if (g_xnet.port_offset != 0) {
            /* Deterministic unique loopback-subnet virtual identity per local instance. */
            uint8_t oct = (uint8_t)(2u + ((g_xnet.port_offset / 100u) % 240u));
            g_xnet.virtual_ip = htonl(0x7F000000u | (uint32_t)oct);
        }
    }

    {
        const char *cip = getenv("RECOMP_CONNECT_IP");
        const char *cpt = getenv("RECOMP_CONNECT_PORT");
        const char *cexp = getenv("RECOMP_CONNECT_PORT_EXPLICIT");
        if (cip && *cip) {
            g_xnet.connect_ip = parse_ipv4_net(cip);
            if (cpt && *cpt) {
                long pv = strtol(cpt, NULL, 10);
                if (pv > 0 && pv <= 65535)
                    g_xnet.connect_port = (uint16_t)pv;
                g_xnet.connect_port_explicit = (cexp && cexp[0] == '1') ? 1 : 0;
                snprintf(g_xnet.connect_target, sizeof g_xnet.connect_target, "%s:%s", cip, cpt);
            } else {
                snprintf(g_xnet.connect_target, sizeof g_xnet.connect_target, "%s", cip);
            }
        }
        const char *pname = getenv("RECOMP_PLAYER_NAME");
        if (pname && *pname)
            snprintf(g_xnet.player_name, sizeof g_xnet.player_name, "%s", pname);
        const char *sname = getenv("RECOMP_SESSION_NAME");
        if (sname && *sname)
            snprintf(g_xnet.session_name, sizeof g_xnet.session_name, "%s", sname);
    }

    g_xnet.initialized = 1;
    g_xnet.wsa_started = 1;
    g_xnet.last_error = 0;

    {
        char lip[32], vip[32];
        format_ipv4_net(g_xnet.local_ip, lip, sizeof lip);
        format_ipv4_net(g_xnet.virtual_ip ? g_xnet.virtual_ip : g_xnet.local_ip, vip, sizeof vip);
        fprintf(stderr, "[XNET-HLE] Initialized native sockets: LAN=%s VirtIP=%s PortOffset=%u MAC=%02X:%02X:%02X:%02X:%02X:%02X\n",
                lip, vip, (unsigned)g_xnet.port_offset,
                g_xnet.mac[0], g_xnet.mac[1], g_xnet.mac[2],
                g_xnet.mac[3], g_xnet.mac[4], g_xnet.mac[5]);
    }

    xnet_unlock();
    return 0;
}

void xnet_hle_shutdown(void)
{
    xnet_lock();
    for (int i = 0; i < XNET_MAX_SOCKETS; i++) {
        if (g_xnet.sockets[i].used && g_xnet.sockets[i].native != INVALID_SOCKET) {
#ifdef _WIN32
            closesocket(g_xnet.sockets[i].native);
#else
            close(g_xnet.sockets[i].native);
#endif
        }
        memset(&g_xnet.sockets[i], 0, sizeof g_xnet.sockets[i]);
        g_xnet.sockets[i].native = INVALID_SOCKET;
    }
    xnet_close_beacon_locked();
    memset(g_xnet.keys, 0, sizeof g_xnet.keys);
    memset(g_xnet.peers, 0, sizeof g_xnet.peers);
    g_xnet.qos_listening = 0;
    g_xnet.initialized = 0;
    g_xnet.wsa_started = 0;
    g_xnet.bound_game_port = 0;
    g_xnet.bound_disc_port = 0;
    g_xnet.unpriv_ports = 0;
    g_xnet.connect_ip = 0;
    g_xnet.connect_port = 0;
    g_xnet.connect_port_explicit = 0;
    g_xnet.connect_resolved_port = 0;
    g_xnet.port_offset = 0;
    g_xnet.virtual_ip = 0;
    g_xnet.local_ip = 0;
    g_xnet.packets_sent = 0;
    g_xnet.packets_recv = 0;
    g_xnet.bytes_sent = 0;
    g_xnet.bytes_recv = 0;
#ifdef _WIN32
    WSACleanup();
#endif
    xnet_unlock();
}

void xnet_hle_configure(uint16_t port_offset, uint32_t bind_ip_net_order, uint32_t virtual_ip_net_order)
{
    if (!g_xnet.initialized)
        xnet_hle_init();
    xnet_lock();
    g_xnet.port_offset = port_offset;
    if (bind_ip_net_order != 0)
        g_xnet.local_ip = bind_ip_net_order;
    if (virtual_ip_net_order != 0)
        g_xnet.virtual_ip = virtual_ip_net_order;
    else if (port_offset > 0) {
        uint8_t oct = (uint8_t)(2u + ((port_offset / 100u) % 240u));
        g_xnet.virtual_ip = htonl(0x7F000000u | (uint32_t)oct);
    }
    g_xnet.mac[5] = (uint8_t)(g_xnet.mac[5] ^ (port_offset & 0xFFu) ^ 0x5Au);
    xnet_unlock();
}

void xnet_hle_get_status(XNetHleStatus *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    xnet_lock();
    out->initialized = g_xnet.initialized;
    out->ina = g_xnet.virtual_ip ? g_xnet.virtual_ip : g_xnet.local_ip;
    out->ina_online = g_xnet.local_ip;
    out->port_online = xnet_htons(default_game_port_locked());
    memcpy(out->mac, g_xnet.mac, 6);
    for (int i = 0; i < XNET_MAX_SOCKETS; i++)
        if (g_xnet.sockets[i].used) out->active_sockets++;
    for (int i = 0; i < XNET_MAX_PEERS; i++)
        if (g_xnet.peers[i].used) out->peer_count++;
    for (int i = 0; i < XNET_MAX_KEYS; i++)
        if (g_xnet.keys[i].used) out->registered_keys++;
    out->packets_sent = g_xnet.packets_sent;
    out->packets_recv = g_xnet.packets_recv;
    out->bytes_sent = g_xnet.bytes_sent;
    out->bytes_recv = g_xnet.bytes_recv;
    out->qos_listening = g_xnet.qos_listening;
    out->port_offset = g_xnet.port_offset;
    out->bound_game_port = g_xnet.bound_game_port;
    out->bound_disc_port = g_xnet.bound_disc_port;
    out->last_wsa_error = (uint32_t)g_xnet.last_error;
    format_ipv4_net(g_xnet.local_ip, out->local_ip_str, sizeof out->local_ip_str);
    format_ipv4_net(out->ina, out->virtual_ip_str, sizeof out->virtual_ip_str);
    snprintf(out->connect_target, sizeof out->connect_target, "%s", g_xnet.connect_target);
    snprintf(out->player_name, sizeof out->player_name, "%s", g_xnet.player_name);
    snprintf(out->session_name, sizeof out->session_name, "%s", g_xnet.session_name);
    xnet_unlock();
}

static XNetSocketSlot *get_slot_locked(uint32_t s)
{
    if (s == 0xFFFFFFFFu || s < XNET_HANDLE_BASE) return NULL;
    uint32_t idx = s - XNET_HANDLE_BASE;
    if (idx >= XNET_MAX_SOCKETS || !g_xnet.sockets[idx].used) return NULL;
    return &g_xnet.sockets[idx];
}

uint32_t xnet_hle_xnet_startup(const void *params_bytes, uint32_t params_size)
{
    (void)params_bytes;
    (void)params_size;
    return (xnet_hle_init() == 0) ? 0u : (uint32_t)XNET_WSANOTINITIALISED;
}

int32_t xnet_hle_xnet_cleanup(void)
{
    /* Leave network subsystem cleanly reusable if title resets shell state. */
    xnet_lock();
    g_xnet.last_error = 0;
    xnet_unlock();
    return 0;
}

int32_t xnet_hle_wsa_startup(uint16_t version, uint8_t *wsadata_out, uint32_t wsadata_size)
{
    if (!g_xnet.initialized && xnet_hle_init() != 0)
        return XNET_WSANOTINITIALISED;

    if (wsadata_out && wsadata_size >= 16) {
        memset(wsadata_out, 0, wsadata_size);
        /* Xbox WSADATA header: wVersion(2), wHighVersion(2), szDescription[257], szSystemStatus[129], iMaxSockets(2), iMaxUdpDg(2) */
        wsadata_out[0] = (uint8_t)(version & 0xFFu);
        wsadata_out[1] = (uint8_t)((version >> 8) & 0xFFu);
        wsadata_out[2] = 0x02;
        wsadata_out[3] = 0x02;
        if (wsadata_size >= 400) {
            snprintf((char *)(wsadata_out + 4), 256, "SWBF2 Recomp XNet WinSock2 Bridge");
            snprintf((char *)(wsadata_out + 261), 128, "Running");
            wsadata_out[390] = 0x80; /* iMaxSockets = 128 */
            wsadata_out[392] = 0xB8; /* iMaxUdpDg = 1464 */
            wsadata_out[393] = 0x05;
        }
    }
    xnet_lock();
    g_xnet.wsa_started = 1;
    g_xnet.last_error = 0;
    xnet_unlock();
    return 0;
}

int32_t xnet_hle_wsa_get_last_error(void)
{
    xnet_lock();
    int32_t e = g_xnet.last_error;
    xnet_unlock();
    return e;
}

void xnet_hle_wsa_set_last_error(int32_t err)
{
    xnet_lock();
    g_xnet.last_error = err;
    xnet_unlock();
}

uint32_t xnet_hle_socket(int32_t af, int32_t type, int32_t protocol)
{
    if (!g_xnet.initialized && xnet_hle_init() != 0) {
        g_xnet.last_error = XNET_WSANOTINITIALISED;
        return 0xFFFFFFFFu;
    }

    int is_vdp = (protocol == XNET_IPPROTO_VDP);
    int native_proto = is_vdp ? IPPROTO_UDP : (protocol ? protocol : IPPROTO_UDP);
    if (type == SOCK_STREAM && protocol == 0) native_proto = IPPROTO_TCP;

    SOCKET ns = socket(af ? af : AF_INET, type ? type : SOCK_DGRAM, native_proto);
    if (ns == INVALID_SOCKET) {
        xnet_lock();
        g_xnet.last_error = xnet_map_native_error();
        xnet_unlock();
        return 0xFFFFFFFFu;
    }

    if (type == SOCK_DGRAM || native_proto == IPPROTO_UDP)
        configure_native_udp_socket(ns);

    xnet_lock();
    int slot = -1;
    for (int i = 0; i < XNET_MAX_SOCKETS; i++) {
        if (!g_xnet.sockets[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        g_xnet.last_error = XNET_WSAENOBUFS;
        xnet_unlock();
#ifdef _WIN32
        closesocket(ns);
#else
        close(ns);
#endif
        return 0xFFFFFFFFu;
    }

    memset(&g_xnet.sockets[slot], 0, sizeof g_xnet.sockets[slot]);
    g_xnet.sockets[slot].used = 1;
    g_xnet.sockets[slot].native = ns;
    g_xnet.sockets[slot].af = af;
    g_xnet.sockets[slot].type = type;
    g_xnet.sockets[slot].protocol = protocol;
    g_xnet.sockets[slot].is_vdp = is_vdp;
    g_xnet.last_error = 0;
    uint32_t handle = XNET_HANDLE_BASE + (uint32_t)slot;
    xnet_unlock();
    return handle;
}

int32_t xnet_hle_closesocket(uint32_t s)
{
    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    memset(slot, 0, sizeof *slot);
    slot->native = INVALID_SOCKET;
    g_xnet.last_error = 0;
    xnet_unlock();

    if (ns != INVALID_SOCKET) {
#ifdef _WIN32
        closesocket(ns);
#else
        close(ns);
#endif
    }
    return 0;
}

int32_t xnet_hle_ioctlsocket(uint32_t s, uint32_t cmd, uint32_t *argp)
{
    if (!argp) {
        xnet_hle_wsa_set_last_error(XNET_WSAEFAULT);
        return -1;
    }
    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    if (cmd == XNET_FIONBIO) slot->nonblocking = (*argp != 0);
    xnet_unlock();

    if (cmd == XNET_FIONBIO) {
#ifdef _WIN32
        u_long val = *argp ? 1u : 0u;
        int r = ioctlsocket(ns, FIONBIO, &val);
#else
        int fl = fcntl(ns, F_GETFL, 0);
        int r = (fl < 0) ? -1 : fcntl(ns, F_SETFL, *argp ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
        if (r != 0) {
            xnet_hle_wsa_set_last_error(xnet_map_native_error());
            return -1;
        }
        xnet_hle_wsa_set_last_error(0);
        return 0;
    }
    if (cmd == XNET_FIONREAD) {
#ifdef _WIN32
        u_long avail = 0;
        int r = ioctlsocket(ns, FIONREAD, &avail);
#else
        int avail = 0;
        int r = ioctl(ns, FIONREAD, &avail);
#endif
        if (r != 0) {
            xnet_hle_wsa_set_last_error(xnet_map_native_error());
            return -1;
        }
        *argp = (uint32_t)avail;
        xnet_hle_wsa_set_last_error(0);
        return 0;
    }

    xnet_hle_wsa_set_last_error(0);
    return 0;
}

int32_t xnet_hle_setsockopt(uint32_t s, int32_t level, int32_t optname, const void *optval, int32_t optlen)
{
    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    if (level == XNET_SOL_SOCKET && optname == XNET_SO_BROADCAST && optval && optlen >= 4)
        slot->broadcast = (read_u32_le((const uint8_t *)optval) != 0);
    xnet_unlock();

    int host_level = (level == XNET_SOL_SOCKET) ? SOL_SOCKET : level;
    int host_opt = optname;
    if (level == XNET_SOL_SOCKET) {
        switch (optname) {
        case XNET_SO_REUSEADDR: host_opt = SO_REUSEADDR; break;
        case XNET_SO_BROADCAST: host_opt = SO_BROADCAST; break;
        case XNET_SO_SNDBUF:    host_opt = SO_SNDBUF;    break;
        case XNET_SO_RCVBUF:    host_opt = SO_RCVBUF;    break;
        default:
            xnet_hle_wsa_set_last_error(0);
            return 0;
        }
        /* Keep game ports exclusive across local multi-instance processes unless port 1001 discovery. */
        if (optname == XNET_SO_REUSEADDR) {
            xnet_hle_wsa_set_last_error(0);
            return 0;
        }
    }

    if (setsockopt(ns, host_level, host_opt, (const char *)optval, optlen) != 0) {
        xnet_hle_wsa_set_last_error(xnet_map_native_error());
        return -1;
    }
    xnet_hle_wsa_set_last_error(0);
    return 0;
}

int32_t xnet_hle_getsockopt(uint32_t s, int32_t level, int32_t optname, void *optval, int32_t *optlen)
{
    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    int32_t type = slot->type;
    xnet_unlock();

    if (level == XNET_SOL_SOCKET && optname == XNET_SO_ERROR && optval && optlen && *optlen >= 4) {
        write_u32_le((uint8_t *)optval, 0);
        *optlen = 4;
        return 0;
    }
    if (level == XNET_SOL_SOCKET && optname == XNET_SO_TYPE && optval && optlen && *optlen >= 4) {
        write_u32_le((uint8_t *)optval, (uint32_t)type);
        *optlen = 4;
        return 0;
    }
    socklen_t hl = optlen ? (socklen_t)*optlen : 0;
    int r = getsockopt(ns, (level == XNET_SOL_SOCKET) ? SOL_SOCKET : level, optname,
                       (char *)optval, optlen ? &hl : NULL);
    if (optlen) *optlen = (int32_t)hl;
    if (r != 0) {
        xnet_hle_wsa_set_last_error(xnet_map_native_error());
        return -1;
    }
    return 0;
}

int32_t xnet_hle_bind(uint32_t s, const uint8_t *sockaddr_in_bytes, int32_t namelen)
{
    if (!sockaddr_in_bytes || namelen < 8) {
        xnet_hle_wsa_set_last_error(XNET_WSAEFAULT);
        return -1;
    }

    uint16_t guest_port = read_u16_net(sockaddr_in_bytes + 2);
    uint32_t guest_addr = 0;
    memcpy(&guest_addr, sockaddr_in_bytes + 4, 4);

    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    uint16_t offset = g_xnet.port_offset;
    int is_vdp = slot->is_vdp;

    /* For multi-instance same-PC operation or unprivileged <1024 POSIX hosts, steer
     * SWBF2's game bind loop to the open port band so advertised XNADDR / beacons match
     * the actual bound UDP socket, while shifting fixed 1001 discovery directly. */
    uint16_t min_offset = (offset > 0) ? offset : (g_xnet.unpriv_ports ? (uint16_t)XNET_UNPRIV_PORT_OFFSET : 0u);
    if (min_offset > 0 && guest_port >= 1000u && guest_port != 1001u && guest_port < (uint16_t)(1000u + min_offset)) {
        g_xnet.last_error = XNET_WSAEADDRINUSE;
        xnet_unlock();
        return -1;
    }

    uint16_t host_port = guest_port;
    if (min_offset > 0 && !is_vdp && guest_port == 1001u && g_xnet.bound_disc_port == 0) {
        /* Shift dedicated System Link UDP discovery socket 1001 -> 1001 + min_offset. */
        host_port = (uint16_t)(1001u + min_offset);
    }

    if (!is_vdp && guest_port == 1001u) {
        int yes = 1;
        setsockopt(ns, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    }
    uint16_t bind_port = xnet_to_native_port(is_vdp, host_port);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(bind_port);
    sa.sin_addr.s_addr = guest_addr;
    xnet_unlock();

    int bind_rc = bind(ns, (const struct sockaddr *)&sa, sizeof sa);
#ifndef _WIN32
    /* On non-root POSIX hosts, UDP ports < 1024 fail with EACCES/EPERM.
     * Fall back deterministically (+XNET_UNPRIV_PORT_OFFSET: 1000->16000, 1001->16001)
     * so default System Link (port_offset=0) binds without root privileges. */
    if (bind_rc != 0 && (errno == EACCES || errno == EPERM) && !is_vdp &&
        bind_port < 1024u && (uint32_t)bind_port + XNET_UNPRIV_PORT_OFFSET <= 65535u) {
        struct sockaddr_in fb_sa = sa;
        fb_sa.sin_port = htons((uint16_t)(bind_port + XNET_UNPRIV_PORT_OFFSET));
        bind_rc = bind(ns, (const struct sockaddr *)&fb_sa, sizeof fb_sa);
    }
#endif
    if (bind_rc != 0) {
        int err = xnet_map_native_error();
        xnet_hle_wsa_set_last_error(err);
        return -1;
    }

    /* Record effective bound port (in logical UDP-equivalent port space, without VDP delta). */
    struct sockaddr_in actual;
    socklen_t alen = (socklen_t)sizeof actual;
    if (getsockname(ns, (struct sockaddr *)&actual, &alen) == 0) {
        host_port = xnet_from_native_port(is_vdp, ntohs(actual.sin_port));
    }

    xnet_lock();
    slot = get_slot_locked(s);
    if (slot) {
        slot->guest_bound_port = guest_port;
        slot->host_bound_port = host_port;
        if (!slot->is_vdp && guest_port == 1001u && slot->broadcast)
            g_xnet.bound_disc_port = host_port;
        else if (!slot->is_vdp && guest_port >= 1000u && guest_port != 1001u && g_xnet.bound_game_port == 0)
            g_xnet.bound_game_port = host_port;
    }
    g_xnet.last_error = 0;
    xnet_unlock();
    return 0;
}

static uint16_t effective_connect_port_locked(void)
{
    if (g_xnet.connect_port_explicit && g_xnet.connect_port != 0)
        return g_xnet.connect_port;
    if (g_xnet.connect_resolved_port != 0)
        return g_xnet.connect_resolved_port;
    return 1000u;
}

static uint32_t translate_dest_ip_port_locked(uint32_t in_ip_net, uint16_t in_port_host, uint16_t *out_port_host)
{
    uint16_t port = in_port_host;
    uint32_t out_ip = in_ip_net;
    uint16_t eff_cport = effective_connect_port_locked();

    if (eff_cport >= 1024u && g_xnet.connect_ip != 0 && in_ip_net == g_xnet.connect_ip) {
        if (port == 1000u) port = eff_cport;
        else if (port == 1001u) port = (uint16_t)(eff_cport + 1u);
    }

    for (int i = 0; i < XNET_MAX_PEERS; i++) {
        if (g_xnet.peers[i].used && g_xnet.peers[i].virtual_ip == in_ip_net) {
            if (g_xnet.peers[i].port_offset > 0 && port == 1001u)
                port = (uint16_t)(1001u + g_xnet.peers[i].port_offset);
            out_ip = g_xnet.peers[i].real_ip;
            break;
        }
    }

    *out_port_host = port;
    if (out_ip == htonl(INADDR_LOOPBACK) && g_xnet.port_offset > 0 && in_port_host == 1001u) {
        return htonl(INADDR_LOOPBACK);
    }
    return out_ip;
}

int32_t xnet_hle_connect(uint32_t s, const uint8_t *sockaddr_in_bytes, int32_t namelen)
{
    if (!sockaddr_in_bytes || namelen < 8) {
        xnet_hle_wsa_set_last_error(XNET_WSAEFAULT);
        return -1;
    }
    uint16_t port = read_u16_net(sockaddr_in_bytes + 2);
    uint32_t ip_net = 0;
    memcpy(&ip_net, sockaddr_in_bytes + 4, 4);

    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    int is_vdp = slot->is_vdp;
    uint16_t tport = port;
    uint32_t tip = translate_dest_ip_port_locked(ip_net, port, &tport);
    slot->connected_ip = ip_net;
    slot->connected_port = port;
    slot->connected_bcast = (ip_net == htonl(INADDR_BROADCAST));
    int is_bcast = slot->connected_bcast;
    if (is_bcast && !slot->broadcast) {
        int yes = 1;
        setsockopt(ns, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);
        slot->broadcast = 1;
    }
    xnet_unlock();

    /* For UDP broadcast-connected sockets (like SWBF2's 0x51AF24), keep underlying
     * socket unconnected so send() can fan out across all LAN broadcast + loopback targets cleanly. */
    if (is_bcast) {
        xnet_hle_wsa_set_last_error(0);
        return 0;
    }

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(xnet_to_native_port(is_vdp, tport));
    sa.sin_addr.s_addr = tip;
    if (connect(ns, (const struct sockaddr *)&sa, sizeof sa) != 0) {
        int err = xnet_map_native_error();
        if (err != XNET_WSAEWOULDBLOCK) {
            xnet_hle_wsa_set_last_error(err);
            return -1;
        }
    }
    xnet_hle_wsa_set_last_error(0);
    return 0;
}

static int32_t fanout_broadcast_locked(SOCKET ns, int is_vdp, const void *buf, int32_t len, int32_t flags,
                                       uint16_t dest_port, uint16_t own_disc_port)
{
    int sent_any = -1;
    for (int i = 0; i < g_xnet.bcast_count; i++) {
        uint32_t bip = g_xnet.bcast_ips[i];
        struct sockaddr_in dst;
        memset(&dst, 0, sizeof dst);
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = bip;

        if (bip == htonl(0x7F000001u) && dest_port == 1001u) {
            /* Forward LAN System Link beacons across local multi-instance offsets and non-root fallback. */
            uint16_t cand_ports[5 + XNET_MAX_PEERS];
            size_t cand_count = 0;
            const uint16_t defaults[5] = {
                1001u, 2001u, 3001u, 4001u, (uint16_t)(1001u + XNET_UNPRIV_PORT_OFFSET)
            };
            for (size_t c = 0; c < 5; c++)
                cand_ports[cand_count++] = defaults[c];
            for (int pi = 0; pi < XNET_MAX_PEERS; pi++) {
                if (!g_xnet.peers[pi].used || g_xnet.peers[pi].port_offset == 0) continue;
                uint16_t pp = (uint16_t)(1001u + g_xnet.peers[pi].port_offset);
                int dup = 0;
                for (size_t c = 0; c < cand_count; c++) {
                    if (cand_ports[c] == pp) { dup = 1; break; }
                }
                if (!dup && cand_count < sizeof cand_ports / sizeof cand_ports[0])
                    cand_ports[cand_count++] = pp;
            }
            for (size_t c = 0; c < cand_count; c++) {
                uint16_t p = cand_ports[c];
                if (p == own_disc_port) continue;
                dst.sin_port = htons(xnet_to_native_port(is_vdp, p));
                int r = sendto(ns, (const char *)buf, len, flags, (const struct sockaddr *)&dst, sizeof dst);
                if (r > 0 && sent_any < r) sent_any = r;
            }
        } else {
            dst.sin_port = htons(xnet_to_native_port(is_vdp, dest_port));
            int r = sendto(ns, (const char *)buf, len, flags, (const struct sockaddr *)&dst, sizeof dst);
            if (r > 0 && sent_any < r) sent_any = r;
            if (!is_vdp && dest_port == 1001u) {
                uint16_t alt_disc = (uint16_t)(1001u + XNET_UNPRIV_PORT_OFFSET);
                dst.sin_port = htons(alt_disc);
                r = sendto(ns, (const char *)buf, len, flags, (const struct sockaddr *)&dst, sizeof dst);
                if (r > 0 && sent_any < r) sent_any = r;
            }
        }
    }
    return sent_any;
}

int32_t xnet_hle_sendto(uint32_t s, const void *buf, int32_t len, int32_t flags,
                        const uint8_t *to_sa, int32_t tolen)
{
    if (!buf && len > 0) {
        xnet_hle_wsa_set_last_error(XNET_WSAEFAULT);
        return -1;
    }

    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    int is_vdp = slot->is_vdp;
    uint16_t own_disc = g_xnet.bound_disc_port;
    xnet_poll_beacon_locked();

    if (!to_sa || tolen < 8) {
        if (slot->connected_bcast) {
            int32_t r = fanout_broadcast_locked(ns, is_vdp, buf, len, flags, slot->connected_port, own_disc);
            if (r >= 0) {
                g_xnet.packets_sent++;
                g_xnet.bytes_sent += (uint64_t)r;
                g_xnet.last_error = 0;
            } else {
                g_xnet.last_error = xnet_map_native_error();
            }
            xnet_unlock();
            return r;
        }
        xnet_unlock();
        int r = send(ns, (const char *)buf, len, flags);
        if (r < 0) {
            xnet_hle_wsa_set_last_error(xnet_map_native_error());
            return -1;
        }
        xnet_lock();
        g_xnet.packets_sent++;
        g_xnet.bytes_sent += (uint64_t)r;
        g_xnet.last_error = 0;
        xnet_unlock();
        return r;
    }

    uint16_t dest_port = read_u16_net(to_sa + 2);
    uint32_t dest_ip = 0;
    memcpy(&dest_ip, to_sa + 4, 4);

    if (dest_ip == htonl(INADDR_BROADCAST)) {
        if (!slot->broadcast) {
            int yes = 1;
            setsockopt(ns, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);
            slot->broadcast = 1;
        }
        int32_t r = fanout_broadcast_locked(ns, is_vdp, buf, len, flags, dest_port, own_disc);
        if (r >= 0) {
            g_xnet.packets_sent++;
            g_xnet.bytes_sent += (uint64_t)r;
            g_xnet.last_error = 0;
        } else {
            g_xnet.last_error = xnet_map_native_error();
        }
        xnet_unlock();
        return r;
    }

    uint16_t tport = dest_port;
    uint32_t tip = translate_dest_ip_port_locked(dest_ip, dest_port, &tport);
    uint16_t unpriv_probe_port = 0;
    if (!is_vdp && g_xnet.connect_ip != 0 && !g_xnet.connect_port_explicit &&
        g_xnet.connect_resolved_port == 0 && dest_ip == g_xnet.connect_ip &&
        (tport == 1000u || tport == 1001u)) {
        uint16_t cand = (uint16_t)(tport + XNET_UNPRIV_PORT_OFFSET);
        int local_target = (tip == htonl(INADDR_LOOPBACK)) ||
                           (g_xnet.local_ip != 0 && tip == g_xnet.local_ip);
        if (!local_target || (cand != g_xnet.bound_game_port && cand != g_xnet.bound_disc_port))
            unpriv_probe_port = cand;
    }
    xnet_unlock();

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons(xnet_to_native_port(is_vdp, tport));
    dst.sin_addr.s_addr = tip;

    int r = sendto(ns, (const char *)buf, len, flags, (const struct sockaddr *)&dst, sizeof dst);
    if (unpriv_probe_port != 0) {
        struct sockaddr_in dst2 = dst;
        dst2.sin_port = htons(unpriv_probe_port);
        int r2 = sendto(ns, (const char *)buf, len, flags, (const struct sockaddr *)&dst2, sizeof dst2);
        if (r < 0 && r2 >= 0) r = r2;
    }
    if (r < 0) {
        xnet_hle_wsa_set_last_error(xnet_map_native_error());
        return -1;
    }

    xnet_lock();
    g_xnet.packets_sent++;
    g_xnet.bytes_sent += (uint64_t)r;
    g_xnet.last_error = 0;
    xnet_unlock();
    return r;
}

int32_t xnet_hle_send(uint32_t s, const void *buf, int32_t len, int32_t flags)
{
    return xnet_hle_sendto(s, buf, len, flags, NULL, 0);
}

static int is_self_port_locked(uint16_t port_host)
{
    if (port_host == 0) return 0;
    uint16_t my_off = g_xnet.port_offset;
    if (port_host >= (uint16_t)(1000u + my_off) &&
        port_host < (uint16_t)(1000u + my_off + 100u))
        return 1;
    if (my_off == 0 &&
        ((g_xnet.bound_game_port >= 1000u && port_host == g_xnet.bound_game_port) ||
         (g_xnet.bound_disc_port >= 1000u && port_host == g_xnet.bound_disc_port) ||
         ((g_xnet.bound_game_port >= (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET) ||
           g_xnet.bound_disc_port >= (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET)) &&
          port_host >= (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET) &&
          port_host < (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET + XNET_UNPRIV_PORT_BAND))))
        return 1;
    return 0;
}

static void record_connect_resolved_locked(uint16_t real_port_host)
{
    uint16_t resolved = real_port_host;
    if (resolved == 1001u)
        resolved = 1000u;
    else if (resolved == (uint16_t)(1001u + XNET_UNPRIV_PORT_OFFSET))
        resolved = (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET);
    g_xnet.connect_resolved_port = resolved;
    for (int i = 0; i < XNET_MAX_PEERS; i++) {
        if (g_xnet.peers[i].used && g_xnet.peers[i].virtual_ip == g_xnet.connect_ip) {
            g_xnet.peers[i].port_offset = (resolved >= 1000u) ? (uint16_t)(resolved - 1000u) : 0u;
            if (g_xnet.connect_port_explicit) {
                g_xnet.peers[i].xnaddr[8] = (uint8_t)((resolved >> 8) & 0xFFu);
                g_xnet.peers[i].xnaddr[9] = (uint8_t)(resolved & 0xFFu);
            }
        }
    }
}

static uint32_t map_remote_source_ip_locked(uint32_t real_ip_net, uint16_t real_port_host)
{
    uint32_t local_id = g_xnet.virtual_ip ? g_xnet.virtual_ip : g_xnet.local_ip;
    int is_local_host_src = (real_ip_net == htonl(INADDR_LOOPBACK)) ||
                            (g_xnet.local_ip != 0 && real_ip_net == g_xnet.local_ip);
    if (g_xnet.connect_ip != 0 && real_port_host != 0) {
        uint16_t target_port = effective_connect_port_locked();
        int ip_matches = (real_ip_net == g_xnet.connect_ip) ||
                         (is_local_host_src &&
                          (g_xnet.connect_ip == htonl(INADDR_LOOPBACK) ||
                           (g_xnet.local_ip != 0 && g_xnet.connect_ip == g_xnet.local_ip)));
        int not_self_port = !is_local_host_src || !is_self_port_locked(real_port_host);
        int unpriv_match = (real_port_host >= (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET) &&
                            real_port_host < (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET + XNET_UNPRIV_PORT_BAND));
        if (ip_matches && not_self_port &&
            (real_port_host == target_port ||
             real_port_host == (uint16_t)(target_port + 1u) ||
             (!g_xnet.connect_port_explicit &&
              ((real_port_host >= 1000u && real_port_host < 11000u) || unpriv_match)))) {
            if (!g_xnet.connect_port_explicit && g_xnet.connect_resolved_port == 0)
                record_connect_resolved_locked(real_port_host);
            return g_xnet.connect_ip;
        }
    }
    if (is_local_host_src && real_port_host != 0) {
        int free_idx = -1;
        /* Keep same-machine peers distinct by matching each peer's own [1000+off .. 1100+off) band. */
        for (int i = 0; i < XNET_MAX_PEERS; i++) {
            if (!g_xnet.peers[i].used) {
                if (free_idx < 0) free_idx = i;
                continue;
            }
            if (g_xnet.peers[i].real_ip == real_ip_net ||
                g_xnet.peers[i].real_ip == htonl(INADDR_LOOPBACK) ||
                (g_xnet.local_ip != 0 && g_xnet.peers[i].real_ip == g_xnet.local_ip)) {
                uint16_t off = g_xnet.peers[i].port_offset;
                if (real_port_host >= (uint16_t)(1000u + off) &&
                    real_port_host < (uint16_t)(1000u + off + 100u)) {
                    return g_xnet.peers[i].virtual_ip;
                }
            }
        }
        /* First incoming packet from another local PortOffset or non-root fallback instance before XNetXnAddrToInAddr:
         * synthesize a deterministic distinct virtual peer IP so host/client never alias to self. */
        uint16_t band = 0;
        int matched_band = 0;
        if (real_port_host >= 1000u && real_port_host < 11000u) {
            band = (uint16_t)(((real_port_host - 1000u) / 1000u) * 1000u);
            matched_band = (real_port_host >= (uint16_t)(1000u + band) &&
                            real_port_host < (uint16_t)(1000u + band + 100u));
        } else if (real_port_host >= (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET) &&
                   real_port_host < (uint16_t)(1000u + XNET_UNPRIV_PORT_OFFSET + XNET_UNPRIV_PORT_BAND)) {
            band = XNET_UNPRIV_PORT_OFFSET;
            matched_band = 1;
        }
        if (matched_band && !is_self_port_locked(real_port_host)) {
            uint32_t syn_vip = (band == 0 || band == XNET_UNPRIV_PORT_OFFSET)
                ? htonl(INADDR_LOOPBACK)
                : htonl(0x7F000000u | (uint32_t)(2u + ((band / 100u) % 240u)));
            if (syn_vip == local_id)
                syn_vip = htonl(0x7F000000u | (uint32_t)(240u - ((band / 1000u) % 200u)));
            if (free_idx >= 0) {
                uint8_t syn[36];
                uint16_t p = (uint16_t)(1000u + band);
                memset(syn, 0, sizeof syn);
                memcpy(syn + 0, &syn_vip, 4);
                memcpy(syn + 4, &syn_vip, 4);
                syn[8] = (uint8_t)((p >> 8) & 0xFFu);
                syn[9] = (uint8_t)(p & 0xFFu);
                syn[0x0A] = 0x04;
                syn[0x0B] = 0x7C;
                syn[0x0C] = 0x16;
                syn[0x0D] = 0x75;
                syn[0x0E] = 0xE2;
                syn[0x0F] = (uint8_t)((band / 100u) & 0xFFu);
                memcpy(syn + 0x10, syn + 0x0A, 6);
                g_xnet.peers[free_idx].used = 1;
                g_xnet.peers[free_idx].virtual_ip = syn_vip;
                g_xnet.peers[free_idx].real_ip = htonl(INADDR_LOOPBACK);
                g_xnet.peers[free_idx].port_offset = band;
                memcpy(g_xnet.peers[free_idx].xnaddr, syn, 36);
                if (g_xnet.keys[0].used)
                    memcpy(g_xnet.peers[free_idx].xnkid, g_xnet.keys[0].xnkid, 8);
                g_xnet.peers[free_idx].connect_status = XNET_CONNECT_CONNECTED;
            }
            return syn_vip;
        }
    }
    return real_ip_net;
}

int32_t xnet_hle_recvfrom(uint32_t s, void *buf, int32_t len, int32_t flags,
                          uint8_t *from_sa, int32_t *fromlen)
{
    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    int is_vdp = slot->is_vdp;
    xnet_poll_beacon_locked();
    xnet_unlock();

    struct sockaddr_in src;
    memset(&src, 0, sizeof src);
    socklen_t srclen = (socklen_t)sizeof src;

    int r = recvfrom(ns, (char *)buf, len, flags,
                     from_sa ? (struct sockaddr *)&src : NULL,
                     from_sa ? &srclen : NULL);
    if (r < 0) {
        int err = xnet_map_native_error();
        xnet_hle_wsa_set_last_error(err);
        return -1;
    }

    xnet_lock();
    if (from_sa && fromlen && *fromlen >= 16) {
        uint16_t sport = xnet_from_native_port(is_vdp, ntohs(src.sin_port));
        uint32_t mapped_ip = map_remote_source_ip_locked((uint32_t)src.sin_addr.s_addr, sport);
        /* For implicit-port Direct IP (-connect <ip> without :port), SWBF2's peer state expects
         * the default guest port (1000/1001) even when native traffic resolved to unpriv 16000/16001. */
        if (g_xnet.connect_ip != 0 && !g_xnet.connect_port_explicit &&
            g_xnet.connect_resolved_port != 0 && mapped_ip == g_xnet.connect_ip) {
            /* SWBF2 Direct IP guest netcode defaults to port 1000 when no :port was supplied
             * (cmdline_parser sets RECOMP_CONNECT_PORT="3074" as a fallback placeholder). */
            uint16_t guest_cport = 1000u;
            if (sport == g_xnet.connect_resolved_port)
                sport = guest_cport;
            else if (sport == (uint16_t)(g_xnet.connect_resolved_port + 1u))
                sport = (uint16_t)(guest_cport + 1u);
        }
        memset(from_sa, 0, 16);
        from_sa[0] = 2; /* AF_INET little-endian */
        from_sa[1] = 0;
        from_sa[2] = (uint8_t)((sport >> 8) & 0xFFu);
        from_sa[3] = (uint8_t)(sport & 0xFFu);
        memcpy(from_sa + 4, &mapped_ip, 4);
        *fromlen = 16;
    }
    g_xnet.packets_recv++;
    g_xnet.bytes_recv += (uint64_t)r;
    g_xnet.last_error = 0;
    xnet_unlock();
    return r;
}

int32_t xnet_hle_recv(uint32_t s, void *buf, int32_t len, int32_t flags)
{
    return xnet_hle_recvfrom(s, buf, len, flags, NULL, NULL);
}

int32_t xnet_hle_getsockname(uint32_t s, uint8_t *name_sa, int32_t *namelen)
{
    if (!name_sa || !namelen || *namelen < 16) {
        xnet_hle_wsa_set_last_error(XNET_WSAEFAULT);
        return -1;
    }
    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    int is_vdp = slot->is_vdp;
    uint16_t gport = slot->guest_bound_port;
    xnet_unlock();

    struct sockaddr_in sa;
    socklen_t len = (socklen_t)sizeof sa;
    if (getsockname(ns, (struct sockaddr *)&sa, &len) != 0) {
        xnet_hle_wsa_set_last_error(xnet_map_native_error());
        return -1;
    }
    uint16_t p = gport ? gport : xnet_from_native_port(is_vdp, ntohs(sa.sin_port));
    memset(name_sa, 0, 16);
    name_sa[0] = 2;
    name_sa[2] = (uint8_t)((p >> 8) & 0xFFu);
    name_sa[3] = (uint8_t)(p & 0xFFu);
    memcpy(name_sa + 4, &sa.sin_addr.s_addr, 4);
    *namelen = 16;
    return 0;
}

int32_t xnet_hle_listen(uint32_t s, int32_t backlog)
{
    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return -1;
    }
    SOCKET ns = slot->native;
    xnet_unlock();
    if (listen(ns, backlog) != 0) {
        xnet_hle_wsa_set_last_error(xnet_map_native_error());
        return -1;
    }
    return 0;
}

uint32_t xnet_hle_accept(uint32_t s, uint8_t *addr_sa, int32_t *addrlen)
{
    xnet_lock();
    XNetSocketSlot *slot = get_slot_locked(s);
    if (!slot) {
        g_xnet.last_error = XNET_WSAENOTSOCK;
        xnet_unlock();
        return 0xFFFFFFFFu;
    }
    SOCKET ns = slot->native;
    xnet_unlock();

    struct sockaddr_in sa;
    socklen_t len = (socklen_t)sizeof sa;
    SOCKET cs = accept(ns, addr_sa ? (struct sockaddr *)&sa : NULL, addr_sa ? &len : NULL);
    if (cs == INVALID_SOCKET) {
        xnet_hle_wsa_set_last_error(xnet_map_native_error());
        return 0xFFFFFFFFu;
    }
    if (addr_sa && addrlen && *addrlen >= 16) {
        uint16_t p = ntohs(sa.sin_port);
        memset(addr_sa, 0, 16);
        addr_sa[0] = 2;
        addr_sa[2] = (uint8_t)((p >> 8) & 0xFFu);
        addr_sa[3] = (uint8_t)(p & 0xFFu);
        memcpy(addr_sa + 4, &sa.sin_addr.s_addr, 4);
        *addrlen = 16;
    }

    xnet_lock();
    for (int i = 0; i < XNET_MAX_SOCKETS; i++) {
        if (!g_xnet.sockets[i].used) {
            memset(&g_xnet.sockets[i], 0, sizeof g_xnet.sockets[i]);
            g_xnet.sockets[i].used = 1;
            g_xnet.sockets[i].native = cs;
            g_xnet.sockets[i].af = AF_INET;
            g_xnet.sockets[i].type = SOCK_STREAM;
            g_xnet.sockets[i].protocol = IPPROTO_TCP;
            uint32_t h = XNET_HANDLE_BASE + (uint32_t)i;
            xnet_unlock();
            return h;
        }
    }
    xnet_unlock();
#ifdef _WIN32
    closesocket(cs);
#else
    close(cs);
#endif
    xnet_hle_wsa_set_last_error(XNET_WSAENOBUFS);
    return 0xFFFFFFFFu;
}

uint32_t xnet_hle_get_ethernet_link_status(void)
{
    /* Active + 100Mbps + FullDuplex = 0x1D */
    return 0x0000001Du;
}

static void fill_local_xnaddr_locked(uint8_t out36[36])
{
    uint32_t ina = g_xnet.virtual_ip ? g_xnet.virtual_ip : g_xnet.local_ip;
    uint16_t p = default_game_port_locked();
    memset(out36, 0, 36);
    memcpy(out36 + 0x00, &ina, 4);
    memcpy(out36 + 0x04, &g_xnet.local_ip, 4);
    out36[0x08] = (uint8_t)((p >> 8) & 0xFFu);
    out36[0x09] = (uint8_t)(p & 0xFFu);
    memcpy(out36 + 0x0A, g_xnet.mac, 6);
    /* Populate non-zero abOnline[20] so title checks see valid Xbox online block. */
    memcpy(out36 + 0x10, g_xnet.mac, 6);
    memcpy(out36 + 0x16, &ina, 4);
    out36[0x1A] = 0x42;
    out36[0x1B] = 0x46;
    out36[0x1C] = (uint8_t)(p & 0xFFu);
    out36[0x1D] = (uint8_t)((p >> 8) & 0xFFu);
}

uint32_t xnet_hle_get_title_xnaddr(uint8_t *xnaddr36_out)
{
    if (!g_xnet.initialized && xnet_hle_init() != 0)
        return 0;
    xnet_lock();
    if (xnaddr36_out)
        fill_local_xnaddr_locked(xnaddr36_out);
    xnet_unlock();
    return XNET_GET_XNADDR_DHCP | XNET_GET_XNADDR_STATIC | XNET_GET_XNADDR_ETHERNET | XNET_GET_XNADDR_ONLINE | 0x80u;
}

int32_t xnet_hle_random(uint8_t *buf, uint32_t len)
{
    if (!buf && len > 0) return XNET_WSAEFAULT;
    static uint32_t s_rng = 0x2468ACE1u;
    xnet_lock();
    if (s_rng == 0x2468ACE1u) {
#ifdef _WIN32
        s_rng ^= (uint32_t)GetTickCount() ^ (uint32_t)GetCurrentProcessId() ^ (g_xnet.port_offset * 2654435761u);
#else
        s_rng ^= (uint32_t)time(NULL) ^ (uint32_t)getpid() ^ (g_xnet.port_offset * 2654435761u);
#endif
    }
    for (uint32_t i = 0; i < len; i++) {
        s_rng = s_rng * 1664525u + 1013904223u;
        buf[i] = (uint8_t)((s_rng >> 16) & 0xFFu);
    }
    xnet_unlock();
    return 0;
}

int32_t xnet_hle_create_key(uint8_t xnkid8_out[8], uint8_t xnkey16_out[16])
{
    if (!xnkid8_out || !xnkey16_out) return XNET_WSAEINVAL;
    xnet_hle_random(xnkid8_out, 8);
    /* System Link uses type 0 in the high three bits. Type 0x80 is an online peer. */
    xnkid8_out[0] &= 0x1Fu;
    xnet_hle_random(xnkey16_out, 16);
    return 0;
}

int32_t xnet_hle_register_key(const uint8_t xnkid8[8], const uint8_t xnkey16[16])
{
    if (!xnkid8 || !xnkey16) return XNET_WSAEINVAL;
    xnet_lock();
    int free_idx = -1;
    for (int i = 0; i < XNET_MAX_KEYS; i++) {
        if (g_xnet.keys[i].used) {
            if (memcmp(g_xnet.keys[i].xnkid, xnkid8, 8) == 0) {
                memcpy(g_xnet.keys[i].xnkey, xnkey16, 16);
                xnet_unlock();
                return 0;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx < 0) {
        xnet_unlock();
        return XNET_WSAENOBUFS;
    }
    g_xnet.keys[free_idx].used = 1;
    memcpy(g_xnet.keys[free_idx].xnkid, xnkid8, 8);
    memcpy(g_xnet.keys[free_idx].xnkey, xnkey16, 16);
    xnet_unlock();
    return 0;
}

int32_t xnet_hle_unregister_key(const uint8_t xnkid8[8])
{
    if (!xnkid8) return XNET_WSAEINVAL;
    xnet_lock();
    for (int i = 0; i < XNET_MAX_KEYS; i++) {
        if (g_xnet.keys[i].used && memcmp(g_xnet.keys[i].xnkid, xnkid8, 8) == 0) {
            memset(&g_xnet.keys[i], 0, sizeof g_xnet.keys[i]);
        }
    }
    for (int i = 0; i < XNET_MAX_PEERS; i++) {
        if (g_xnet.peers[i].used && memcmp(g_xnet.peers[i].xnkid, xnkid8, 8) == 0) {
            memset(&g_xnet.peers[i], 0, sizeof g_xnet.peers[i]);
        }
    }
    xnet_unlock();
    return 0;
}

int32_t xnet_hle_xnaddr_to_inaddr(const uint8_t xnaddr36[36], const uint8_t xnkid8[8], uint32_t *in_addr_net_out)
{
    if (!xnaddr36 || !in_addr_net_out) return XNET_WSAEINVAL;
    if (!g_xnet.initialized && xnet_hle_init() != 0) return XNET_WSANOTINITIALISED;

    xnet_lock();
    uint32_t peer_ina = 0;
    uint32_t peer_online = 0;
    memcpy(&peer_ina, xnaddr36 + 0, 4);
    memcpy(&peer_online, xnaddr36 + 4, 4);
    uint16_t peer_port = read_u16_net(xnaddr36 + 8);
    uint32_t self_ina = g_xnet.virtual_ip ? g_xnet.virtual_ip : g_xnet.local_ip;

    if (memcmp(xnaddr36 + 0x0A, g_xnet.mac, 6) == 0 && peer_ina == self_ina) {
        *in_addr_net_out = htonl(INADDR_LOOPBACK);
        xnet_unlock();
        return 0;
    }

    uint32_t virtual_ip = peer_ina ? peer_ina : peer_online;
    uint32_t real_ip = peer_ina ? peer_ina : peer_online;
    uint16_t p_off = (peer_port > 1000u) ? (uint16_t)(peer_port - 1000u) : 0u;

    /* Same-host multi-instance peer advertised with virtual 127.0.0.x or matching our LAN IP -> route over 127.0.0.1. */
    if (((ntohl(virtual_ip) & 0xFFFFFF00u) == 0x7F000000u && virtual_ip != htonl(INADDR_LOOPBACK)) ||
        (g_xnet.local_ip != 0 && real_ip == g_xnet.local_ip) ||
        (g_xnet.local_ip != 0 && peer_online == g_xnet.local_ip)) {
        real_ip = htonl(INADDR_LOOPBACK);
    }
    if (virtual_ip == self_ina) {
        virtual_ip = htonl(0x7F000000u | (uint32_t)(2u + ((p_off / 100u) % 240u)));
        if (virtual_ip == self_ina)
            virtual_ip = htonl(0x7F000000u | (uint32_t)(240u - (p_off / 1000u)));
    }

    int slot = -1;
    int free_idx = -1;
    for (int i = 0; i < XNET_MAX_PEERS; i++) {
        if (g_xnet.peers[i].used) {
            if (g_xnet.peers[i].virtual_ip == virtual_ip ||
                memcmp(g_xnet.peers[i].xnaddr + 0x0A, xnaddr36 + 0x0A, 6) == 0) {
                slot = i;
                break;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (slot < 0) slot = free_idx;
    if (slot < 0) {
        xnet_unlock();
        return XNET_WSAENOBUFS;
    }

    g_xnet.peers[slot].used = 1;
    g_xnet.peers[slot].virtual_ip = virtual_ip;
    g_xnet.peers[slot].real_ip = real_ip;
    g_xnet.peers[slot].port_offset = p_off;
    memcpy(g_xnet.peers[slot].xnaddr, xnaddr36, 36);
    if (xnkid8) memcpy(g_xnet.peers[slot].xnkid, xnkid8, 8);
    g_xnet.peers[slot].connect_status = XNET_CONNECT_CONNECTED;

    *in_addr_net_out = virtual_ip;
    xnet_unlock();
    return 0;
}

int32_t xnet_hle_inaddr_to_xnaddr(uint32_t in_addr_net, uint8_t xnaddr36_out[36], uint8_t xnkid8_out[8])
{
    if (!g_xnet.initialized && xnet_hle_init() != 0) return XNET_WSANOTINITIALISED;

    xnet_lock();
    uint32_t self_ina = g_xnet.virtual_ip ? g_xnet.virtual_ip : g_xnet.local_ip;
    uint16_t target_port = effective_connect_port_locked();
    uint16_t self_game_port = default_game_port_locked();
    int ip_aliases_self = (in_addr_net == self_ina) ||
                          (in_addr_net == htonl(INADDR_LOOPBACK) &&
                           (g_xnet.port_offset == 0 || self_ina == htonl(INADDR_LOOPBACK)));
    int is_connect_target = (g_xnet.connect_ip != 0 && in_addr_net == g_xnet.connect_ip &&
                             (!ip_aliases_self || target_port != self_game_port));
    if (!is_connect_target && ip_aliases_self) {
        if (xnaddr36_out) fill_local_xnaddr_locked(xnaddr36_out);
        if (xnkid8_out) {
            if (g_xnet.keys[0].used) memcpy(xnkid8_out, g_xnet.keys[0].xnkid, 8);
            else memset(xnkid8_out, 0, 8);
        }
        xnet_unlock();
        return 0;
    }

    int slot = -1;
    int free_idx = -1;
    for (int i = 0; i < XNET_MAX_PEERS; i++) {
        if (g_xnet.peers[i].used) {
            if (g_xnet.peers[i].virtual_ip == in_addr_net) {
                slot = i;
                break;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    if (slot >= 0) {
        if (xnaddr36_out) memcpy(xnaddr36_out, g_xnet.peers[slot].xnaddr, 36);
        if (xnkid8_out) memcpy(xnkid8_out, g_xnet.peers[slot].xnkid, 8);
        xnet_unlock();
        return 0;
    }

    /* Auto-synthesize peer record on first incoming LAN / Direct IP datagram. */
    if (free_idx >= 0 && in_addr_net != 0) {
        uint8_t syn[36];
        uint32_t h = ntohl(in_addr_net);
        uint16_t p_off = ((h & 0xFFFFFF00u) == 0x7F000000u && h != INADDR_LOOPBACK && (h & 0xFFu) >= 2u)
                       ? (uint16_t)(((h & 0xFFu) - 2u) * 100u)
                       : 0u;
        uint16_t p = (uint16_t)(1000u + p_off);
        if (is_connect_target) {
            p = g_xnet.connect_port_explicit ? target_port : 1000u;
            p_off = (target_port >= 1000u) ? (uint16_t)(target_port - 1000u) : 0u;
        }
        memset(syn, 0, sizeof syn);
        memcpy(syn + 0, &in_addr_net, 4);
        memcpy(syn + 4, &in_addr_net, 4);
        syn[8] = (uint8_t)((p >> 8) & 0xFFu);
        syn[9] = (uint8_t)(p & 0xFFu);
        syn[0x0A] = 0x02;
        syn[0x0B] = 0x42;
        syn[0x0C] = (uint8_t)((h >> 24) & 0xFFu);
        syn[0x0D] = (uint8_t)((h >> 16) & 0xFFu);
        syn[0x0E] = (uint8_t)((h >> 8) & 0xFFu);
        syn[0x0F] = (uint8_t)(h & 0xFFu);
        memcpy(syn + 0x10, syn + 0x0A, 6);

        g_xnet.peers[free_idx].used = 1;
        g_xnet.peers[free_idx].virtual_ip = in_addr_net;
        g_xnet.peers[free_idx].real_ip = ((h & 0xFFFFFF00u) == 0x7F000000u || (g_xnet.local_ip != 0 && in_addr_net == g_xnet.local_ip))
                                       ? htonl(INADDR_LOOPBACK) : in_addr_net;
        g_xnet.peers[free_idx].port_offset = p_off;
        memcpy(g_xnet.peers[free_idx].xnaddr, syn, 36);
        if (g_xnet.keys[0].used)
            memcpy(g_xnet.peers[free_idx].xnkid, g_xnet.keys[0].xnkid, 8);
        g_xnet.peers[free_idx].connect_status = XNET_CONNECT_CONNECTED;

        if (xnaddr36_out) memcpy(xnaddr36_out, syn, 36);
        if (xnkid8_out) memcpy(xnkid8_out, g_xnet.peers[free_idx].xnkid, 8);
        xnet_unlock();
        return 0;
    }

    xnet_unlock();
    return XNET_WSAEINVAL;
}

int32_t xnet_hle_unregister_inaddr(uint32_t in_addr_net)
{
    xnet_lock();
    for (int i = 0; i < XNET_MAX_PEERS; i++) {
        if (g_xnet.peers[i].used && g_xnet.peers[i].virtual_ip == in_addr_net) {
            memset(&g_xnet.peers[i], 0, sizeof g_xnet.peers[i]);
        }
    }
    xnet_unlock();
    return 0;
}

int32_t xnet_hle_xnet_connect(uint32_t in_addr_net)
{
    xnet_lock();
    for (int i = 0; i < XNET_MAX_PEERS; i++) {
        if (g_xnet.peers[i].used && g_xnet.peers[i].virtual_ip == in_addr_net) {
            g_xnet.peers[i].connect_status = XNET_CONNECT_CONNECTED;
            xnet_unlock();
            return 0;
        }
    }
    xnet_unlock();
    /* Ensure unknown Direct-IP peer creates an entry and transitions to CONNECTED cleanly. */
    uint8_t tmp_xna[36];
    uint8_t tmp_kid[8];
    return xnet_hle_inaddr_to_xnaddr(in_addr_net, tmp_xna, tmp_kid);
}

int32_t xnet_hle_get_connect_status(uint32_t in_addr_net)
{
    if (in_addr_net == htonl(INADDR_LOOPBACK))
        return XNET_CONNECT_CONNECTED;
    xnet_lock();
    for (int i = 0; i < XNET_MAX_PEERS; i++) {
        if (g_xnet.peers[i].used && g_xnet.peers[i].virtual_ip == in_addr_net) {
            int32_t st = g_xnet.peers[i].connect_status;
            xnet_unlock();
            return st;
        }
    }
    xnet_unlock();
    return XNET_CONNECT_CONNECTED;
}

int32_t xnet_hle_qos_listen(const uint8_t *xnkid8, const uint8_t *data, uint32_t data_len,
                        uint32_t bits_per_sec, uint32_t flags)
{
    xnet_lock();
    if (flags & XNET_QOS_LISTEN_RELEASE) {
        g_xnet.qos_listening = 0;
        g_xnet.qos_data_len = 0;
        xnet_close_beacon_locked();
        xnet_unlock();
        return 0;
    }
    if (flags & XNET_QOS_LISTEN_DISABLE) {
        g_xnet.qos_listening = 0;
    }
    if ((flags & XNET_QOS_LISTEN_SET_DATA) || (data && data_len > 0)) {
        uint32_t copy_len = data_len > sizeof g_xnet.qos_data ? (uint32_t)sizeof g_xnet.qos_data : data_len;
        if (data && copy_len > 0) memcpy(g_xnet.qos_data, data, copy_len);
        g_xnet.qos_data_len = copy_len;
    }
    if (xnkid8) memcpy(g_xnet.qos_xnkid, xnkid8, 8);
    if (bits_per_sec) g_xnet.qos_bps = bits_per_sec;
    if (flags & XNET_QOS_LISTEN_ENABLE) {
        g_xnet.qos_listening = 1;
        xnet_open_beacon_locked();
    }
    xnet_unlock();
    return 0;
}

int32_t xnet_hle_qos_release_host(void *host_ptr)
{
    free(host_ptr);
    return 0;
}
