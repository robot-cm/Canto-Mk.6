/**
 * @file cos_net_proxy.c
 * @brief SOCKS5 client implementation (Core system service).
 *
 * Implements the SOCKS5 protocol client side:
 *   - greeting (methods: no-auth 0x00, user/pass 0x02)
 *   - optional username/password auth (RFC 1929)
 *   - CONNECT request (IPv4 / domain name) and reply parsing
 *
 * The transport is abstracted by cos_net_sock (sim backend = loopback
 * SOCKS5 server, so the handshake is fully verifiable on PC). The protocol
 * logic here is platform-agnostic and identical on real hardware.
 */

#include "cos_net_proxy.h"
#include "cos_net_sock.h"
#include "cos_service_config.h"
#include "cos_error.h"
#include "cos_log.h"
#include "cos_mem.h"
#include "cos_port_critical.h"

#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>

#define COS_NET_PROXY_LOG_TAG "SOCKS5"

/* Config keys (proxy.*) */
#define K_ENABLED  "proxy.enabled"
#define K_HOST     "proxy.host"
#define K_PORT     "proxy.port"
#define K_USER     "proxy.username"
#define K_PASS     "proxy.password"

#define HOST_MAX   128
#define USER_MAX   64
#define PASS_MAX   64
#define TUNNEL_MAX 8

/* Module state -------------------------------------------------*/
static bool                     g_enabled = false;
static char                     g_host[HOST_MAX] = {0};
static uint16_t                 g_port = 1080;
static char                     g_user[USER_MAX] = {0};
static char                     g_pass[PASS_MAX] = {0};
static bool                     g_auth = false;
static cos_net_proxy_status_t   g_status = COS_NET_PROXY_DISABLED;
static int                      g_tunnels = 0;

/* Lock helpers -------------------------------------------------*/
static void _proxy_set_status(cos_net_proxy_status_t s)
{
    cos_critical_ctx_t c = cos_critical_enter();
    g_status = s;
    cos_critical_leave(c);
}

/* SOCKS5 protocol helpers -------------------------------------*/

static size_t build_greeting(uint8_t *buf, bool with_auth)
{
    buf[0] = 0x05; /* VER */
    if (with_auth)
    {
        buf[1] = 0x02;       /* NMETHODS */
        buf[2] = 0x00;       /* no auth */
        buf[3] = 0x02;       /* user/pass */
        return 4;
    }
    buf[1] = 0x01;
    buf[2] = 0x00;
    return 3;
}

static cos_result_t parse_method(const uint8_t *buf, size_t len, uint8_t *method)
{
    if (len < 2 || buf[0] != 0x05)
        return COS_ERR_NET_PROTOCOL;
    uint8_t m = buf[1];
    if (m != 0x00 && m != 0x02 && m != 0xFF)
        return COS_ERR_NET_PROTOCOL;
    *method = m;
    return COS_OK;
}

static size_t build_auth(uint8_t *buf, const char *user, const char *pass)
{
    size_t ulen = strlen(user);
    size_t plen = strlen(pass);
    if (ulen > 255) ulen = 255;
    if (plen > 255) plen = 255;
    buf[0] = 0x01;                 /* VER (RFC 1929) */
    buf[1] = (uint8_t)ulen;
    memcpy(buf + 2, user, ulen);
    buf[2 + ulen] = (uint8_t)plen;
    memcpy(buf + 3 + ulen, pass, plen);
    return 3 + ulen + plen;
}

static cos_result_t parse_auth_status(const uint8_t *buf, size_t len, bool *ok)
{
    if (len < 2 || buf[0] != 0x01)
        return COS_ERR_NET_PROTOCOL;
    *ok = (buf[1] == 0x00);
    return COS_OK;
}

static bool parse_ipv4(const char *s, uint8_t out[4])
{
    int parts[4] = {0};
    int n = 0;
    const char *p = s;
    for (int i = 0; i < 4; i++)
    {
        if (!isdigit((unsigned char)*p))
            return false;
        long v = strtol(p, (char **)&p, 10);
        if (v < 0 || v > 255)
            return false;
        parts[i] = (int)v;
        n++;
        if (i < 3)
        {
            if (*p != '.')
                return false;
            p++;
        }
    }
    if (*p != '\0')
        return false;
    for (int i = 0; i < 4; i++)
        out[i] = (uint8_t)parts[i];
    (void)n;
    return true;
}

/* Build a CONNECT request; returns total length. */
static size_t build_connect(uint8_t *buf, const char *host, uint16_t port)
{
    buf[0] = 0x05; /* VER */
    buf[1] = 0x01; /* CMD = CONNECT */
    buf[2] = 0x00; /* RSV */

    uint8_t ip[4];
    size_t pos;
    if (parse_ipv4(host, ip))
    {
        buf[3] = 0x01; /* ATYP = IPv4 */
        memcpy(buf + 4, ip, 4);
        pos = 8;
    }
    else
    {
        size_t dlen = strlen(host);
        if (dlen > 255) dlen = 255;
        buf[3] = 0x03; /* ATYP = DOMAIN */
        buf[4] = (uint8_t)dlen;
        memcpy(buf + 5, host, dlen);
        pos = 5 + dlen;
    }
    buf[pos++] = (uint8_t)((port >> 8) & 0xFF);
    buf[pos++] = (uint8_t)(port & 0xFF);
    return pos;
}

/* Send all bytes; fail if the transport reports an error. */
static cos_result_t _send_all(cos_net_sock_t *sock, const uint8_t *data, size_t len)
{
    if (!sock || !data || len == 0)
        return COS_ERR_INVALID_ARG;
    return cos_net_sock_send(sock, data, len);
}

/* Receive exactly need bytes, retrying short reads. */
static cos_result_t _recv_exact(cos_net_sock_t *sock, uint8_t *buf, size_t need)
{
    size_t got = 0;
    while (got < need)
    {
        size_t n = 0;
        cos_result_t r = cos_net_sock_recv(sock, buf + got, need - got, &n);
        if (r != COS_OK)
            return r;
        if (n == 0)
            return COS_ERR_NET_HANDSHAKE;
        got += n;
    }
    return COS_OK;
}

/* Read and validate the complete CONNECT reply (VER REP RSV ATYP BND.ADDR
 * BND.PORT) so no reply bytes are left behind to corrupt the tunnel stream. */
static cos_result_t read_connect_reply(cos_net_sock_t *sock, uint8_t *rep)
{
    uint8_t hdr[4];
    cos_result_t r = _recv_exact(sock, hdr, sizeof(hdr));
    if (r != COS_OK)
        return r;
    if (hdr[0] != 0x05)
        return COS_ERR_NET_PROTOCOL;
    *rep = hdr[1];

    size_t addr_len = 0;
    switch (hdr[3])
    {
        case 0x01:
            addr_len = 4;
            break;
        case 0x04:
            addr_len = 16;
            break;
        case 0x03:
        {
            uint8_t dlen = 0;
            r = _recv_exact(sock, &dlen, 1);
            if (r != COS_OK)
                return r;
            addr_len = dlen;
            break;
        }
        default:
            return COS_ERR_NET_PROTOCOL;
    }

    uint8_t tmp[64];
    size_t left = addr_len;
    while (left > 0)
    {
        size_t chunk = left > sizeof(tmp) ? sizeof(tmp) : left;
        r = _recv_exact(sock, tmp, chunk);
        if (r != COS_OK)
            return r;
        left -= chunk;
    }

    uint8_t port[2];
    return _recv_exact(sock, port, sizeof(port));
}

/* Tunnel type -------------------------------------------------*/
struct cos_net_proxy_tunnel_t
{
    cos_net_sock_t *sock;
    char target[256];
    uint16_t target_port;
};

/* Lifecycle ---------------------------------------------------*/
void cos_net_proxy_init(void)
{
    bool enabled = cos_config_get_bool(K_ENABLED, false);
    char host[HOST_MAX] = {0};
    char user[USER_MAX] = {0};
    char pass[PASS_MAX] = {0};
    uint16_t port = 1080;

    char *h = cos_config_get_string(K_HOST, "");
    if (h)
    {
        strncpy(host, h, sizeof(host) - 1);
        host[sizeof(host) - 1] = '\0';
        cos_free(h);
    }
    port = (uint16_t)cos_config_get_number(K_PORT, 1080);

    char *u = cos_config_get_string(K_USER, "");
    if (u)
    {
        strncpy(user, u, sizeof(user) - 1);
        user[sizeof(user) - 1] = '\0';
        cos_free(u);
    }
    char *p = cos_config_get_string(K_PASS, "");
    if (p)
    {
        strncpy(pass, p, sizeof(pass) - 1);
        pass[sizeof(pass) - 1] = '\0';
        cos_free(p);
    }

    cos_critical_ctx_t c = cos_critical_enter();
    g_enabled = enabled;
    memcpy(g_host, host, sizeof(g_host));
    memcpy(g_user, user, sizeof(g_user));
    memcpy(g_pass, pass, sizeof(g_pass));
    g_port = port;
    g_auth = (g_user[0] != '\0');
    g_tunnels = 0;
    g_status = g_enabled ? COS_NET_PROXY_IDLE : COS_NET_PROXY_DISABLED;
    bool log_auth = g_auth;
    cos_critical_leave(c);

    COS_LOG_I("[%s] init: enabled=%d server=%s:%u auth=%d",
              COS_NET_PROXY_LOG_TAG, enabled, host, port, log_auth);
}

/* Configuration -----------------------------------------------*/
bool cos_net_proxy_is_enabled(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    bool v = g_enabled;
    cos_critical_leave(c);
    return v;
}

cos_result_t cos_net_proxy_set_enabled(bool enabled)
{
    cos_critical_ctx_t c = cos_critical_enter();
    g_enabled = enabled;
    g_status = enabled ? (g_tunnels > 0 ? COS_NET_PROXY_CONNECTED : COS_NET_PROXY_IDLE)
                       : COS_NET_PROXY_DISABLED;
    cos_critical_leave(c);
    return cos_config_set_bool(K_ENABLED, enabled);
}

cos_result_t cos_net_proxy_set_server(const char *host, uint16_t port)
{
    if (!host)
        return COS_ERR_VAR_NULL;
    char host_copy[HOST_MAX] = {0};
    strncpy(host_copy, host, sizeof(host_copy) - 1);

    cos_critical_ctx_t c = cos_critical_enter();
    memcpy(g_host, host_copy, sizeof(g_host));
    g_port = port;
    cos_critical_leave(c);

    cos_result_t r = cos_config_set_string(K_HOST, host_copy);
    if (r == COS_OK)
        r = cos_config_set_number(K_PORT, port);
    return r;
}

cos_result_t cos_net_proxy_set_credentials(const char *user, const char *pass)
{
    char user_copy[USER_MAX] = {0};
    char pass_copy[PASS_MAX] = {0};

    cos_critical_ctx_t c = cos_critical_enter();
    if (user)
    {
        strncpy(user_copy, user, sizeof(user_copy) - 1);
        memcpy(g_user, user_copy, sizeof(g_user));
    }
    else
    {
        memcpy(user_copy, g_user, sizeof(user_copy));
    }
    if (pass)
    {
        strncpy(pass_copy, pass, sizeof(pass_copy) - 1);
        memcpy(g_pass, pass_copy, sizeof(g_pass));
    }
    else
    {
        memcpy(pass_copy, g_pass, sizeof(pass_copy));
    }
    g_auth = (g_user[0] != '\0');
    cos_critical_leave(c);

    cos_result_t r = cos_config_set_string(K_USER, user_copy);
    if (r == COS_OK)
        r = cos_config_set_string_silent(K_PASS, pass_copy); /* never log password */
    return r;
}

cos_result_t cos_net_proxy_save(void)
{
    bool enabled;
    char host[HOST_MAX];
    uint16_t port;
    char user[USER_MAX];
    char pass[PASS_MAX];

    cos_critical_ctx_t c = cos_critical_enter();
    enabled = g_enabled;
    memcpy(host, g_host, sizeof(host));
    port = g_port;
    memcpy(user, g_user, sizeof(user));
    memcpy(pass, g_pass, sizeof(pass));
    cos_critical_leave(c);

    cos_result_t r = cos_config_set_bool(K_ENABLED, enabled);
    if (r == COS_OK) r = cos_config_set_string(K_HOST, host);
    if (r == COS_OK) r = cos_config_set_number(K_PORT, port);
    if (r == COS_OK) r = cos_config_set_string(K_USER, user);
    if (r == COS_OK) r = cos_config_set_string_silent(K_PASS, pass);
    return r;
}

/* Status / accessors ------------------------------------------*/
cos_net_proxy_status_t cos_net_proxy_status(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    cos_net_proxy_status_t s = g_status;
    cos_critical_leave(c);
    return s;
}

bool cos_net_proxy_auth_configured(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    bool v = g_auth;
    cos_critical_leave(c);
    return v;
}

const char *cos_net_proxy_host(void) { return g_host; }

uint16_t cos_net_proxy_port(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    uint16_t p = g_port;
    cos_critical_leave(c);
    return p;
}

const char *cos_net_proxy_server_str(char *buf, size_t buflen)
{
    if (!buf || buflen == 0)
        return "";
    char host[HOST_MAX];
    uint16_t port;
    cos_critical_ctx_t c = cos_critical_enter();
    memcpy(host, g_host, sizeof(host));
    port = g_port;
    cos_critical_leave(c);

    if (host[0] == '\0')
    {
        strncpy(buf, "unset", buflen - 1);
        buf[buflen - 1] = '\0';
        return buf;
    }
    snprintf(buf, buflen, "%s:%u", host, port);
    return buf;
}

const char *cos_net_proxy_status_str(cos_net_proxy_status_t s)
{
    switch (s)
    {
        case COS_NET_PROXY_DISABLED:   return "disabled";
        case COS_NET_PROXY_IDLE:       return "idle";
        case COS_NET_PROXY_CONNECTING: return "connecting";
        case COS_NET_PROXY_CONNECTED:  return "connected";
        case COS_NET_PROXY_ERROR:      return "error";
        default:                       return "?";
    }
}

/* Dial --------------------------------------------------------*/
cos_result_t cos_net_proxy_dial(const char *target_host, uint16_t target_port,
                                cos_net_proxy_tunnel_t **out)
{
    if (!target_host || !out)
        return COS_ERR_VAR_NULL;

    char host[HOST_MAX];
    char user[USER_MAX];
    char pass[PASS_MAX];
    uint16_t port = 0;
    bool auth = false;

    cos_critical_ctx_t c = cos_critical_enter();
    if (g_host[0] == '\0')
    {
        g_status = COS_NET_PROXY_ERROR;
        cos_critical_leave(c);
        return COS_ERR_NET_NOT_CONFIGURED;
    }
    memcpy(host, g_host, sizeof(host));
    memcpy(user, g_user, sizeof(user));
    memcpy(pass, g_pass, sizeof(pass));
    port = g_port;
    auth = g_auth;
    g_status = COS_NET_PROXY_CONNECTING;
    cos_critical_leave(c);

    cos_net_sock_t *sock = NULL;
    cos_result_t r = cos_net_sock_connect(host, port, &sock);
    if (r != COS_OK)
    {
        _proxy_set_status(COS_NET_PROXY_ERROR);
        return r;
    }

    uint8_t buf[600];
    size_t len = 0;
    uint8_t method = 0;

    /* 1) greeting */
    len = build_greeting(buf, auth);
    r = _send_all(sock, buf, len);
    if (r == COS_OK)
    {
        uint8_t sel[2];
        r = _recv_exact(sock, sel, sizeof(sel));
        if (r == COS_OK)
            r = parse_method(sel, sizeof(sel), &method);
    }
    if (r != COS_OK || method == 0xFF)
    {
        cos_net_sock_close(sock);
        _proxy_set_status(COS_NET_PROXY_ERROR);
        return (r != COS_OK) ? r : COS_ERR_NET_HANDSHAKE; /* no acceptable method */
    }

    /* 2) optional username/password auth */
    if (method == 0x02)
    {
        if (user[0] == '\0')
        {
            cos_net_sock_close(sock);
            _proxy_set_status(COS_NET_PROXY_ERROR);
            return COS_ERR_NET_HANDSHAKE;
        }
        len = build_auth(buf, user, pass);
        r = _send_all(sock, buf, len);
        if (r == COS_OK)
        {
            uint8_t st[2];
            r = _recv_exact(sock, st, sizeof(st));
            if (r == COS_OK)
            {
                bool ok = false;
                r = parse_auth_status(st, sizeof(st), &ok);
                if (r == COS_OK && !ok)
                    r = COS_ERR_NET_HANDSHAKE;
            }
        }
        if (r != COS_OK)
        {
            cos_net_sock_close(sock);
            _proxy_set_status(COS_NET_PROXY_ERROR);
            return r;
        }
    }

    /* 3) CONNECT */
    len = build_connect(buf, target_host, target_port);
    r = _send_all(sock, buf, len);
    if (r == COS_OK)
    {
        uint8_t rep = 0;
        r = read_connect_reply(sock, &rep);
        if (r == COS_OK && rep != 0x00)
            r = COS_ERR_NET_HANDSHAKE;
    }
    if (r != COS_OK)
    {
        cos_net_sock_close(sock);
        _proxy_set_status(COS_NET_PROXY_ERROR);
        return r;
    }

    cos_net_proxy_tunnel_t *t = (cos_net_proxy_tunnel_t *)cos_malloc(sizeof(*t));
    if (!t)
    {
        cos_net_sock_close(sock);
        _proxy_set_status(COS_NET_PROXY_ERROR);
        return COS_ERR_MEM;
    }
    memset(t, 0, sizeof(*t));
    t->sock = sock;
    strncpy(t->target, target_host, sizeof(t->target) - 1);
    t->target_port = target_port;

    c = cos_critical_enter();
    g_tunnels++;
    g_status = COS_NET_PROXY_CONNECTED;
    cos_critical_leave(c);
    *out = t;
    return COS_OK;
}

cos_result_t cos_net_proxy_tunnel_send(cos_net_proxy_tunnel_t *t,
                                       const uint8_t *data, size_t len)
{
    if (!t || !t->sock || !data)
        return COS_ERR_VAR_NULL;
    return cos_net_sock_send(t->sock, data, len);
}

cos_result_t cos_net_proxy_tunnel_recv(cos_net_proxy_tunnel_t *t,
                                       uint8_t *buf, size_t buflen, size_t *out_len)
{
    if (!t || !t->sock || !buf || !out_len)
        return COS_ERR_VAR_NULL;
    return cos_net_sock_recv(t->sock, buf, buflen, out_len);
}

void cos_net_proxy_tunnel_close(cos_net_proxy_tunnel_t *t)
{
    if (!t)
        return;
    if (t->sock)
        cos_net_sock_close(t->sock);
    cos_free(t);

    cos_critical_ctx_t c = cos_critical_enter();
    if (g_tunnels > 0)
        g_tunnels--;
    g_status = g_enabled ? (g_tunnels > 0 ? COS_NET_PROXY_CONNECTED : COS_NET_PROXY_IDLE)
                         : COS_NET_PROXY_DISABLED;
    cos_critical_leave(c);
}
