// Host tests for the read-only MTP 1.1 responder (source/mtp.c).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "mtp.h"
#include "usb.h"
#include "bis.h"
#include "bisfs.h"

static int g_checks, g_failures;
static char g_work[512];

#define CHECK(cond, fmt, ...)                                                                      \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            fprintf(stderr, "  FAIL %s:%d: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__);         \
        }                                                                                          \
    } while (0)

// ---------------------------------------------------------------------------------------------
// Fake USB bulk backend capturing every data/response/ZLP message
// ---------------------------------------------------------------------------------------------

typedef struct {
    u8 stream[512 * 1024];
    size_t stream_len;
    int zlp_count;
    bool last_need_zlp;
    UsbLinkSpeed speed;
    u8 rx_data[4096];
    size_t rx_len, rx_pos;
    u32 urb;
    u32 last_write_size;
    u8* last_write_buf;
    bool zlt_on;
} FakeMtpUsb;

static FakeMtpUsb g_usb;

static void usb_reset_cap(void) {
    g_usb.stream_len = 0;
    g_usb.zlp_count = 0;
    g_usb.last_need_zlp = false;
    g_usb.rx_len = g_usb.rx_pos = 0;
    g_usb.zlt_on = false;
}

static Result f_open(UsbMode mode) {
    (void)mode;
    return 0;
}
static void f_close(void) {}
static bool f_poll_state(int* raw_state_out, UsbLinkSpeed* speed_out) {
    if (raw_state_out) *raw_state_out = 5;
    if (speed_out) *speed_out = g_usb.speed;
    return true;
}
static Result f_bulk_read_post(void* buf, u32 size, u32* urb) {
    u32 take = size;
    if (take > g_usb.rx_len - g_usb.rx_pos) take = (u32)(g_usb.rx_len - g_usb.rx_pos);
    if (take > 0) memcpy(buf, g_usb.rx_data + g_usb.rx_pos, take);
    g_usb.rx_pos += take;
    g_usb.last_write_size = take;
    *urb = 1;
    return 0;
}
static bool f_bulk_read_poll(u32 urb, u64 timeout_ns, Result* rc_out, u32* got_out) {
    (void)urb; (void)timeout_ns; (void)rc_out; (void)got_out;
    return false;
}
static Result f_bulk_read_wait(u32 urb, u32* got_out) {
    (void)urb;
    *got_out = g_usb.last_write_size;
    return 0;
}
static void f_bulk_read_cancel(void) {}

static Result f_bulk_write_post(void* buf, u32 size, u32* urb) {
    CHECK((((uintptr_t)buf) & 0xfffu) == 0, "MTP write buffer %p is not 4 KiB aligned", buf);
    g_usb.last_write_buf = buf;
    g_usb.last_write_size = size;
    *urb = ++g_usb.urb;
    if (size == 0) {
        g_usb.zlp_count++;
    } else if (g_usb.stream_len + size <= sizeof g_usb.stream) {
        memcpy(g_usb.stream + g_usb.stream_len, buf, size);
        g_usb.stream_len += size;
    }
    return 0;
}

static Result f_bulk_write_wait(u32 urb, u32* got_out) {
    (void)urb;
    *got_out = g_usb.last_write_size;
    return 0;
}

static Result f_set_zlt(bool enable) {
    g_usb.zlt_on = enable;
    if (enable) g_usb.zlp_count++;
    return 0;
}

static const UsbHwOps g_ops = {
    .open = f_open,
    .close = f_close,
    .poll_state = f_poll_state,
    .bulk_read_post = f_bulk_read_post,
    .bulk_read_poll = f_bulk_read_poll,
    .bulk_read_wait = f_bulk_read_wait,
    .bulk_read_cancel = f_bulk_read_cancel,
    .bulk_write_post = f_bulk_write_post,
    .bulk_write_wait = f_bulk_write_wait,
    .set_zlt = f_set_zlt,
};

// ---------------------------------------------------------------------------------------------
// MTP container helpers
// ---------------------------------------------------------------------------------------------

static u16 rd16(const u8* p) { u16 v; memcpy(&v, p, 2); return v; }
static u32 rd32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }
static u64 rd64(const u8* p) { u64 v; memcpy(&v, p, 8); return v; }

static bool send_cmd(u16 code, int np, u32 p0, u32 p1, u32 p2, u32 p3, u32 p4) {
    usb_reset_cap();
    u8 pkt[32];
    memset(pkt, 0, sizeof pkt);
    const u32 len = 12u + (u32)np * 4u;
    const u16 type = 1;
    const u32 tid = 0x1234u;
    memcpy(pkt + 0, &len, 4);
    memcpy(pkt + 4, &type, 2);
    memcpy(pkt + 6, &code, 2);
    memcpy(pkt + 8, &tid, 4);
    memcpy(pkt + 12, &p0, 4);
    memcpy(pkt + 16, &p1, 4);
    memcpy(pkt + 20, &p2, 4);
    memcpy(pkt + 24, &p3, 4);
    memcpy(pkt + 28, &p4, 4);
    return mtp_handle(pkt, len);
}

static bool send_cmd_with_data(u16 code, int np, u32 p0, u32 p1, const u8* body, u32 body_len) {
    usb_reset_cap();
    const u32 dlen = 12u + body_len;
    const u16 dtype = 2;
    const u32 tid = 0x5555u;
    memcpy(g_usb.rx_data + 0, &dlen, 4);
    memcpy(g_usb.rx_data + 4, &dtype, 2);
    memcpy(g_usb.rx_data + 6, &code, 2);
    memcpy(g_usb.rx_data + 8, &tid, 4);
    if (body_len > 0) memcpy(g_usb.rx_data + 12, body, body_len);
    g_usb.rx_len = dlen;

    u8 pkt[32];
    memset(pkt, 0, sizeof pkt);
    const u32 len = 12u + (u32)np * 4u;
    const u16 type = 1;
    memcpy(pkt + 0, &len, 4);
    memcpy(pkt + 4, &type, 2);
    memcpy(pkt + 6, &code, 2);
    memcpy(pkt + 8, &tid, 4);
    memcpy(pkt + 12, &p0, 4);
    memcpy(pkt + 16, &p1, 4);
    return mtp_handle(pkt, len);
}

// Parse captured stream into optional CT_DATA payload and CT_RESPONSE code/params.
static void parse_reply(const u8** data_out, u32* data_len_out, u16* rc_out, u32* p0_out) {
    *data_out = NULL;
    *data_len_out = 0;
    *rc_out = 0;
    if (p0_out) *p0_out = 0;

    size_t off = 0;
    while (off + 12 <= g_usb.stream_len) {
        const u32 clen = rd32(g_usb.stream + off);
        const u16 ctype = rd16(g_usb.stream + off + 4);
        const u16 ccode = rd16(g_usb.stream + off + 6);
        if (ctype == 2) {
            *data_out = g_usb.stream + off + 12;
            *data_len_out = clen - 12;
        } else if (ctype == 3) {
            *rc_out = ccode;
            if (p0_out && clen >= 16) *p0_out = rd32(g_usb.stream + off + 12);
        }
        off += clen;
    }
}

static void read_mtp_str(const u8* buf, u32 len, u32* off, char* out, size_t cap) {
    if (*off >= len) {
        out[0] = '\0';
        return;
    }
    const u8 count = buf[(*off)++];
    size_t pos = 0;
    for (u8 i = 0; i < count; i++) {
        if (*off + 2 > len) break;
        const u16 ch = rd16(buf + *off);
        *off += 2;
        if (ch != 0 && pos + 1 < cap) out[pos++] = (char)ch;
    }
    out[pos] = '\0';
}

static int g_cancel_after;
static int g_prog_calls;
static bool mtp_prog_cb(void* user, const MtpProgress* pg) {
    (void)user; (void)pg;
    g_prog_calls++;
    return g_cancel_after == 0 || g_prog_calls < g_cancel_after;
}

static void write_file(const char* path, const u8* data, size_t n) {
    FILE* f = fopen(path, "wb");
    if (!f) abort();
    if (n > 0 && fwrite(data, 1, n, f) != n) abort();
    fclose(f);
}

static u8* read_file_all(const char* path, size_t* n_out) {
    FILE* f = fopen(path, "rb");
    if (!f) abort();
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8* buf = malloc((size_t)(sz > 0 ? sz : 1));
    if (!buf) abort();
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) abort();
    fclose(f);
    *n_out = (size_t)sz;
    return buf;
}

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: test_mtp <workdir>\n");
        return 2;
    }
    snprintf(g_work, sizeof g_work, "%s", argv[1]);

    char sd[600], img_raw[600], img_zlp[600], fs_root[600], fs_sub[640], fs_f1[680], fs_f2[680];
    snprintf(sd, sizeof sd, "%s/sd", g_work);
    snprintf(img_raw, sizeof img_raw, "%s/p30.bin", g_work);
    snprintf(img_zlp, sizeof img_zlp, "%s/p0.bin", g_work);
    snprintf(fs_root, sizeof fs_root, "%s/fs28", g_work);
    snprintf(fs_sub, sizeof fs_sub, "%s/fs28/sub", g_work);
    snprintf(fs_f1, sizeof fs_f1, "%s/fs28/cal.dat", g_work);
    snprintf(fs_f2, sizeof fs_f2, "%s/fs28/sub/cert.bin", g_work);
    mkdir(sd, 0755);
    mkdir(fs_root, 0755);
    mkdir(fs_sub, 0755);

    shim_init(sd);
    // p30: multi-chunk raw partition (140,000 B > 2 * 64 KiB MTP_XFER_SIZE in host test)
    shim_make_image(img_raw, 140000, 42, NULL, 0);
    shim_storage_set(30, img_raw);
    // p0: 500 B + 12-byte MTP header = 512 B (exact High Speed packet multiple -> ZLP required!)
    shim_make_image(img_zlp, 500, 99, NULL, 0);
    shim_storage_set(0, img_zlp);

    const char* f1_txt = "calibration-bytes";
    write_file(fs_f1, (const u8*)f1_txt, strlen(f1_txt));
    u8 f2_bin[700];
    for (size_t i = 0; i < sizeof f2_bin; i++) f2_bin[i] = (u8)(i * 31 + 7);
    write_file(fs_f2, f2_bin, sizeof f2_bin);
    shim_fs_set(28, fs_root);

    BisTable t;
    bis_scan(&t);

    g_usb.speed = UsbLinkSpeed_High;
    usb_set_hw_ops(&g_ops);
    CHECK(R_SUCCEEDED(usb_open(UsbMode_Mtp)), "usb_open MTP failed");
    MtpCallbacks cb = { NULL, mtp_prog_cb, NULL };
    CHECK(mtp_init(&t, &cb), "mtp_init failed");

    const u8* d = NULL;
    u32 dl = 0, p0 = 0;
    u16 rc = 0;

    // 1. GetDeviceInfo & OpenSession & StorageIDs & StorageInfo (read-only)
    CHECK(send_cmd(0x1001, 0, 0, 0, 0, 0, 0), "GetDeviceInfo failed");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && dl > 20, "GetDeviceInfo rc=0x%04x len=%u", rc, dl);
    // Confirm DeleteObject (0x100B) is NOT advertised in ops list.
    {
        u32 off = 4 + 2 + 2; // skip stdVer(2) + extId(4) + extVer(2)
        char tmp[128];
        read_mtp_str(d, dl, &off, tmp, sizeof tmp);
        off += 2; // functional mode
        const u32 nops = rd32(d + off);
        off += 4;
        bool has_delete = false, has_partial64 = false;
        for (u32 i = 0; i < nops; i++) {
            const u16 op = rd16(d + off + i * 2);
            if (op == 0x100Bu) has_delete = true;
            if (op == 0x95C1u) has_partial64 = true;
        }
        CHECK(!has_delete, "write op DeleteObject must not be advertised");
        CHECK(has_partial64, "GetPartialObject64 must be advertised");
    }

    // Before OpenSession -> SessionNotOpen
    CHECK(send_cmd(0x1004, 0, 0, 0, 0, 0, 0), "GetStorageIDs pre-session");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2003, "expected SessionNotOpen, got 0x%04x", rc);

    CHECK(send_cmd(0x1002, 1, 1, 0, 0, 0, 0), "OpenSession failed");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001, "OpenSession rc=0x%04x", rc);

    CHECK(send_cmd(0x1004, 0, 0, 0, 0, 0, 0), "GetStorageIDs failed");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && rd32(d) == 1 && rd32(d + 4) == 0x00010001u, "bad StorageIDs");

    CHECK(send_cmd(0x1005, 1, 0x00010001u, 0, 0, 0, 0), "GetStorageInfo failed");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && rd16(d + 4) == 0x0001u, "StorageInfo AccessCapability != ReadOnly");

    // 2. Root handles: partitions.txt, BootPartition1Root.bin, User.bin, CalibrationFile-fs
    CHECK(send_cmd(0x1006, 3, 0x00010001u, 0, 0xFFFFFFFFu, 0, 0), "GetNumObjects root");
    parse_reply(&d, &dl, &rc, &p0);
    CHECK(rc == 0x2001 && p0 == 4, "expected 4 root objects, got %u", p0);

    CHECK(send_cmd(0x1007, 3, 0x00010001u, 0, 0xFFFFFFFFu, 0, 0), "GetObjectHandles root");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && rd32(d) == 4, "expected 4 root handles");
    u32 root_hs[4];
    for (u32 i = 0; i < 4; i++) root_hs[i] = rd32(d + 4 + i * 4);
    u32 h_partlist = 0, h_p0 = 0, h_p30 = 0, h_fsdir = 0;
    for (u32 i = 0; i < 4; i++) {
        const u32 h = root_hs[i];
        CHECK(send_cmd(0x1008, 1, h, 0, 0, 0, 0), "GetObjectInfo %u", h);
        const u8* id = NULL;
        u32 il = 0;
        u16 irc = 0;
        parse_reply(&id, &il, &irc, NULL);
        CHECK(irc == 0x2001 && rd16(id + 6) == 1, "ProtectionStatus != ReadOnly");
        u32 off = 52;
        char nm[96];
        read_mtp_str(id, il, &off, nm, sizeof nm);
        if (strcmp(nm, "partitions.txt") == 0) h_partlist = h;
        else if (strcmp(nm, "BootPartition1Root.bin") == 0) h_p0 = h;
        else if (strcmp(nm, "User.bin") == 0) h_p30 = h;
        else if (strcmp(nm, "CalibrationFile-fs") == 0) h_fsdir = h;
    }
    CHECK(h_partlist && h_p0 && h_p30 && h_fsdir, "missing root object handles");

    // 3. GetObjectPropList (depth 1 on root) & GetObjectPropValue (64-bit size)
    CHECK(send_cmd(0x9805, 5, 0xFFFFFFFFu, 0, 0xFFFFFFFFu, 0, 1), "GetObjectPropList root");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && rd32(d) == 4 * 10, "PropList root count=%u expected 40", rd32(d));

    CHECK(send_cmd(0x9803, 2, h_p30, 0xDC04u, 0, 0, 0), "GetObjectPropValue ObjectSize");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && dl == 8 && rd64(d) == 140000ULL, "ObjectSize mismatch");

    CHECK(send_cmd(0x9802, 1, 0xDC04u, 0, 0, 0, 0), "GetObjectPropDesc ObjectSize");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && d[4] == 0, "ObjectPropDesc GetSet must be 0 (read-only)");

    CHECK(send_cmd(0x1015, 1, 0xD402u, 0, 0, 0, 0), "GetDevicePropValue FriendlyName");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && dl > 4, "FriendlyName missing");

    // 4. Read partitions.txt
    CHECK(send_cmd(0x1009, 1, h_partlist, 0, 0, 0, 0), "GetObject partitions.txt");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && strstr((const char*)d, "User") != NULL, "partitions.txt missing User");

    // 5. ZLP check: p0 is 500 B -> 512 B total == exact High Speed packet multiple.
    CHECK(send_cmd(0x1009, 1, h_p0, 0, 0, 0, 0), "GetObject p0");
    CHECK(g_usb.zlp_count == 1, "512-byte total MTP data phase missing ZLP");
    parse_reply(&d, &dl, &rc, NULL);
    size_t want_len = 0;
    u8* want_p0 = read_file_all(img_zlp, &want_len);
    CHECK(rc == 0x2001 && dl == want_len && memcmp(d, want_p0, want_len) == 0, "p0 bytes mismatch");
    free(want_p0);

    // 6. Multi-chunk double-buffered GetObject on p30 (140,000 B with 12-byte carry).
    g_prog_calls = 0;
    g_cancel_after = 0;
    CHECK(send_cmd(0x1009, 1, h_p30, 0, 0, 0, 0), "GetObject p30");
    parse_reply(&d, &dl, &rc, NULL);
    u8* want_p30 = read_file_all(img_raw, &want_len);
    CHECK(rc == 0x2001 && dl == want_len && memcmp(d, want_p30, want_len) == 0, "p30 bytes mismatch");
    CHECK(g_prog_calls >= 2, "expected progress callbacks during p30");

    // 7. GetPartialObject and GetPartialObject64 at unaligned offsets/lengths.
    CHECK(send_cmd(0x101B, 3, h_p30, 777, 1500, 0, 0), "GetPartialObject unaligned");
    parse_reply(&d, &dl, &rc, &p0);
    CHECK(rc == 0x2001 && p0 == 1500 && dl == 1500 && memcmp(d, want_p30 + 777, 1500) == 0,
          "GetPartialObject mismatch");

    CHECK(send_cmd(0x95C1, 4, h_p30, 139500, 0, 2000, 0), "GetPartialObject64 clamped");
    parse_reply(&d, &dl, &rc, &p0);
    CHECK(rc == 0x2001 && p0 == 500 && dl == 500 && memcmp(d, want_p30 + 139500, 500) == 0,
          "GetPartialObject64 mismatch");
    free(want_p30);

    // 8. Progress cancellation mid-GetObject.
    g_prog_calls = 0;
    g_cancel_after = 1;
    CHECK(!send_cmd(0x1009, 1, h_p30, 0, 0, 0, 0), "cancelled GetObject should return false");
    g_cancel_after = 0;

    // 9. FS partition tree & nested file download (CalibrationFile-fs/sub/cert.bin).
    CHECK(send_cmd(0x1007, 3, 0x00010001u, 0, h_fsdir, 0, 0), "GetObjectHandles fsdir");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && rd32(d) == 2, "expected 2 entries in CalibrationFile-fs");
    u32 fs_hs[2];
    for (u32 i = 0; i < 2; i++) fs_hs[i] = rd32(d + 4 + i * 4);
    u32 h_sub = 0;
    for (u32 i = 0; i < 2; i++) {
        const u32 h = fs_hs[i];
        CHECK(send_cmd(0x1008, 1, h, 0, 0, 0, 0), "GetObjectInfo child");
        const u8* id = NULL; u32 il = 0; u16 irc = 0;
        parse_reply(&id, &il, &irc, NULL);
        u32 off = 52; char nm[96];
        read_mtp_str(id, il, &off, nm, sizeof nm);
        if (strcmp(nm, "sub") == 0) h_sub = h;
    }
    CHECK(h_sub != 0, "missing sub/ folder");
    CHECK(send_cmd(0x1007, 3, 0x00010001u, 0, h_sub, 0, 0), "GetObjectHandles sub");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && rd32(d) == 1, "expected 1 file in sub/");
    const u32 h_cert = rd32(d + 4);
    CHECK(send_cmd(0x1009, 1, h_cert, 0, 0, 0, 0), "GetObject cert.bin");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001 && dl == sizeof f2_bin && memcmp(d, f2_bin, sizeof f2_bin) == 0,
          "cert.bin mismatch");

    // 10. Write/modify operations must be refused read-only.
    CHECK(send_cmd(0x100B, 1, h_p0, 0, 0, 0, 0), "DeleteObject");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x200Du, "DeleteObject expected ObjectWriteProtected, got 0x%04x", rc);

    const u8 dummy[4] = { 1, 2, 3, 4 };
    CHECK(send_cmd_with_data(0x100C, 2, 0x00010001u, 0xFFFFFFFFu, dummy, sizeof dummy), "SendObjectInfo");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x200Fu, "SendObjectInfo expected AccessDenied, got 0x%04x", rc);

    CHECK(send_cmd_with_data(0x9804, 2, h_p0, 0xDC07u, dummy, sizeof dummy), "SetObjectPropValue");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x200Du, "SetObjectPropValue expected ObjectWriteProtected, got 0x%04x", rc);

    CHECK(send_cmd(0x1019, 3, h_p0, 0x00010001u, 0xFFFFFFFFu, 0, 0), "MoveObject");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x200Fu, "MoveObject expected AccessDenied, got 0x%04x", rc);

    CHECK(send_cmd(0x1003, 0, 0, 0, 0, 0, 0), "CloseSession");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001u, "CloseSession failed");

    // 11. Verify >4 GiB ObjectInfo clamp to 0xFFFFFFFF while ObjectPropValue reports 64-bit size.
    BisTable big_t;
    memset(&big_t, 0, sizeof big_t);
    big_t.count = 1;
    big_t.parts[0].id = 20;
    snprintf(big_t.parts[0].name, sizeof big_t.parts[0].name, "UserDataRoot");
    big_t.parts[0].openable = true;
    big_t.parts[0].kind = BisKind_Raw;
    big_t.parts[0].size = (s64)(5ULL << 30);
    mtp_rebuild(&big_t);
    CHECK(send_cmd(0x1002, 1, 2, 0, 0, 0, 0), "OpenSession 2");
    CHECK(send_cmd(0x1008, 1, 2, 0, 0, 0, 0), "GetObjectInfo 5 GiB");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001u && rd32(d + 8) == 0xFFFFFFFFu, "5 GiB ObjectInfo size not clamped");
    CHECK(send_cmd(0x9803, 2, 2, 0xDC04u, 0, 0, 0), "GetObjectPropValue 5 GiB");
    parse_reply(&d, &dl, &rc, NULL);
    CHECK(rc == 0x2001u && rd64(d) == (5ULL << 30), "5 GiB 64-bit ObjectSize mismatch");

    mtp_exit();
    usb_close();
    printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
