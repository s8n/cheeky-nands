#include "usb.h"
#include <stdio.h>
#include <string.h>

#define USB_TX_PIECE       (256ULL * 1024) // zero-copy bulk IN chunk (multiple of 0x1000)
#define USB_TX_BOUNCE_SIZE (64ULL * 1024)  // aligned bounce buffer for unaligned/small sends
#define USB_ZLP_BUF_SIZE   0x1000U
#define USB_CANCEL_WAIT_NS 500000000ULL
#define USB_BULK_SLICE_NS  250000000ULL
#define USB_STATE_DETACHED 0
#define USB_STATE_CONFIGURED 5

static UsbMode g_mode = UsbMode_Off;
static UsbLinkSpeed g_speed = UsbLinkSpeed_None;
static int g_last_state = -1;
static bool g_zlt_works = true;
static bool (*g_wait_hook)(void* user);
static void* g_wait_hook_user;

static u8 g_tx_bounce[USB_TX_BOUNCE_SIZE] __attribute__((aligned(0x1000)));
static u8 g_zlp_buf[USB_ZLP_BUF_SIZE] __attribute__((aligned(0x1000)));
static u8 g_pending[USB_RX_BUF_SIZE];
static size_t g_pending_len;

#ifndef NBE_HOST_TEST
// ---------------------------------------------------------------------------------------------
// Console hardware backend (usb:ds via libounce on Switch 2 / libnx on Switch 1)
// ---------------------------------------------------------------------------------------------

static UsbDsInterface* g_intf;
static UsbDsEndpoint* g_ep_in;
static UsbDsEndpoint* g_ep_out;
static UsbDsEndpoint* g_ep_intr;
static bool g_up;
static bool g_rx_posted;
static u32 g_rx_urb;
static u8 g_rx_dma[USB_RX_BUF_SIZE] __attribute__((aligned(0x1000)));

static bool is_timeout(Result rc) {
    return R_MODULE(rc) == Module_Kernel && R_DESCRIPTION(rc) == KernelError_TimedOut;
}

static bool is_not_found(Result rc) {
    return rc == MAKERESULT(Module_Libnx, LibnxError_NotFound);
}

static UsbLinkSpeed convert_speed(UsbDeviceSpeed s) {
    switch (s) {
    case UsbDeviceSpeed_Full:  return UsbLinkSpeed_Full;
    case UsbDeviceSpeed_High:  return UsbLinkSpeed_High;
    case UsbDeviceSpeed_Super: return UsbLinkSpeed_Super;
    default:                   return UsbLinkSpeed_None;
    }
}

static bool hw_poll_state(int* raw_state_out, UsbLinkSpeed* speed_out) {
    UsbState st = UsbState_Detached;
    if (!g_up || R_FAILED(usbDsGetState(&st))) {
        if (raw_state_out) *raw_state_out = -1;
        if (speed_out) *speed_out = UsbLinkSpeed_None;
        return false;
    }
    if (raw_state_out) *raw_state_out = (int)st;
    if (st == UsbState_Configured) {
        UsbDeviceSpeed ds = UsbDeviceSpeed_High;
        if (R_FAILED(usbDsGetSpeed(&ds))) ds = UsbDeviceSpeed_High;
        if (speed_out) *speed_out = convert_speed(ds);
        return true;
    }
    if (speed_out) *speed_out = UsbLinkSpeed_None;
    return false;
}

// Clear the endpoint completion event and pull the report entry for `urb`.
// LibnxError_NotFound means the event fired for an older (e.g. cancelled) transfer.
static Result hw_report(UsbDsEndpoint* ep, u32 urb, u32* got_out) {
    UsbDsReportData rep;
    eventClear(&ep->CompletionEvent);
    Result rc = usbDsEndpoint_GetReportData(ep, &rep);
    if (R_FAILED(rc)) return rc;
    u32 n = 0;
    rc = usbDsParseReportData(&rep, urb, NULL, &n);
    if (got_out) *got_out = n;
    return rc;
}

static void hw_cancel_ep(UsbDsEndpoint* ep, bool* posted) {
    if (!ep) return;
    if (posted && !*posted) return;
    (void)usbDsEndpoint_Cancel(ep);
    if (R_SUCCEEDED(eventWait(&ep->CompletionEvent, USB_CANCEL_WAIT_NS))) {
        eventClear(&ep->CompletionEvent);
        UsbDsReportData rep;
        (void)usbDsEndpoint_GetReportData(ep, &rep);
    }
    if (posted) *posted = false;
}

static Result append_speed_config(UsbDeviceSpeed speed, const struct usb_interface_descriptor* intf,
                                  const struct usb_endpoint_descriptor* eps, int num_eps,
                                  const struct usb_ss_endpoint_companion_descriptor* comp) {
    Result rc = usbDsInterface_AppendConfigurationData(g_intf, speed, intf, USB_DT_INTERFACE_SIZE);
    if (R_FAILED(rc)) return rc;
    for (int i = 0; i < num_eps; i++) {
        rc = usbDsInterface_AppendConfigurationData(g_intf, speed, &eps[i], USB_DT_ENDPOINT_SIZE);
        if (R_FAILED(rc)) return rc;
        if (comp) {
            rc = usbDsInterface_AppendConfigurationData(g_intf, speed, &comp[i],
                                                        USB_DT_SS_ENDPOINT_COMPANION_SIZE);
            if (R_FAILED(rc)) return rc;
        }
    }
    return 0;
}

static Result hw_open_inner(UsbMode mode) {
    if (!hosversionAtLeast(5, 0, 0))
        return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);

    Result rc = usbDsInitialize();
    if (R_FAILED(rc)) return rc;

    const bool mtp = (mode == UsbMode_Mtp);
    static const u16 langs[1] = { 0x0409 };
    u8 i_mfg = 0, i_prod = 0, i_serial = 0, i_intf = 0;

    rc = usbDsAddUsbLanguageStringDescriptor(NULL, langs, 1);
    if (R_SUCCEEDED(rc)) rc = usbDsAddUsbStringDescriptor(&i_mfg, "Nintendo");
    if (R_SUCCEEDED(rc))
        rc = usbDsAddUsbStringDescriptor(&i_prod, mtp ? "Nintendo Switch 2" : "cheeky-nands");
    if (R_SUCCEEDED(rc)) rc = usbDsAddUsbStringDescriptor(&i_serial, "cheeky-nands");
    if (R_SUCCEEDED(rc)) rc = usbDsAddUsbStringDescriptor(&i_intf, mtp ? "MTP" : "Bulk");
    if (R_FAILED(rc)) return rc;

    // 22-byte BOS descriptor (fits within Switch 2's 0x20-byte limit).
    static const u8 bos[0x16] = {
        0x05, USB_DT_BOS, 0x16, 0x00, 0x02,
        0x07, USB_DT_DEVICE_CAPABILITY, 0x02, 0x02, 0x00, 0x00, 0x00,
        0x0A, USB_DT_DEVICE_CAPABILITY, 0x03, 0x00, 0x0E, 0x00, 0x03, 0x00, 0x00, 0x00,
    };

    struct usb_device_descriptor dev = {
        .bLength = USB_DT_DEVICE_SIZE,
        .bDescriptorType = USB_DT_DEVICE,
        .bcdUSB = 0x0210,
        .bMaxPacketSize0 = 0x40,
        .idVendor = mtp ? NBE_USB_MTP_VID : NBE_USB_RAW_VID,
        .idProduct = mtp ? NBE_USB_MTP_PID : NBE_USB_RAW_PID,
        .bcdDevice = 0x0100,
        .iManufacturer = i_mfg,
        .iProduct = i_prod,
        .iSerialNumber = i_serial,
        .bNumConfigurations = 1,
    };
    // High Speed is required; Full and Super Speed are best-effort.
    rc = usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_High, &dev);
    if (R_FAILED(rc)) return rc;
    const bool has_full = R_SUCCEEDED(usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Full, &dev));
    const bool has_bos = R_SUCCEEDED(usbDsSetBinaryObjectStore(bos, sizeof bos));
    bool has_super = false;
    if (has_bos) {
        dev.bcdUSB = 0x0300;
        dev.bMaxPacketSize0 = 0x09;
        has_super = R_SUCCEEDED(usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Super, &dev));
    }

    rc = usbDsRegisterInterface(&g_intf);
    if (R_FAILED(rc)) return rc;
    const u8 num = g_intf->interface_index;
    const int num_eps = mtp ? 3 : 2;

    struct usb_interface_descriptor intf = {
        .bLength = USB_DT_INTERFACE_SIZE,
        .bDescriptorType = USB_DT_INTERFACE,
        .bInterfaceNumber = num,
        .bNumEndpoints = (u8)num_eps,
        .bInterfaceClass = mtp ? USB_CLASS_IMAGE : USB_CLASS_VENDOR_SPEC,
        .bInterfaceSubClass = mtp ? 0x01 : 0xFF,
        .bInterfaceProtocol = mtp ? 0x01 : 0xFF,
        .iInterface = i_intf,
    };
    const u8 addr_in = (u8)(USB_ENDPOINT_IN | (num + 1));
    const u8 addr_out = (u8)(USB_ENDPOINT_OUT | (num + 1));
    const u8 addr_intr = (u8)(USB_ENDPOINT_IN | (num + 2));
    struct usb_endpoint_descriptor eps[3] = {
        { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, addr_in,   USB_TRANSFER_TYPE_BULK,      0x40, 0 },
        { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, addr_out,  USB_TRANSFER_TYPE_BULK,      0x40, 0 },
        { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, addr_intr, USB_TRANSFER_TYPE_INTERRUPT, 0x1C, 6 },
    };
    if (has_full) {
        rc = append_speed_config(UsbDeviceSpeed_Full, &intf, eps, num_eps, NULL);
        if (R_FAILED(rc)) return rc;
    }
    eps[0].wMaxPacketSize = eps[1].wMaxPacketSize = 0x200;
    rc = append_speed_config(UsbDeviceSpeed_High, &intf, eps, num_eps, NULL);
    if (R_FAILED(rc)) return rc;
    if (has_super) {
        eps[0].wMaxPacketSize = eps[1].wMaxPacketSize = 0x400;
        struct usb_ss_endpoint_companion_descriptor comp[3] = {
            { sizeof comp[0], USB_DT_SS_ENDPOINT_COMPANION, 0x0F, 0, 0 },
            { sizeof comp[0], USB_DT_SS_ENDPOINT_COMPANION, 0x0F, 0, 0 },
            { sizeof comp[0], USB_DT_SS_ENDPOINT_COMPANION, 0x00, 0, 0x1C },
        };
        rc = append_speed_config(UsbDeviceSpeed_Super, &intf, eps, num_eps, comp);
        if (R_FAILED(rc)) return rc;
    }

    rc = usbDsInterface_RegisterEndpoint(g_intf, &g_ep_in, addr_in);
    if (R_FAILED(rc)) return rc;
    rc = usbDsInterface_RegisterEndpoint(g_intf, &g_ep_out, addr_out);
    if (R_FAILED(rc)) return rc;
    if (mtp) {
        rc = usbDsInterface_RegisterEndpoint(g_intf, &g_ep_intr, addr_intr);
        if (R_FAILED(rc)) return rc;
    }

    rc = usbDsInterface_EnableInterface(g_intf);
    if (R_FAILED(rc)) return rc;

    // Multi-chunk messages must not get a ZLP after every chunk.
    g_zlt_works = R_SUCCEEDED(usbDsEndpoint_SetZlt(g_ep_in, false));

    return usbDsEnable();
}

static Result hw_open(UsbMode mode) {
    g_up = false;
    g_rx_posted = false;
    g_rx_urb = 0;
    g_intf = NULL;
    g_ep_in = g_ep_out = g_ep_intr = NULL;
    const Result rc = hw_open_inner(mode);
    if (R_FAILED(rc)) {
        usbDsExit();
        g_intf = NULL;
        g_ep_in = g_ep_out = g_ep_intr = NULL;
        return rc;
    }
    g_up = true;
    return 0;
}

static void hw_close(void) {
    if (!g_up) return;
    hw_cancel_ep(g_ep_out, &g_rx_posted);
    usbDsExit();
    g_intf = NULL;
    g_ep_in = g_ep_out = g_ep_intr = NULL;
    g_up = false;
    g_rx_posted = false;
}

static Result hw_rx_ensure_posted(void) {
    if (!g_up || !g_ep_out) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (g_rx_posted) return 0;
    const Result rc = usbDsEndpoint_PostBufferAsync(g_ep_out, g_rx_dma, sizeof g_rx_dma, &g_rx_urb);
    if (R_SUCCEEDED(rc)) g_rx_posted = true;
    return rc;
}

static int hw_rx_try_reap(u8* dst, size_t cap, size_t* got_out) {
    if (!g_rx_posted || !g_ep_out) return 0;
    const Result wrc = eventWait(&g_ep_out->CompletionEvent, 0);
    if (is_timeout(wrc)) return 0;
    if (R_FAILED(wrc)) return -1;
    u32 got = 0;
    const Result rrc = hw_report(g_ep_out, g_rx_urb, &got);
    if (is_not_found(rrc)) return 0;
    g_rx_posted = false;
    if (R_FAILED(rrc)) return -1;
    if (got > cap) got = (u32)cap;
    if (got > 0) memcpy(dst, g_rx_dma, got);
    *got_out = got;
    return 1;
}

static int hw_rx_wait(u64 wait_ns, u8* dst, size_t cap, size_t* got_out, bool* disconnected_out) {
    if (disconnected_out) *disconnected_out = false;
    if (R_FAILED(hw_rx_ensure_posted())) return -1;

    Event* state_ev = usbDsGetStateChangeEvent();
    const u64 deadline = armTicksToNs(armGetSystemTick()) + wait_ns;
    for (;;) {
        const u64 now = armTicksToNs(armGetSystemTick());
        if (now >= deadline) return 0;
        const u64 rem = deadline - now;

        Waiter waiters[2];
        waiters[0] = waiterForEvent(&g_ep_out->CompletionEvent);
        waiters[1] = waiterForEvent(state_ev);
        s32 idx = -1;
        const Result wrc = waitObjects(&idx, waiters, 2, rem);
        if (is_timeout(wrc)) return 0;
        if (R_FAILED(wrc)) return -1;
        if (idx == 1) {
            eventClear(state_ev);
            if (!hw_poll_state(NULL, NULL)) {
                if (disconnected_out) *disconnected_out = true;
                hw_cancel_ep(g_ep_out, &g_rx_posted);
                return -1;
            }
            continue;
        }
        u32 got = 0;
        const Result rrc = hw_report(g_ep_out, g_rx_urb, &got);
        if (is_not_found(rrc)) continue;
        g_rx_posted = false;
        if (R_FAILED(rrc)) return -1;
        if (got > cap) got = (u32)cap;
        if (got > 0) memcpy(dst, g_rx_dma, got);
        *got_out = got;
        return 1;
    }
}

static void hw_rx_cancel(void) {
    hw_cancel_ep(g_ep_out, &g_rx_posted);
}

static Result hw_tx_transfer(void* aligned_buf, size_t len, size_t* sent_out,
                             bool (*idle)(void* user, u64 idle_ns), void* idle_user,
                             u64* progress_ns, u8* interrupt_buf, size_t interrupt_cap,
                             size_t* interrupt_len_out, bool* disconnected_out) {
    if (sent_out) *sent_out = 0;
    if (interrupt_len_out) *interrupt_len_out = 0;
    if (disconnected_out) *disconnected_out = false;
    if (!g_up || !g_ep_in) return NBE_RC_USB;
    if (!hw_poll_state(NULL, NULL)) {
        if (disconnected_out) *disconnected_out = true;
        return NBE_RC_USB;
    }

    u32 urb = 0;
    Result rc = usbDsEndpoint_PostBufferAsync(g_ep_in, aligned_buf, len, &urb);
    if (R_FAILED(rc)) return NBE_RC_USB;

    // Keep Bulk OUT posted so a host Ctrl+C + SYNC wakes us immediately mid-transfer.
    (void)hw_rx_ensure_posted();
    Event* state_ev = usbDsGetStateChangeEvent();

    for (;;) {
        Waiter waiters[3];
        s32 nwait = 0;
        waiters[nwait++] = waiterForEvent(&g_ep_in->CompletionEvent);
        waiters[nwait++] = waiterForEvent(state_ev);
        const bool watching_rx = g_rx_posted && g_ep_out != NULL;
        if (watching_rx) waiters[nwait++] = waiterForEvent(&g_ep_out->CompletionEvent);

        s32 idx = -1;
        const Result wrc = waitObjects(&idx, waiters, nwait, (u64)USB_WAIT_MS * 1000000ULL);
        if (is_timeout(wrc)) {
            if (!hw_poll_state(NULL, NULL)) {
                if (disconnected_out) *disconnected_out = true;
                hw_cancel_ep(g_ep_in, NULL);
                return NBE_RC_USB;
            }
            if (idle && !idle(idle_user, bis_now_ns() - *progress_ns)) {
                hw_cancel_ep(g_ep_in, NULL);
                return NBE_RC_USB;
            }
            continue;
        }
        if (R_FAILED(wrc)) {
            hw_cancel_ep(g_ep_in, NULL);
            return NBE_RC_USB;
        }
        if (idx == 0) {
            u32 got = 0;
            const Result rrc = hw_report(g_ep_in, urb, &got);
            if (is_not_found(rrc)) continue;
            if (R_FAILED(rrc)) return NBE_RC_USB;
            if (sent_out) *sent_out = got;
            *progress_ns = bis_now_ns();
            return 0;
        }
        if (idx == 1) {
            eventClear(state_ev);
            if (!hw_poll_state(NULL, NULL)) {
                if (disconnected_out) *disconnected_out = true;
                hw_cancel_ep(g_ep_in, NULL);
                return NBE_RC_USB;
            }
            continue;
        }
        if (idx == 2) {
            u32 got = 0;
            const Result rrc = hw_report(g_ep_out, g_rx_urb, &got);
            if (is_not_found(rrc)) continue;
            g_rx_posted = false;
            if (R_FAILED(rrc)) continue;
            if (got == 0) {
                (void)hw_rx_ensure_posted();
                continue;
            }
            if (interrupt_buf && interrupt_cap > 0) {
                if (got > interrupt_cap) got = (u32)interrupt_cap;
                memcpy(interrupt_buf, g_rx_dma, got);
                if (interrupt_len_out) *interrupt_len_out = got;
            }
            hw_cancel_ep(g_ep_in, NULL);
            return NBE_RC_USB;
        }
    }
}

static Result hw_stall_in(void) {
    if (!g_up || !g_ep_in) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return usbDsEndpoint_Stall(g_ep_in);
}

static Result hw_bulk_post(UsbDsEndpoint* ep, void* aligned_buf, u32 size, u32* urb) {
    if (!g_up || !ep) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return usbDsEndpoint_PostBufferAsync(ep, aligned_buf, size, urb);
}

static Result hw_bulk_wait(UsbDsEndpoint* ep, u32 urb, u32* got_out) {
    if (!g_up || !ep) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    for (;;) {
        const Result wrc = eventWait(&ep->CompletionEvent, USB_BULK_SLICE_NS);
        if (R_SUCCEEDED(wrc)) {
            const Result rrc = hw_report(ep, urb, got_out);
            if (!is_not_found(rrc)) return rrc;
            continue;
        }
        if (!is_timeout(wrc)) return wrc;
        const bool gone = !hw_poll_state(NULL, NULL);
        const bool cancel = !gone && g_wait_hook && g_wait_hook(g_wait_hook_user);
        if (gone || cancel) {
            hw_cancel_ep(ep, NULL);
            return MAKERESULT(Module_Kernel, KernelError_Cancelled);
        }
    }
}

static Result hw_bulk_read_post(void* aligned_buf, u32 size, u32* urb) {
    return hw_bulk_post(g_ep_out, aligned_buf, size, urb);
}

static bool hw_bulk_read_poll(u32 urb, u64 timeout_ns, Result* rc_out, u32* got_out) {
    if (!g_up || !g_ep_out) {
        *rc_out = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
        return true;
    }
    const Result wrc = eventWait(&g_ep_out->CompletionEvent, timeout_ns);
    if (is_timeout(wrc)) return false;
    if (R_FAILED(wrc)) {
        *rc_out = wrc;
        return true;
    }
    const Result rrc = hw_report(g_ep_out, urb, got_out);
    if (is_not_found(rrc)) return false;
    *rc_out = rrc;
    return true;
}

static Result hw_bulk_read_wait(u32 urb, u32* got_out) {
    return hw_bulk_wait(g_ep_out, urb, got_out);
}

static void hw_bulk_read_cancel(void) {
    hw_cancel_ep(g_ep_out, NULL);
}

static Result hw_bulk_write_post(void* aligned_buf, u32 size, u32* urb) {
    return hw_bulk_post(g_ep_in, aligned_buf, size, urb);
}

static Result hw_bulk_write_wait(u32 urb, u32* got_out) {
    return hw_bulk_wait(g_ep_in, urb, got_out);
}

static Result hw_set_zlt(bool enable) {
    if (!g_up || !g_ep_in) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return usbDsEndpoint_SetZlt(g_ep_in, enable);
}

static const UsbHwOps* hw_ops(void) {
    static const UsbHwOps ops = {
        .open = hw_open,
        .close = hw_close,
        .poll_state = hw_poll_state,
        .rx_ensure_posted = hw_rx_ensure_posted,
        .rx_try_reap = hw_rx_try_reap,
        .rx_wait = hw_rx_wait,
        .rx_cancel = hw_rx_cancel,
        .tx_transfer = hw_tx_transfer,
        .stall_in = hw_stall_in,
        .bulk_read_post = hw_bulk_read_post,
        .bulk_read_poll = hw_bulk_read_poll,
        .bulk_read_wait = hw_bulk_read_wait,
        .bulk_read_cancel = hw_bulk_read_cancel,
        .bulk_write_post = hw_bulk_write_post,
        .bulk_write_wait = hw_bulk_write_wait,
        .set_zlt = hw_set_zlt,
    };
    return &ops;
}
#else
static const UsbHwOps* g_test_ops;

void usb_set_hw_ops(const UsbHwOps* ops) {
    g_test_ops = ops;
}

static const UsbHwOps* hw_ops(void) {
    return g_test_ops;
}
#endif

// ---------------------------------------------------------------------------------------------
// Device lifecycle and state
// ---------------------------------------------------------------------------------------------

Result usb_open(UsbMode mode) {
    if (mode == UsbMode_Off) return 0;
    const UsbHwOps* ops = hw_ops();
    if (!ops || !ops->open) return NBE_RC_USB;
    if (g_mode != UsbMode_Off) usb_close();

    g_pending_len = 0;
    g_speed = UsbLinkSpeed_None;
    g_zlt_works = true;
    const Result rc = ops->open(mode);
    if (R_FAILED(rc)) return rc;

    g_mode = mode;
    int st = -1;
    UsbLinkSpeed sp = UsbLinkSpeed_None;
    if (ops->poll_state && ops->poll_state(&st, &sp)) g_speed = sp;
    g_last_state = st;
    return 0;
}

void usb_close(void) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode != UsbMode_Off && ops && ops->close) ops->close();
    g_mode = UsbMode_Off;
    g_speed = UsbLinkSpeed_None;
    g_last_state = -1;
    g_pending_len = 0;
}

UsbMode usb_mode(void) {
    return g_mode;
}

bool usb_is_configured(void) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode == UsbMode_Off || !ops || !ops->poll_state) return false;
    int st = -1;
    UsbLinkSpeed sp = UsbLinkSpeed_None;
    const bool cfg = ops->poll_state(&st, &sp);
    g_speed = cfg ? sp : UsbLinkSpeed_None;
    return cfg;
}

int usb_raw_state(void) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode == UsbMode_Off || !ops || !ops->poll_state) return -1;
    int st = -1;
    (void)ops->poll_state(&st, NULL);
    return st;
}

UsbLinkSpeed usb_speed(void) {
    (void)usb_is_configured();
    return g_speed;
}

u32 usb_packet_size(void) {
    switch (usb_speed()) {
    case UsbLinkSpeed_Super: return 0x400u;
    case UsbLinkSpeed_Full:  return 0x40u;
    default:                 return 0x200u;
    }
}

const char* usb_speed_short(UsbMode mode, UsbLinkSpeed s) {
    if (mode == UsbMode_Off) return "OFF";
    if (mode == UsbMode_Mtp) {
        switch (s) {
        case UsbLinkSpeed_Full:  return "MTP1";
        case UsbLinkSpeed_High:  return "MTP2";
        case UsbLinkSpeed_Super: return "MTP3";
        default:                 return "WAIT";
        }
    }
    switch (s) {
    case UsbLinkSpeed_Full:  return "USB1";
    case UsbLinkSpeed_High:  return "USB2";
    case UsbLinkSpeed_Super: return "USB3";
    default:                 return "WAIT";
    }
}

const char* usb_speed_name(UsbLinkSpeed s) {
    switch (s) {
    case UsbLinkSpeed_Full:  return "USB 1.1 Full Speed";
    case UsbLinkSpeed_High:  return "USB 2.0 High Speed";
    case UsbLinkSpeed_Super: return "USB 3.0 SuperSpeed";
    default:                 return "USB";
    }
}

bool usb_poll_detach_restart(Result* rc_out) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode == UsbMode_Off || !ops || !ops->poll_state) return false;
    int st = -1;
    UsbLinkSpeed sp = UsbLinkSpeed_None;
    const bool cfg = ops->poll_state(&st, &sp);
    g_speed = cfg ? sp : UsbLinkSpeed_None;
    if (st < 0) return false;

    const bool detached_now = (st == USB_STATE_DETACHED && g_last_state >= 0 &&
                               g_last_state != USB_STATE_DETACHED);
    g_last_state = st;
    if (!detached_now) return false;

    const UsbMode mode = g_mode;
    usb_close();
    const Result rc = usb_open(mode);
    if (rc_out) *rc_out = rc;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Low-level bulk API (for source/mtp.c)
// ---------------------------------------------------------------------------------------------

void usb_set_wait_hook(bool (*hook)(void* user), void* user) {
    g_wait_hook = hook;
    g_wait_hook_user = user;
}

Result usb_bulk_read_post(void* aligned_buf, u32 size, u32* urb) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode == UsbMode_Off || !ops || !ops->bulk_read_post) return NBE_RC_USB;
    return ops->bulk_read_post(aligned_buf, size, urb);
}

bool usb_bulk_read_poll(u32 urb, u64 timeout_ns, Result* rc_out, u32* got_out) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode == UsbMode_Off || !ops || !ops->bulk_read_poll) {
        if (rc_out) *rc_out = NBE_RC_USB;
        return true;
    }
    return ops->bulk_read_poll(urb, timeout_ns, rc_out, got_out);
}

Result usb_bulk_read_wait(u32 urb, u32* got_out) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode == UsbMode_Off || !ops || !ops->bulk_read_wait) return NBE_RC_USB;
    return ops->bulk_read_wait(urb, got_out);
}

Result usb_bulk_read(void* aligned_buf, u32 size, u32* got_out) {
    u32 urb = 0;
    Result rc = usb_bulk_read_post(aligned_buf, size, &urb);
    if (R_SUCCEEDED(rc)) rc = usb_bulk_read_wait(urb, got_out);
    return rc;
}

void usb_bulk_read_cancel(void) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode != UsbMode_Off && ops && ops->bulk_read_cancel) ops->bulk_read_cancel();
}

Result usb_bulk_write_post(void* aligned_buf, u32 size, u32* urb) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode == UsbMode_Off || !ops || !ops->bulk_write_post) return NBE_RC_USB;
    return ops->bulk_write_post(aligned_buf, size, urb);
}

Result usb_bulk_write_wait(u32 urb, u32* got_out) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode == UsbMode_Off || !ops || !ops->bulk_write_wait) return NBE_RC_USB;
    return ops->bulk_write_wait(urb, got_out);
}

Result usb_bulk_write(void* aligned_buf, u32 size) {
    u32 urb = 0, got = 0;
    Result rc = usb_bulk_write_post(aligned_buf, size, &urb);
    if (R_SUCCEEDED(rc)) rc = usb_bulk_write_wait(urb, &got);
    if (R_SUCCEEDED(rc) && got != size) return NBE_RC_USB;
    return rc;
}

Result usb_bulk_write_last(void* aligned_buf, u32 size, bool need_zlp) {
    if (!need_zlp) return usb_bulk_write(aligned_buf, size);
    const UsbHwOps* ops = hw_ops();
    if (g_zlt_works && size > 0 && ops && ops->set_zlt) {
        Result rc = ops->set_zlt(true);
        if (R_SUCCEEDED(rc)) {
            rc = usb_bulk_write(aligned_buf, size);
            const Result rc2 = ops->set_zlt(false);
            return R_FAILED(rc) ? rc : rc2;
        }
        g_zlt_works = false;
    }
    Result rc = size > 0 ? usb_bulk_write(aligned_buf, size) : 0;
    if (R_SUCCEEDED(rc)) rc = usb_bulk_write(g_zlp_buf, 0);
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Raw reader NbeLink connection (UsbMode_Raw)
// ---------------------------------------------------------------------------------------------

static Result usb_conn_send(void* user, const void* data, size_t len);
static int usb_conn_recv(void* user, char* line, size_t cap);

static void conn_setup(UsbConn* c, size_t rx_len) {
    memset(c, 0, sizeof *c);
    c->link.user = c;
    c->link.send_all = usb_conn_send;
    c->link.recv_line = usb_conn_recv;
    c->progress_ns = bis_now_ns();
    c->rx_len = rx_len;
}

bool usb_accept(UsbConn* c) {
    const UsbHwOps* ops = hw_ops();
    if (g_mode != UsbMode_Raw || !ops) return false;

    if (g_pending_len > 0) {
        const size_t n = g_pending_len;
        g_pending_len = 0;
        conn_setup(c, n);
        memcpy(c->rx_buf, g_pending, n);
        return true;
    }

    if (!usb_is_configured()) return false;
    if (ops->rx_ensure_posted && R_FAILED(ops->rx_ensure_posted())) return false;
    if (!ops->rx_try_reap) return false;

    u8 tmp[USB_RX_BUF_SIZE];
    size_t got = 0;
    const int r = ops->rx_try_reap(tmp, sizeof tmp, &got);
    if (r != 1 || got == 0) return false;
    conn_setup(c, got);
    memcpy(c->rx_buf, tmp, got);
    return true;
}

void usb_conn_set_idle(UsbConn* c, bool (*idle)(void* user, u64 idle_ns), void* user) {
    c->idle = idle;
    c->idle_user = user;
}

bool usb_conn_check_abort(UsbConn* c) {
    const UsbHwOps* ops = hw_ops();
    if (c->disconnected || c->interrupted) return true;
    if (!ops) return false;

    if (!usb_is_configured()) {
        c->disconnected = true;
        return true;
    }
    if (g_pending_len > 0) {
        c->interrupted = true;
        return true;
    }
    if (ops->rx_ensure_posted && R_SUCCEEDED(ops->rx_ensure_posted()) && ops->rx_try_reap) {
        size_t got = 0;
        const int r = ops->rx_try_reap(g_pending, sizeof g_pending, &got);
        if (r == 1 && got > 0) {
            g_pending_len = got;
            c->interrupted = true;
            return true;
        }
    }
    return false;
}

void usb_conn_finish(UsbConn* c, bool aborted) {
    const UsbHwOps* ops = hw_ops();
    if (aborted && !c->disconnected && !c->interrupted && ops && ops->stall_in)
        (void)ops->stall_in();
}

static Result send_one_piece(UsbConn* c, void* aligned_buf, size_t len, size_t* sent_out) {
    const UsbHwOps* ops = hw_ops();
    size_t interrupt_len = 0;
    bool disconnected = false;
    const Result rc = ops->tx_transfer(aligned_buf, len, sent_out, c->idle, c->idle_user,
                                       &c->progress_ns, g_pending, sizeof g_pending,
                                       &interrupt_len, &disconnected);
    if (disconnected) c->disconnected = true;
    if (interrupt_len > 0) {
        g_pending_len = interrupt_len;
        c->interrupted = true;
    }
    return rc;
}

static Result usb_conn_send(void* user, const void* data, size_t len) {
    UsbConn* c = user;
    const UsbHwOps* ops = hw_ops();
    if (!ops || !ops->tx_transfer) return NBE_RC_USB;
    const u8* p = data;
    size_t rem = len;

    while (rem > 0) {
        void* tx_buf;
        size_t piece;
        if (((uintptr_t)p & 0xfffu) == 0 && rem >= 0x1000u) {
            // Zero-copy for aligned buffers (e.g. bis.c's g_chunk).
            piece = rem < USB_TX_PIECE ? (rem & ~(size_t)0xfffu) : (size_t)USB_TX_PIECE;
            tx_buf = (void*)p;
        } else {
            piece = rem < USB_TX_BOUNCE_SIZE ? rem : (size_t)USB_TX_BOUNCE_SIZE;
            memcpy(g_tx_bounce, p, piece);
            tx_buf = g_tx_bounce;
        }
        size_t sent = 0;
        const Result rc = send_one_piece(c, tx_buf, piece, &sent);
        if (R_FAILED(rc) || sent == 0) return NBE_RC_USB;
        if (sent > piece) sent = piece;
        p += sent;
        rem -= sent;
    }

    const u32 pkt = usb_packet_size();
    if (len > 0 && pkt > 0 && (len % pkt) == 0) {
        size_t sent = 0;
        const Result rc = send_one_piece(c, g_zlp_buf, 0, &sent);
        if (R_FAILED(rc)) return NBE_RC_USB;
    }
    return 0;
}

static int refill_rx(UsbConn* c) {
    const UsbHwOps* ops = hw_ops();
    if (!ops || !ops->rx_wait) return -1;
    for (;;) {
        size_t got = 0;
        bool disconnected = false;
        const int r = ops->rx_wait((u64)USB_WAIT_MS * 1000000ULL, c->rx_buf, sizeof c->rx_buf,
                                   &got, &disconnected);
        if (r == 1) {
            if (got == 0) continue; // ignore 0-byte ZLP on Bulk OUT
            c->rx_pos = 0;
            c->rx_len = got;
            c->progress_ns = bis_now_ns();
            return 1;
        }
        if (r < 0) {
            if (disconnected) c->disconnected = true;
            return -1;
        }
        if (c->idle && !c->idle(c->idle_user, bis_now_ns() - c->progress_ns)) {
            if (ops->rx_cancel) ops->rx_cancel();
            return -1;
        }
    }
}

static int usb_conn_recv(void* user, char* line, size_t cap) {
    UsbConn* c = user;
    if (cap == 0) return -1;
    // End of a single-request session when no pipelined request is waiting.
    if (c->served_one && c->rx_pos >= c->rx_len) return 0;

    size_t n = 0;
    for (;;) {
        if (c->rx_pos >= c->rx_len) {
            if (refill_rx(c) != 1) return -1;
        }
        const char ch = (char)c->rx_buf[c->rx_pos++];
        if (ch == '\n') {
            line[n] = '\0';
            const size_t pfx_len = strlen(USB_SYNC_PREFIX);
            if (strncmp(line, USB_SYNC_PREFIX, pfx_len) == 0) {
                char reply[96];
                snprintf(reply, sizeof reply, USB_SYNC_REPLY "%.64s\n", line + pfx_len);
                if (R_FAILED(usb_conn_send(c, reply, strlen(reply)))) return -1;
                n = 0;
                continue;
            }
            c->served_one = true;
            return 1;
        }
        if (n + 1 >= cap) return -1;
        if (ch != '\r') line[n++] = ch;
    }
}
