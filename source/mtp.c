// Read-only MTP 1.1 responder exposing NAND partitions over USB.
// Wire layout follows MTP v1.1 / PTP (ISO 15740) and asuasu/ounce-mtp.
#include "mtp.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nbe_fmt.h"
#include "usb.h"

#define MTP_STORAGE_ID  0x00010001u
#define MTP_OBJ_ROOT    0u
#define MTP_MAX_DEPTH   24
#define MTP_MAX_OBJECTS 4096
#define MTP_DIR_BATCH   8
#define MTP_HDR_SIZE    12u
#define MTP_SECTOR_SIZE 512ULL
#define MTP_BOUNCE_RC   0xD401u

// Container types
#define CT_COMMAND  1u
#define CT_DATA     2u
#define CT_RESPONSE 3u

// Operations (read-only subset advertised in GetDeviceInfo)
#define OP_GetDeviceInfo           0x1001u
#define OP_OpenSession             0x1002u
#define OP_CloseSession            0x1003u
#define OP_GetStorageIDs           0x1004u
#define OP_GetStorageInfo          0x1005u
#define OP_GetNumObjects           0x1006u
#define OP_GetObjectHandles        0x1007u
#define OP_GetObjectInfo           0x1008u
#define OP_GetObject               0x1009u
#define OP_DeleteObject            0x100Bu
#define OP_SendObjectInfo          0x100Cu
#define OP_SendObject              0x100Du
#define OP_GetDevicePropDesc       0x1014u
#define OP_GetDevicePropValue      0x1015u
#define OP_SetDevicePropValue      0x1016u
#define OP_MoveObject              0x1019u
#define OP_GetPartialObject        0x101Bu
#define OP_GetObjectPropsSupported 0x9801u
#define OP_GetObjectPropDesc       0x9802u
#define OP_GetObjectPropValue      0x9803u
#define OP_SetObjectPropValue      0x9804u
#define OP_GetObjectPropList       0x9805u
#define OP_SendObjectPropList      0x9808u
#define OP_SetObjectReferences     0x9811u
#define OP_GetPartialObject64      0x95C1u

// Responses
#define RC_OK                     0x2001u
#define RC_GeneralError           0x2002u
#define RC_SessionNotOpen         0x2003u
#define RC_OperationNotSupported  0x2005u
#define RC_IncompleteTransfer     0x2007u
#define RC_InvalidStorageID       0x2008u
#define RC_InvalidObjectHandle    0x2009u
#define RC_DevicePropNotSupported 0x200Au
#define RC_ObjectWriteProtected   0x200Du
#define RC_AccessDenied           0x200Fu
#define RC_InvalidParentObject    0x201Au
#define RC_InvalidObjectPropCode  0xA801u
#define RC_SpecByGroupUnsupported 0xA807u
#define RC_SpecByDepthUnsupported 0xA808u

// Formats
#define FMT_Undefined   0x3000u
#define FMT_Association 0x3001u

// Data types
#define DT_UINT16  0x0004u
#define DT_UINT32  0x0006u
#define DT_UINT64  0x0008u
#define DT_UINT128 0x000Au
#define DT_STR     0xFFFFu

// Object properties
#define PR_StorageID        0xDC01u
#define PR_ObjectFormat     0xDC02u
#define PR_ProtectionStatus 0xDC03u
#define PR_ObjectSize       0xDC04u
#define PR_ObjectFileName   0xDC07u
#define PR_DateCreated      0xDC08u
#define PR_DateModified     0xDC09u
#define PR_ParentObject     0xDC0Bu
#define PR_PersistentUID    0xDC41u
#define PR_Name             0xDC44u

#define DPR_FriendlyName    0xD402u

static const u16 k_ops[] = {
    OP_GetDeviceInfo, OP_OpenSession, OP_CloseSession, OP_GetStorageIDs,
    OP_GetStorageInfo, OP_GetNumObjects, OP_GetObjectHandles, OP_GetObjectInfo,
    OP_GetObject, OP_GetDevicePropDesc, OP_GetDevicePropValue,
    OP_GetPartialObject, OP_GetObjectPropsSupported, OP_GetObjectPropDesc,
    OP_GetObjectPropValue, OP_GetObjectPropList, OP_GetPartialObject64,
};

static const u16 k_props[] = {
    PR_StorageID, PR_ObjectFormat, PR_ProtectionStatus, PR_ObjectSize,
    PR_ObjectFileName, PR_DateCreated, PR_DateModified, PR_ParentObject,
    PR_PersistentUID, PR_Name,
};

typedef enum {
    MtpObj_PartList = 0,
    MtpObj_RawPart,
    MtpObj_FsDir,
    MtpObj_FsFile,
} MtpObjKind;

typedef struct {
    u32 handle;
    u32 parent;
    MtpObjKind kind;
    u32 part_id;
    u64 size;
    char name[96];
    char fs_path[FS_MAX_PATH];
} MtpObj;

typedef struct {
    u32 len;
    u16 type;
    u16 code;
    u32 tid;
    u32 p[5];
} MtpContainer;

static u8* g_cmd;
static u8* g_rsp;
static u8* g_buf[2];
static bool g_ready;
static bool g_session;
static bool g_cmd_posted;
static u32 g_cmd_urb;

static MtpObj* g_objs;
static int g_obj_count;
static int g_obj_cap;
static u64 g_total_bytes;

static char* g_part_list;
static u64 g_part_list_len;

static MtpCallbacks g_cb;
static const char* g_active_name;
static u64 g_active_done;
static u64 g_active_total;
static u64 g_active_t0;
static bool g_active_cancelled;

static FsDirectoryEntry g_dir_batch[MTP_MAX_DEPTH + 1][MTP_DIR_BATCH];

static void mtp_log(const char* fmt, ...) {
    if (!g_cb.log) return;
    char line[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    g_cb.log(g_cb.user, line);
}

static const char* device_name(void) {
    return nbe_is_switch2() ? "Nintendo Switch 2" : "cheeky-nands";
}

// ---------------------------------------------------------------------------------------------
// Aligned allocation helper (works on C11 / libounce / libnx)
// ---------------------------------------------------------------------------------------------

static u8* alloc_aligned_4k(size_t size) {
    return aligned_alloc(0x1000, size);
}

// ---------------------------------------------------------------------------------------------
// Little-endian dataset writer
// ---------------------------------------------------------------------------------------------

typedef struct {
    u8* p;
    u32 n;
    u32 cap;
    bool overflow;
} Writer;

static void wput(Writer* w, const void* src, u32 n) {
    if (w->overflow || n > w->cap - w->n) {
        w->overflow = true;
        return;
    }
    if (n > 0) memcpy(w->p + w->n, src, n);
    w->n += n;
}

static void w8(Writer* w, u8 v)   { wput(w, &v, 1); }
static void w16(Writer* w, u16 v) { wput(w, &v, 2); }
static void w32(Writer* w, u32 v) { wput(w, &v, 4); }
static void w64(Writer* w, u64 v) { wput(w, &v, 8); }

static void wstr(Writer* w, const char* s) {
    if (!s || !s[0]) {
        w8(w, 0);
        return;
    }
    const size_t slen = strlen(s);
    const u8 count = (u8)(slen >= 254 ? 255 : slen + 1);
    w8(w, count);
    for (u8 i = 0; i < count - 1; i++) w16(w, (u8)s[i]);
    w16(w, 0);
}

static void warr16(Writer* w, const u16* v, u32 n) {
    w32(w, n);
    for (u32 i = 0; i < n; i++) w16(w, v[i]);
}

// ---------------------------------------------------------------------------------------------
// Virtual object tree
// ---------------------------------------------------------------------------------------------

static MtpObj* add_obj(u32 parent, MtpObjKind kind, u32 part_id, u64 size, const char* name,
                       const char* fs_path) {
    if (g_obj_count >= MTP_MAX_OBJECTS) return NULL;
    if (g_obj_count >= g_obj_cap) {
        const int next = g_obj_cap ? g_obj_cap * 2 : 64;
        const int capped = next > MTP_MAX_OBJECTS ? MTP_MAX_OBJECTS : next;
        MtpObj* grown = realloc(g_objs, (size_t)capped * sizeof *grown);
        if (!grown) return NULL;
        g_objs = grown;
        g_obj_cap = capped;
    }
    MtpObj* o = &g_objs[g_obj_count++];
    memset(o, 0, sizeof *o);
    o->handle = (u32)g_obj_count; // 1-based handles
    o->parent = parent;
    o->kind = kind;
    o->part_id = part_id;
    o->size = size;
    snprintf(o->name, sizeof o->name, "%s", name ? name : "");
    snprintf(o->fs_path, sizeof o->fs_path, "%s", fs_path ? fs_path : "");
    if (kind != MtpObj_FsDir) g_total_bytes += size;
    return o;
}

static const MtpObj* find_obj(u32 handle) {
    if (handle == 0 || handle > (u32)g_obj_count) return NULL;
    return &g_objs[handle - 1];
}

static bool join_fs_path(char* out, size_t cap, const char* base, const char* name) {
    const bool at_root = base[0] == '/' && base[1] == '\0';
    const int n = at_root ? snprintf(out, cap, "/%s", name)
                          : snprintf(out, cap, "%s/%s", base, name);
    return n > 0 && (size_t)n < cap;
}

static void walk_fs_dir(FsFileSystem* fs, u32 part_id, u32 parent_handle, const char* path,
                        int depth) {
    if (depth > MTP_MAX_DEPTH || g_obj_count >= MTP_MAX_OBJECTS) return;
    char dir_path[FS_MAX_PATH];
    snprintf(dir_path, sizeof dir_path, "%s", path);
    FsDir dir;
    if (R_FAILED(fsFsOpenDirectory(fs, dir_path, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles,
                                   &dir)))
        return;

    for (;;) {
        s64 got = 0;
        const Result rc = fsDirRead(&dir, &got, MTP_DIR_BATCH, g_dir_batch[depth]);
        if (R_FAILED(rc) || got <= 0) break;
        for (s64 i = 0; i < got; i++) {
            const FsDirectoryEntry* e = &g_dir_batch[depth][i];
            if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0) continue;
            char child_path[FS_MAX_PATH];
            if (!join_fs_path(child_path, sizeof child_path, path, e->name)) continue;
            if (e->type == FsDirEntryType_Dir) {
                MtpObj* d = add_obj(parent_handle, MtpObj_FsDir, part_id, 0, e->name, child_path);
                if (d) {
                    const u32 dh = d->handle; // capture before recursive realloc
                    walk_fs_dir(fs, part_id, dh, child_path, depth + 1);
                }
            } else {
                const u64 sz = e->file_size > 0 ? (u64)e->file_size : 0;
                (void)add_obj(parent_handle, MtpObj_FsFile, part_id, sz, e->name, child_path);
            }
            if (g_obj_count >= MTP_MAX_OBJECTS) break;
        }
        if (g_obj_count >= MTP_MAX_OBJECTS) break;
    }
    fsDirClose(&dir);
}

static void build_partitions_txt(const BisTable* table) {
    free(g_part_list);
    g_part_list = NULL;
    g_part_list_len = 0;

    const size_t cap = (size_t)(table ? table->count + 4 : 4) * 128 + 128;
    char* buf = malloc(cap);
    if (!buf) return;

    size_t pos = 0;
    int n = snprintf(buf + pos, cap - pos, "%5s  %-4s  %14s  %-10s  %s\n",
                     "id", "open", "size", "result", "name");
    if (n > 0) pos += (size_t)n;

    if (table) {
        for (int i = 0; i < table->count && pos + 1 < cap; i++) {
            const BisPartition* p = &table->parts[i];
            char rc_txt[16];
            if (p->open_rc == 0) rc_txt[0] = '\0';
            else snprintf(rc_txt, sizeof rc_txt, "0x%08x", (unsigned)R_VALUE(p->open_rc));
            n = snprintf(buf + pos, cap - pos, "%5u  %-4s  %14lld  %-10s  %s\n",
                         p->id, p->openable ? "yes" : "no", (long long)p->size, rc_txt, p->name);
            if (n > 0) pos += (size_t)n < cap - pos ? (size_t)n : cap - pos - 1;
        }
        if (table->truncated && pos + 16 < cap) {
            n = snprintf(buf + pos, cap - pos, "END truncated\n");
            if (n > 0) pos += (size_t)n;
        }
    }

    g_part_list = buf;
    g_part_list_len = (u64)pos;
}

void mtp_rebuild(const BisTable* table) {
    g_obj_count = 0;
    g_total_bytes = 0;
    build_partitions_txt(table);
    (void)add_obj(MTP_OBJ_ROOT, MtpObj_PartList, 0, g_part_list_len, "partitions.txt", "");
    if (!table) return;

    for (int i = 0; i < table->count; i++) {
        const BisPartition* p = &table->parts[i];
        char name[96];
        if (p->kind == BisKind_Raw && p->openable && p->size >= 0) {
            snprintf(name, sizeof name, "%s.bin", p->name);
            (void)add_obj(MTP_OBJ_ROOT, MtpObj_RawPart, p->id, (u64)p->size, name, "");
        } else if (p->kind == BisKind_Fs && R_SUCCEEDED(p->fs_rc)) {
            snprintf(name, sizeof name, "%s-fs", p->name);
            MtpObj* root = add_obj(MTP_OBJ_ROOT, MtpObj_FsDir, p->id, 0, name, "/");
            if (!root) continue;
            const u32 rh = root->handle;
            FsFileSystem fs;
            if (R_SUCCEEDED(fsOpenBisFileSystem(&fs, (FsBisPartitionId)p->id, "/"))) {
                walk_fs_dir(&fs, p->id, rh, "/", 0);
                fsFsClose(&fs);
            }
        }
    }
}

bool mtp_init(const BisTable* table, const MtpCallbacks* cb) {
    mtp_exit();
    if (cb) g_cb = *cb;
    else memset(&g_cb, 0, sizeof g_cb);

    g_cmd = alloc_aligned_4k(0x1000);
    g_rsp = alloc_aligned_4k(0x1000);
    g_buf[0] = alloc_aligned_4k(MTP_XFER_SIZE);
    g_buf[1] = alloc_aligned_4k(MTP_XFER_SIZE);
    if (!g_cmd || !g_rsp || !g_buf[0] || !g_buf[1]) {
        mtp_exit();
        return false;
    }

    mtp_rebuild(table);
    g_session = false;
    g_cmd_posted = false;
    g_ready = true;
    return true;
}

void mtp_reset(void) {
    g_session = false;
    g_cmd_posted = false;
}

void mtp_exit(void) {
    if (g_cmd_posted) {
        usb_bulk_read_cancel();
        g_cmd_posted = false;
    }
    usb_set_wait_hook(NULL, NULL);
    free(g_cmd);
    free(g_rsp);
    free(g_buf[0]);
    free(g_buf[1]);
    free(g_objs);
    free(g_part_list);
    g_cmd = g_rsp = g_buf[0] = g_buf[1] = NULL;
    g_objs = NULL;
    g_part_list = NULL;
    g_obj_count = g_obj_cap = 0;
    g_total_bytes = 0;
    g_part_list_len = 0;
    g_ready = false;
    g_session = false;
    g_cmd_posted = false;
    memset(&g_cb, 0, sizeof g_cb);
}

// ---------------------------------------------------------------------------------------------
// Transport helpers
// ---------------------------------------------------------------------------------------------

static bool mtp_wait_hook(void* user) {
    (void)user;
    if (!g_cb.progress || !g_active_name) return false;
    MtpProgress pg;
    pg.name = g_active_name;
    pg.done = g_active_done;
    pg.total = g_active_total;
    pg.elapsed_ns = bis_now_ns() - g_active_t0;
    if (!g_cb.progress(g_cb.user, &pg)) {
        g_active_cancelled = true;
        return true; // true cancels USB transfer
    }
    return false;
}

static bool respond(const MtpContainer* cmd, u16 code, int np, u32 a, u32 b, u32 c) {
    MtpContainer r;
    memset(&r, 0, sizeof r);
    r.len = MTP_HDR_SIZE + (u32)np * 4u;
    r.type = CT_RESPONSE;
    r.code = code;
    r.tid = cmd->tid;
    r.p[0] = a;
    r.p[1] = b;
    r.p[2] = c;
    memcpy(g_rsp, &r, sizeof r);
    return R_SUCCEEDED(usb_bulk_write(g_rsp, r.len));
}

static void fill_data_header(u8* dst, const MtpContainer* cmd, u64 total) {
    MtpContainer h;
    memset(&h, 0, sizeof h);
    h.len = total > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (u32)total;
    h.type = CT_DATA;
    h.code = cmd->code;
    h.tid = cmd->tid;
    memcpy(dst, &h, MTP_HDR_SIZE);
}

static bool send_dataset(const MtpContainer* cmd, const Writer* w) {
    if (w->overflow) return false;
    const u32 total = w->n + MTP_HDR_SIZE;
    fill_data_header(g_buf[0], cmd, total);
    const u32 pkt = usb_packet_size();
    return R_SUCCEEDED(usb_bulk_write_last(g_buf[0], total, (total % pkt) == 0));
}

static Writer dataset_writer(void) {
    Writer w = { g_buf[0] + MTP_HDR_SIZE, 0, MTP_XFER_SIZE - MTP_HDR_SIZE, false };
    return w;
}

static bool has_data_out(u16 op) {
    return op == OP_SendObjectInfo || op == OP_SendObject || op == OP_SetDevicePropValue ||
           op == OP_SetObjectPropValue || op == OP_SendObjectPropList ||
           op == OP_SetObjectReferences;
}

// Drain an unwanted host->device data phase before returning a read-only refusal.
static bool drain_data(void) {
    const u32 pkt = usb_packet_size();
    u32 got = 0;
    if (R_FAILED(usb_bulk_read(g_buf[0], pkt, &got))) return false;
    if (got < MTP_HDR_SIZE) return true;
    MtpContainer h;
    memset(&h, 0, sizeof h);
    memcpy(&h, g_buf[0], MTP_HDR_SIZE);
    if (h.type != CT_DATA || h.len <= got) {
        if (got == pkt && h.len == pkt) {
            (void)usb_bulk_read(g_buf[0], pkt, &got);
        }
        return true;
    }
    u64 rem = (h.len == 0xFFFFFFFFu) ? 0 : (u64)h.len - got;
    const bool expect_zlp = (h.len != 0xFFFFFFFFu && (h.len % pkt) == 0);
    while (rem > 0) {
        const u32 want = rem > MTP_XFER_SIZE ? MTP_XFER_SIZE : (u32)rem;
        u32 req = (want + pkt - 1u) & ~(pkt - 1u);
        if (req > MTP_XFER_SIZE) req = MTP_XFER_SIZE;
        if (R_FAILED(usb_bulk_read(g_buf[0], req, &got))) return false;
        if (got == 0) break;
        rem = got >= rem ? 0 : rem - got;
        if (got < req) break;
    }
    if (expect_zlp) {
        (void)usb_bulk_read(g_buf[0], pkt, &got);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Sector-safe NAND read helpers with 0xD401 bounce fallback
// ---------------------------------------------------------------------------------------------

static Result storage_read_bounce(FsStorage* st, s64 off, u8* dst, size_t n) {
    Result rc = fsStorageRead(st, off, dst, n);
    if (R_VALUE(rc) != MTP_BOUNCE_RC) return rc;

    u8 tmp[0x4000];
    for (size_t d = 0; d < n; d += sizeof tmp) {
        const size_t m = n - d < sizeof tmp ? n - d : sizeof tmp;
        rc = fsStorageRead(st, off + (s64)d, tmp, m);
        if (R_FAILED(rc)) return rc;
        memcpy(dst + d, tmp, m);
    }
    return 0;
}

// Read arbitrary [off, off + len) from a raw FsStorage using 512-byte aligned requests,
// clamping the final sector read to part_size so non-512-multiple images never read past EOF.
static Result bis_read_range(FsStorage* st, u64 part_size, u64 off, u8* dst, size_t len) {
    if (len == 0) return 0;
    if ((off & (MTP_SECTOR_SIZE - 1u)) == 0 && (len & (MTP_SECTOR_SIZE - 1u)) == 0)
        return storage_read_bounce(st, (s64)off, dst, len);

    u8 sector[MTP_SECTOR_SIZE];
    u64 cur = off;
    size_t rem = len;
    u8* p = dst;

    const size_t head_off = (size_t)(cur & (MTP_SECTOR_SIZE - 1u));
    if (head_off != 0) {
        const u64 aligned = cur - head_off;
        const size_t avail = aligned < part_size ? (size_t)(part_size - aligned) : 0;
        const size_t rlen = avail < MTP_SECTOR_SIZE ? avail : (size_t)MTP_SECTOR_SIZE;
        const size_t take = (MTP_SECTOR_SIZE - head_off) < rem ? (MTP_SECTOR_SIZE - head_off) : rem;
        if (rlen < head_off + take) return NBE_RC_SIZE_MISMATCH;
        const Result rc = storage_read_bounce(st, (s64)aligned, sector, rlen);
        if (R_FAILED(rc)) return rc;
        memcpy(p, sector + head_off, take);
        p += take;
        cur += take;
        rem -= take;
    }

    const size_t mid = rem & ~(size_t)(MTP_SECTOR_SIZE - 1u);
    if (mid > 0) {
        const Result rc = storage_read_bounce(st, (s64)cur, p, mid);
        if (R_FAILED(rc)) return rc;
        p += mid;
        cur += mid;
        rem -= mid;
    }

    if (rem > 0) {
        const size_t avail = cur < part_size ? (size_t)(part_size - cur) : 0;
        const size_t rlen = avail < MTP_SECTOR_SIZE ? avail : (size_t)MTP_SECTOR_SIZE;
        if (rlen < rem) return NBE_RC_SIZE_MISMATCH;
        const Result rc = storage_read_bounce(st, (s64)cur, sector, rlen);
        if (R_FAILED(rc)) return rc;
        memcpy(p, sector, rem);
    }
    return 0;
}

static Result fs_read_bounce(FsFile* f, u64 off, u8* dst, size_t n) {
    u64 got = 0;
    Result rc = fsFileRead(f, (s64)off, dst, n, FsReadOption_None, &got);
    if (R_VALUE(rc) == MTP_BOUNCE_RC) {
        u8 tmp[0x4000];
        for (size_t d = 0; d < n; d += sizeof tmp) {
            const size_t m = n - d < sizeof tmp ? n - d : sizeof tmp;
            got = 0;
            rc = fsFileRead(f, (s64)off + (s64)d, tmp, m, FsReadOption_None, &got);
            if (R_FAILED(rc)) return rc;
            if (got != m) return NBE_RC_SIZE_MISMATCH;
            memcpy(dst + d, tmp, m);
        }
        return 0;
    }
    if (R_FAILED(rc)) return rc;
    return got == n ? 0 : NBE_RC_SIZE_MISMATCH;
}

typedef Result (*ReadChunkFn)(void* ctx, u64 off, u8* dst, size_t n);

// Double-buffered, 4 KiB-aligned, exact-packet-multiple streaming with a 12-byte carry buffer
// so every storage read and every USB transfer stays aligned and zero intermediate short packets
// are emitted.
static bool stream_object(const MtpContainer* cmd, const MtpObj* o, u64 offset, u64 size,
                          ReadChunkFn read_fn, void* ctx, bool* io_error) {
    const u32 pkt = usb_packet_size();
    const u64 total = size + MTP_HDR_SIZE;
    const bool need_zlp = (total % pkt) == 0;
    *io_error = false;

    u8 carry[MTP_HDR_SIZE];
    u32 carry_len = MTP_HDR_SIZE;
    fill_data_header(carry, cmd, total);

    g_active_name = o->name;
    g_active_done = 0;
    g_active_total = size;
    g_active_t0 = bis_now_ns();
    g_active_cancelled = false;
    usb_set_wait_hook(mtp_wait_hook, NULL);

    u64 left = size;
    u64 pos = offset;
    u64 sent = 0;
    int cur = 0;
    u32 cur_len = 0;
    bool ok = true;

    // Fill the first buffer before entering the overlapping send/read loop.
    if (left == 0) {
        memcpy(g_buf[cur], carry, carry_len);
        cur_len = carry_len;
        carry_len = 0;
    } else {
        const u32 m = left < MTP_XFER_SIZE ? (u32)left : MTP_XFER_SIZE;
        if (!*io_error && R_FAILED(read_fn(ctx, pos, g_buf[cur], m))) {
            *io_error = true;
            memset(g_buf[cur], 0, m);
        }
        pos += m;
        left -= m;
        if (m + carry_len <= MTP_XFER_SIZE) {
            memmove(g_buf[cur] + carry_len, g_buf[cur], m);
            memcpy(g_buf[cur], carry, carry_len);
            cur_len = m + carry_len;
            carry_len = 0;
        } else {
            u8 next_carry[MTP_HDR_SIZE];
            const u32 spill = (m + carry_len) - MTP_XFER_SIZE;
            memcpy(next_carry, g_buf[cur] + (m - spill), spill);
            memmove(g_buf[cur] + carry_len, g_buf[cur], m - spill);
            memcpy(g_buf[cur], carry, carry_len);
            memcpy(carry, next_carry, spill);
            carry_len = spill;
            cur_len = MTP_XFER_SIZE;
        }
    }

    for (;;) {
        if (left == 0 && carry_len == 0) {
            if (R_FAILED(usb_bulk_write_last(g_buf[cur], cur_len, need_zlp))) ok = false;
            else sent += cur_len;
            break;
        }

        u32 urb = 0;
        if (R_FAILED(usb_bulk_write_post(g_buf[cur], cur_len, &urb))) {
            ok = false;
            break;
        }

        const int nxt = cur ^ 1;
        u32 nxt_len = 0;
        if (left == 0) {
            memcpy(g_buf[nxt], carry, carry_len);
            nxt_len = carry_len;
            carry_len = 0;
        } else {
            const u32 m = left < MTP_XFER_SIZE ? (u32)left : MTP_XFER_SIZE;
            if (!*io_error && R_FAILED(read_fn(ctx, pos, g_buf[nxt], m))) {
                *io_error = true;
                memset(g_buf[nxt], 0, m);
            }
            pos += m;
            left -= m;
            if (m + carry_len <= MTP_XFER_SIZE) {
                memmove(g_buf[nxt] + carry_len, g_buf[nxt], m);
                memcpy(g_buf[nxt], carry, carry_len);
                nxt_len = m + carry_len;
                carry_len = 0;
            } else {
                u8 next_carry[MTP_HDR_SIZE];
                const u32 spill = (m + carry_len) - MTP_XFER_SIZE;
                memcpy(next_carry, g_buf[nxt] + (m - spill), spill);
                memmove(g_buf[nxt] + carry_len, g_buf[nxt], m - spill);
                memcpy(g_buf[nxt], carry, carry_len);
                memcpy(carry, next_carry, spill);
                carry_len = spill;
                nxt_len = MTP_XFER_SIZE;
            }
        }

        u32 got = 0;
        if (R_FAILED(usb_bulk_write_wait(urb, &got)) || got != cur_len) {
            ok = false;
            break;
        }
        sent += cur_len;
        g_active_done = sent > MTP_HDR_SIZE ? sent - MTP_HDR_SIZE : 0;
        if (g_cb.progress) {
            MtpProgress pg = { o->name, g_active_done, size, bis_now_ns() - g_active_t0 };
            if (!g_cb.progress(g_cb.user, &pg)) {
                g_active_cancelled = true;
                ok = false;
                break;
            }
        }

        cur = nxt;
        cur_len = nxt_len;
    }

    if (ok && g_cb.progress) {
        MtpProgress pg = { o->name, size, size, bis_now_ns() - g_active_t0 };
        (void)g_cb.progress(g_cb.user, &pg);
    }

    usb_set_wait_hook(NULL, NULL);
    g_active_name = NULL;
    return ok;
}

static Result read_partlist(void* ctx, u64 off, u8* dst, size_t n) {
    (void)ctx;
    if (off + n > g_part_list_len) return NBE_RC_SIZE_MISMATCH;
    memcpy(dst, g_part_list + off, n);
    return 0;
}

typedef struct {
    FsStorage st;
    u64 size;
} RawReadCtx;

static Result read_raw_part(void* ctx, u64 off, u8* dst, size_t n) {
    RawReadCtx* rc = ctx;
    return bis_read_range(&rc->st, rc->size, off, dst, n);
}

static Result read_fs_file(void* ctx, u64 off, u8* dst, size_t n) {
    return fs_read_bounce((FsFile*)ctx, off, dst, n);
}

// ---------------------------------------------------------------------------------------------
// Property helpers
// ---------------------------------------------------------------------------------------------

static u16 prop_type(u16 prop) {
    switch (prop) {
    case PR_StorageID:
    case PR_ParentObject:
        return DT_UINT32;
    case PR_ObjectFormat:
    case PR_ProtectionStatus:
        return DT_UINT16;
    case PR_ObjectSize:
        return DT_UINT64;
    case PR_PersistentUID:
        return DT_UINT128;
    case PR_ObjectFileName:
    case PR_Name:
    case PR_DateCreated:
    case PR_DateModified:
        return DT_STR;
    default:
        return 0;
    }
}

static bool write_prop_value(Writer* w, const MtpObj* o, u16 prop) {
    switch (prop) {
    case PR_StorageID:        w32(w, MTP_STORAGE_ID); return true;
    case PR_ObjectFormat:     w16(w, o->kind == MtpObj_FsDir ? FMT_Association : FMT_Undefined); return true;
    case PR_ProtectionStatus: w16(w, 1); return true; // read-only
    case PR_ObjectSize:       w64(w, o->kind == MtpObj_FsDir ? 0 : o->size); return true;
    case PR_ObjectFileName:
    case PR_Name:             wstr(w, o->name); return true;
    case PR_DateCreated:
    case PR_DateModified:     wstr(w, "19700101T000000"); return true;
    case PR_ParentObject:     w32(w, o->parent); return true;
    case PR_PersistentUID:    w64(w, o->handle); w64(w, 0); return true;
    default:                  return false;
    }
}

// ---------------------------------------------------------------------------------------------
// MTP operations
// ---------------------------------------------------------------------------------------------

static bool op_get_device_info(const MtpContainer* c) {
    Writer w = dataset_writer();
    w16(&w, 100);
    w32(&w, 6); // Microsoft vendor extension
    w16(&w, 100);
    wstr(&w, "microsoft.com: 1.0; android.com: 1.0;");
    w16(&w, 0);
    warr16(&w, k_ops, sizeof k_ops / sizeof k_ops[0]);
    warr16(&w, NULL, 0); // events
    static const u16 dev_props[] = { DPR_FriendlyName };
    warr16(&w, dev_props, 1);
    warr16(&w, NULL, 0); // capture formats
    static const u16 formats[] = { FMT_Undefined, FMT_Association };
    warr16(&w, formats, 2);
    wstr(&w, "Nintendo");
    wstr(&w, device_name());
    wstr(&w, NBE_APP_NAME " " NBE_APP_VERSION);
    wstr(&w, "cheeky-nands");
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_storage_ids(const MtpContainer* c) {
    Writer w = dataset_writer();
    w32(&w, 1);
    w32(&w, MTP_STORAGE_ID);
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_storage_info(const MtpContainer* c) {
    if (c->p[0] != MTP_STORAGE_ID) return respond(c, RC_InvalidStorageID, 0, 0, 0, 0);
    Writer w = dataset_writer();
    w16(&w, 0x0003); // Fixed RAM
    w16(&w, 0x0002); // Generic hierarchical
    w16(&w, 0x0001); // Read-only without object deletion
    w64(&w, g_total_bytes);
    w64(&w, 0);      // FreeSpaceInBytes
    w32(&w, 0);      // FreeSpaceInObjects
    wstr(&w, "NAND (Read-Only)");
    wstr(&w, "cheeky-nands");
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool obj_is_descendant(const MtpObj* o, u32 ancestor) {
    u32 cur = o->parent;
    for (int depth = 0; depth <= MTP_MAX_DEPTH + 1; depth++) {
        if (cur == ancestor) return true;
        if (cur == MTP_OBJ_ROOT) return false;
        const MtpObj* p = find_obj(cur);
        if (!p) return false;
        cur = p->parent;
    }
    return false;
}

static int collect_handles(const MtpContainer* c, u32* out, int cap, u16* err) {
    if (c->p[0] != MTP_STORAGE_ID && c->p[0] != 0xFFFFFFFFu && c->p[0] != 0) {
        *err = RC_InvalidStorageID;
        return -1;
    }
    const u32 fmt = c->p[1];
    const u32 raw_parent = c->p[2];
    const bool recursive = (raw_parent == 0);
    const u32 parent = (raw_parent == 0xFFFFFFFFu) ? MTP_OBJ_ROOT : raw_parent;
    if (parent != MTP_OBJ_ROOT) {
        const MtpObj* po = find_obj(parent);
        if (!po || po->kind != MtpObj_FsDir) {
            *err = RC_InvalidParentObject;
            return -1;
        }
    }

    int count = 0;
    for (int i = 0; i < g_obj_count && count < cap; i++) {
        const MtpObj* o = &g_objs[i];
        if (recursive) {
            if (!obj_is_descendant(o, parent) && o->parent != parent) continue;
        } else {
            if (o->parent != parent) continue;
        }
        const u16 ofmt = o->kind == MtpObj_FsDir ? FMT_Association : FMT_Undefined;
        if (fmt != 0 && fmt != 0xFFFFFFFFu && fmt != ofmt) continue;
        out[count++] = o->handle;
    }
    return count;
}

static bool op_get_num_objects(const MtpContainer* c) {
    u32* handles = malloc((size_t)(g_obj_count > 0 ? g_obj_count : 1) * sizeof *handles);
    if (!handles) return respond(c, RC_GeneralError, 0, 0, 0, 0);
    u16 err = 0;
    const int n = collect_handles(c, handles, g_obj_count, &err);
    free(handles);
    if (n < 0) return respond(c, err, 0, 0, 0, 0);
    return respond(c, RC_OK, 1, (u32)n, 0, 0);
}

static bool op_get_object_handles(const MtpContainer* c) {
    u32* handles = malloc((size_t)(g_obj_count > 0 ? g_obj_count : 1) * sizeof *handles);
    if (!handles) return respond(c, RC_GeneralError, 0, 0, 0, 0);
    u16 err = 0;
    const int n = collect_handles(c, handles, g_obj_count, &err);
    if (n < 0) {
        free(handles);
        return respond(c, err, 0, 0, 0, 0);
    }
    Writer w = dataset_writer();
    w32(&w, (u32)n);
    for (int i = 0; i < n; i++) w32(&w, handles[i]);
    free(handles);
    if (w.overflow) return respond(c, RC_GeneralError, 0, 0, 0, 0);
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_object_info(const MtpContainer* c) {
    const MtpObj* o = find_obj(c->p[0]);
    if (!o) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    const bool is_dir = (o->kind == MtpObj_FsDir);
    const u64 sz = is_dir ? 0 : o->size;

    Writer w = dataset_writer();
    w32(&w, MTP_STORAGE_ID);
    w16(&w, is_dir ? FMT_Association : FMT_Undefined);
    w16(&w, 1); // ProtectionStatus: read-only
    w32(&w, sz > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (u32)sz);
    w16(&w, 0); w32(&w, 0); w32(&w, 0); w32(&w, 0); // thumbnail
    w32(&w, 0); w32(&w, 0); w32(&w, 0);             // image dims
    w32(&w, o->parent);
    w16(&w, is_dir ? 0x0001u : 0x0000u);
    w32(&w, 0);
    w32(&w, 0);
    wstr(&w, o->name);
    wstr(&w, "19700101T000000");
    wstr(&w, "19700101T000000");
    wstr(&w, "");
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_object_range(const MtpContainer* c, u32 handle, u64 offset, u64 max,
                                bool partial) {
    const MtpObj* o = find_obj(handle);
    if (!o || o->kind == MtpObj_FsDir) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);

    u64 size = o->size;
    u64 n = offset >= size ? 0 : size - offset;
    if (partial && n > max) n = max;

    bool ok = false;
    bool io_error = false;
    if (o->kind == MtpObj_PartList) {
        ok = stream_object(c, o, offset, n, read_partlist, NULL, &io_error);
    } else if (o->kind == MtpObj_RawPart) {
        RawReadCtx rctx;
        rctx.size = o->size;
        if (R_FAILED(fsOpenBisStorage(&rctx.st, (FsBisPartitionId)o->part_id)))
            return respond(c, RC_AccessDenied, 0, 0, 0, 0);
        mtp_log("mtp: sending %s (%llu B)", o->name, (unsigned long long)n);
        ok = stream_object(c, o, offset, n, read_raw_part, &rctx, &io_error);
        fsStorageClose(&rctx.st);
    } else if (o->kind == MtpObj_FsFile) {
        FsFileSystem fs;
        if (R_FAILED(fsOpenBisFileSystem(&fs, (FsBisPartitionId)o->part_id, "/")))
            return respond(c, RC_AccessDenied, 0, 0, 0, 0);
        FsFile f;
        char fpath[FS_MAX_PATH];
        snprintf(fpath, sizeof fpath, "%s", o->fs_path);
        if (R_FAILED(fsFsOpenFile(&fs, fpath, FsOpenMode_Read, &f))) {
            fsFsClose(&fs);
            return respond(c, RC_AccessDenied, 0, 0, 0, 0);
        }
        ok = stream_object(c, o, offset, n, read_fs_file, &f, &io_error);
        fsFileClose(&f);
        fsFsClose(&fs);
    }

    if (!ok) {
        if (g_active_cancelled) mtp_log("mtp: cancelled %s", o->name);
        return false;
    }
    if (io_error) return respond(c, RC_IncompleteTransfer, 0, 0, 0, 0);
    return partial ? respond(c, RC_OK, 1, (u32)n, 0, 0) : respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_object_props_supported(const MtpContainer* c) {
    Writer w = dataset_writer();
    warr16(&w, k_props, sizeof k_props / sizeof k_props[0]);
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_object_prop_desc(const MtpContainer* c) {
    const u16 prop = (u16)c->p[0];
    const u16 type = prop_type(prop);
    if (!type) return respond(c, RC_InvalidObjectPropCode, 0, 0, 0, 0);
    Writer w = dataset_writer();
    w16(&w, prop);
    w16(&w, type);
    w8(&w, 0); // Get only (read-only)
    switch (type) {
    case DT_UINT16:  w16(&w, 0); break;
    case DT_UINT32:  w32(&w, 0); break;
    case DT_UINT64:  w64(&w, 0); break;
    case DT_UINT128: w64(&w, 0); w64(&w, 0); break;
    default:         w8(&w, 0); break;
    }
    w32(&w, 0);
    w8(&w, 0);
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_object_prop_value(const MtpContainer* c) {
    const MtpObj* o = find_obj(c->p[0]);
    if (!o) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    Writer w = dataset_writer();
    if (!write_prop_value(&w, o, (u16)c->p[1]))
        return respond(c, RC_InvalidObjectPropCode, 0, 0, 0, 0);
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_object_prop_list(const MtpContainer* c) {
    const u32 handle = c->p[0];
    const u32 fmt = c->p[1];
    const u32 prop = c->p[2];
    const u32 depth = c->p[4];

    if (prop == 0) return respond(c, RC_SpecByGroupUnsupported, 0, 0, 0, 0);
    if (prop != 0xFFFFFFFFu && !prop_type((u16)prop))
        return respond(c, RC_InvalidObjectPropCode, 0, 0, 0, 0);

    u32* handles = malloc((size_t)(g_obj_count > 0 ? g_obj_count : 1) * sizeof *handles);
    if (!handles) return respond(c, RC_GeneralError, 0, 0, 0, 0);
    int n = 0;

    if (depth == 0) {
        if (handle == 0 || handle == 0xFFFFFFFFu) {
            free(handles);
            return respond(c, RC_SpecByDepthUnsupported, 0, 0, 0, 0);
        }
        if (!find_obj(handle)) {
            free(handles);
            return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
        }
        handles[0] = handle;
        n = 1;
    } else if (depth == 1) {
        const u32 parent = (handle == 0 || handle == 0xFFFFFFFFu) ? MTP_OBJ_ROOT : handle;
        const MtpObj* po = (parent == MTP_OBJ_ROOT) ? NULL : find_obj(parent);
        if (parent != MTP_OBJ_ROOT && !po) {
            free(handles);
            return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
        }
        if (!po || po->kind == MtpObj_FsDir) {
            for (int i = 0; i < g_obj_count; i++)
                if (g_objs[i].parent == parent) handles[n++] = g_objs[i].handle;
        }
    } else {
        free(handles);
        return respond(c, RC_SpecByDepthUnsupported, 0, 0, 0, 0);
    }

    Writer w = dataset_writer();
    w32(&w, 0); // placeholder for element count
    u32 count = 0;
    for (int i = 0; i < n && !w.overflow; i++) {
        const MtpObj* o = find_obj(handles[i]);
        if (!o) continue;
        const u16 ofmt = o->kind == MtpObj_FsDir ? FMT_Association : FMT_Undefined;
        if (fmt != 0 && fmt != 0xFFFFFFFFu && fmt != ofmt) continue;
        for (size_t k = 0; k < sizeof k_props / sizeof k_props[0]; k++) {
            const u16 pc = k_props[k];
            if (prop != 0xFFFFFFFFu && prop != pc) continue;
            w32(&w, o->handle);
            w16(&w, pc);
            w16(&w, prop_type(pc));
            write_prop_value(&w, o, pc);
            count++;
        }
    }
    free(handles);
    if (w.overflow) return respond(c, RC_GeneralError, 0, 0, 0, 0);
    memcpy(w.p, &count, 4);
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_device_prop_desc(const MtpContainer* c) {
    if (c->p[0] != DPR_FriendlyName) return respond(c, RC_DevicePropNotSupported, 0, 0, 0, 0);
    Writer w = dataset_writer();
    w16(&w, DPR_FriendlyName);
    w16(&w, DT_STR);
    w8(&w, 0); // Get only
    wstr(&w, device_name());
    wstr(&w, device_name());
    w8(&w, 0);
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool op_get_device_prop_value(const MtpContainer* c) {
    if (c->p[0] != DPR_FriendlyName) return respond(c, RC_DevicePropNotSupported, 0, 0, 0, 0);
    Writer w = dataset_writer();
    wstr(&w, device_name());
    return send_dataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

bool mtp_handle(const u8* data, u32 len) {
    if (!g_ready || len < MTP_HDR_SIZE) return true; // ignore short/ZLP packets
    MtpContainer c;
    memset(&c, 0, sizeof c);
    memcpy(&c, data, len < sizeof c ? len : sizeof c);
    if (c.type != CT_COMMAND) return true; // ignore stray data packets

    if (c.len < MTP_HDR_SIZE) return true;
    int np = (int)((c.len - MTP_HDR_SIZE) / 4u);
    if (np > 5) np = 5;
    for (int i = np; i < 5; i++) c.p[i] = 0;

    if (c.code != OP_GetDeviceInfo && c.code != OP_OpenSession && !g_session) {
        if (has_data_out(c.code) && !drain_data()) return false;
        return respond(&c, RC_SessionNotOpen, 0, 0, 0, 0);
    }

    switch (c.code) {
    case OP_GetDeviceInfo:           return op_get_device_info(&c);
    case OP_OpenSession:
        g_session = true;
        return respond(&c, RC_OK, 0, 0, 0, 0);
    case OP_CloseSession:
        g_session = false;
        return respond(&c, RC_OK, 0, 0, 0, 0);
    case OP_GetStorageIDs:           return op_get_storage_ids(&c);
    case OP_GetStorageInfo:          return op_get_storage_info(&c);
    case OP_GetNumObjects:           return op_get_num_objects(&c);
    case OP_GetObjectHandles:        return op_get_object_handles(&c);
    case OP_GetObjectInfo:           return op_get_object_info(&c);
    case OP_GetObject:               return op_get_object_range(&c, c.p[0], 0, 0, false);
    case OP_GetPartialObject:        return op_get_object_range(&c, c.p[0], c.p[1], c.p[2], true);
    case OP_GetPartialObject64:
        return op_get_object_range(&c, c.p[0], (u64)c.p[1] | ((u64)c.p[2] << 32), c.p[3], true);
    case OP_GetObjectPropsSupported: return op_get_object_props_supported(&c);
    case OP_GetObjectPropDesc:       return op_get_object_prop_desc(&c);
    case OP_GetObjectPropValue:      return op_get_object_prop_value(&c);
    case OP_GetObjectPropList:       return op_get_object_prop_list(&c);
    case OP_GetDevicePropDesc:       return op_get_device_prop_desc(&c);
    case OP_GetDevicePropValue:      return op_get_device_prop_value(&c);
    case OP_DeleteObject:
        return respond(&c, RC_ObjectWriteProtected, 0, 0, 0, 0);
    case OP_SetObjectPropValue:
        if (!drain_data()) return false;
        return respond(&c, RC_ObjectWriteProtected, 0, 0, 0, 0);
    case OP_SendObjectInfo:
    case OP_SendObject:
    case OP_SendObjectPropList:
        if (!drain_data()) return false;
        return respond(&c, RC_AccessDenied, 0, 0, 0, 0);
    case OP_MoveObject:
        return respond(&c, RC_AccessDenied, 0, 0, 0, 0);
    default:
        if (has_data_out(c.code) && !drain_data()) return false;
        return respond(&c, RC_OperationNotSupported, 0, 0, 0, 0);
    }
}

bool mtp_step(void) {
    if (!g_ready || usb_mode() != UsbMode_Mtp) return false;

    Result restart_rc = 0;
    if (usb_poll_detach_restart(&restart_rc)) {
        g_cmd_posted = false;
        g_session = false;
        if (R_FAILED(restart_rc)) mtp_log("usb: MTP restart failed [0x%08X]", (unsigned)restart_rc);
        return false;
    }

    if (!usb_is_configured()) {
        if (g_cmd_posted) {
            usb_bulk_read_cancel();
            g_cmd_posted = false;
        }
        g_session = false;
        return false;
    }

    if (!g_cmd_posted) {
        if (R_FAILED(usb_bulk_read_post(g_cmd, usb_packet_size(), &g_cmd_urb))) return false;
        g_cmd_posted = true;
    }

    Result rc = 0;
    u32 got = 0;
    if (!usb_bulk_read_poll(g_cmd_urb, 0, &rc, &got)) return false;
    g_cmd_posted = false;
    if (R_FAILED(rc) || got == 0) return false;

    if (!mtp_handle(g_cmd, got)) {
        mtp_log("mtp: transfer failed, resetting session");
        mtp_reset();
    }
    return true;
}
