// Host end-to-end USB server running real source/usb.c + source/bis.c over a loopback
// packet-framed USB simulator so test/usb_test.sh can exercise usb_pull.py and net_pull.py --usb.
//
// Frame format: [1 byte kind][4 bytes big-endian length][payload]
//   'O' (client -> server): Bulk OUT data (0-length = ZLP)
//   'C' (client -> server): clear_halt on Bulk IN
//   'I' (server -> client): Bulk IN data
//   'Z' (server -> client): Bulk IN zero-length packet
//   'S' (server -> client): Bulk IN STALL
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "usb.h"
#include "bis.h"

static int g_fd = -1;
static UsbLinkSpeed g_speed = UsbLinkSpeed_High;
static size_t g_drop_after;
static bool g_drop_used;
static bool g_arm_drop;
static size_t g_read_sent;
static size_t g_stale_bytes;
static bool g_stale_sent;
static bool g_in_stalled;
static bool g_client_gone;

static u8 g_rx_q[16][USB_RX_BUF_SIZE];
static size_t g_rx_len[16];
static int g_rx_head, g_rx_tail;

static int send_all_raw(const void* buf, size_t len) {
    const u8* p = buf;
    while (len > 0) {
        const ssize_t n = send(g_fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            g_client_gone = true;
            return -1;
        }
        if (n == 0) {
            g_client_gone = true;
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int recv_all_raw(void* buf, size_t len) {
    u8* p = buf;
    while (len > 0) {
        const ssize_t n = recv(g_fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            g_client_gone = true;
            return -1;
        }
        if (n == 0) {
            g_client_gone = true;
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_frame(u8 kind, const void* payload, u32 len) {
    if (g_fd < 0 || g_client_gone) return -1;
    u8 hdr[5];
    hdr[0] = kind;
    hdr[1] = (u8)(len >> 24);
    hdr[2] = (u8)(len >> 16);
    hdr[3] = (u8)(len >> 8);
    hdr[4] = (u8)(len);
    if (send_all_raw(hdr, 5) != 0) return -1;
    if (len > 0 && send_all_raw(payload, len) != 0) return -1;
    return 0;
}

static int pump_incoming(int timeout_ms) {
    if (g_fd < 0 || g_client_gone) return -1;
    struct pollfd pfd = { g_fd, POLLIN, 0 };
    const int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) return errno == EINTR ? 0 : -1;
    if (pr == 0) return 0;

    u8 hdr[5];
    if (recv_all_raw(hdr, 5) != 0) return -1;
    const u8 kind = hdr[0];
    const u32 len = ((u32)hdr[1] << 24) | ((u32)hdr[2] << 16) | ((u32)hdr[3] << 8) | (u32)hdr[4];
    u8 tmp[USB_RX_BUF_SIZE];
    u32 rem = len;
    u32 stored = 0;
    while (rem > 0) {
        const u32 take = rem < sizeof tmp - stored ? rem : (u32)(sizeof tmp - stored);
        if (take == 0) {
            u8 sink[256];
            const u32 drop = rem < sizeof sink ? rem : (u32)sizeof sink;
            if (recv_all_raw(sink, drop) != 0) return -1;
            rem -= drop;
            continue;
        }
        if (recv_all_raw(tmp + stored, take) != 0) return -1;
        stored += take;
        rem -= take;
    }

    if (kind == 'C') {
        g_in_stalled = false;
        return 1;
    }
    if (kind == 'O') {
        if (g_stale_bytes > 0 && !g_stale_sent) {
            g_stale_sent = true;
            u8 junk[4096];
            memset(junk, 0xA5, sizeof junk);
            size_t left = g_stale_bytes;
            while (left > 0) {
                const u32 m = left < sizeof junk ? (u32)left : (u32)sizeof junk;
                if (send_frame('I', junk, m) != 0) return -1;
                left -= m;
            }
        }
        if (((g_rx_tail + 1) % 16) != g_rx_head) {
            if (stored > 0) memcpy(g_rx_q[g_rx_tail], tmp, stored);
            g_rx_len[g_rx_tail] = stored;
            g_rx_tail = (g_rx_tail + 1) % 16;
            if (g_drop_after > 0 && !g_drop_used && stored >= 5 &&
                memcmp(tmp, "READ ", 5) == 0) {
                g_arm_drop = true;
                g_drop_used = true;
                g_read_sent = 0;
            }
        }
        return 1;
    }
    return 0;
}

static Result f_open(UsbMode mode) { (void)mode; return 0; }
static void f_close(void) {}
static bool f_poll_state(int* raw_state_out, UsbLinkSpeed* speed_out) {
    const bool up = g_fd >= 0 && !g_client_gone;
    if (raw_state_out) *raw_state_out = up ? 5 : 0;
    if (speed_out) *speed_out = up ? g_speed : UsbLinkSpeed_None;
    return up;
}
static Result f_rx_ensure_posted(void) { return 0; }

static int pop_rx(u8* dst, size_t cap, size_t* got_out) {
    if (g_rx_head == g_rx_tail) return 0;
    size_t n = g_rx_len[g_rx_head];
    if (n > cap) n = cap;
    if (n > 0) memcpy(dst, g_rx_q[g_rx_head], n);
    g_rx_head = (g_rx_head + 1) % 16;
    *got_out = n;
    return 1;
}

static int f_rx_try_reap(u8* dst, size_t cap, size_t* got_out) {
    if (g_rx_head == g_rx_tail) (void)pump_incoming(0);
    return pop_rx(dst, cap, got_out);
}

static int f_rx_wait(u64 wait_ns, u8* dst, size_t cap, size_t* got_out, bool* disconnected_out) {
    if (disconnected_out) *disconnected_out = false;
    if (g_rx_head != g_rx_tail) return pop_rx(dst, cap, got_out);
    const int ms = (int)(wait_ns / 1000000ULL);
    const int r = pump_incoming(ms > 0 ? ms : 1);
    if (r < 0) {
        if (disconnected_out) *disconnected_out = true;
        return -1;
    }
    return pop_rx(dst, cap, got_out);
}

static void f_rx_cancel(void) {}

static Result f_tx_transfer(void* aligned_buf, size_t len, size_t* sent_out,
                            bool (*idle)(void* user, u64 idle_ns), void* idle_user,
                            u64* progress_ns, u8* interrupt_buf, size_t interrupt_cap,
                            size_t* interrupt_len_out, bool* disconnected_out) {
    (void)idle; (void)idle_user; (void)interrupt_buf; (void)interrupt_cap;
    *sent_out = 0;
    *interrupt_len_out = 0;
    *disconnected_out = false;
    if (g_client_gone) {
        *disconnected_out = true;
        return NBE_RC_USB;
    }
    while (g_in_stalled) {
        if (pump_incoming(5) < 0) {
            *disconnected_out = true;
            return NBE_RC_USB;
        }
    }
    if (g_arm_drop && g_read_sent + len > g_drop_after) {
        g_arm_drop = false;
        return NBE_RC_USB;
    }
    const int rc = len == 0 ? send_frame('Z', NULL, 0) : send_frame('I', aligned_buf, (u32)len);
    if (rc != 0) {
        *disconnected_out = true;
        return NBE_RC_USB;
    }
    if (g_arm_drop) g_read_sent += len;
    *sent_out = len;
    *progress_ns = bis_now_ns();
    return 0;
}

static Result f_stall_in(void) {
    g_in_stalled = true;
    (void)send_frame('S', NULL, 0);
    return 0;
}

static const UsbHwOps g_ops = {
    .open = f_open,
    .close = f_close,
    .poll_state = f_poll_state,
    .rx_ensure_posted = f_rx_ensure_posted,
    .rx_try_reap = f_rx_try_reap,
    .rx_wait = f_rx_wait,
    .rx_cancel = f_rx_cancel,
    .tx_transfer = f_tx_transfer,
    .stall_in = f_stall_in,
};

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 3) {
        fprintf(stderr, "usage: test_usb <port> [drop-after=N] [stale-before-sync=N] [mps=64|512|1024] "
                        "<id>=<file>:<size>:<seed> ...\n");
        return 2;
    }
    const int port = atoi(argv[1]);
    shim_init("/nonexistent");
    for (int i = 2; i < argc; i++) {
        unsigned id;
        char file[600];
        unsigned long long size, seed;
        if (strncmp(argv[i], "drop-after=", 11) == 0) {
            g_drop_after = (size_t)strtoull(argv[i] + 11, NULL, 0);
            continue;
        }
        if (strncmp(argv[i], "stale-before-sync=", 18) == 0) {
            g_stale_bytes = (size_t)strtoull(argv[i] + 18, NULL, 0);
            continue;
        }
        if (strncmp(argv[i], "mps=", 4) == 0) {
            const int mps = atoi(argv[i] + 4);
            if (mps == 64) g_speed = UsbLinkSpeed_Full;
            else if (mps == 1024) g_speed = UsbLinkSpeed_Super;
            else g_speed = UsbLinkSpeed_High;
            continue;
        }
        if (sscanf(argv[i], "%u=%599[^:]:%llu:%llu", &id, file, &size, &seed) != 4) {
            fprintf(stderr, "bad argument: %s\n", argv[i]);
            return 2;
        }
        shim_make_image(file, (s64)size, seed, NULL, 0);
        shim_storage_set(id, file);
    }

    BisTable t;
    bis_scan(&t);

    const int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return 1;
    const int yes = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u16)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(lfd, (struct sockaddr*)&addr, sizeof addr) != 0 || listen(lfd, 4) != 0) return 1;
    printf("listening on %d\n", port);
    fflush(stdout);

    usb_set_hw_ops(&g_ops);
    if (R_FAILED(usb_open(UsbMode_Raw))) return 1;

    for (;;) {
        const int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        g_fd = cfd;
        g_client_gone = false;
        g_in_stalled = false;
        g_rx_head = g_rx_tail = 0;

        while (!g_client_gone) {
            UsbConn c;
            if (!usb_accept(&c)) {
                if (pump_incoming(10) < 0) break;
                continue;
            }
            BisServeResult r;
            bis_serve(&c.link, &t, NULL, &r);
            const bool aborted = (r.cancelled || R_FAILED(r.rc)) && !r.refused;
            usb_conn_finish(&c, aborted);
            printf("served \"%s\" rc=%08x stage=%s sent=%lld stalled=%d\n",
                   r.request, (unsigned)r.rc, r.stage, (long long)r.sent, aborted ? 1 : 0);
            fflush(stdout);
        }
        close(cfd);
        g_fd = -1;
    }
}
