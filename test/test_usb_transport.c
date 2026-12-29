// Host unit tests for source/usb.c using the UsbHwOps hook.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "usb.h"
#include "bis.h"

static int g_checks, g_failures;

#define CHECK(cond, fmt, ...)                                                                      \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            fprintf(stderr, "  FAIL %s:%d: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__);         \
        }                                                                                          \
    } while (0)

// ---------------------------------------------------------------------------------------------
// Fake USB hardware backend
// ---------------------------------------------------------------------------------------------

typedef struct {
    bool is_open;
    UsbMode mode;
    int open_calls;
    int close_calls;
    int raw_state;
    bool configured;
    UsbLinkSpeed speed;
    int stall_calls;

    // Scripted RX packets
    u8 rx_pkts[16][USB_RX_BUF_SIZE];
    size_t rx_pkt_len[16];
    int rx_head, rx_tail;
    int rx_wait_timeouts;
    bool rx_disconnect_next;
    int rx_cancel_calls;

    // TX capture and fault injection
    u8 tx_data[256 * 1024];
    size_t tx_len;
    int tx_calls;
    int tx_zlp_calls;
    void* tx_ptrs[32];
    size_t tx_sizes[32];
    int tx_rec_n;
    int tx_wait_idle_polls;
    bool tx_disconnect_next;
    u8 tx_interrupt[USB_RX_BUF_SIZE];
    size_t tx_interrupt_len;

    // SetZlt tracking
    bool zlt_fail;
    int zlt_calls;
    bool zlt_history[8];
    int zlt_hist_n;

    // Low-level bulk mock
    Result bulk_read_rc;
    u32 bulk_read_got;
    bool bulk_read_ready;
    u32 bulk_write_urb;
    u32 bulk_write_last_size;
} FakeUsb;

static FakeUsb g_hw;

static void hw_reset(void) {
    memset(&g_hw, 0, sizeof g_hw);
    g_hw.raw_state = 5;
    g_hw.configured = true;
    g_hw.speed = UsbLinkSpeed_High;
}

static void push_rx(const void* data, size_t len) {
    CHECK(g_hw.rx_tail < 16, "rx queue overflow");
    if (len > 0) memcpy(g_hw.rx_pkts[g_hw.rx_tail], data, len);
    g_hw.rx_pkt_len[g_hw.rx_tail] = len;
    g_hw.rx_tail++;
}

static Result f_open(UsbMode mode) {
    g_hw.is_open = true;
    g_hw.mode = mode;
    g_hw.open_calls++;
    return 0;
}

static void f_close(void) {
    g_hw.is_open = false;
    g_hw.mode = UsbMode_Off;
    g_hw.close_calls++;
}

static bool f_poll_state(int* raw_state_out, UsbLinkSpeed* speed_out) {
    if (raw_state_out) *raw_state_out = g_hw.raw_state;
    if (speed_out) *speed_out = g_hw.configured ? g_hw.speed : UsbLinkSpeed_None;
    return g_hw.configured;
}

static Result f_rx_ensure_posted(void) { return 0; }

static int f_rx_try_reap(u8* dst, size_t cap, size_t* got_out) {
    if (g_hw.rx_head >= g_hw.rx_tail) return 0;
    size_t n = g_hw.rx_pkt_len[g_hw.rx_head];
    if (n > cap) n = cap;
    if (n > 0) memcpy(dst, g_hw.rx_pkts[g_hw.rx_head], n);
    g_hw.rx_head++;
    *got_out = n;
    return 1;
}

static int f_rx_wait(u64 wait_ns, u8* dst, size_t cap, size_t* got_out, bool* disconnected_out) {
    if (disconnected_out) *disconnected_out = false;
    if (g_hw.rx_disconnect_next) {
        g_hw.rx_disconnect_next = false;
        g_hw.configured = false;
        if (disconnected_out) *disconnected_out = true;
        return -1;
    }
    if (g_hw.rx_wait_timeouts > 0) {
        g_hw.rx_wait_timeouts--;
        shim_advance_ns(wait_ns);
        return 0;
    }
    return f_rx_try_reap(dst, cap, got_out);
}

static void f_rx_cancel(void) { g_hw.rx_cancel_calls++; }

static Result f_tx_transfer(void* aligned_buf, size_t len, size_t* sent_out,
                            bool (*idle)(void* user, u64 idle_ns), void* idle_user,
                            u64* progress_ns, u8* interrupt_buf, size_t interrupt_cap,
                            size_t* interrupt_len_out, bool* disconnected_out) {
    CHECK((((uintptr_t)aligned_buf) & 0xfffu) == 0, "TX buffer %p is not 4 KiB aligned", aligned_buf);
    *sent_out = 0;
    *interrupt_len_out = 0;
    *disconnected_out = false;

    while (g_hw.tx_wait_idle_polls > 0) {
        g_hw.tx_wait_idle_polls--;
        shim_advance_ns(1000000000ULL);
        if (idle && !idle(idle_user, bis_now_ns() - *progress_ns)) return NBE_RC_USB;
    }
    if (g_hw.tx_disconnect_next) {
        g_hw.tx_disconnect_next = false;
        g_hw.configured = false;
        *disconnected_out = true;
        return NBE_RC_USB;
    }
    if (g_hw.tx_interrupt_len > 0) {
        size_t n = g_hw.tx_interrupt_len;
        if (n > interrupt_cap) n = interrupt_cap;
        memcpy(interrupt_buf, g_hw.tx_interrupt, n);
        *interrupt_len_out = n;
        g_hw.tx_interrupt_len = 0;
        return NBE_RC_USB;
    }

    g_hw.tx_calls++;
    if (g_hw.tx_rec_n < 32) {
        g_hw.tx_ptrs[g_hw.tx_rec_n] = aligned_buf;
        g_hw.tx_sizes[g_hw.tx_rec_n] = len;
        g_hw.tx_rec_n++;
    }
    if (len == 0) g_hw.tx_zlp_calls++;
    else if (g_hw.tx_len + len <= sizeof g_hw.tx_data) {
        memcpy(g_hw.tx_data + g_hw.tx_len, aligned_buf, len);
        g_hw.tx_len += len;
    }
    *sent_out = len;
    *progress_ns = bis_now_ns();
    return 0;
}

static Result f_stall_in(void) {
    g_hw.stall_calls++;
    return 0;
}

static Result f_bulk_read_post(void* aligned_buf, u32 size, u32* urb) {
    CHECK((((uintptr_t)aligned_buf) & 0xfffu) == 0, "bulk_read buf not 4 KiB aligned");
    (void)size;
    *urb = 1;
    return 0;
}

static bool f_bulk_read_poll(u32 urb, u64 timeout_ns, Result* rc_out, u32* got_out) {
    (void)urb;
    (void)timeout_ns;
    if (!g_hw.bulk_read_ready) return false;
    g_hw.bulk_read_ready = false;
    *rc_out = g_hw.bulk_read_rc;
    *got_out = g_hw.bulk_read_got;
    return true;
}

static Result f_bulk_read_wait(u32 urb, u32* got_out) {
    (void)urb;
    *got_out = g_hw.bulk_read_got;
    return g_hw.bulk_read_rc;
}

static void f_bulk_read_cancel(void) { g_hw.rx_cancel_calls++; }

static Result f_bulk_write_post(void* aligned_buf, u32 size, u32* urb) {
    CHECK((((uintptr_t)aligned_buf) & 0xfffu) == 0, "bulk_write buf not 4 KiB aligned");
    g_hw.bulk_write_last_size = size;
    *urb = ++g_hw.bulk_write_urb;
    if (size == 0) g_hw.tx_zlp_calls++;
    else g_hw.tx_calls++;
    return 0;
}

static Result f_bulk_write_wait(u32 urb, u32* got_out) {
    (void)urb;
    *got_out = g_hw.bulk_write_last_size;
    return 0;
}

#ifndef Module_Libnx_Shim
#define Module_Libnx_Shim 345
#endif

static Result f_set_zlt(bool enable) {
    if (g_hw.zlt_fail) return MAKERESULT(Module_Libnx_Shim, 1);
    if (g_hw.zlt_hist_n < 8) g_hw.zlt_history[g_hw.zlt_hist_n++] = enable;
    g_hw.zlt_calls++;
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
    .bulk_read_post = f_bulk_read_post,
    .bulk_read_poll = f_bulk_read_poll,
    .bulk_read_wait = f_bulk_read_wait,
    .bulk_read_cancel = f_bulk_read_cancel,
    .bulk_write_post = f_bulk_write_post,
    .bulk_write_wait = f_bulk_write_wait,
    .set_zlt = f_set_zlt,
};

// ---------------------------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------------------------

static void test_lifecycle_and_speed(void) {
    hw_reset();
    usb_set_hw_ops(&g_ops);

    CHECK(usb_mode() == UsbMode_Off, "initial mode is not Off");
    CHECK(strcmp(usb_speed_short(UsbMode_Off, UsbLinkSpeed_None), "OFF") == 0, "short OFF");
    CHECK(strcmp(usb_speed_short(UsbMode_Mtp, UsbLinkSpeed_None), "WAIT") == 0, "MTP WAIT");
    CHECK(strcmp(usb_speed_short(UsbMode_Mtp, UsbLinkSpeed_Full), "MTP1") == 0, "MTP1");
    CHECK(strcmp(usb_speed_short(UsbMode_Mtp, UsbLinkSpeed_High), "MTP2") == 0, "MTP2");
    CHECK(strcmp(usb_speed_short(UsbMode_Mtp, UsbLinkSpeed_Super), "MTP3") == 0, "MTP3");
    CHECK(strcmp(usb_speed_short(UsbMode_Raw, UsbLinkSpeed_Super), "USB3") == 0, "USB3");
    CHECK(strcmp(usb_speed_short(UsbMode_Raw, UsbLinkSpeed_High), "USB2") == 0, "USB2");
    CHECK(strcmp(usb_speed_short(UsbMode_Raw, UsbLinkSpeed_Full), "USB1") == 0, "USB1");

    CHECK(R_SUCCEEDED(usb_open(UsbMode_Mtp)), "usb_open MTP failed");
    CHECK(usb_mode() == UsbMode_Mtp && usb_is_configured(), "MTP not configured");
    g_hw.speed = UsbLinkSpeed_Super;
    CHECK(usb_packet_size() == 1024, "SuperSpeed packet size != 1024");
    g_hw.speed = UsbLinkSpeed_Full;
    CHECK(usb_packet_size() == 64, "Full Speed packet size != 64");
    g_hw.speed = UsbLinkSpeed_High;
    CHECK(usb_packet_size() == 512, "High Speed packet size != 512");

    // Switching modes closes the previous mode first.
    CHECK(R_SUCCEEDED(usb_open(UsbMode_Raw)), "switch to Raw failed");
    CHECK(g_hw.open_calls == 2 && g_hw.close_calls == 1, "mode switch did not close previous");

    // Detach restart triggers ONLY on non-detached -> detached transition.
    Result rrc = 0;
    CHECK(!usb_poll_detach_restart(&rrc), "configured state should not restart");
    g_hw.configured = false;
    g_hw.raw_state = 0;
    CHECK(usb_poll_detach_restart(&rrc), "transition to detached should restart");
    CHECK(R_SUCCEEDED(rrc) && g_hw.open_calls == 3 && g_hw.close_calls == 2, "restart counts wrong");
    CHECK(!usb_poll_detach_restart(&rrc), "staying detached must not loop restarts");

    // SetZlt happy path and fallback to explicit 0-byte ZLP.
    u8 aligned[0x1000] __attribute__((aligned(0x1000)));
    memset(aligned, 0x55, sizeof aligned);
    CHECK(R_SUCCEEDED(usb_bulk_write_last(aligned, 512, true)), "SetZlt write_last failed");
    CHECK(g_hw.zlt_hist_n == 2 && g_hw.zlt_history[0] && !g_hw.zlt_history[1],
          "SetZlt not toggled true->false");
    CHECK(g_hw.tx_zlp_calls == 0, "unexpected explicit ZLP when SetZlt succeeded");

    g_hw.zlt_fail = true;
    CHECK(R_SUCCEEDED(usb_bulk_write_last(aligned, 512, true)), "ZLP fallback failed");
    CHECK(g_hw.tx_zlp_calls == 1, "expected explicit ZLP after SetZlt failure");

    // Low-level bulk_read_poll
    g_hw.bulk_read_ready = true;
    g_hw.bulk_read_got = 12;
    g_hw.bulk_read_rc = 0;
    Result prc = 99;
    u32 got = 0;
    CHECK(usb_bulk_read_poll(1, 0, &prc, &got) && prc == 0 && got == 12, "bulk_read_poll failed");

    usb_close();
    CHECK(usb_mode() == UsbMode_Off, "mode not Off after close");
}

static void test_tx_alignment_and_zlp(void) {
    hw_reset();
    usb_set_hw_ops(&g_ops);
    CHECK(R_SUCCEEDED(usb_open(UsbMode_Raw)), "open failed");

    // Aligned >= 4 KiB buffer is passed zero-copy.
    static u8 big[0x2000 + 100] __attribute__((aligned(0x1000)));
    memset(big, 0xAB, sizeof big);
    push_rx("PING\n", 5);
    UsbConn c;
    CHECK(usb_accept(&c), "accept failed");
    CHECK(R_SUCCEEDED(c.link.send_all(c.link.user, big, sizeof big)), "send big failed");
    CHECK(g_hw.tx_rec_n == 2, "expected 2 pieces (8192 aligned + 100 bounce), got %d", g_hw.tx_rec_n);
    CHECK(g_hw.tx_ptrs[0] == big && g_hw.tx_sizes[0] == 0x2000, "first piece was not zero-copy");
    CHECK(g_hw.tx_ptrs[1] != big + 0x2000 && g_hw.tx_sizes[1] == 100, "tail did not use bounce");
    CHECK(g_hw.tx_zlp_calls == 0, "non-multiple should not send ZLP");

    // Unaligned small buffer uses bounce; exact multiples of 64/512/1024 send ZLP.
    u8 unaligned[1025];
    memset(unaligned, 0xCD, sizeof unaligned);
    g_hw.tx_rec_n = g_hw.tx_zlp_calls = 0;
    g_hw.speed = UsbLinkSpeed_Full;
    CHECK(R_SUCCEEDED(c.link.send_all(c.link.user, unaligned + 1, 64)), "send 64 failed");
    CHECK(g_hw.tx_zlp_calls == 1, "Full Speed 64-byte send missing ZLP");

    g_hw.tx_zlp_calls = 0;
    g_hw.speed = UsbLinkSpeed_High;
    CHECK(R_SUCCEEDED(c.link.send_all(c.link.user, unaligned + 1, 512)), "send 512 failed");
    CHECK(g_hw.tx_zlp_calls == 1, "High Speed 512-byte send missing ZLP");

    g_hw.tx_zlp_calls = 0;
    g_hw.speed = UsbLinkSpeed_Super;
    CHECK(R_SUCCEEDED(c.link.send_all(c.link.user, unaligned + 1, 1024)), "send 1024 failed");
    CHECK(g_hw.tx_zlp_calls == 1, "SuperSpeed 1024-byte send missing ZLP");

    usb_close();
}

static void test_framing_sync_and_boundaries(void) {
    hw_reset();
    usb_set_hw_ops(&g_ops);
    CHECK(R_SUCCEEDED(usb_open(UsbMode_Raw)), "open failed");

    // SYNC + PING + pipelined second line in one packet, with CRLF and a preceding ZLP packet.
    const char* req = USB_SYNC_PREFIX "deadbeef01234567\r\nPING\r\nLIST\n";
    push_rx(NULL, 0); // ignored on accept
    push_rx(req, strlen(req));
    UsbConn c;
    CHECK(!usb_accept(&c), "0-byte ZLP must not accept");
    CHECK(usb_accept(&c), "accept after ZLP failed");

    char line[256];
    CHECK(c.link.recv_line(c.link.user, line, sizeof line) == 1, "first line failed");
    CHECK(strcmp(line, "PING") == 0, "got '%s', wanted PING", line);
    const char* expect_ok = USB_SYNC_REPLY "deadbeef01234567\n";
    CHECK(g_hw.tx_len == strlen(expect_ok) && memcmp(g_hw.tx_data, expect_ok, g_hw.tx_len) == 0,
          "wrong SYNC reply");

    // Pipelined line still in rx_buf is returned before EOF.
    CHECK(c.link.recv_line(c.link.user, line, sizeof line) == 1 && strcmp(line, "LIST") == 0,
          "pipelined LIST failed");
    // Now rx_buf is empty after serving a request -> clean EOF (0).
    CHECK(c.link.recv_line(c.link.user, line, sizeof line) == 0, "expected clean EOF after request");

    // Overlong line returns -1.
    char tiny[4];
    push_rx("abcdef\n", 7);
    CHECK(usb_accept(&c), "accept overlong failed");
    CHECK(c.link.recv_line(c.link.user, tiny, sizeof tiny) == -1, "overlong line did not fail");

    usb_close();
}

static int g_idle_calls;
static int g_idle_limit;
static bool idle_cb(void* user, u64 idle_ns) {
    (void)user;
    (void)idle_ns;
    g_idle_calls++;
    return g_idle_calls < g_idle_limit;
}

static void test_interrupt_abort_stall_and_idle(void) {
    hw_reset();
    shim_set_virtual_time(1);
    usb_set_hw_ops(&g_ops);
    CHECK(R_SUCCEEDED(usb_open(UsbMode_Raw)), "open failed");

    // Mid-send interruption stashes packet for the next usb_accept() and suppresses stall.
    push_rx("READ 30 0 65536\n", 16);
    UsbConn c;
    CHECK(usb_accept(&c), "accept failed");
    const char* intr = USB_SYNC_PREFIX "cafebabe\nPING\n";
    memcpy(g_hw.tx_interrupt, intr, strlen(intr));
    g_hw.tx_interrupt_len = strlen(intr);
    CHECK(R_FAILED(c.link.send_all(c.link.user, "OK 0 1 1\n", 9)), "send should fail on interrupt");
    CHECK(c.interrupted && !c.disconnected, "interrupted flag wrong");
    usb_conn_finish(&c, true);
    CHECK(g_hw.stall_calls == 0, "interrupted connection must not stall ep_in");

    // Next usb_accept() immediately hands back the stashed SYNC+PING.
    CHECK(usb_accept(&c), "stashed interrupt packet not accepted");
    char line[128];
    CHECK(c.link.recv_line(c.link.user, line, sizeof line) == 1 && strcmp(line, "PING") == 0,
          "stashed PING not parsed");

    // Normal abort (no disconnect, no interrupt) stalls Bulk IN.
    usb_conn_finish(&c, true);
    CHECK(g_hw.stall_calls == 1, "aborted connection must stall ep_in");

    // usb_conn_check_abort detects incoming packet and disconnect.
    push_rx("X", 1);
    CHECK(usb_conn_check_abort(&c) && c.interrupted, "check_abort missed incoming packet");
    push_rx("PING\n", 5);
    CHECK(usb_accept(&c), "accept before disconnect check failed");
    g_hw.configured = false;
    CHECK(usb_conn_check_abort(&c) && c.disconnected, "check_abort missed disconnect");
    usb_conn_finish(&c, true);
    CHECK(g_hw.stall_calls == 1, "disconnected connection must not stall ep_in");

    // Idle callback aborts stalled RX wait and cancels ep_out.
    g_hw.configured = true;
    g_hw.rx_head = g_hw.rx_tail = 0;
    push_rx(USB_SYNC_PREFIX "1111\n", strlen(USB_SYNC_PREFIX "1111\n"));
    CHECK(usb_accept(&c), "accept for idle test failed");
    usb_conn_set_idle(&c, idle_cb, NULL);
    g_idle_calls = 0;
    g_idle_limit = 2;
    g_hw.rx_wait_timeouts = 5;
    CHECK(c.link.recv_line(c.link.user, line, sizeof line) == -1, "idle abort did not fail recv");
    CHECK(g_idle_calls == 2 && g_hw.rx_cancel_calls == 1, "idle/cancel counts wrong");

    // Idle callback aborts stalled TX wait.
    g_idle_calls = 0;
    g_idle_limit = 2;
    g_hw.tx_wait_idle_polls = 5;
    CHECK(R_FAILED(c.link.send_all(c.link.user, "hello\n", 6)), "idle abort did not fail send");
    CHECK(g_idle_calls == 2, "TX idle count wrong");

    usb_close();
}

int main(void) {
    printf("lifecycle & speed: "); test_lifecycle_and_speed(); printf("ok\n");
    printf("tx align & ZLP:    "); test_tx_alignment_and_zlp(); printf("ok\n");
    printf("framing & sync:    "); test_framing_sync_and_boundaries(); printf("ok\n");
    printf("abort/stall/idle:  "); test_interrupt_abort_stall_and_idle(); printf("ok\n");
    printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
