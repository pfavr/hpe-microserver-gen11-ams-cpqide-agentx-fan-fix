// agentx_preload.c
// LD_PRELOAD shim: synchronous (no cross-call buffering) AgentX Response PDU patcher.
// Patches ONLY the cpqIde AtaDiskTable temperature column (OID ...23.1.*).
//
// Tracking:
// - Interposes connect() to detect AF_UNIX filesystem socket connect to TARGET_SOCK.
// - Tracks that fd as the AgentX stream.
// - Interposes close() to clear tracking.
//
// Patch rule (very specific):
// - Only AgentX Response PDUs (type == 18)
// - Only if Response error == 0 (noError)
// - Only VarBind type == 66 (GAUGE32)
// - Only if VarBind OID matches:
//     1.3.6.1.4.1.232.14.2.4.1.1.23.1.*
//   (requires at least one more subid after ...23.1)
// - Then replace 32-bit value with max(0, value - SUBTRACT_AMOUNT)
// - Never changes any lengths; only overwrites the 4-byte value.
//
// Build flags:
// -DDEBUG_ENABLE=1 : log old/new values when a patch is applied (or would be applied in DRYRUN)
// -DDRYRUN=1       : do not modify bytes; log only (if DEBUG_ENABLE=1)
//
// Build:
// cc -fPIC -shared -O2 -Wall -Wextra -pthread -ldl -DDEBUG_ENABLE=1 -DDRYRUN=1 -o /tmp/agentx_preload.so agentx_preload.c
//
// Run:
// LD_PRELOAD=/tmp/agentx_preload.so /usr/sbin/cpqIde

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef TARGET_SOCK
#define TARGET_SOCK "/var/agentx/bmc"
#endif

#ifndef SUBTRACT_AMOUNT
#define SUBTRACT_AMOUNT 25u
#endif

#ifndef DEBUG_ENABLE
#define DEBUG_ENABLE 0
#endif

#ifndef DRYRUN
#define DRYRUN 0
#endif

// ---- Real function pointers ----
static int     (*real_connect)(int, const struct sockaddr*, socklen_t);
static ssize_t (*real_write)(int, const void*, size_t);
static ssize_t (*real_sendto)(int, const void*, size_t, int, const struct sockaddr*, socklen_t);
static ssize_t (*real_sendmsg)(int, const struct msghdr*, int);
static int     (*real_close)(int);

// ---- State ----
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_agentx_fd = -1;

// Reentrancy guard (per-thread)
static __thread int tls_in_hook = 0;

// ---- Debug logging without libc recursion ----
static void dbg_stderr(const char *s) {
#if DEBUG_ENABLE
    if (!s) return;
    (void)syscall(SYS_write, 2, s, strlen(s));
#else
    (void)s;
#endif
}

static void dbg_patch_oid_u32(const uint32_t *oid, size_t oid_len,
                             uint32_t oldv, uint32_t newv) {
#if DEBUG_ENABLE
    char line[640];
    size_t pos = 0;

    int n = snprintf(line + pos, sizeof(line) - pos,
                     "[agentx_preload] %s OID=",
                     (DRYRUN ? "DRYRUN" : "PATCH"));
    if (n < 0) return;
    pos += (size_t)n;
    if (pos >= sizeof(line)) pos = sizeof(line) - 1;

    for (size_t i = 0; i < oid_len && pos + 12 < sizeof(line); i++) {
        n = snprintf(line + pos, sizeof(line) - pos,
                     "%s%u", (i ? "." : ""), oid[i]);
        if (n < 0) break;
        pos += (size_t)n;
        if (pos >= sizeof(line)) { pos = sizeof(line) - 1; break; }
    }

    n = snprintf(line + pos, sizeof(line) - pos,
                 " old=%u new=%u\n", oldv, newv);
    if (n > 0) {
        pos += (size_t)n;
        if (pos >= sizeof(line)) pos = sizeof(line) - 1;
        line[pos] = '\0';
    } else {
        line[sizeof(line) - 1] = '\0';
    }

    dbg_stderr(line);
#else
    (void)oid; (void)oid_len; (void)oldv; (void)newv;
#endif
}

static void shim_init(void) __attribute__((constructor));
static void shim_init(void) {
    real_connect = dlsym(RTLD_NEXT, "connect");
    real_write   = dlsym(RTLD_NEXT, "write");
    real_sendto  = dlsym(RTLD_NEXT, "sendto");
    real_sendmsg = dlsym(RTLD_NEXT, "sendmsg");
    real_close   = dlsym(RTLD_NEXT, "close");

    if (!real_connect || !real_write || !real_sendto || !real_sendmsg || !real_close) {
        const char *msg = "agentx_preload: dlsym failed\n";
        (void)syscall(SYS_write, 2, msg, strlen(msg));
    }
}

static void shim_fini(void) __attribute__((destructor));
static void shim_fini(void) {
    pthread_mutex_lock(&g_lock);
    g_agentx_fd = -1;
    pthread_mutex_unlock(&g_lock);
}

// ---- Endian helpers ----
static uint32_t load_u32(const uint8_t *b, int network_order) {
    if (network_order) return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
    return ((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) | ((uint32_t)b[1] << 8) | (uint32_t)b[0];
}
static uint16_t load_u16(const uint8_t *b, int network_order) {
    if (network_order) return (uint16_t)(((uint16_t)b[0] << 8) | (uint16_t)b[1]);
    return (uint16_t)(((uint16_t)b[1] << 8) | (uint16_t)b[0]);
}
static void store_u32(uint8_t *b, uint32_t v, int network_order)
    __attribute__((unused));
static void store_u32(uint8_t *b, uint32_t v, int network_order) {
    if (network_order) {
        b[0] = (uint8_t)(v >> 24);
        b[1] = (uint8_t)(v >> 16);
        b[2] = (uint8_t)(v >> 8);
        b[3] = (uint8_t)(v);
    } else {
        b[0] = (uint8_t)(v);
        b[1] = (uint8_t)(v >> 8);
        b[2] = (uint8_t)(v >> 16);
        b[3] = (uint8_t)(v >> 24);
    }
}

// ---- Safe AF_UNIX sun_path comparison (bounded) ----
static int sockaddr_un_path_equals(const struct sockaddr *addr, socklen_t len, const char *path) {
    if (!addr || addr->sa_family != AF_UNIX) return 0;
    if (len <= (socklen_t)offsetof(struct sockaddr_un, sun_path)) return 0;

    const struct sockaddr_un *un = (const struct sockaddr_un*)addr;
    if (un->sun_path[0] == '\0') return 0; // ignore abstract sockets

    size_t base = offsetof(struct sockaddr_un, sun_path);
    size_t avail = (size_t)len - base;
    size_t max = avail < sizeof(un->sun_path) ? avail : sizeof(un->sun_path);

    const void *nul = memchr(un->sun_path, '\0', max);
    if (!nul) return 0;

    return strcmp(un->sun_path, path) == 0;
}

// ---- AgentX OID decode (minimal) ----
static int decode_oid(const uint8_t *p, const uint8_t *end, int network_order,
                      uint32_t *out, size_t out_cap, size_t *out_len, const uint8_t **next) {
    if ((size_t)(end - p) < 4) return -1;
    uint8_t n_subid = p[0];
    uint8_t prefix  = p[1];
    p += 4;

    size_t need = (size_t)n_subid * 4u;
    if ((size_t)(end - p) < need) return -1;

    size_t n = 0;
    if (prefix != 0) {
        uint32_t pre[] = {1, 3, 6, 1, (uint32_t)prefix};
        for (size_t i = 0; i < sizeof(pre)/sizeof(pre[0]); i++) {
            if (n >= out_cap) return -1;
            out[n++] = pre[i];
        }
    }

    for (uint8_t i = 0; i < n_subid; i++) {
        if (n >= out_cap) return -1;
        out[n++] = load_u32(p, network_order);
        p += 4;
    }

    *out_len = n;
    *next = p;
    return 0;
}

// Match exactly: 1.3.6.1.4.1.232.14.2.4.1.1.23.1.*
static int oid_matches_temp_23_1(const uint32_t *oid, size_t oid_len) {
    static const uint32_t base[] = {1,3,6,1,4,1,232,14,2,4,1,1,23,1};
    const size_t base_len = sizeof(base)/sizeof(base[0]);
    if (oid_len < base_len + 1) return 0; // require at least one more subid after ...23.1
    for (size_t i = 0; i < base_len; i++) if (oid[i] != base[i]) return 0;
    return 1;
}

// ---- Patch a single complete AgentX PDU in-place (if applicable) ----
static void maybe_patch_one_pdu(uint8_t *pdu, size_t pdu_len) {
    if (pdu_len < 20) return;

    uint8_t *hdr = pdu;
    if (hdr[1] != 18) return; // Response only

    int network_order = (hdr[2] & (1u << 4)) ? 1 : 0;
    uint32_t payload_len = load_u32(hdr + 16, network_order);
    if (20u + (size_t)payload_len != pdu_len) return;
    if (payload_len < 8) return;

    uint8_t *payload = pdu + 20;

    // Response fixed fields: sysUpTime(4) + error(2) + index(2)
    uint16_t err = load_u16(payload + 4, network_order);
    if (err != 0) return; // patch only successful responses

    uint8_t *cur = payload + 8;
    uint8_t *end = payload + payload_len;

    while (cur < end) {
        if ((size_t)(end - cur) < 4) return;

        uint16_t vtype = load_u16(cur, network_order);
        cur += 4;

        uint32_t oidbuf[256];
        size_t oidlen = 0;
        const uint8_t *after_oid = NULL;
        if (decode_oid(cur, end, network_order, oidbuf, 256, &oidlen, &after_oid) < 0) return;
        cur = (uint8_t*)after_oid;

        // Patch ONLY GAUGE32 (66), per your updated spec
        if (vtype == 66) {
            if ((size_t)(end - cur) < 4) return;

            if (oid_matches_temp_23_1(oidbuf, oidlen)) {
                uint32_t oldv = load_u32(cur, network_order);
                uint32_t newv = (oldv > (uint32_t)SUBTRACT_AMOUNT) ? (oldv - (uint32_t)SUBTRACT_AMOUNT) : 0u;

                dbg_patch_oid_u32(oidbuf, oidlen, oldv, newv);

#if !DRYRUN
                store_u32(cur, newv, network_order);
#endif
            }

            cur += 4;
            continue;
        }

        // Skip other types (enough to keep parsing aligned)
        if (vtype == 2 || vtype == 65 || vtype == 67) {
            if ((size_t)(end - cur) < 4) return;
            cur += 4;
        } else if (vtype == 70) { // Counter64
            if ((size_t)(end - cur) < 8) return;
            cur += 8;
        } else if (vtype == 4 || vtype == 64 || vtype == 68) {
            if ((size_t)(end - cur) < 4) return;
            uint32_t L = load_u32(cur, network_order);
            cur += 4;
            if ((size_t)(end - cur) < L) return;
            cur += L;
            size_t pad = (4 - (L % 4)) % 4;
            if ((size_t)(end - cur) < pad) return;
            cur += pad;
        } else if (vtype == 6) { // OID value
            uint32_t dummy[256];
            size_t dlen = 0;
            const uint8_t *next2 = NULL;
            if (decode_oid(cur, end, network_order, dummy, 256, &dlen, &next2) < 0) return;
            cur = (uint8_t*)next2;
        } else {
            // Null / noSuch* / endOfMibView or unknown: assume no payload bytes
        }
    }
}

// Verify buffer is composed of whole PDUs; patch each PDU in-place.
// Returns 0 if fully parseable as complete PDUs; -1 otherwise.
static int patch_pdus_in_buffer(uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        if (n - off < 20) return -1;

        uint8_t *hdr = buf + off;
        int network_order = (hdr[2] & (1u << 4)) ? 1 : 0;
        uint32_t payload_len = load_u32(hdr + 16, network_order);
        size_t pdu_len = 20u + (size_t)payload_len;

        if (pdu_len < 20) return -1;
        if (pdu_len > (n - off)) return -1;

        maybe_patch_one_pdu(hdr, pdu_len);
        off += pdu_len;
    }
    return 0;
}

// ---- Interposed functions ----
static int is_tracked_fd(int fd) {
    pthread_mutex_lock(&g_lock);
    int tracked = (fd == g_agentx_fd);
    pthread_mutex_unlock(&g_lock);
    return tracked;
}

int connect(int fd, const struct sockaddr *addr, socklen_t len) {
    if (!real_connect) shim_init();

    int rc = real_connect(fd, addr, len);

    if (rc == 0 && sockaddr_un_path_equals(addr, len, TARGET_SOCK)) {
        pthread_mutex_lock(&g_lock);
        if (g_agentx_fd != -1 && g_agentx_fd != fd) {
            dbg_stderr("[agentx_preload] WARNING: overwriting tracked fd\n");
        }
        g_agentx_fd = fd;
        pthread_mutex_unlock(&g_lock);
    }
    return rc;
}

int close(int fd) {
    if (!real_close) shim_init();

    pthread_mutex_lock(&g_lock);
    if (fd == g_agentx_fd) g_agentx_fd = -1;
    pthread_mutex_unlock(&g_lock);

    return real_close(fd);
}

ssize_t write(int fd, const void *buf, size_t n) {
    if (!real_write) shim_init();
    if (tls_in_hook) return real_write(fd, buf, n);
    if (!is_tracked_fd(fd) || n == 0) return real_write(fd, buf, n);

    uint8_t *tmp = (uint8_t*)malloc(n);
    if (!tmp) return real_write(fd, buf, n); // pass through unpatched
    memcpy(tmp, buf, n);

    (void)patch_pdus_in_buffer(tmp, n);

    tls_in_hook++;
    ssize_t rc = real_write(fd, tmp, n);
    tls_in_hook--;

    int saved = errno;
    free(tmp);
    errno = saved;
    return rc;
}

ssize_t sendto(int fd, const void *buf, size_t n, int flags,
               const struct sockaddr *dest, socklen_t dlen) {
    if (!real_sendto) shim_init();
    if (tls_in_hook) return real_sendto(fd, buf, n, flags, dest, dlen);
    if (!is_tracked_fd(fd) || n == 0) return real_sendto(fd, buf, n, flags, dest, dlen);

    uint8_t *tmp = (uint8_t*)malloc(n);
    if (!tmp) return real_sendto(fd, buf, n, flags, dest, dlen); // pass through unpatched
    memcpy(tmp, buf, n);

    (void)patch_pdus_in_buffer(tmp, n);

    tls_in_hook++;
    ssize_t rc = real_sendto(fd, tmp, n, flags, dest, dlen);
    tls_in_hook--;

    int saved = errno;
    free(tmp);
    errno = saved;
    return rc;
}

ssize_t sendmsg(int fd, const struct msghdr *msg, int flags) {
    if (!real_sendmsg) shim_init();
    if (tls_in_hook) return real_sendmsg(fd, msg, flags);
    if (!is_tracked_fd(fd)) return real_sendmsg(fd, msg, flags);

    size_t total = 0;
    for (size_t i = 0; msg && i < msg->msg_iovlen; i++) total += msg->msg_iov[i].iov_len;

    uint8_t *tmp = (uint8_t*)malloc(total ? total : 1);
    if (!tmp) return real_sendmsg(fd, msg, flags); // pass through unpatched

    size_t off = 0;
    for (size_t i = 0; msg && i < msg->msg_iovlen; i++) {
        memcpy(tmp + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
        off += msg->msg_iov[i].iov_len;
    }

    (void)patch_pdus_in_buffer(tmp, total);

    struct iovec iov;
    iov.iov_base = tmp;
    iov.iov_len = total;

    struct msghdr m2 = *msg;
    m2.msg_iov = &iov;
    m2.msg_iovlen = 1;

    tls_in_hook++;
    ssize_t rc = real_sendmsg(fd, &m2, flags);
    tls_in_hook--;

    int saved = errno;
    free(tmp);
    errno = saved;
    return rc;
}
