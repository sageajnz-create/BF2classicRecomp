#ifndef BF2_XNET_HLE_H
#define BF2_XNET_HLE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Xbox XNet / WinSock2 / XOnline High-Level Emulation (HLE)
 *
 * Bridges SWBF2's statically-linked Xbox XNet/XOnline stack onto native
 * host UDP/TCP sockets (WinSock2 on Windows, BSD sockets on POSIX) so
 * System Link LAN, Direct IP (-connect / BeginJoinIP), and local multi-
 * instance loopback play work out of the box without NVNet MMIO hardware.
 * ============================================================================ */

typedef struct {
    uint32_t ina;            /* Network byte order local/LAN IPv4 */
    uint32_t ina_online;     /* Network byte order online/relay IPv4 */
    uint16_t port_online;    /* Network byte order port */
    uint8_t  mac[6];         /* 6-byte Ethernet address */
    uint32_t active_sockets;
    uint32_t peer_count;
    uint32_t registered_keys;
    uint64_t packets_sent;
    uint64_t packets_recv;
    uint64_t bytes_sent;
    uint64_t bytes_recv;
    int32_t  initialized;
    int32_t  qos_listening;
    uint16_t port_offset;    /* Multi-instance RECOMP_NET_PORT_BASE offset */
    uint16_t bound_game_port;/* Primary bound game UDP port (host order) */
    uint16_t bound_disc_port;/* Primary bound discovery UDP port (host order) */
    uint32_t last_wsa_error;
    char     local_ip_str[32];
    char     virtual_ip_str[32];
    char     connect_target[64];
    char     player_name[64];
    char     session_name[64];
} XNetHleStatus;

/* Initialize/shutdown core HLE networking (safe to call from main or CTest). */
int  xnet_hle_init(void);
void xnet_hle_shutdown(void);
void xnet_hle_get_status(XNetHleStatus *out);

/* Allow native unit tests or runtime hooks to override virtual/loopback config. */
void xnet_hle_configure(uint16_t port_offset, uint32_t bind_ip_net_order, uint32_t virtual_ip_net_order);

/* Host/Native WinSock & XNet APIs (testable without guest CPU state). */
uint32_t xnet_hle_xnet_startup(const void *params_bytes, uint32_t params_size);
int32_t  xnet_hle_xnet_cleanup(void);
int32_t  xnet_hle_wsa_startup(uint16_t version, uint8_t *wsadata_out, uint32_t wsadata_size);
int32_t  xnet_hle_wsa_get_last_error(void);
void     xnet_hle_wsa_set_last_error(int32_t err);

uint32_t xnet_hle_socket(int32_t af, int32_t type, int32_t protocol);
int32_t  xnet_hle_closesocket(uint32_t s);
int32_t  xnet_hle_ioctlsocket(uint32_t s, uint32_t cmd, uint32_t *argp);
int32_t  xnet_hle_setsockopt(uint32_t s, int32_t level, int32_t optname, const void *optval, int32_t optlen);
int32_t  xnet_hle_getsockopt(uint32_t s, int32_t level, int32_t optname, void *optval, int32_t *optlen);
int32_t  xnet_hle_bind(uint32_t s, const uint8_t *sockaddr_in_bytes, int32_t namelen);
int32_t  xnet_hle_connect(uint32_t s, const uint8_t *sockaddr_in_bytes, int32_t namelen);
int32_t  xnet_hle_send(uint32_t s, const void *buf, int32_t len, int32_t flags);
int32_t  xnet_hle_sendto(uint32_t s, const void *buf, int32_t len, int32_t flags,
                         const uint8_t *to_sa, int32_t tolen);
int32_t  xnet_hle_recv(uint32_t s, void *buf, int32_t len, int32_t flags);
int32_t  xnet_hle_recvfrom(uint32_t s, void *buf, int32_t len, int32_t flags,
                           uint8_t *from_sa, int32_t *fromlen);
int32_t  xnet_hle_getsockname(uint32_t s, uint8_t *name_sa, int32_t *namelen);
int32_t  xnet_hle_listen(uint32_t s, int32_t backlog);
uint32_t xnet_hle_accept(uint32_t s, uint8_t *addr_sa, int32_t *addrlen);

uint32_t xnet_hle_get_ethernet_link_status(void);
uint32_t xnet_hle_get_title_xnaddr(uint8_t *xnaddr36_out);
int32_t  xnet_hle_create_key(uint8_t xnkid8_out[8], uint8_t xnkey16_out[16]);
int32_t  xnet_hle_register_key(const uint8_t xnkid8[8], const uint8_t xnkey16[16]);
int32_t  xnet_hle_unregister_key(const uint8_t xnkid8[8]);
int32_t  xnet_hle_xnaddr_to_inaddr(const uint8_t xnaddr36[36], const uint8_t xnkid8[8], uint32_t *in_addr_net_out);
int32_t  xnet_hle_inaddr_to_xnaddr(uint32_t in_addr_net, uint8_t xnaddr36_out[36], uint8_t xnkid8_out[8]);
int32_t  xnet_hle_unregister_inaddr(uint32_t in_addr_net);
int32_t  xnet_hle_xnet_connect(uint32_t in_addr_net);
int32_t  xnet_hle_get_connect_status(uint32_t in_addr_net);
int32_t  xnet_hle_random(uint8_t *buf, uint32_t len);
int32_t  xnet_hle_qos_listen(const uint8_t *xnkid8, const uint8_t *data, uint32_t data_len,
                             uint32_t bits_per_sec, uint32_t flags);
int32_t  xnet_hle_qos_release_host(void *host_ptr);

/* Guest ABI shims invoked by generated recomp functions & recomp_lookup_manual(). */
#define DECLARE_XNET_GUEST_SHIM(va_hex) void xnet_guest_sub_##va_hex(void)

DECLARE_XNET_GUEST_SHIM(003E043A); /* XNetCreateKey */
DECLARE_XNET_GUEST_SHIM(003E0445); /* XNetRegisterKey */
DECLARE_XNET_GUEST_SHIM(003E0450); /* XNetUnregisterKey */
DECLARE_XNET_GUEST_SHIM(003E045B); /* XNetXnAddrToInAddr */
DECLARE_XNET_GUEST_SHIM(003E0494); /* XNetQosListen */
DECLARE_XNET_GUEST_SHIM(003E04A3); /* XNetQosLookup */
DECLARE_XNET_GUEST_SHIM(003E04BF); /* XNetQosRelease */
DECLARE_XNET_GUEST_SHIM(003E04CA); /* XNetGetTitleXnAddr */
DECLARE_XNET_GUEST_SHIM(003E04D5); /* socket */
DECLARE_XNET_GUEST_SHIM(003E04E0); /* closesocket */
DECLARE_XNET_GUEST_SHIM(003E04F6); /* ioctlsocket */
DECLARE_XNET_GUEST_SHIM(003E0501); /* setsockopt */
DECLARE_XNET_GUEST_SHIM(003E0510); /* bind */
DECLARE_XNET_GUEST_SHIM(003E051B); /* connect */
DECLARE_XNET_GUEST_SHIM(003E0526); /* getsockopt */
DECLARE_XNET_GUEST_SHIM(003E0535); /* getsockname */
DECLARE_XNET_GUEST_SHIM(003E054F); /* accept */
DECLARE_XNET_GUEST_SHIM(003E055E); /* recvfrom */
DECLARE_XNET_GUEST_SHIM(003E056D); /* send */
DECLARE_XNET_GUEST_SHIM(003E0587); /* sendto */
DECLARE_XNET_GUEST_SHIM(003E0660); /* XNetInAddrToXnAddr */
DECLARE_XNET_GUEST_SHIM(003E0682); /* XNetConnect */
DECLARE_XNET_GUEST_SHIM(003E068D); /* XNetGetConnectStatus */
DECLARE_XNET_GUEST_SHIM(003E0698); /* XNetQosServiceLookup */
DECLARE_XNET_GUEST_SHIM(003E08A9); /* XNetStartup */
DECLARE_XNET_GUEST_SHIM(003E08C0); /* WSAStartup */
DECLARE_XNET_GUEST_SHIM(003E09AE); /* XNetCleanup / WSACleanup */
DECLARE_XNET_GUEST_SHIM(003E0A3E); /* WSAGetLastError */
DECLARE_XNET_GUEST_SHIM(003E12EA); /* htons / ntohs */
DECLARE_XNET_GUEST_SHIM(002292C0); /* Direct IP sockaddr_in -> NetAddr (XNADDR + host port) */

/* XOnline minimal clean HLE shims so online/matchmaking paths never crash or hang. */
DECLARE_XNET_GUEST_SHIM(003BDFD7); /* XOnlineStartup */
DECLARE_XNET_GUEST_SHIM(003BE0D4); /* XOnlineCleanup */
DECLARE_XNET_GUEST_SHIM(003BD9C0); /* XOnlineTaskContinue */
DECLARE_XNET_GUEST_SHIM(003BD9CB); /* XOnlineTaskClose */
DECLARE_XNET_GUEST_SHIM(003BD9D6); /* XOnlineGetUsersFromHD */
DECLARE_XNET_GUEST_SHIM(003BD9E1); /* XOnlineLogon */
DECLARE_XNET_GUEST_SHIM(003BD9F0); /* XOnlineLogonTaskGetResults */
DECLARE_XNET_GUEST_SHIM(003BD9FB); /* XOnlineSilentLogon */
DECLARE_XNET_GUEST_SHIM(003BDA06); /* XOnlineGetServiceInfo */
DECLARE_XNET_GUEST_SHIM(003BDA11); /* XOnlineGetLogonUsers */
DECLARE_XNET_GUEST_SHIM(003BDA1C); /* XOnlineGetNatType / query */
DECLARE_XNET_GUEST_SHIM(003BDA27); /* XOnlineNotification */
DECLARE_XNET_GUEST_SHIM(003BDA32); /* XOnlineLaunchNewImage */
DECLARE_XNET_GUEST_SHIM(003BDA4C); /* XOnlineMatchSessionCreate */
DECLARE_XNET_GUEST_SHIM(003BDA87); /* XOnlineMatchSearch / update */
DECLARE_XNET_GUEST_SHIM(003BDAA5); /* XOnlineMatchSearch */
DECLARE_XNET_GUEST_SHIM(003BDAB4); /* XOnlineMatchSearchGetResults */
DECLARE_XNET_GUEST_SHIM(003BDABF); /* XOnlineMatchSearchParse */
DECLARE_XNET_GUEST_SHIM(003BDACA); /* XOnlineMatchSessionDelete */
DECLARE_XNET_GUEST_SHIM(003BDAD5); /* XOnlineMatchSessionFindFromID */

#undef DECLARE_XNET_GUEST_SHIM

#ifdef __cplusplus
}
#endif

#endif /* BF2_XNET_HLE_H */
