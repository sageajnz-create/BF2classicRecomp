#ifndef _WIN32
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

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

    /* 5. Same-PC multi-instance: VDP (6001) + UDP discovery (1001 -> 6001) must coexist */
    assert(xnet_hle_init() == 0);
    xnet_hle_configure(5000, htonl(0xC0A80132u), 0); /* 192.168.1.50 LAN, offset 5000 -> VirtIP 127.0.0.52 */

    uint32_t c_game = xnet_hle_socket(2, 2, 17);
    uint32_t c_vdp  = xnet_hle_socket(2, 2, 254);
    uint32_t c_disc = xnet_hle_socket(2, 2, 17);
    uint32_t h_tx   = xnet_hle_socket(2, 2, 17);
    uint32_t h_vdp  = xnet_hle_socket(2, 2, 254);
    assert(c_game != 0xFFFFFFFFu && c_vdp != 0xFFFFFFFFu && c_disc != 0xFFFFFFFFu);
    assert(h_tx != 0xFFFFFFFFu && h_vdp != 0xFFFFFFFFu);

    uint32_t c_nb = 1, bcast_on = 1;
    assert(xnet_hle_ioctlsocket(c_game, 0x8004667Eu, &c_nb) == 0);
    assert(xnet_hle_ioctlsocket(c_vdp,  0x8004667Eu, &c_nb) == 0);
    assert(xnet_hle_ioctlsocket(c_disc, 0x8004667Eu, &c_nb) == 0);
    assert(xnet_hle_setsockopt(c_disc, 0xFFFF, 0x0020, &bcast_on, sizeof bcast_on) == 0);

    uint8_t sa_bind[16], sa_tmp[16];
    /* Port loop: 1000 rejected (< 6000), 6000 accepted */
    make_sockaddr(sa_bind, 0, 1000);
    assert(xnet_hle_bind(c_game, sa_bind, 16) == -1);
    assert(xnet_hle_wsa_get_last_error() == 10048);
    make_sockaddr(sa_bind, 0, 6000);
    assert(xnet_hle_bind(c_game, sa_bind, 16) == 0);

    /* VDP binds 6001, then UDP discovery binds 1001 (-> host 6001) without colliding with VDP */
    make_sockaddr(sa_bind, 0, 6001);
    assert(xnet_hle_bind(c_vdp, sa_bind, 16) == 0);
    make_sockaddr(sa_bind, 0, 1001);
    assert(xnet_hle_bind(c_disc, sa_bind, 16) == 0);

    nlen = 16;
    assert(xnet_hle_getsockname(c_vdp, sa_tmp, &nlen) == 0);
    assert(get_sockaddr_port(sa_tmp) == 6001);
    assert(xnet_hle_getsockname(c_disc, sa_tmp, &nlen) == 0);
    assert(get_sockaddr_port(sa_tmp) == 1001);

    xnet_hle_get_status(&hst);
    assert(hst.bound_game_port == 6000);
    assert(hst.bound_disc_port == 6001);

    /* Discovery packet to 127.0.0.1:6001 arrives strictly on c_disc, never c_vdp */
    make_sockaddr(sa_bind, htonl(0x7F000001u), 0);
    assert(xnet_hle_bind(h_tx, sa_bind, 16) == 0);
    make_sockaddr(sa_tmp, htonl(0x7F000001u), 6001);
    const char disc_ad[] = "LAN_ADVERT_101";
    assert(xnet_hle_sendto(h_tx, disc_ad, (int32_t)sizeof disc_ad, 0, sa_tmp, 16) == (int32_t)sizeof disc_ad);

    flen = 16;
    assert(xnet_hle_recvfrom(c_vdp, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == -1);
    assert(xnet_hle_wsa_get_last_error() == 10035);
    memset(rx, 0, sizeof rx);
    flen = 16;
    assert(xnet_hle_recvfrom(c_disc, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == (int32_t)sizeof disc_ad);
    assert(strcmp((const char *)rx, disc_ad) == 0);

    /* VDP packet from peer VDP socket (6002 -> 6001) arrives strictly on c_vdp, unshifted port 6002 */
    make_sockaddr(sa_bind, htonl(0x7F000001u), 6002);
    assert(xnet_hle_bind(h_vdp, sa_bind, 16) == 0);
    const char vdp_pkt[] = "VDP_VOICE_GAME";
    assert(xnet_hle_sendto(h_vdp, vdp_pkt, (int32_t)sizeof vdp_pkt, 0, sa_tmp, 16) == (int32_t)sizeof vdp_pkt);
    memset(rx, 0, sizeof rx);
    flen = 16;
    assert(xnet_hle_recvfrom(c_vdp, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == (int32_t)sizeof vdp_pkt);
    assert(strcmp((const char *)rx, vdp_pkt) == 0);
    assert(get_sockaddr_port(from_sa) == 6002);

    /* Same-PC Host XNADDR sharing local LAN IP maps via loopback and resolves 127.0.0.1 as host, not self */
    uint8_t host_xna[36], host_kid[8];
    memset(host_xna, 0, sizeof host_xna);
    uint32_t lan_ip = htonl(0xC0A80132u);
    memcpy(host_xna + 0, &lan_ip, 4);
    memcpy(host_xna + 4, &lan_ip, 4);
    host_xna[8] = 0x03; host_xna[9] = 0xE8; /* port 1000 */
    host_xna[0x0A] = 0x04; host_xna[0x0B] = 0x7C; host_xna[0x0C] = 0x16;
    host_xna[0x0D] = 0x75; host_xna[0x0E] = 0xE1; host_xna[0x0F] = 0xEB;
    memset(host_kid, 0x11, 8);
    uint32_t host_mapped = 0;
    assert(xnet_hle_xnaddr_to_inaddr(host_xna, host_kid, &host_mapped) == 0);
    assert(host_mapped == lan_ip);
    uint8_t loopback_xna[36], loopback_kid[8];
    assert(xnet_hle_inaddr_to_xnaddr(htonl(0x7F000001u), loopback_xna, loopback_kid) == 0);
    assert(((uint16_t)loopback_xna[8] << 8 | loopback_xna[9]) == 1000u);

    xnet_hle_closesocket(c_game);
    xnet_hle_closesocket(c_vdp);
    xnet_hle_closesocket(c_disc);
    xnet_hle_closesocket(h_tx);
    xnet_hle_closesocket(h_vdp);
    xnet_hle_shutdown();

    /* 6. Non-root offset=0 <1024 fallback: XNetGetTitleXnAddr pre-bind & SWBF2 bind loop 1000..16000 + VDP 16001 */
    assert(xnet_hle_init() == 0);
    xnet_hle_configure(0, htonl(0xC0A80132u), 0);
    uint8_t zero_xna[36];
    assert(xnet_hle_get_title_xnaddr(zero_xna) != 0);
    uint16_t init_xna_port = (uint16_t)(((uint16_t)zero_xna[8] << 8) | zero_xna[9]);
    assert(init_xna_port == 1000u || init_xna_port == 16000u);

    uint32_t s_game = xnet_hle_socket(2, 2, 17);
    uint32_t s_vdp  = xnet_hle_socket(2, 2, 254);
    uint32_t s_disc = xnet_hle_socket(2, 2, 17);
    assert(s_game != 0xFFFFFFFFu && s_vdp != 0xFFFFFFFFu && s_disc != 0xFFFFFFFFu);
    assert(xnet_hle_ioctlsocket(s_game, 0x8004667Eu, &nb) == 0);
    assert(xnet_hle_ioctlsocket(s_vdp,  0x8004667Eu, &nb) == 0);
    assert(xnet_hle_ioctlsocket(s_disc, 0x8004667Eu, &nb) == 0);
    assert(xnet_hle_setsockopt(s_disc, 0xFFFF, 0x0020, &bcast_on, sizeof bcast_on) == 0);

    /* Simulate SWBF2 sub_0024C2B0 bind loop (1000, 1002, ...): skips <16000 cleanly on unpriv POSIX */
    uint16_t bound_p = 0;
    for (uint16_t p = 1000u; p <= 17000u; p += 2u) {
        make_sockaddr(sa_bind, 0, p);
        if (xnet_hle_bind(s_game, sa_bind, 16) == 0) {
            bound_p = p;
            break;
        }
    }
    assert(bound_p == init_xna_port);
    /* VDP socket binds bound_p + 1 cleanly without colliding with fixed 1001 -> bound_p + 1 discovery */
    make_sockaddr(sa_bind, 0, (uint16_t)(bound_p + 1u));
    assert(xnet_hle_bind(s_vdp, sa_bind, 16) == 0);
    make_sockaddr(sa_bind, 0, 1001);
    assert(xnet_hle_bind(s_disc, sa_bind, 16) == 0);

    nlen = 16;
    assert(xnet_hle_getsockname(s_game, sa_tmp, &nlen) == 0);
    assert(get_sockaddr_port(sa_tmp) == bound_p);
    assert(xnet_hle_getsockname(s_vdp, sa_tmp, &nlen) == 0);
    assert(get_sockaddr_port(sa_tmp) == (uint16_t)(bound_p + 1u));
    assert(xnet_hle_getsockname(s_disc, sa_tmp, &nlen) == 0);
    assert(get_sockaddr_port(sa_tmp) == 1001u);

    xnet_hle_get_status(&hst);
    assert(hst.bound_game_port == bound_p);
    assert(hst.bound_disc_port == (uint16_t)(bound_p + 1u));
    assert(xnet_hle_get_title_xnaddr(zero_xna) != 0);
    assert(((uint16_t)zero_xna[8] << 8 | zero_xna[9]) == hst.bound_game_port);

    /* Unprivileged host (bound_game_port) receives and replies to loopback probe cleanly */
    uint32_t cli_tx = xnet_hle_socket(2, 2, 17);
    assert(cli_tx != 0xFFFFFFFFu);
    assert(xnet_hle_ioctlsocket(cli_tx, 0x8004667Eu, &nb) == 0);
    make_sockaddr(sa_bind, htonl(0x7F000001u), 0);
    assert(xnet_hle_bind(cli_tx, sa_bind, 16) == 0);
    make_sockaddr(sa_tmp, htonl(0x7F000001u), hst.bound_disc_port);
    const char probe_msg[] = "SYSLINK_DISCOVERY_0";
    assert(xnet_hle_sendto(cli_tx, probe_msg, (int32_t)sizeof probe_msg, 0, sa_tmp, 16) == (int32_t)sizeof probe_msg);
    memset(rx, 0, sizeof rx);
    flen = 16;
    assert(xnet_hle_recvfrom(s_disc, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == (int32_t)sizeof probe_msg);
    assert(strcmp((const char *)rx, probe_msg) == 0);

    /* Host responds from bound_game_port (s_game) back to cli_tx's actual source address/port */
    const char host_ack[] = "SYSLINK_HOST_INFO";
    assert(xnet_hle_sendto(s_game, host_ack, (int32_t)sizeof host_ack, 0, from_sa, flen) == (int32_t)sizeof host_ack);
    memset(rx, 0, sizeof rx);
    flen = 16;
    assert(xnet_hle_recvfrom(cli_tx, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == (int32_t)sizeof host_ack);
    assert(strcmp((const char *)rx, host_ack) == 0);

    xnet_hle_closesocket(cli_tx);
    xnet_hle_closesocket(s_vdp);
    xnet_hle_closesocket(s_game);
    xnet_hle_closesocket(s_disc);
    xnet_hle_shutdown();

    /* 7. Client instance (offset=2000) resolves non-root unpriv Host XNADDR (port 16000) */
    assert(xnet_hle_init() == 0);
    xnet_hle_configure(2000, htonl(0xC0A80132u), 0);
    uint8_t unpriv_xna[36], unpriv_kid[8];
    memset(unpriv_xna, 0, sizeof unpriv_xna);
    memcpy(unpriv_xna + 0, &lan_ip, 4);
    memcpy(unpriv_xna + 4, &lan_ip, 4);
    unpriv_xna[8] = (uint8_t)(16000u >> 8);
    unpriv_xna[9] = (uint8_t)(16000u & 0xFFu);
    unpriv_xna[0x0A] = 0x02; unpriv_xna[0x0F] = 0xAA;
    memset(unpriv_kid, 0x12, 8);
    uint32_t unpriv_mapped = 0;
    assert(xnet_hle_xnaddr_to_inaddr(unpriv_xna, unpriv_kid, &unpriv_mapped) == 0);
    assert(unpriv_mapped == lan_ip);
    xnet_hle_shutdown();

    /* 8. Implicit-port Direct IP (-connect 127.0.0.1 without :port) probes 16000 and keeps guest port 1000 */
#ifdef _WIN32
    _putenv_s("RECOMP_CONNECT_IP", "127.0.0.1");
    _putenv_s("RECOMP_CONNECT_PORT", "1000");
    _putenv_s("RECOMP_CONNECT_PORT_EXPLICIT", "0");
#else
    setenv("RECOMP_CONNECT_IP", "127.0.0.1", 1);
    setenv("RECOMP_CONNECT_PORT", "1000", 1);
    setenv("RECOMP_CONNECT_PORT_EXPLICIT", "0", 1);
#endif
    assert(xnet_hle_init() == 0);
    xnet_hle_configure(2000, htonl(0xC0A80132u), 0);

    uint32_t cli_dir = xnet_hle_socket(2, 2, 17);
    uint32_t hst_dir = xnet_hle_socket(2, 2, 17);
    assert(cli_dir != 0xFFFFFFFFu && hst_dir != 0xFFFFFFFFu);
    assert(xnet_hle_ioctlsocket(cli_dir, 0x8004667Eu, &nb) == 0);
    assert(xnet_hle_ioctlsocket(hst_dir, 0x8004667Eu, &nb) == 0);
    make_sockaddr(sa_bind, htonl(0x7F000001u), 3000u);
    assert(xnet_hle_bind(cli_dir, sa_bind, 16) == 0);
    make_sockaddr(sa_bind, htonl(0x7F000001u), 16000u);
    assert(xnet_hle_bind(hst_dir, sa_bind, 16) == 0);

    make_sockaddr(sa_tmp, htonl(0x7F000001u), 1000u);
    const char dir_qos[] = "DIRECT_QOS";
    assert(xnet_hle_sendto(cli_dir, dir_qos, (int32_t)sizeof dir_qos, 0, sa_tmp, 16) == (int32_t)sizeof dir_qos);
    memset(rx, 0, sizeof rx);
    flen = 16;
    assert(xnet_hle_recvfrom(hst_dir, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == (int32_t)sizeof dir_qos);
    assert(strcmp((const char *)rx, dir_qos) == 0);

    const char dir_rsp[] = "DIRECT_RSP";
    assert(xnet_hle_sendto(hst_dir, dir_rsp, (int32_t)sizeof dir_rsp, 0, from_sa, flen) == (int32_t)sizeof dir_rsp);
    memset(rx, 0, sizeof rx);
    flen = 16;
    assert(xnet_hle_recvfrom(cli_dir, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == (int32_t)sizeof dir_rsp);
    assert(strcmp((const char *)rx, dir_rsp) == 0);
    assert(get_sockaddr_port(from_sa) == 1000u);

    uint8_t dir_xna[36], dir_kid[8];
    assert(xnet_hle_inaddr_to_xnaddr(htonl(0x7F000001u), dir_xna, dir_kid) == 0);
    assert((((uint16_t)dir_xna[8] << 8) | dir_xna[9]) == 1000u);

    const char dir_join[] = "DIRECT_JOIN";
    make_sockaddr(sa_tmp, htonl(0x7F000001u), 1000u);
    assert(xnet_hle_sendto(cli_dir, dir_join, (int32_t)sizeof dir_join, 0, sa_tmp, 16) == (int32_t)sizeof dir_join);
    memset(rx, 0, sizeof rx);
    flen = 16;
    assert(xnet_hle_recvfrom(hst_dir, rx, (int32_t)sizeof rx, 0, from_sa, &flen) == (int32_t)sizeof dir_join);
    assert(strcmp((const char *)rx, dir_join) == 0);

    xnet_hle_closesocket(hst_dir);
    xnet_hle_closesocket(cli_dir);
    xnet_hle_shutdown();
#ifdef _WIN32
    _putenv_s("RECOMP_CONNECT_IP", "");
    _putenv_s("RECOMP_CONNECT_PORT", "");
    _putenv_s("RECOMP_CONNECT_PORT_EXPLICIT", "");
#else
    unsetenv("RECOMP_CONNECT_IP");
    unsetenv("RECOMP_CONNECT_PORT");
    unsetenv("RECOMP_CONNECT_PORT_EXPLICIT");
#endif
    printf("All xnet_hle checks passed!\n");
    return 0;
}
