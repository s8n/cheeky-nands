// Stand-in for source/usb.c and source/mtp.c in scripted UI runs (test/ui_test.sh).
#include <stdio.h>
#include <string.h>
#include "usb.h"
#include "mtp.h"
#include "ui_shim.h"

#define STEP_NS 1000000000ULL

static UsbMode g_mode = UsbMode_Off;
static UsbLinkSpeed g_speed = UsbLinkSpeed_None;
static bool g_configured;
static Result g_open_rc;
static char g_requests[16][96];
static int g_req_n, g_req_i;
static int g_silent_before;
static u64 g_silence;
static bool g_disconnect_on_send;
static bool g_interrupt_on_send;
static int g_call;
static int g_mtp_steps;
static bool g_served_one;
static bool g_disconnected;
static bool g_interrupted;

void ui_usb_reset(void) {
    g_mode = UsbMode_Off;
    g_speed = UsbLinkSpeed_None;
    g_configured = false;
    g_open_rc = 0;
    g_req_n = g_req_i = 0;
    g_silent_before = 0;
    g_silence = 0;
    g_disconnect_on_send = false;
    g_interrupt_on_send = false;
    g_call = 0;
    g_mtp_steps = 0;
    g_served_one = false;
    g_disconnected = false;
    g_interrupted = false;
}

void ui_usb_set_open_rc(Result rc) { g_open_rc = rc; }
void ui_usb_set_link(bool configured, int speed) {
    g_configured = configured;
    g_speed = configured ? (UsbLinkSpeed)speed : UsbLinkSpeed_None;
}
void ui_usb_request(const char* line) {
    if (g_req_n < 16) snprintf(g_requests[g_req_n++], sizeof g_requests[0], "%s", line);
}
void ui_usb_silent(int before_call, int seconds) {
    g_silent_before = before_call;
    g_silence = (u64)seconds * STEP_NS;
}
void ui_usb_disconnect_on_send(bool yes) { g_disconnect_on_send = yes; }
void ui_usb_interrupt_on_send(bool yes) { g_interrupt_on_send = yes; }
int ui_usb_mtp_steps(void) { return g_mtp_steps; }

Result usb_open(UsbMode mode) {
    if (R_FAILED(g_open_rc)) return g_open_rc;
    g_mode = mode;
    return 0;
}

void usb_close(void) { g_mode = UsbMode_Off; }
UsbMode usb_mode(void) { return g_mode; }
bool usb_is_configured(void) { return g_mode != UsbMode_Off && g_configured; }
int usb_raw_state(void) { return g_mode == UsbMode_Off ? -1 : (g_configured ? 5 : 0); }
UsbLinkSpeed usb_speed(void) { return usb_is_configured() ? g_speed : UsbLinkSpeed_None; }
u32 usb_packet_size(void) {
    switch (usb_speed()) {
    case UsbLinkSpeed_Super: return 1024;
    case UsbLinkSpeed_Full:  return 64;
    default:                 return 512;
    }
}
const char* usb_speed_short(UsbMode mode, UsbLinkSpeed s) {
    if (mode == UsbMode_Off) return "OFF";
    if (mode == UsbMode_Mtp) {
        if (s == UsbLinkSpeed_Super) return "MTP3";
        if (s == UsbLinkSpeed_High)  return "MTP2";
        if (s == UsbLinkSpeed_Full)  return "MTP1";
        return "WAIT";
    }
    if (s == UsbLinkSpeed_Super) return "USB3";
    if (s == UsbLinkSpeed_High)  return "USB2";
    if (s == UsbLinkSpeed_Full)  return "USB1";
    return "WAIT";
}
const char* usb_speed_name(UsbLinkSpeed s) {
    switch (s) {
    case UsbLinkSpeed_Super: return "USB 3.0 SuperSpeed";
    case UsbLinkSpeed_High:  return "USB 2.0 High Speed";
    case UsbLinkSpeed_Full:  return "USB 1.1 Full Speed";
    default:                 return "USB";
    }
}
bool usb_poll_detach_restart(Result* rc_out) {
    if (rc_out) *rc_out = 0;
    return false;
}

static bool silence_first(UsbConn* c) {
    g_call++;
    if (g_call != g_silent_before) return true;
    g_silent_before = 0;
    if (!c->idle) return true;
    for (u64 t = STEP_NS; t <= g_silence; t += STEP_NS)
        if (!c->idle(c->idle_user, t)) return false;
    return true;
}

static Result stub_send(void* user, const void* data, size_t len) {
    (void)data; (void)len;
    UsbConn* c = user;
    if (!silence_first(c)) return NBE_RC_USB;
    if (g_disconnect_on_send) {
        g_disconnect_on_send = false;
        g_configured = false;
        c->disconnected = g_disconnected = true;
        return NBE_RC_USB;
    }
    if (g_interrupt_on_send) {
        g_interrupt_on_send = false;
        c->interrupted = g_interrupted = true;
        return NBE_RC_USB;
    }
    return 0;
}

static int stub_recv(void* user, char* line, size_t cap) {
    UsbConn* c = user;
    if (g_served_one) return 0;
    if (g_req_i >= g_req_n) return 0;
    if (!silence_first(c)) return -1;
    if (g_requests[g_req_i][0] == '\0') {
        g_req_i++;
        return 0;
    }
    snprintf(line, cap, "%s", g_requests[g_req_i++]);
    g_served_one = true;
    return 1;
}

bool usb_accept(UsbConn* c) {
    if (g_mode != UsbMode_Raw || !g_configured || g_req_i >= g_req_n) return false;
    memset(c, 0, sizeof *c);
    c->link.user = c;
    c->link.send_all = stub_send;
    c->link.recv_line = stub_recv;
    g_call = 0;
    g_served_one = false;
    g_disconnected = false;
    g_interrupted = false;
    return true;
}

void usb_conn_set_idle(UsbConn* c, bool (*idle)(void* user, u64 idle_ns), void* user) {
    c->idle = idle;
    c->idle_user = user;
}

bool usb_conn_check_abort(UsbConn* c) {
    (void)c;
    return false;
}

void usb_conn_finish(UsbConn* c, bool aborted) {
    (void)c; (void)aborted;
}

bool mtp_init(const BisTable* table, const MtpCallbacks* cb) { (void)table; (void)cb; return true; }
void mtp_rebuild(const BisTable* table) { (void)table; }
void mtp_reset(void) {}
void mtp_exit(void) {}
bool mtp_step(void) { g_mtp_steps++; return false; }
bool mtp_handle(const u8* data, u32 len) { (void)data; (void)len; return true; }
