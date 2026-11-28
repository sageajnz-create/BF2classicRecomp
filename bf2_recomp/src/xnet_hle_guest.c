#include "xnet_hle.h"
#include "recomp_types.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Guest CPU ABI Shims -> Native WinSock/XNet/XOnline Engine (xnet_hle.c)
 *
 * Every shim reads stdcall/cdecl arguments from guest ESP (`MEM32(g_esp + 4*n)`),
 * translates guest pointers safely via XBOX_PTR/XBOX_MEM_BASE, invokes the
 * native implementation, updates `g_eax`, and pops return address + arguments
 * (`g_esp += pop_bytes`) matching the verified original XBE stack cleanup.
 *
 * Callee-saved registers (`g_ebx`, `g_esi`, `g_edi`, `g_ebp`, `g_seh_ebp`) are
 * never altered by these shims.
 * ============================================================================ */

static void *guest_ptr_opt(uint32_t va)
{
    if (!va || va >= 0xFD000000u) return NULL;
    return (void *)(uintptr_t)XBOX_PTR(va);
}

/* Keep Xbox TEB TLS LastError (0x00321DB7 / 0x00321DDF layout) in sync with WSA. */
static void sync_guest_teb_last_error(int32_t err)
{
    uint32_t tls_idx = MEM32(0x004E3E88u);
    uint32_t tls_arr = MEM32(XBOX_FS_BASE + 4u);
    if (!tls_arr || tls_arr >= 0xFD000000u) return;
    uint32_t slot = MEM32(tls_arr + tls_idx * 4u);
    if (!slot || slot >= 0xFD000000u) return;
    MEM32(slot + 4u) = (uint32_t)err;
}

static uint16_t bswap16(uint16_t v)
{
    return (uint16_t)(((v & 0x00FFu) << 8) | ((v & 0xFF00u) >> 8));
}

/* ── WinSock & XNet Wrappers (recomp_0078.c) ─────────────────────────── */

void xnet_guest_sub_003E08A9(void) /* XNetStartup(const XNetStartupParams *pxnsp) : ret 4 */
{
    uint32_t params_va = MEM32(g_esp + 4u);
    const void *params = guest_ptr_opt(params_va);
    g_eax = xnet_hle_xnet_startup(params, params ? 12u : 0u);
    g_esp += 8u;
}

void xnet_guest_sub_003E08C0(void) /* WSAStartup(WORD wVersion, LPWSADATA lpWSAData) : ret 8 */
{
    uint16_t ver = (uint16_t)(MEM32(g_esp + 4u) & 0xFFFFu);
    uint8_t *wsa = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    g_eax = (uint32_t)xnet_hle_wsa_startup(ver, wsa, wsa ? 400u : 0u);
    g_esp += 12u;
}

void xnet_guest_sub_003E09AE(void) /* XNetCleanup() : ret 0 */
{
    g_eax = (uint32_t)xnet_hle_xnet_cleanup();
    g_esp += 4u;
}

void xnet_guest_sub_003E0A3E(void) /* WSAGetLastError() : ret 0 */
{
    g_eax = (uint32_t)xnet_hle_wsa_get_last_error();
    g_esp += 4u;
}

void xnet_guest_sub_003E12EA(void) /* htons / ntohs(uint16_t) : ret 4 */
{
    uint16_t v = (uint16_t)(MEM32(g_esp + 4u) & 0xFFFFu);
    g_eax = (uint32_t)bswap16(v);
    g_esp += 8u;
}

void xnet_guest_sub_003E04D5(void) /* socket(af, type, protocol) : ret 12 */
{
    int32_t af = (int32_t)MEM32(g_esp + 4u);
    int32_t type = (int32_t)MEM32(g_esp + 8u);
    int32_t proto = (int32_t)MEM32(g_esp + 12u);
    uint32_t s = xnet_hle_socket(af, type, proto);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = s;
    g_esp += 16u;
}

void xnet_guest_sub_003E04E0(void) /* closesocket(SOCKET s) : ret 4 */
{
    uint32_t s = MEM32(g_esp + 4u);
    int32_t r = xnet_hle_closesocket(s);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 8u;
}

void xnet_guest_sub_003E04F6(void) /* ioctlsocket(s, cmd, argp) : ret 12 */
{
    uint32_t s = MEM32(g_esp + 4u);
    uint32_t cmd = MEM32(g_esp + 8u);
    uint32_t *argp = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 12u));
    int32_t r = xnet_hle_ioctlsocket(s, cmd, argp);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 16u;
}

void xnet_guest_sub_003E0501(void) /* setsockopt(s, level, optname, optval, optlen) : ret 20 */
{
    uint32_t s = MEM32(g_esp + 4u);
    int32_t level = (int32_t)MEM32(g_esp + 8u);
    int32_t optname = (int32_t)MEM32(g_esp + 12u);
    const void *optval = guest_ptr_opt(MEM32(g_esp + 16u));
    int32_t optlen = (int32_t)MEM32(g_esp + 20u);
    int32_t r = xnet_hle_setsockopt(s, level, optname, optval, optlen);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 24u;
}

void xnet_guest_sub_003E0510(void) /* bind(s, name, namelen) : ret 12 */
{
    uint32_t s = MEM32(g_esp + 4u);
    const uint8_t *name = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    int32_t namelen = (int32_t)MEM32(g_esp + 12u);
    int32_t r = xnet_hle_bind(s, name, namelen);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 16u;
}

void xnet_guest_sub_003E051B(void) /* connect(s, name, namelen) : ret 12 */
{
    uint32_t s = MEM32(g_esp + 4u);
    const uint8_t *name = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    int32_t namelen = (int32_t)MEM32(g_esp + 12u);
    int32_t r = xnet_hle_connect(s, name, namelen);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 16u;
}

void xnet_guest_sub_003E0526(void) /* getsockopt(s, level, optname, optval, optlen) : ret 20 */
{
    uint32_t s = MEM32(g_esp + 4u);
    int32_t level = (int32_t)MEM32(g_esp + 8u);
    int32_t optname = (int32_t)MEM32(g_esp + 12u);
    void *optval = guest_ptr_opt(MEM32(g_esp + 16u));
    int32_t *optlen = (int32_t *)guest_ptr_opt(MEM32(g_esp + 20u));
    int32_t r = xnet_hle_getsockopt(s, level, optname, optval, optlen);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 24u;
}

void xnet_guest_sub_003E0535(void) /* getsockname(s, name, namelen) : ret 12 (or 20 via WSA wrapper) */
{
    uint32_t s = MEM32(g_esp + 4u);
    uint8_t *name = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    int32_t *namelen = (int32_t *)guest_ptr_opt(MEM32(g_esp + 12u));
    int32_t r = xnet_hle_getsockname(s, name, namelen);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 16u;
}

void xnet_guest_sub_003E054F(void) /* listen / accept helper */
{
    uint32_t s = MEM32(g_esp + 4u);
    uint8_t *addr = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    int32_t *addrlen = (int32_t *)guest_ptr_opt(MEM32(g_esp + 12u));
    uint32_t r = xnet_hle_accept(s, addr, addrlen);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = r;
    g_esp += 16u;
}

void xnet_guest_sub_003E055E(void) /* recvfrom(s, buf, len, flags, from, fromlen) : ret 24 */
{
    uint32_t s = MEM32(g_esp + 4u);
    void *buf = guest_ptr_opt(MEM32(g_esp + 8u));
    int32_t len = (int32_t)MEM32(g_esp + 12u);
    int32_t flags = (int32_t)MEM32(g_esp + 16u);
    uint8_t *from = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 20u));
    int32_t *fromlen = (int32_t *)guest_ptr_opt(MEM32(g_esp + 24u));
    int32_t r = xnet_hle_recvfrom(s, buf, len, flags, from, fromlen);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 28u;
}

void xnet_guest_sub_003E056D(void) /* send(s, buf, len, flags) : ret 16 */
{
    uint32_t s = MEM32(g_esp + 4u);
    const void *buf = guest_ptr_opt(MEM32(g_esp + 8u));
    int32_t len = (int32_t)MEM32(g_esp + 12u);
    int32_t flags = (int32_t)MEM32(g_esp + 16u);
    int32_t r = xnet_hle_send(s, buf, len, flags);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 20u;
}

void xnet_guest_sub_003E0587(void) /* sendto(s, buf, len, flags, to, tolen) : ret 24 */
{
    uint32_t s = MEM32(g_esp + 4u);
    const void *buf = guest_ptr_opt(MEM32(g_esp + 8u));
    int32_t len = (int32_t)MEM32(g_esp + 12u);
    int32_t flags = (int32_t)MEM32(g_esp + 16u);
    const uint8_t *to = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 20u));
    int32_t tolen = (int32_t)MEM32(g_esp + 24u);
    int32_t r = xnet_hle_sendto(s, buf, len, flags, to, tolen);
    sync_guest_teb_last_error(xnet_hle_wsa_get_last_error());
    g_eax = (uint32_t)r;
    g_esp += 28u;
}

void xnet_guest_sub_003E043A(void) /* XNetCreateKey(pxnkid, pxnkey) : ret 8 */
{
    uint8_t *kid = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 4u));
    uint8_t *key = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    g_eax = (uint32_t)xnet_hle_create_key(kid, key);
    g_esp += 12u;
}

void xnet_guest_sub_003E0445(void) /* XNetRegisterKey(pxnkid, pxnkey) : ret 8 */
{
    const uint8_t *kid = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 4u));
    const uint8_t *key = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    g_eax = (uint32_t)xnet_hle_register_key(kid, key);
    g_esp += 12u;
}

void xnet_guest_sub_003E0450(void) /* XNetUnregisterKey(pxnkid) : ret 4 */
{
    const uint8_t *kid = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 4u));
    g_eax = (uint32_t)xnet_hle_unregister_key(kid);
    g_esp += 8u;
}

void xnet_guest_sub_003E045B(void) /* XNetXnAddrToInAddr(pxna, pxnkid, pina) : ret 12 */
{
    const uint8_t *xna = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 4u));
    const uint8_t *kid = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    uint32_t *pina = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 12u));
    g_eax = (uint32_t)xnet_hle_xnaddr_to_inaddr(xna, kid, pina);
    g_esp += 16u;
}

void xnet_guest_sub_003E0660(void) /* XNetInAddrToXnAddr(ina, pxna, pxnkid) : ret 12 */
{
    uint32_t ina = MEM32(g_esp + 4u);
    uint8_t *xna = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    uint8_t *kid = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 12u));
    g_eax = (uint32_t)xnet_hle_inaddr_to_xnaddr(ina, xna, kid);
    g_esp += 16u;
}

void xnet_guest_sub_003E0682(void) /* XNetConnect(ina) : ret 4 */
{
    uint32_t ina = MEM32(g_esp + 4u);
    g_eax = (uint32_t)xnet_hle_xnet_connect(ina);
    g_esp += 8u;
}

void xnet_guest_sub_003E068D(void) /* XNetGetConnectStatus(ina) : ret 4 */
{
    uint32_t ina = MEM32(g_esp + 4u);
    g_eax = (uint32_t)xnet_hle_get_connect_status(ina);
    g_esp += 8u;
}

void xnet_guest_sub_003E04CA(void) /* XNetGetTitleXnAddr(pxna) : ret 4 */
{
    uint8_t *xna = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 4u));
    g_eax = xnet_hle_get_title_xnaddr(xna);
    g_esp += 8u;
}

void xnet_guest_sub_003E0494(void) /* XNetQosListen(pxnkid, pb, cb, bps, flags) : ret 20 */
{
    const uint8_t *kid = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 4u));
    const uint8_t *pb = (const uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    uint32_t cb = MEM32(g_esp + 12u);
    uint32_t bps = MEM32(g_esp + 16u);
    uint32_t flags = MEM32(g_esp + 20u);
    g_eax = (uint32_t)xnet_hle_qos_listen(kid, pb, cb, bps, flags);
    g_esp += 24u;
}

static uint32_t alloc_guest_xnqos(uint32_t count, int immediate_ok)
{
    if (count == 0) count = 1u;
    if (count > 64u) count = 64u;
    uint32_t size = 8u + 0x18u * count;
    uint32_t va = xbox_HeapAlloc(size, 16u);
    if (!va) return 0;

    memset((void *)(uintptr_t)XBOX_PTR(va), 0, size);
    MEM32(va + 0u) = count; /* cxnqos */
    MEM32(va + 4u) = 0u;    /* cxnqosPending = 0 (completed) */

    for (uint32_t i = 0; i < count; i++) {
        uint32_t info = va + 8u + i * 0x18u;
        MEM8(info + 0x00u) = immediate_ok ? 0x15u : 0x11u; /* CONTACTED | (DATA_RECEIVED) | COMPLETE */
        MEM16(info + 0x02u) = 4u;         /* cProbesXmit */
        MEM16(info + 0x04u) = 4u;         /* cProbesRecv */
        MEM16(info + 0x06u) = 0u;         /* cbData */
        MEM32(info + 0x08u) = 0u;         /* pbData */
        MEM16(info + 0x0Cu) = 2u;         /* wRttMinInMsecs */
        MEM16(info + 0x0Eu) = 4u;         /* wRttMedInMsecs */
        MEM32(info + 0x10u) = 10000000u;  /* dwUpBitsPerSec (10 Mbps) */
        MEM32(info + 0x14u) = 10000000u;  /* dwDnBitsPerSec (10 Mbps) */
    }
    return va;
}

void xnet_guest_sub_003E04A3(void) /* XNetQosLookup(12 args) : ret 48 */
{
    uint32_t cxna = MEM32(g_esp + 4u);
    uint32_t cina = MEM32(g_esp + 20u);
    uint32_t ppxnqos_va = MEM32(g_esp + 48u);
    uint32_t total = cxna + cina;

    uint32_t qos_va = alloc_guest_xnqos(total, 1);
    if (!qos_va) {
        g_eax = 10055u; /* WSAENOBUFS */
        g_esp += 52u;
        return;
    }
    if (total == 0) {
        MEM32(qos_va + 0u) = 0u;
    }
    uint32_t *pout = (uint32_t *)guest_ptr_opt(ppxnqos_va);
    if (pout) *pout = qos_va;

    g_eax = 0u;
    g_esp += 52u;
}

void xnet_guest_sub_003E0698(void) /* XNetQosServiceLookup(dwFlags, hEvent, ppxnqos) : ret 12 */
{
    uint32_t ppxnqos_va = MEM32(g_esp + 12u);
    uint32_t qos_va = alloc_guest_xnqos(1u, 1);
    if (!qos_va) {
        g_eax = 10055u;
        g_esp += 16u;
        return;
    }
    uint32_t *pout = (uint32_t *)guest_ptr_opt(ppxnqos_va);
    if (pout) *pout = qos_va;
    g_eax = 0u;
    g_esp += 16u;
}

void xnet_guest_sub_003E04BF(void) /* XNetQosRelease(XNQOS *pqos) : ret 4 */
{
    uint32_t qos_va = MEM32(g_esp + 4u);
    if (qos_va && qos_va < 0xFD000000u)
        xbox_HeapFree(qos_va);
    g_eax = 0u;
    g_esp += 8u;
}

/* ── XOnline Minimal HLE Shims (recomp_0075.c) ─────────────────────────
 * System Link and Direct IP don't require Xbox Live backend servers;
 * these shims ensure XOnline paths never stall, reboot to xonlinedash.xbe,
 * or fault if the player visits Xbox Live UI tabs.
 * ──────────────────────────────────────────────────────────────────── */

void xnet_guest_sub_003BDFD7(void) /* XOnlineStartup(pxosp) : ret 4 */
{
    xnet_hle_init();
    g_eax = 0u; /* S_OK */
    g_esp += 8u;
}

void xnet_guest_sub_003BE0D4(void) /* XOnlineCleanup() : ret 0 */
{
    g_eax = 0u;
    g_esp += 4u;
}

void xnet_guest_sub_003BD9C0(void) /* XOnlineTaskContinue(hTask) : ret 4 */
{
    g_eax = 0x00150001u; /* XONLINETASK_S_RESULTS_AVAIL */
    g_esp += 8u;
}

void xnet_guest_sub_003BD9CB(void) /* XOnlineTaskClose(hTask) : ret 4 */
{
    g_eax = 0u;
    g_esp += 8u;
}

void xnet_guest_sub_003BD9D6(void) /* XOnlineGetUsersFromHD(pUsers, pcUsers) : ret 8 */
{
    uint32_t *pcUsers = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    if (pcUsers) *pcUsers = 0u;
    g_eax = 0u; /* S_OK (0 stored live accounts; System Link / Direct IP remain open) */
    g_esp += 12u;
}

void xnet_guest_sub_003BD9E1(void) /* XOnlineLogon(5 args) : ret 20 */
{
    uint32_t *phTask = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 20u));
    if (phTask) *phTask = 0u;
    g_eax = 0x80151001u; /* XONLINE_E_LOGON_NO_NETWORK / service unavailable -> clean error */
    g_esp += 24u;
}

void xnet_guest_sub_003BD9F0(void) /* XOnlineLogonTaskGetResults(hTask) : ret 4 */
{
    g_eax = 0x80151001u;
    g_esp += 8u;
}

void xnet_guest_sub_003BD9FB(void) /* XOnlineSilentLogon(3 args) : ret 12 */
{
    uint32_t *phTask = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 12u));
    if (phTask) *phTask = 0u;
    g_eax = 0x80151001u;
    g_esp += 16u;
}

void xnet_guest_sub_003BDA06(void) /* XOnlineGetServiceInfo(svc, info) : ret 8 */
{
    uint8_t *info = (uint8_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    if (info) memset(info, 0, 16);
    g_eax = 0x80151200u; /* XONLINE_E_LOGON_SERVICE_NOT_AUTHORIZED */
    g_esp += 12u;
}

void xnet_guest_sub_003BDA11(void) /* XOnlineGetLogonUsers() : ret 0 */
{
    g_eax = 0u;
    g_esp += 4u;
}

void xnet_guest_sub_003BDA1C(void) /* XOnlineGetNatType(flags, pout) : ret 8 */
{
    uint32_t *pout = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 8u));
    if (pout) *pout = 1u; /* Open NAT */
    g_eax = 0u;
    g_esp += 12u;
}

void xnet_guest_sub_003BDA27(void) /* XOnlineNotification(1 arg) : ret 4 */
{
    g_eax = 0u;
    g_esp += 8u;
}

void xnet_guest_sub_003BDA32(void) /* XOnlineLaunchNewImage(1 arg) : ret 4 */
{
    /* Never reboot into missing xonlinedash.xbe. */
    g_eax = 0u;
    g_esp += 8u;
}

void xnet_guest_sub_003BDA4C(void) /* XOnlineMatchSessionCreate(10 args) : ret 40 */
{
    uint32_t *phTask = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 40u));
    if (phTask) *phTask = 0u;
    g_eax = 0x80004005u;
    g_esp += 44u;
}

void xnet_guest_sub_003BDA87(void) /* XOnlineMatchSessionUpdate(4 args) : ret 16 */
{
    g_eax = 0u;
    g_esp += 20u;
}

void xnet_guest_sub_003BDAA5(void) /* XOnlineMatchSearch(7 args) : ret 28 */
{
    uint32_t *phTask = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 28u));
    if (phTask) *phTask = 0u;
    g_eax = 0x80004005u;
    g_esp += 32u;
}

void xnet_guest_sub_003BDAB4(void) /* XOnlineMatchSearchGetResults(3 args) : ret 12 */
{
    uint32_t *pc = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 12u));
    if (pc) *pc = 0u;
    g_eax = 0u;
    g_esp += 16u;
}

void xnet_guest_sub_003BDABF(void) /* XOnlineMatchSearchParse(4 args) : ret 16 */
{
    g_eax = 0u;
    g_esp += 20u;
}

void xnet_guest_sub_003BDACA(void) /* XOnlineMatchSessionDelete(3 args) : ret 12 */
{
    g_eax = 0u;
    g_esp += 16u;
}

void xnet_guest_sub_003BDAD5(void) /* XOnlineMatchSessionFindFromID(6 args) : ret 24 */
{
    uint32_t *phTask = (uint32_t *)guest_ptr_opt(MEM32(g_esp + 24u));
    if (phTask) *phTask = 0u;
    g_eax = 0x80004005u;
    g_esp += 28u;
}

/* Populate the 40-byte Direct IP NetAddr (36-byte XNADDR + 4-byte host-order port).
 * Original default.xbe 0x002292C0 leaves out40[36..39] uninitialized after ntohs/htons,
 * causing sub_0022F300 to send join packets to stack garbage ports instead of the host. */
void xnet_guest_sub_002292C0(void)
{
    uint32_t sa_va = g_eax;
    uint32_t out_va = MEM32(g_esp + 4u);
    const uint8_t *sa = (const uint8_t *)guest_ptr_opt(sa_va);
    uint8_t *out40 = (uint8_t *)guest_ptr_opt(out_va);
    if (sa && out40) {
        uint32_t in_addr_net = 0u;
        uint16_t port_net = 0u;
        memcpy(&in_addr_net, sa + 4, 4);
        memcpy(&port_net, sa + 2, 2);
        uint32_t port_host = (uint32_t)(((port_net & 0xFFu) << 8) | ((port_net >> 8) & 0xFFu));
        memset(out40, 0, 40);
        int32_t rc = xnet_hle_inaddr_to_xnaddr(in_addr_net, out40, NULL);
        memcpy(out40 + 36, &port_host, 4);
        g_eax = (uint32_t)rc;
    } else {
        g_eax = 0xFFFFFFFFu;
    }
    g_esp += 4u;
}
