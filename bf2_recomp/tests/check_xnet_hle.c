#include "../src/xnet_hle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#endif

static void make_sockaddr(uint8_t out[16], uint32_t ip_net, uint16_t port_host)
{
    memset(out, 0, 16);
    out[0] = 2; /* AF_INET */
    out[2] = (uint8_t)((port_host >> 8) & 0xFFu);
    out[3] = (uint8_t)(port_host & 0xFFu);
    memcpy(out + 4, &ip_net, 4);
}

static uint16_t get_sockaddr_port(const uint8_t sa[16])
{
    return (uint16_t)(((uint16_t)sa[2] << 8) | (uint16_t)sa[3]);
}

int main(void)
{
    printf("Testing xnet_hle...\n");

    assert(xnet_hle_init() == 0);

    /* 1. Startup, link status, local XNADDR */
    uint8_t wsadata[400];
    assert(xnet_hle_xnet_startup(NULL, 0) == 0);
    assert(xnet_hle_wsa_startup(0x0202, wsadata, sizeof wsadata) == 0);
    assert(wsadata[0] == 0x02 && wsadata[1] == 0x02);
    assert((xnet_hle_get_ethernet_link_status() & 0x01u) != 0);

    uint8_t xnaddr[36];
    uint32_t st = xnet_hle_get_title_xnaddr(xnaddr);
    assert(st != 0);

    /* 2. Key registration + XNADDR <-> IN_ADDR roundtrip & loopback self check */
    uint8_t xnkid[8], xnkey[16];
    assert(xnet_hle_create_key(xnkid, xnkey) == 0);
    assert((xnkid[0] & 0xE0u) == 0);
    assert(xnet_hle_register_key(xnkid, xnkey) == 0);

    uint32_t self_ina = 0;
    assert(xnet_hle_xnaddr_to_inaddr(xnaddr, xnkid, &self_ina) == 0);
    assert(self_ina == htonl(INADDR_LOOPBACK));
    assert(xnet_hle_get_connect_status(self_ina) == 2); /* CONNECTED */

    /* Unknown LAN/Direct-IP peer should synthesize cleanly on first receive */
    uint32_t fake_peer_ip = htonl(0xC0A80163u); /* 192.168.1.99 */
    uint8_t peer_xna[36], peer_kid[8];
    assert(xnet_hle_inaddr_to_xnaddr(fake_peer_ip, peer_xna, peer_kid) == 0);
    assert(memcmp(peer_xna, &fake_peer_ip, 4) == 0);
    assert(xnet_hle_xnet_connect(fake_peer_ip) == 0);
    assert(xnet_hle_get_connect_status(fake_peer_ip) == 2);

    /* 3. UDP & VDP (254) socket bind + nonblocking + real loopback packet transfer */
    uint32_t sock_srv = xnet_hle_socket(2, 2, 17);  /* UDP */
    uint32_t sock_vdp = xnet_hle_socket(2, 2, 254); /* IPPROTO_VDP -> UDP */
    assert(sock_srv != 0xFFFFFFFFu);
    assert(sock_vdp != 0xFFFFFFFFu);

    uint32_t nb = 1;
    assert(xnet_hle_ioctlsocket(sock_srv, 0x8004667Eu, &nb) == 0);
    assert(xnet_hle_ioctlsocket(sock_vdp, 0x8004667Eu, &nb) == 0);

    uint8_t sa_srv[16], sa_cli[16];
    make_sockaddr(sa_srv, htonl(0x7F000001u), 0); /* ephemeral free loopback port */
    make_sockaddr(sa_cli, htonl(0x7F000001u), 0);
    assert(xnet_hle_bind(sock_srv, sa_srv, 16) == 0);
    assert(xnet_hle_bind(sock_vdp, sa_cli, 16) == 0);

    int32_t nlen = 16;
    assert(xnet_hle_getsockname(sock_srv, sa_srv, &nlen) == 0);
    uint16_t srv_port = get_sockaddr_port(sa_srv);
    assert(srv_port != 0);

    /* Nonblocking empty read yields WSAEWOULDBLOCK (10035) */
    uint8_t rx[128], from_sa[16];
    int32_t flen = 16;
    assert(xnet_hle_recvfrom(sock_srv, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == -1);
    assert(xnet_hle_wsa_get_last_error() == 10035);

    const char msg[] = "SWBF2_SYSTEM_LINK_PING";
    assert(xnet_hle_sendto(sock_vdp, msg, (int32_t)sizeof msg, 0, sa_srv, 16) == (int32_t)sizeof msg);

    memset(rx, 0, sizeof rx);
    flen = 16;
    int32_t r = xnet_hle_recvfrom(sock_srv, rx, (int32_t)sizeof rx, 0, from_sa, &flen);
    assert(r == (int32_t)sizeof msg);
    assert(strcmp((const char *)rx, msg) == 0);

    /* Reply back cleanly */
    const char reply[] = "SWBF2_SYSTEM_LINK_PONG";
    assert(xnet_hle_sendto(sock_srv, reply, (int32_t)sizeof reply, 0, from_sa, flen) == (int32_t)sizeof reply);

    memset(rx, 0, sizeof rx);
    flen = 16;
    r = xnet_hle_recvfrom(sock_vdp, rx, (int32_t)sizeof rx, 0, from_sa, &flen);
    assert(r == (int32_t)sizeof reply);
    assert(strcmp((const char *)rx, reply) == 0);

    /* 4. Telemetry status & QoS listen beacon */
    const uint8_t qos_blob[] = { 1, 2, 3, 4 };
    assert(xnet_hle_qos_listen(xnkid, qos_blob, sizeof qos_blob, 100000, 0x01u | 0x04u) == 0);

    XNetHleStatus hst;
    xnet_hle_get_status(&hst);
    assert(hst.initialized == 1);
    assert(hst.qos_listening == 1);
    assert(hst.active_sockets == 2);
    assert(hst.packets_sent >= 2);
    assert(hst.packets_recv >= 2);

    assert(xnet_hle_qos_listen(xnkid, NULL, 0, 0, 0x10u) == 0); /* RELEASE */
    assert(xnet_hle_unregister_key(xnkid) == 0);
    assert(xnet_hle_closesocket(sock_srv) == 0);
    assert(xnet_hle_closesocket(sock_vdp) == 0);

    /* Closed socket must fail with WSAENOTSOCK (10038) */
    assert(xnet_hle_closesocket(sock_srv) == -1);
    assert(xnet_hle_wsa_get_last_error() == 10038);

    xnet_hle_shutdown();
    printf("All xnet_hle checks passed!\n");
    return 0;
}
