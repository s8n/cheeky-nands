// Shared USB device transport (usb:ds) for Switch 2 (libounce) and Switch 1 (libnx).
//
// Supports two mutually exclusive modes on one USB device session:
//   - UsbMode_Mtp (057E:201D): MTP bulk + interrupt endpoints for source/mtp.c
//   - UsbMode_Raw (057E:3000): vendor bulk endpoints implementing NbeLink for bis_serve()
//
// All Switch 2 usb:ds quirks (page-aligned DMA buffers, no ctrl completion events, BOS <= 0x20
// bytes, SetZlt handling, LibnxError_NotFound stale URB reports, detach restart) live in usb.c.
#pragma once
#include "nbe_platform.h"
#include "bis.h"

#define NBE_USB_MTP_VID 0x057Eu
#define NBE_USB_MTP_PID 0x201Du
#define NBE_USB_RAW_VID 0x057Eu
#define NBE_USB_RAW_PID 0x3000u

#define USB_WAIT_MS     16
#define USB_RX_BUF_SIZE 0x1000U
#define USB_SYNC_PREFIX "\x18SYNC "
#define USB_SYNC_REPLY  "\x18OK "

typedef enum {
    UsbMode_Off = 0,
    UsbMode_Mtp,
    UsbMode_Raw,
} UsbMode;

typedef enum {
    UsbLinkSpeed_None = 0,
    UsbLinkSpeed_Full,
    UsbLinkSpeed_High,
    UsbLinkSpeed_Super,
} UsbLinkSpeed;

// ---------------------------------------------------------------------------------------------
// Device lifecycle and state (shared by MTP and Raw modes)
// ---------------------------------------------------------------------------------------------

Result usb_open(UsbMode mode);
void usb_close(void);
UsbMode usb_mode(void);
bool usb_is_configured(void);
// Raw UsbState (0 detached ... 5 configured, 6 suspended), or -1 when closed.
int usb_raw_state(void);
UsbLinkSpeed usb_speed(void);
u32 usb_packet_size(void); // 64 (Full), 512 (High/default), 1024 (Super)
const char* usb_speed_short(UsbMode mode, UsbLinkSpeed s);
const char* usb_speed_name(UsbLinkSpeed s);

// Detect a UsbState_Detached transition after a previously non-detached state and restart usb:ds
// in the active mode so Switch 2 enumerates again on re-plug. Returns true when a restart was
// attempted, with *rc_out set to the reopen result (if rc_out is non-NULL).
bool usb_poll_detach_restart(Result* rc_out);

// ---------------------------------------------------------------------------------------------
// Low-level page-aligned bulk I/O (used by source/mtp.c)
// ---------------------------------------------------------------------------------------------

void usb_set_wait_hook(bool (*hook)(void* user), void* user);
Result usb_bulk_read_post(void* aligned_buf, u32 size, u32* urb);
bool usb_bulk_read_poll(u32 urb, u64 timeout_ns, Result* rc_out, u32* got_out);
Result usb_bulk_read_wait(u32 urb, u32* got_out);
Result usb_bulk_read(void* aligned_buf, u32 size, u32* got_out);
void usb_bulk_read_cancel(void);
Result usb_bulk_write_post(void* aligned_buf, u32 size, u32* urb);
Result usb_bulk_write_wait(u32 urb, u32* got_out);
Result usb_bulk_write(void* aligned_buf, u32 size);
// Send the final chunk of a message, appending a ZLP when need_zlp is true.
Result usb_bulk_write_last(void* aligned_buf, u32 size, bool need_zlp);

// ---------------------------------------------------------------------------------------------
// High-level NbeLink raw reader connection (used by bis_serve() in UsbMode_Raw)
// ---------------------------------------------------------------------------------------------

typedef struct {
    NbeLink link;     // what bis_serve() talks to
    bool (*idle)(void* user, u64 idle_ns);
    void* idle_user;
    u64 progress_ns;  // when a byte last went through the link
    u8 rx_buf[USB_RX_BUF_SIZE];
    size_t rx_pos;
    size_t rx_len;
    bool served_one;   // true once one bis_serve() request line has been handed out
    bool disconnected; // cable unplugged / host unconfigured mid-session
    bool interrupted;  // host sent new bytes on Bulk OUT mid-transfer (e.g. Ctrl+C + SYNC)
} UsbConn;

// Non-blocking: polls state/ep_out and initializes `c` when initial bytes (or stashed bytes from
// an interrupted transfer) are ready for bis_serve().
bool usb_accept(UsbConn* c);

// To be asked while the link waits. Without one, the link waits as long as it takes.
void usb_conn_set_idle(UsbConn* c, bool (*idle)(void* user, u64 idle_ns), void* user);

// Non-blocking check for disconnect or incoming Bulk OUT bytes (used in cb_progress during HASH).
bool usb_conn_check_abort(UsbConn* c);

// Finish a served connection: if aborted without disconnect or host interruption, stall Bulk IN
// so the PC fails fast with EPIPE instead of timing out.
void usb_conn_finish(UsbConn* c, bool aborted);

typedef struct {
    Result (*open)(UsbMode mode);
    void (*close)(void);
    bool (*poll_state)(int* raw_state_out, UsbLinkSpeed* speed_out);
    Result (*rx_ensure_posted)(void);
    int (*rx_try_reap)(u8* dst, size_t cap, size_t* got_out);
    int (*rx_wait)(u64 wait_ns, u8* dst, size_t cap, size_t* got_out, bool* disconnected_out);
    void (*rx_cancel)(void);
    Result (*tx_transfer)(void* aligned_buf, size_t len, size_t* sent_out,
                          bool (*idle)(void* user, u64 idle_ns), void* idle_user, u64* progress_ns,
                          u8* interrupt_buf, size_t interrupt_cap, size_t* interrupt_len_out,
                          bool* disconnected_out);
    Result (*stall_in)(void);
    Result (*bulk_read_post)(void* aligned_buf, u32 size, u32* urb);
    bool (*bulk_read_poll)(u32 urb, u64 timeout_ns, Result* rc_out, u32* got_out);
    Result (*bulk_read_wait)(u32 urb, u32* got_out);
    void (*bulk_read_cancel)(void);
    Result (*bulk_write_post)(void* aligned_buf, u32 size, u32* urb);
    Result (*bulk_write_wait)(u32 urb, u32* got_out);
    Result (*set_zlt)(bool enable);
} UsbHwOps;

#ifdef NBE_HOST_TEST
void usb_set_hw_ops(const UsbHwOps* ops);
#endif
