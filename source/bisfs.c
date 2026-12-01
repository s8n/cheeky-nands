// The filesystem half of cheeky-nands: a partition that FS will not hand out as raw bytes but
// will mount (OpenBisFileSystem) is copied file by file to the SD card.
//
// NAND is only ever read here: the mounted filesystem is opened for reading only, and the only
// writes are fsFsCreateDirectory/fsFsCreateFile/fsFileWrite on the SD card's FsFileSystem.
#include "bisfs.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "nbe_fmt.h"

#define FS_FOLDER_SUFFIX "-fs"
#define FS_TREE_BATCH    8   // entries asked from fsDirRead at once
#define FS_MAX_DEPTH     24  // levels below the mount point

// The FspPath handed to OpenBisFileSystem. FS validates it as a path even though the name of the
// mount is the client's business (atmosphere passes an empty one and notes Nintendo ignores it).
// A relative name is refused: on a Switch 2, fw 23.0.1, "nbe" came back 0x2EEA02
// ResultInvalidPathFormat. "/" is what the engine's own root-probe-bis-filesystem passes, and the
// firmware accepts it; the path itself is not used to select anything inside the partition.
#define FS_MOUNT_PATH "/"

// The FS sysmodule's "cannot map the caller's buffer for IPC" result; the copy falls back to a
// stack buffer for it, exactly as the raw dumper does (see bis.c).
#define RC_BUFFER_UNUSABLE 0xD401

static u8 g_fs_chunk[BIS_CHUNK_SIZE] __attribute__((aligned(0x1000)));
// fsDirRead's batch, one row per recursion level: a level that opens another directory would
// otherwise lose the entries it had not looked at yet.
static FsDirectoryEntry g_ents[FS_MAX_DEPTH + 1][FS_TREE_BATCH];
static bool g_fs_used_bounce;

static void setmsg(char* dst, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dst, cap, fmt, ap);
    va_end(ap);
}

// ---------------------------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------------------------

// "<out_dir>/<name>-fs" and its three side files. An empty string means "does not fit".
static void fs_prefix(char* out, size_t cap, const char* out_dir, const char* name) {
    const int n = snprintf(out, cap, "%s/%s" FS_FOLDER_SUFFIX, out_dir, name);
    if (n <= 0 || (size_t)n >= cap) out[0] = '\0';
}

static void fs_sidecar(char* out, size_t cap, const char* prefix, const char* ext) {
    const int n = snprintf(out, cap, "%s%s", prefix, ext);
    if (n <= 0 || (size_t)n >= cap) out[0] = '\0';
}

// A path inside the mounted filesystem or under the output folder: "/a/b", "/" for the root.
// `cap` is FS_MAX_PATH for everything that reaches FS.
static bool join_path(char* out, size_t cap, const char* base, const char* name) {
    const bool at_root = base[0] == '/' && base[1] == '\0';
    const int n = at_root ? snprintf(out, cap, "/%s", name)
                          : snprintf(out, cap, "%s/%s", base, name);
    return n > 0 && (size_t)n < cap;
}

// The part of an absolute path without its leading '/': what the tree and manifest list.
static const char* rel_of(const char* path) { return path[0] == '/' ? path + 1 : path; }

// ---------------------------------------------------------------------------------------------
// Low-level I/O
// ---------------------------------------------------------------------------------------------

static Result io_read(FsFile* f, s64 off, u8* buf, size_t n) {
    u64 got = 0;
    Result rc = fsFileRead(f, off, buf, n, FsReadOption_None, &got);
    if (R_VALUE(rc) == RC_BUFFER_UNUSABLE) {
        g_fs_used_bounce = true;
        u8 tmp[0x4000];
        for (size_t d = 0; d < n; d += sizeof tmp) {
            const size_t m = n - d < sizeof tmp ? n - d : sizeof tmp;
            got = 0;
            rc = fsFileRead(f, off + (s64)d, tmp, m, FsReadOption_None, &got);
            if (R_FAILED(rc)) return rc;
            if (got != m) return NBE_RC_SIZE_MISMATCH;
            memcpy(buf + d, tmp, m);
        }
        return 0;
    }
    if (R_FAILED(rc)) return rc;
    return got == n ? 0 : NBE_RC_SIZE_MISMATCH;
}

static Result io_write(FsFile* f, s64 off, const u8* buf, size_t n) {
    Result rc = fsFileWrite(f, off, buf, n, FsWriteOption_None);
    if (R_VALUE(rc) != RC_BUFFER_UNUSABLE) return rc;

    g_fs_used_bounce = true;
    u8 tmp[0x4000];
    for (size_t d = 0; d < n; d += sizeof tmp) {
        const size_t m = n - d < sizeof tmp ? n - d : sizeof tmp;
        memcpy(tmp, buf + d, m);
        rc = fsFileWrite(f, off + (s64)d, tmp, m, FsWriteOption_None);
        if (R_FAILED(rc)) return rc;
    }
    return 0;
}

// Text file writer: creates `path` empty and appends. The Append bit is required by the FS
// sysmodule for any write beyond the current length (0x307202); see the raw dumper.
typedef struct {
    FsFile f;
    s64 pos;
    Result rc;
    bool open;
} TextWriter;

static void tw_open(TextWriter* w, FsFileSystem* sd, const char* path) {
    memset(w, 0, sizeof *w);
    if (!path[0]) {
        w->rc = NBE_RC_BAD_SIZE;
        return;
    }
    w->rc = fsFsCreateFile(sd, path, 0, 0);
    if (R_SUCCEEDED(w->rc))
        w->rc = fsFsOpenFile(sd, path, FsOpenMode_Write | FsOpenMode_Append, &w->f);
    w->open = R_SUCCEEDED(w->rc);
}

static void tw_printf(TextWriter* w, const char* fmt, ...) {
    if (R_FAILED(w->rc)) return;
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof line - 1) n = (int)sizeof line - 1;
    w->rc = io_write(&w->f, w->pos, (const u8*)line, (size_t)n);
    if (R_SUCCEEDED(w->rc)) w->pos += n;
}

static Result tw_close(TextWriter* w) {
    if (!w->open) return R_SUCCEEDED(w->rc) ? NBE_RC_BAD_SIZE : w->rc;
    if (R_SUCCEEDED(w->rc)) w->rc = fsFileFlush(&w->f);
    fsFileClose(&w->f);
    w->open = false;
    return w->rc;
}

// ---------------------------------------------------------------------------------------------
// Walking and copying
// ---------------------------------------------------------------------------------------------

typedef struct {
    FsFileSystem* src;
    FsFileSystem* sd;
    const BisPartition* part;
    const char* prefix;   // "<out_dir>/<name>-fs"
    const char* folder;   // "<name>-fs" (the manifest's path prefix)
    const BisFsCallbacks* cb;
    BisFsResult* r;

    bool copying;         // false: count only
    int files, dirs;      // this pass
    s64 bytes;            // this pass, counted from the listing
    int done_files;
    s64 done_bytes;
    int expect_files;     // from the counting pass, for the progress line
    s64 expect_bytes;

    TextWriter tree, sha;
    bool tree_open, sha_open;

    int skipped_paths, skipped_oversize;
    bool cancel;
    u64 t0;
} State;

static bool tick(State* st, const char* path, const char* phase) {
    if (st->cancel) return false;
    if (!st->cb || !st->cb->progress) return true;
    BisFsProgress pg;
    memset(&pg, 0, sizeof pg);
    pg.part = st->part;
    pg.phase = phase;
    pg.rel = path;
    pg.files = st->done_files;
    pg.file_total = st->copying ? st->expect_files : 0;
    pg.done = st->done_bytes;
    pg.total = st->copying ? st->expect_bytes : 0;
    pg.elapsed_ns = bis_now_ns() - st->t0;
    if (!st->cb->progress(st->cb->user, &pg)) {
        st->cancel = true;
        return false;
    }
    return true;
}

// The copy's "-- then it stopped" bookkeeping: the entry and the result code.
static Result fail_at(State* st, Result rc, const char* path) {
    snprintf(st->r->rel, sizeof st->r->rel, "%s", path ? path : "");
    return rc;
}

static Result create_dir(State* st, const char* path) {
    char target[FS_MAX_PATH];
    if (!join_path(target, sizeof target, st->prefix, rel_of(path)))
        return fail_at(st, NBE_RC_BAD_SIZE, path);
    Result rc = fsFsCreateDirectory(st->sd, target);
    if (R_FAILED(rc)) return fail_at(st, rc, path);
    if (st->tree_open) tw_printf(&st->tree, "D %s\n", rel_of(path));
    return 0;
}

// Copy one file and verify what landed on the SD card. A file at or above BIS_PART_SIZE is
// skipped and the copy marked incomplete: nothing in the partitions this tool copies as files is
// expected to be that large, and the copy does not pretend to handle it.
static Result copy_file(State* st, const char* path) {
    FsFile src, dst;
    Sha256Context sha;
    u8 hash[32], check[32];
    char target[FS_MAX_PATH];
    s64 size = 0;
    bool src_open = false, dst_open = false;
    Result rc = 0;

    rc = fsFsOpenFile(st->src, path, FsOpenMode_Read, &src);
    if (R_FAILED(rc)) return fail_at(st, rc, path);
    src_open = true;
    rc = fsFileGetSize(&src, &size);
    if (R_FAILED(rc)) goto out;
    if (size < 0) {
        rc = NBE_RC_BAD_SIZE;
        goto out;
    }
    // At or above the limit it is skipped and the copy is marked incomplete: nothing in the
    // partitions copied as files is expected to be that large, and no part of this tool splits.
    if (size >= (s64)BIS_PART_SIZE) {
        st->skipped_oversize++;
        st->r->skipped_oversize = st->skipped_oversize;
        st->r->skipped = true;
        if (st->tree_open)
            tw_printf(&st->tree, "SKIP too large for one file (%lld B) %s\n", (long long)size,
                      rel_of(path));
        rc = 0;
        goto out;
    }

    if (!join_path(target, sizeof target, st->prefix, rel_of(path))) {
        rc = fail_at(st, NBE_RC_BAD_SIZE, path);
        goto out;
    }

    rc = fsFsCreateFile(st->sd, target, size, 0);
    if (R_FAILED(rc)) {
        rc = fail_at(st, rc, path);
        goto out;
    }
    rc = fsFsOpenFile(st->sd, target, FsOpenMode_Write, &dst);
    if (R_FAILED(rc)) {
        rc = fail_at(st, rc, path);
        goto out;
    }
    dst_open = true;

    sha256ContextCreate(&sha);
    for (s64 off = 0; off < size;) {
        const size_t n = (size_t)((size - off) < (s64)BIS_CHUNK_SIZE ? (size - off)
                                                                   : (s64)BIS_CHUNK_SIZE);
        rc = io_read(&src, off, g_fs_chunk, n);
        if (R_FAILED(rc)) {
            rc = fail_at(st, rc, path);
            goto out;
        }
        rc = io_write(&dst, off, g_fs_chunk, n);
        if (R_FAILED(rc)) {
            rc = fail_at(st, rc, path);
            goto out;
        }
        sha256ContextUpdate(&sha, g_fs_chunk, n);
        off += (s64)n;
        st->done_bytes += (s64)n;
        if (!tick(st, path, "copying")) { // cancelled: the caller deletes the folder
            rc = 0;
            goto out;
        }
    }
    rc = fsFileFlush(&dst);
    if (R_FAILED(rc)) {
        rc = fail_at(st, rc, path);
        goto out;
    }
    fsFileClose(&dst);
    dst_open = false;
    sha256ContextGetHash(&sha, hash);

    // What the SD card holds: the length asked for, and the same bytes. A filesystem that
    // cannot store the size, or a write that landed differently, must not pass silently.
    st->r->stage = "verify";
    rc = fsFsOpenFile(st->sd, target, FsOpenMode_Read, &dst);
    if (R_FAILED(rc)) {
        rc = fail_at(st, rc, path);
        goto out;
    }
    dst_open = true;
    s64 got_size = -1;
    rc = fsFileGetSize(&dst, &got_size);
    if (R_FAILED(rc)) {
        rc = fail_at(st, rc, path);
        goto out;
    }
    if (got_size != size) {
        rc = fail_at(st, NBE_RC_SIZE_MISMATCH, path);
        goto out;
    }
    sha256ContextCreate(&sha);
    for (s64 off = 0; off < size;) {
        const size_t n = (size_t)((size - off) < (s64)BIS_CHUNK_SIZE ? (size - off)
                                                                   : (s64)BIS_CHUNK_SIZE);
        rc = io_read(&dst, off, g_fs_chunk, n);
        if (R_FAILED(rc)) {
            rc = fail_at(st, rc, path);
            goto out;
        }
        sha256ContextUpdate(&sha, g_fs_chunk, n);
        off += (s64)n;
        if (!tick(st, path, "verifying")) {
            rc = 0;
            goto out;
        }
    }
    sha256ContextGetHash(&sha, check);
    if (memcmp(hash, check, sizeof hash) != 0) {
        rc = fail_at(st, NBE_RC_SIZE_MISMATCH, path);
        goto out;
    }
    fsFileClose(&dst);
    dst_open = false;
    st->r->stage = "copy";

    if (st->tree_open) tw_printf(&st->tree, "F %lld %s\n", (long long)size, rel_of(path));
    if (st->sha_open) {
        char hex[65];
        nbe_fmt_hex32(hash, hex);
        tw_printf(&st->sha, "%s  %s%s\n", hex, st->folder, path);
    }
    st->done_files++;
    rc = 0;

out:
    if (dst_open) fsFileClose(&dst);
    if (src_open) fsFileClose(&src);
    return rc;
}

// Walk one directory of the mounted filesystem, in and below `path` ("/...").
static Result walk_tree(State* st, const char* path, int depth) {
    FsDir dir;
    Result rc = fsFsOpenDirectory(st->src, path, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles,
                                  &dir);
    if (R_FAILED(rc)) return fail_at(st, rc, path);

    for (;;) {
        s64 n = 0;
        rc = fsDirRead(&dir, &n, FS_TREE_BATCH, g_ents[depth]);
        if (R_FAILED(rc)) {
            rc = fail_at(st, rc, path);
            break;
        }
        if (n <= 0) break;

        for (s64 i = 0; i < n; i++) {
            // Copy what this entry is before anything below it is walked: the batch buffer is
            // shared, and a recursive walk refills it.
            const FsDirectoryEntry* e = &g_ents[depth][i];
            char name[FS_MAX_PATH], child[FS_MAX_PATH];
            const s8 type = e->type;
            const s64 listed = e->file_size;
            const size_t nn = strnlen(e->name, sizeof e->name - 1);
            memcpy(name, e->name, nn);
            name[nn] = '\0';
            if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
            if (!join_path(child, sizeof child, path, name)) {
                st->skipped_paths++;
                st->r->skipped_paths = st->skipped_paths;
                st->r->skipped = true;
                if (st->tree_open) tw_printf(&st->tree, "SKIP path too long %s/%s\n", rel_of(path),
                                             name);
                continue;
            }

            if (type == FsDirEntryType_Dir) {
                st->dirs++;
                if (st->copying) {
                    rc = create_dir(st, child);
                    if (R_FAILED(rc)) goto out;
                }
                if (depth + 1 > FS_MAX_DEPTH) {
                    st->skipped_paths++;
                    st->r->skipped_paths = st->skipped_paths;
                    st->r->skipped = true;
                    if (st->tree_open)
                        tw_printf(&st->tree, "SKIP too deep %s\n", rel_of(child));
                    continue;
                }
                rc = walk_tree(st, child, depth + 1);
                if (R_FAILED(rc)) goto out;
                if (st->cancel) {
                    rc = 0;
                    goto out;
                }
            } else {
                st->files++;
                st->bytes += listed;
                if (st->copying) {
                    rc = copy_file(st, child);
                    if (R_FAILED(rc)) goto out;
                    if (st->cancel) {
                        rc = 0;
                        goto out;
                    }
                } else {
                    st->done_files++;
                    st->done_bytes += listed;
                    if (!tick(st, child, "counting")) {
                        rc = 0;
                        goto out;
                    }
                }
            }
        }
    }

out:
    fsDirClose(&dir);
    return rc;
}

// Every output path has to fit; an empty one means it did not.
static bool paths_ok(const char* a, const char* b, const char* c, const char* d) {
    return a[0] && b[0] && c[0] && d[0];
}

// ---------------------------------------------------------------------------------------------
// The mount-and-walk probe used by the scan
// ---------------------------------------------------------------------------------------------

static Result measure_with(FsFileSystem* fs, const BisPartition* p, BisFsTree* out, State* st,
                           BisFsResult* scratch) {
    memset(out, 0, sizeof *out);
    Result rc = fsOpenBisFileSystem(fs, (FsBisPartitionId)p->id, FS_MOUNT_PATH);
    if (R_FAILED(rc)) return rc;

    memset(st, 0, sizeof *st);
    memset(scratch, 0, sizeof *scratch);
    st->src = fs;
    st->part = p;
    st->r = scratch;
    st->t0 = bis_now_ns();
    rc = walk_tree(st, "/", 0);
    out->files = st->files;
    out->dirs = st->dirs;
    out->bytes = st->bytes;
    fsFsClose(fs);
    return rc;
}

Result bisfs_measure(const BisPartition* p, BisFsTree* out) {
    FsFileSystem fs;
    State st;
    BisFsResult scratch;
    memset(&fs, 0, sizeof fs);
    return measure_with(&fs, p, out, &st, &scratch);
}

void bisfs_probe_table(BisTable* t) {
    for (int i = 0; i < t->count; i++) {
        BisPartition* p = &t->parts[i];
        if (p->kind != BisKind_Fs) continue;
        BisFsTree tree;
        p->fs_rc = bisfs_measure(p, &tree);
        p->fs_mounted = R_SUCCEEDED(p->fs_rc) || tree.files + tree.dirs > 0;
        p->fs_files = tree.files;
        p->fs_dirs = tree.dirs;
        p->fs_bytes = tree.bytes;
        if (R_SUCCEEDED(p->fs_rc)) {
            t->fs_count++;
            t->fs_total += tree.bytes;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Output side files and the folder
// ---------------------------------------------------------------------------------------------

static void output_paths(char* prefix, char* sha, char* info, char* tree, const char* out_dir,
                         const char* name) {
    fs_prefix(prefix, FS_MAX_PATH, out_dir, name);
    fs_sidecar(sha, FS_MAX_PATH, prefix, ".sha256");
    fs_sidecar(info, FS_MAX_PATH, prefix, ".info");
    fs_sidecar(tree, FS_MAX_PATH, prefix, ".tree.txt");
}

static bool path_exists(FsFileSystem* sd, const char* path) {
    FsDirEntryType type = FsDirEntryType_File;
    return path[0] && R_SUCCEEDED(fsFsGetEntryType(sd, path, &type));
}

bool bisfs_outputs_exist(FsFileSystem* sd, const char* out_dir, const char* name) {
    char prefix[FS_MAX_PATH], sha[FS_MAX_PATH], info[FS_MAX_PATH], tree[FS_MAX_PATH];
    output_paths(prefix, sha, info, tree, out_dir, name);
    return path_exists(sd, prefix) || path_exists(sd, sha) || path_exists(sd, info) ||
           path_exists(sd, tree);
}

static Result delete_one(FsFileSystem* sd, const char* path) {
    FsDirEntryType type = FsDirEntryType_File;
    Result rc = fsFsGetEntryType(sd, path, &type);
    if (R_FAILED(rc)) return 0; // nothing there
    if (type == FsDirEntryType_Dir) return fsFsDeleteDirectoryRecursively(sd, path);
    rc = fsFsDeleteFile(sd, path);
    return R_VALUE(rc) == 0x202 ? 0 : rc; // PathNotFound: it raced away, nothing to do
}

Result bisfs_delete_outputs(FsFileSystem* sd, const char* out_dir, const char* name) {
    char prefix[FS_MAX_PATH], sha[FS_MAX_PATH], info[FS_MAX_PATH], tree[FS_MAX_PATH];
    output_paths(prefix, sha, info, tree, out_dir, name);
    Result err = delete_one(sd, prefix);
    const char* more[3] = { sha, info, tree };
    for (int i = 0; i < 3; i++) {
        const Result rc = delete_one(sd, more[i]);
        if (R_FAILED(rc) && R_SUCCEEDED(err)) err = rc;
    }
    return err;
}

static s64 sidecar_size(FsFileSystem* sd, const char* path) {
    FsFile f;
    s64 len = -1;
    Result rc = fsFsOpenFile(sd, path, FsOpenMode_Read, &f);
    if (R_SUCCEEDED(rc)) {
        rc = fsFileGetSize(&f, &len);
        fsFileClose(&f);
    }
    return R_SUCCEEDED(rc) && len >= 0 ? len : -1;
}

s64 bisfs_outputs_size(FsFileSystem* sd, const char* out_dir, const char* name) {
    char prefix[FS_MAX_PATH], sha[FS_MAX_PATH], info[FS_MAX_PATH], tree[FS_MAX_PATH];
    output_paths(prefix, sha, info, tree, out_dir, name);
    if (!prefix[0] || !sha[0] || !info[0] || !tree[0]) return -1;

    s64 total = 0;
    if (path_exists(sd, prefix)) {
        State st;
        BisFsResult scratch;
        memset(&st, 0, sizeof st);
        memset(&scratch, 0, sizeof scratch);
        st.src = sd;
        st.r = &scratch;
        st.t0 = bis_now_ns();
        if (R_FAILED(walk_tree(&st, prefix, 0))) return -1;
        total += st.bytes;
    }
    const char* more[3] = { sha, info, tree };
    for (int i = 0; i < 3; i++) {
        if (!path_exists(sd, more[i])) continue;
        const s64 len = sidecar_size(sd, more[i]);
        if (len < 0) return -1;
        total += len;
    }
    return total;
}

// ---------------------------------------------------------------------------------------------
// The copy
// ---------------------------------------------------------------------------------------------

BisFsStatus bisfs_copy(const BisPartition* p, FsFileSystem* sd, const char* out_dir,
                       const BisFsCallbacks* cb, BisFsResult* r) {
    FsFileSystem src;
    FsFileSystem* srcp = NULL;
    State st;
    char prefix[FS_MAX_PATH] = "", sha[FS_MAX_PATH] = "", info[FS_MAX_PATH] = "", tree[FS_MAX_PATH] = "";
    char folder[80];
    bool replacing = false, ok = false;
    const u64 t0 = bis_now_ns();

    memset(&st, 0, sizeof st);
    memset(r, 0, sizeof *r);
    g_fs_used_bounce = false;
    r->status = BisFs_Error;
    r->stage = "plan";
    r->rc = 0;

    if ((int)strlen(p->name) + (int)strlen(FS_FOLDER_SUFFIX) >= (int)sizeof folder) {
        setmsg(r->message, sizeof r->message, "the name %s is too long for an output folder",
               p->name);
        goto cleanup;
    }
    snprintf(folder, sizeof folder, "%s" FS_FOLDER_SUFFIX, p->name);
    output_paths(prefix, sha, info, tree, out_dir, p->name);
    if (!paths_ok(prefix, sha, info, tree)) {
        setmsg(r->message, sizeof r->message, "the output paths for %s do not fit", p->name);
        goto cleanup;
    }
    snprintf(r->dir, sizeof r->dir, "%s", prefix);

    r->stage = "mount";
    r->rc = fsOpenBisFileSystem(&src, (FsBisPartitionId)p->id, FS_MOUNT_PATH);
    if (R_FAILED(r->rc)) {
        setmsg(r->message, sizeof r->message, "OpenBisFileSystem(%u) failed", p->id);
        goto cleanup;
    }
    srcp = &src;

    // First pass: count and find anything that cannot be copied, before an earlier copy of this
    // partition is touched.
    memset(&st, 0, sizeof st);
    st.src = &src;
    st.sd = sd;
    st.part = p;
    st.prefix = prefix;
    st.folder = folder;
    st.cb = cb;
    st.r = r;
    st.t0 = t0;

    r->stage = "walk";
    r->rc = walk_tree(&st, "/", 0);
    if (st.cancel) {
        r->status = BisFs_Cancelled;
        r->stage = "progress";
        setmsg(r->message, sizeof r->message, "cancelled while counting the files");
        goto cleanup;
    }
    if (R_FAILED(r->rc)) {
        setmsg(r->message, sizeof r->message, "walking %s (at %s) failed", p->name, r->rel);
        goto cleanup;
    }
    r->files = st.files;
    r->dirs = st.dirs;
    r->size = st.bytes;
    r->skipped_paths = st.skipped_paths;
    r->skipped_oversize = st.skipped_oversize;
    r->skipped = r->skipped_paths > 0 || r->skipped_oversize > 0;

    r->stage = "replace";
    r->rc = bisfs_delete_outputs(sd, out_dir, p->name);
    if (R_FAILED(r->rc)) {
        setmsg(r->message, sizeof r->message, "removing the previous files of %s failed", p->name);
        goto cleanup;
    }
    replacing = true; // from here on the new copy owns the name

    r->stage = "create";
    r->rc = fsFsCreateDirectory(sd, prefix);
    if (R_FAILED(r->rc)) {
        setmsg(r->message, sizeof r->message, "creating %s failed", prefix);
        goto cleanup;
    }

    tw_open(&st.tree, sd, tree);
    st.tree_open = R_SUCCEEDED(st.tree.rc);
    if (!st.tree_open) {
        r->rc = st.tree.rc;
        r->stage = "tree";
        setmsg(r->message, sizeof r->message, "writing %s failed", tree);
        goto cleanup;
    }
    tw_printf(&st.tree, "# %s %s files of %s (id %u), %d file(s), %d director%s\n", NBE_APP_NAME,
              NBE_APP_VERSION, p->name, p->id, r->files, r->dirs, r->dirs == 1 ? "y" : "ies");
    tw_printf(&st.tree, "# entries: 'F <bytes> <path>', 'D <path>', 'SKIP <why> <path>'\n");

    tw_open(&st.sha, sd, sha);
    st.sha_open = R_SUCCEEDED(st.sha.rc);
    if (!st.sha_open) {
        r->rc = st.sha.rc;
        r->stage = "sha256";
        setmsg(r->message, sizeof r->message, "writing %s failed", sha);
        goto cleanup;
    }
    tw_printf(&st.sha, "# SHA-256 of every file, sha256sum -c format (run from sdmc:%s)\n",
              out_dir);

    // Second pass: the copy itself.
    const int kept_skipped_paths = st.skipped_paths, kept_skipped_oversize = st.skipped_oversize;
    st.expect_files = st.files;
    st.expect_bytes = st.bytes;
    st.copying = true;
    st.files = st.dirs = 0;
    st.bytes = 0;
    st.done_files = 0;
    st.done_bytes = 0;
    st.skipped_paths = st.skipped_oversize = 0;

    r->stage = "copy";
    r->rc = walk_tree(&st, "/", 0);
    const bool cancelled = st.cancel;
    const Result tree_rc = tw_close(&st.tree);
    st.tree_open = false;
    const Result sha_rc = tw_close(&st.sha);
    st.sha_open = false;

    r->files = st.done_files;
    r->dirs = st.dirs;
    r->size = st.done_bytes;
    r->skipped_paths = kept_skipped_paths + st.skipped_paths;
    r->skipped_oversize = kept_skipped_oversize + st.skipped_oversize;
    r->skipped = r->skipped_paths > 0 || r->skipped_oversize > 0;

    if (cancelled) {
        r->status = BisFs_Cancelled;
        r->stage = "progress";
        setmsg(r->message, sizeof r->message, "cancelled after %d file(s)", r->files);
        goto cleanup;
    }
    if (R_FAILED(r->rc)) {
        setmsg(r->message, sizeof r->message, "copying (at %s) failed", r->rel);
        goto cleanup;
    }
    if (R_FAILED(tree_rc)) {
        r->rc = tree_rc;
        r->stage = "tree";
        setmsg(r->message, sizeof r->message, "writing %s failed", tree);
        goto cleanup;
    }
    if (R_FAILED(sha_rc)) {
        r->rc = sha_rc;
        r->stage = "sha256";
        setmsg(r->message, sizeof r->message, "writing %s failed", sha);
        goto cleanup;
    }

    r->stage = "info";
    {
        TextWriter w;
        const u64 ms = (bis_now_ns() - t0) / 1000000ULL;
        tw_open(&w, sd, info);
        tw_printf(&w, "# written by %s %s (%s)\n", NBE_APP_NAME, NBE_APP_VERSION, nbe_platform());
        tw_printf(&w, "timestamp_unix=%lld\n", (long long)time(NULL));
        tw_printf(&w, "partition_id=%u\n", p->id);
        tw_printf(&w, "partition_name=%s\n", p->name);
        if (p->alias) tw_printf(&w, "partition_alias=%s\n", p->alias);
        tw_printf(&w, "kind=filesystem\n");
        tw_printf(&w, "folder=%s\n", folder);
        tw_printf(&w, "files=%d\n", r->files);
        tw_printf(&w, "dirs=%d\n", r->dirs);
        tw_printf(&w, "size=%lld\n", (long long)r->size);
        tw_printf(&w, "skipped_paths=%d\n", r->skipped_paths);
        tw_printf(&w, "skipped_oversize=%d\n", r->skipped_oversize);
        tw_printf(&w, "elapsed_ms=%llu\n", (unsigned long long)ms);
        tw_printf(&w, "status=%s\n", r->skipped ? "incomplete" : "ok");
        r->rc = tw_close(&w);
        if (R_FAILED(r->rc)) {
            setmsg(r->message, sizeof r->message, "writing %s failed", info);
            goto cleanup;
        }
    }

    // Harmless on the SD card, as in the raw dumper.
    r->stage = "commit";
    (void)fsFsCommit(sd);

    ok = true;
    r->status = BisFs_Ok;
    r->rc = 0;
    r->stage = "done";
    {
        char sz[24];
        nbe_fmt_size(sz, sizeof sz, r->size);
        if (r->skipped)
            setmsg(r->message, sizeof r->message,
                   "copied %d file(s), %s, but skipped %d entr%s: the copy is incomplete", r->files,
                   sz, r->skipped_paths + r->skipped_oversize,
                   r->skipped_paths + r->skipped_oversize == 1 ? "y" : "ies");
        else
            setmsg(r->message, sizeof r->message, "copied %d file(s), %s into %s", r->files, sz,
                   folder);
    }

cleanup:
    if (st.tree_open) tw_close(&st.tree);
    if (st.sha_open) tw_close(&st.sha);
    if (srcp) fsFsClose(srcp);
    r->skipped = r->skipped_paths > 0 || r->skipped_oversize > 0;
    r->used_bounce = g_fs_used_bounce;
    if (!ok && replacing) {
        const Result rc = bisfs_delete_outputs(sd, out_dir, p->name);
        if (R_FAILED(rc)) {
            const size_t n = strlen(r->message);
            snprintf(r->message + n, sizeof r->message - n,
                     " (and deleting the leftovers failed: %08x)", (unsigned)rc);
        }
    }
    r->elapsed_ns = bis_now_ns() - t0;
    return r->status;
}
