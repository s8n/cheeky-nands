// Host tests for the filesystem copy (source/bisfs.c, compiled unchanged with NBE_HOST_TEST).
// The "console" filesystem is a directory tree behind the shim's OpenBisFileSystem; the SD card
// is another. Independent oracles: the copied files are compared with the model byte for byte,
// and the .sha256 sidecar is checked with coreutils sha256sum -c.
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>
#include "shim.h"
#include "bis.h"
#include "bisfs.h"
#include "nbe_fmt.h"

static int g_checks, g_failures;

#define CHECK(cond, ...) \
    do { \
        g_checks++; \
        if (!(cond)) { \
            g_failures++; \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__); \
            printf("\n"); \
        } \
    } while (0)

#define OUT_DIR "/dumps"
#define PART_ID 28
#define PART_NAME "CalibrationFile"
#define RC_READ_FAIL  0x11112222
#define RC_CREATE_FAIL 0x33334444

static char g_root[512], g_sd[600], g_fs_root[700];
static FsFileSystem g_fs;

typedef struct {
    int calls;
    int cancel_at; // -1: never; else return false at this call (1-based)
    s64 last_done;
} Ctx;

static BisFsProgress g_last_pg;

static bool on_progress(void* user, const BisFsProgress* pg) {
    Ctx* c = user;
    g_last_pg = *pg;
    g_last_pg.part = NULL;
    c->calls++;
    c->last_done = pg->done;
    CHECK(pg->part != NULL && pg->phase != NULL && pg->rel != NULL, "progress has no part/phase");
    return c->cancel_at < 0 || c->calls < c->cancel_at;
}

// ---- world -----------------------------------------------------------------------------------

#ifndef NBE_TEST_TMPDIR
#define NBE_TEST_TMPDIR "build-host/tmp"
#endif

static void remove_tree(const char* path) {
    DIR* d = opendir(path);
    if (d) {
        const struct dirent* e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char sub[1200];
            snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
            remove_tree(sub);
        }
        closedir(d);
    }
    remove(path);
}

static void make_dirs(const char* path) {
    char buf[1200];
    snprintf(buf, sizeof buf, "%s", path);
    for (char* s = buf + 1; *s; s++) {
        if (*s != '/') continue;
        *s = '\0';
        mkdir(buf, 0755);
        *s = '/';
    }
    mkdir(buf, 0755);
}

static bool g_world_ready;

static void remove_world(void) {
    if (g_world_ready) remove_tree(g_root);
}

static void world(void) {
    if (!g_world_ready) {
        char tmpl[1200];
        make_dirs(NBE_TEST_TMPDIR);
        snprintf(tmpl, sizeof tmpl, "%s/run-XXXXXX", NBE_TEST_TMPDIR);
        const char* d = mkdtemp(tmpl);
        if (!d) {
            printf("cannot create a run directory in %s: %s\n", NBE_TEST_TMPDIR, strerror(errno));
            exit(2);
        }
        if (strlen(d) > 300) {
            printf("NBE_TEST_TMPDIR is too long for the test's path buffers: %s\n", d);
            exit(2);
        }
        snprintf(g_root, sizeof g_root, "%s", d);
        snprintf(g_sd, sizeof g_sd, "%s/sdcard", g_root);
        snprintf(g_fs_root, sizeof g_fs_root, "%s/console-fs", g_root);
        atexit(remove_world);
        g_world_ready = true;
    }
    shim_init(g_sd);
    g_fs.root = g_sd;
    remove_tree(g_sd);
    remove_tree(g_fs_root);
    make_dirs(g_sd);
    make_dirs(g_fs_root);
    char dumps[1200];
    snprintf(dumps, sizeof dumps, "%s" OUT_DIR, g_sd);
    mkdir(dumps, 0755);
}

// ---- the model filesystem and the SD card ----------------------------------------------------

static const char* model(const char* rel) {
    static char out[4][1200];
    static int i;
    char* o = out[i++ & 3];
    snprintf(o, sizeof out[0], "%s%s", g_fs_root, rel);
    return o;
}

static s64 fsize(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) ? (s64)st.st_size : -1;
}

static void mkdir_model(const char* rel) { make_dirs(model(rel)); }

static void mkfile(const char* rel, s64 size, u64 seed) {
    const char* p = model(rel);
    char dir[1200];
    snprintf(dir, sizeof dir, "%s", p);
    char* slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        make_dirs(dir);
    }
    shim_make_image(p, size, seed, NULL, 0);
    CHECK(fsize(p) == size, "model file %s has size %lld", rel, (long long)fsize(p));
}

static bool is_dir(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static const char* sd(const char* rel) {
    static char out[4][1200];
    static int i;
    char* o = out[i++ & 3];
    snprintf(o, sizeof out[0], "%s%s", g_sd, rel);
    return o;
}

static int sha256sum_check(void) { // the manifest, from the output directory
    char cmd[1400];
    snprintf(cmd, sizeof cmd, "cd '%s" OUT_DIR "' && sha256sum -c " PART_NAME
             "-fs.sha256 >/dev/null 2>&1", g_sd);
    return system(cmd);
}

static char* slurp(const char* path, char* buf, size_t cap) {
    buf[0] = '\0';
    FILE* f = fopen(path, "rb");
    if (!f) return buf;
    const size_t n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static BisPartition part(void) {
    BisPartition p;
    memset(&p, 0, sizeof p);
    p.id = PART_ID;
    p.kind = BisKind_Fs;
    snprintf(p.name, sizeof p.name, "%s", PART_NAME);
    p.alias = "PRODINFOF";
    return p;
}

static BisFsStatus do_copy(Ctx* c, BisFsResult* r) {
    BisPartition p = part();
    BisFsCallbacks cb = { c, on_progress, NULL };
    return bisfs_copy(&p, &g_fs, OUT_DIR, &cb, r);
}

static const char* out(const char* rel) { // a path under the output folder
    static char o[4][1200];
    static int i;
    char* p = o[i++ & 3];
    snprintf(p, sizeof o[0], "%s" OUT_DIR "/" PART_NAME "-fs%s", g_sd, rel);
    return p;
}

// ---- scenarios -------------------------------------------------------------------------------

static void test_flat(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a-empty.bin", 0, 1);
    mkfile("/b.bin", 17, 2);
    mkfile("/c.bin", 5000, 3);
    shim_fs_set(PART_ID, g_fs_root);

    const BisFsStatus s = do_copy(&c, &r);
    CHECK(s == BisFs_Ok && r.status == BisFs_Ok, "copy: status %d stage %s rc %08x: %s", (int)s,
          r.stage ? r.stage : "?", (unsigned)r.rc, r.message);
    if (s != BisFs_Ok) return;
    CHECK(r.files == 3 && r.size == 5017, "%d file(s), %lld bytes", r.files, (long long)r.size);
    CHECK(strcmp(r.dir, OUT_DIR "/" PART_NAME "-fs") == 0, "result folder %s", r.dir);
    CHECK(fsize(out("/a-empty.bin")) == 0 && fsize(out("/b.bin")) == 17 &&
              fsize(out("/c.bin")) == 5000,
          "copied sizes are wrong");
    CHECK(shim_files_equal(out("/b.bin"), model("/b.bin")), "b.bin differs");
    CHECK(shim_files_equal(out("/c.bin"), model("/c.bin")), "c.bin differs");
    CHECK(shim_files_equal(model("/c.bin"), model("/c.bin")), "the model vanished");
    CHECK(sha256sum_check() == 0, "sha256sum -c rejects the manifest");
    CHECK(fsize(sd(OUT_DIR "/" PART_NAME "-fs.info")) > 0 &&
              fsize(sd(OUT_DIR "/" PART_NAME "-fs.tree.txt")) > 0,
          "side files missing");
    {
        static char buf[4096];
        slurp(sd(OUT_DIR "/" PART_NAME "-fs.info"), buf, sizeof buf);
        CHECK(strstr(buf, "partition_id=28") && strstr(buf, "kind=filesystem") &&
                  strstr(buf, "files=3") && strstr(buf, "status=ok"),
              "the .info does not describe the copy:\n%s", buf);
        CHECK(strstr(buf, "partition_alias=PRODINFOF") != NULL, "the .info loses the alias");
    }
    {
        static char buf[4096];
        slurp(sd(OUT_DIR "/" PART_NAME "-fs.tree.txt"), buf, sizeof buf);
        CHECK(strstr(buf, "F 17 b.bin") && strstr(buf, "F 5000 c.bin") &&
                  strstr(buf, "F 0 a-empty.bin"),
              "the .tree.txt does not list the files:\n%s", buf);
    }
    CHECK(bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "outputs_exist says no");
    CHECK(bisfs_outputs_size(&g_fs, OUT_DIR, PART_NAME) > 5017, "outputs_size too small");
    CHECK(c.calls > 0 && g_last_pg.files > 0, "no progress was reported");
}

static void test_nested(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkdir_model("/dir1");
    mkdir_model("/dir1/dir2");
    mkdir_model("/empty");
    mkfile("/dir1/x.bin", 100, 4);
    mkfile("/dir1/dir2/y.bin", 200, 5);
    mkfile("/top.bin", 1, 6);
    shim_fs_set(PART_ID, g_fs_root);

    const BisFsStatus s = do_copy(&c, &r);
    CHECK(s == BisFs_Ok, "copy: %s", r.message);
    if (s != BisFs_Ok) return;
    CHECK(r.files == 3 && r.dirs == 3, "%d files, %d dirs", r.files, r.dirs);
    CHECK(is_dir(out("/dir1")) && is_dir(out("/dir1/dir2")) && is_dir(out("/empty")),
          "a copied directory is missing");
    CHECK(shim_files_equal(out("/dir1/x.bin"), model("/dir1/x.bin")), "x.bin differs");
    CHECK(shim_files_equal(out("/dir1/dir2/y.bin"), model("/dir1/dir2/y.bin")), "y.bin differs");
    CHECK(sha256sum_check() == 0, "sha256sum -c rejects a nested manifest");
    {
        static char buf[4096];
        slurp(sd(OUT_DIR "/" PART_NAME "-fs.tree.txt"), buf, sizeof buf);
        CHECK(strstr(buf, "D dir1") && strstr(buf, "D dir1/dir2") && strstr(buf, "D empty"),
              "the tree does not list the directories:\n%s", buf);
        CHECK(strstr(buf, "F 200 dir1/dir2/y.bin") != NULL, "a nested file is not in the tree");
    }
}

static void test_mount_refused(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a.bin", 10, 7);
    shim_fs_deny(PART_ID, 0x320002); // PermissionDenied
    CHECK(do_copy(&c, &r) == BisFs_Error, "a refused mount passed");
    CHECK(strcmp(r.stage, "mount") == 0 && r.rc == 0x320002, "stage %s rc %08x", r.stage,
          (unsigned)r.rc);
    CHECK(strstr(r.message, "OpenBisFileSystem(28)") != NULL, "message: %s", r.message);
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "something was written");

    // An id that is not a filesystem at all: FS answers InvalidArgument.
    world();
    shim_fs_set(PART_ID, g_fs_root);
    shim_fs_deny(PART_ID, 0x2EE202);
    CHECK(do_copy(&c, &r) == BisFs_Error && r.rc == 0x2EE202, "rc %08x", (unsigned)r.rc);
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "something was written");
}

static void test_cancel_counting(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a.bin", 10, 8);
    shim_fs_set(PART_ID, g_fs_root);
    CHECK(do_copy(&c, &r) == BisFs_Ok, "the first copy failed: %s", r.message);

    // A second copy, cancelled while counting: the earlier one must be untouched.
    mkfile("/b.bin", 20, 9);
    c.calls = 0;
    c.cancel_at = 1;
    CHECK(do_copy(&c, &r) == BisFs_Cancelled, "cancelling during the walk did not stop it");
    CHECK(strcmp(r.stage, "progress") == 0 && r.files == 0, "stage %s files %d", r.stage, r.files);
    CHECK(bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "the earlier copy was lost");
    CHECK(fsize(out("/a.bin")) == 10, "the earlier copy was damaged");
    CHECK(fsize(out("/b.bin")) < 0, "the cancelled copy wrote a file");
}

static void test_cancel_copy(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a.bin", 5000, 10);
    shim_fs_set(PART_ID, g_fs_root);

    c.calls = 0;
    c.cancel_at = 2; // the walk makes one call, the copy of a.bin the next
    CHECK(do_copy(&c, &r) == BisFs_Cancelled, "cancelling during the copy did not stop it");
    CHECK(strcmp(r.stage, "progress") == 0, "stage %s", r.stage);
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "a cancelled copy left files behind");
}

static void test_read_failure(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a.bin", 5000, 11);
    shim_fs_set(PART_ID, g_fs_root);
    shim_fs_fail_read_at(0, RC_READ_FAIL, 1); // the first source read, in the copy pass

    CHECK(do_copy(&c, &r) == BisFs_Error, "a failing read passed");
    CHECK(r.rc == RC_READ_FAIL && strcmp(r.stage, "copy") == 0, "stage %s rc %08x", r.stage,
          (unsigned)r.rc);
    CHECK(strstr(r.rel, "a.bin") != NULL, "the failing file is not named: %s", r.rel);
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "a failed copy left files behind");
}

static void test_create_failure(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a.bin", 10, 12);
    shim_fs_set(PART_ID, g_fs_root);
    shim_fs_fail_create(".bin", RC_CREATE_FAIL);

    CHECK(do_copy(&c, &r) == BisFs_Error, "a failing CreateFile passed");
    CHECK(r.rc == RC_CREATE_FAIL, "rc %08x", (unsigned)r.rc);
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "a failed copy left files behind");
}

static void test_write_that_did_not_take(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a.bin", 5000, 13);
    shim_fs_set(PART_ID, g_fs_root);
    shim_fs_corrupt_write_at("/a.bin", 100); // one byte of the copy lands flipped

    CHECK(do_copy(&c, &r) == BisFs_Error, "a write that landed differently passed");
    CHECK(r.rc == NBE_RC_SIZE_MISMATCH && strcmp(r.stage, "verify") == 0,
          "stage %s rc %08x", r.stage, (unsigned)r.rc);
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "a failed verify left the files behind");
}

static void test_size_mismatch(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a.bin", 5000, 32);
    shim_fs_set(PART_ID, g_fs_root);
    shim_fs_size_skew(-3); // the length the card keeps is short of what was asked for

    CHECK(do_copy(&c, &r) == BisFs_Error, "a file that came back short passed");
    CHECK(r.rc == NBE_RC_SIZE_MISMATCH && strcmp(r.stage, "verify") == 0, "stage %s rc %08x",
          r.stage, (unsigned)r.rc);
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME),
          "a copy that failed the length check left files behind");
}

static void test_oversize_skipped(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/small.bin", 10, 14);
    mkfile("/huge.bin", (s64)BIS_PART_SIZE, 15); // one byte more than a single file may hold
    shim_fs_set(PART_ID, g_fs_root);

    CHECK(do_copy(&c, &r) == BisFs_Ok, "copy: %s", r.message);
    CHECK(r.skipped && r.skipped_oversize == 1, "skipped %d, oversize %d", r.skipped,
          r.skipped_oversize);
    CHECK(r.files == 1 && fsize(out("/small.bin")) == 10, "%d files copied", r.files);
    CHECK(fsize(out("/huge.bin")) < 0, "the oversize file was written anyway");
    {
        static char buf[4096];
        slurp(sd(OUT_DIR "/" PART_NAME "-fs.tree.txt"), buf, sizeof buf);
        CHECK(strstr(buf, "SKIP too large") != NULL, "the skip is not in the tree:\n%s", buf);
        slurp(sd(OUT_DIR "/" PART_NAME "-fs.info"), buf, sizeof buf);
        CHECK(strstr(buf, "status=incomplete") && strstr(buf, "skipped_oversize=1"),
              "the .info does not mark the copy incomplete:\n%s", buf);
    }
    CHECK(sha256sum_check() == 0, "the manifest of a partly copied tree is wrong");
}

static void test_path_too_long(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    char seg[220], path[1000];
    world();
    mkfile("/ok.bin", 5, 16);
    seg[0] = '/';
    for (int i = 0; i < 200; i++) seg[1 + i] = (char)('a' + (i % 26));
    seg[201] = '\0';
    snprintf(path, sizeof path, "%s%s%s%s/deep.bin", seg, seg, seg, seg);
    mkfile(path, 10, 17);
    shim_fs_set(PART_ID, g_fs_root);

    CHECK(do_copy(&c, &r) == BisFs_Ok, "copy: %s", r.message);
    CHECK(r.skipped && r.skipped_paths >= 1, "skipped %d, paths %d", r.skipped, r.skipped_paths);
    CHECK(fsize(out("/ok.bin")) == 5, "the copyable file was not copied");
    {
        static char buf[8192];
        slurp(sd(OUT_DIR "/" PART_NAME "-fs.tree.txt"), buf, sizeof buf);
        CHECK(strstr(buf, "SKIP path too long") != NULL, "the skipped path is not in the tree");
    }
}

static void test_too_deep(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    char path[600] = "";
    world();
    for (int i = 0; i < 30; i++) {
        char seg[16];
        snprintf(seg, sizeof seg, "/d%d", i);
        strncat(path, seg, sizeof path - strlen(path) - 1);
    }
    char file[700];
    snprintf(file, sizeof file, "%s/x.bin", path);
    mkfile(file, 7, 18);
    shim_fs_set(PART_ID, g_fs_root);

    CHECK(do_copy(&c, &r) == BisFs_Ok, "copy: %s", r.message);
    CHECK(r.skipped && r.skipped_paths >= 1, "a tree deeper than the limit was not skipped");
    CHECK(fsize(out("/x.bin")) < 0, "a file below the depth limit was copied");
}

static void test_overwrite(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/old.bin", 10, 19);
    shim_fs_set(PART_ID, g_fs_root);
    CHECK(do_copy(&c, &r) == BisFs_Ok, "first copy: %s", r.message);
    CHECK(fsize(out("/old.bin")) == 10, "first copy has no old.bin");

    // Change the model: another file, and the old one gone.
    remove(model("/old.bin"));
    mkfile("/new.bin", 20, 20);
    CHECK(do_copy(&c, &r) == BisFs_Ok, "second copy: %s", r.message);
    CHECK(fsize(out("/new.bin")) == 20, "the new file is missing");
    CHECK(fsize(out("/old.bin")) < 0, "the earlier copy's file survived the replacement");
    CHECK(sha256sum_check() == 0, "the replaced manifest is wrong");
}

static void test_output_helpers(void) {
    world();
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "outputs exist on an empty card");
    CHECK(bisfs_outputs_size(&g_fs, OUT_DIR, PART_NAME) == 0, "size of nothing");
    CHECK(bisfs_delete_outputs(&g_fs, OUT_DIR, PART_NAME) == 0, "deleting nothing failed");

    // A folder and its side files, without a copy: the helpers must see and remove them.
    mkdir(sd(OUT_DIR "/" PART_NAME "-fs"), 0755);
    shim_make_image(sd(OUT_DIR "/" PART_NAME "-fs/tree.bin"), 100, 21, NULL, 0);
    shim_make_image(sd(OUT_DIR "/" PART_NAME "-fs.sha256"), 10, 22, NULL, 0);
    shim_make_image(sd(OUT_DIR "/" PART_NAME "-fs.info"), 20, 23, NULL, 0);
    shim_make_image(sd(OUT_DIR "/" PART_NAME "-fs.tree.txt"), 30, 24, NULL, 0);
    CHECK(bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "outputs_exist says no");
    const s64 size = bisfs_outputs_size(&g_fs, OUT_DIR, PART_NAME);
    CHECK(size == 160, "outputs_size %lld, expected 160", (long long)size);
    CHECK(bisfs_delete_outputs(&g_fs, OUT_DIR, PART_NAME) == 0, "delete failed");
    CHECK(!bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "outputs survived the delete");
}

static void test_measure_and_probe(void) {
    char img[900];
    BisTable t;
    world();
    mkfile("/f1.bin", 10, 25);
    mkfile("/dir/f2.bin", 20, 26);
    shim_fs_set(PART_ID, g_fs_root);
    shim_storage_deny(PART_ID, 0x2EE202); // raw handle refused, as on a Switch 2

    BisFsTree tree;
    BisPartition mp = part();
    CHECK(bisfs_measure(&mp, &tree) == 0, "measure failed");
    CHECK(tree.files == 2 && tree.dirs == 1 && tree.bytes == 30, "measure: %d files, %d dirs, %lld",
          tree.files, tree.dirs, (long long)tree.bytes);

    bis_scan_as(&t, true);
    const BisPartition* p = NULL;
    for (int i = 0; i < t.count; i++)
        if (t.parts[i].id == PART_ID) p = &t.parts[i];
    CHECK(p != NULL, "id 28 is not in the table");
    if (p) {
        CHECK(p->kind == BisKind_Fs, "id 28 has kind %d", (int)p->kind);
        CHECK(!p->openable && p->open_rc == 0x2EE202, "the raw refusal was not recorded");
        CHECK(R_SUCCEEDED(p->fs_rc) && p->fs_mounted, "the mount result: %08x", (unsigned)p->fs_rc);
        CHECK(p->fs_files == 2 && p->fs_bytes == 30, "row counts: %d files, %lld bytes",
              p->fs_files, (long long)p->fs_bytes);
        CHECK(strcmp(nbe_result_hint(p->open_rc), "InvalidArgument") == 0, "hint");
    }
    CHECK(t.fs_count == 1 && t.fs_total == 30, "table: %d filesystems, %lld bytes", t.fs_count,
          (long long)t.fs_total);
    CHECK(t.openable_count == 0 && t.openable_total == 0, "raw totals were counted anyway");

    // The same row with a raw handle as well (a Switch 1): still no raw bytes in the totals.
    world();
    mkfile("/f1.bin", 10, 27);
    snprintf(img, sizeof img, "%s/raw28.bin", g_root);
    shim_make_image(img, 4096, 28, NULL, 0);
    shim_storage_set(PART_ID, img);
    shim_fs_set(PART_ID, g_fs_root);
    bis_scan_as(&t, false);
    p = NULL;
    for (int i = 0; i < t.count; i++)
        if (t.parts[i].id == PART_ID) p = &t.parts[i];
    CHECK(p && p->openable && p->size == 4096, "the raw handle of id 28 was not listed");
    CHECK(t.openable_count == 0 && t.openable_total == 0,
          "id 28's raw size is in the raw totals: %d, %lld", t.openable_count,
          (long long)t.openable_total);
    CHECK(t.fs_count == 1 && t.fs_total == 10, "fs totals: %d, %lld", t.fs_count,
          (long long)t.fs_total);
}

static void test_unmounted_row(void) {
    BisTable t;
    world();
    // No shim_fs_set: the mount is refused like a non-FAT id.
    bis_scan_as(&t, false);
    const BisPartition* p = NULL;
    for (int i = 0; i < t.count; i++)
        if (t.parts[i].id == PART_ID) p = &t.parts[i];
    CHECK(p != NULL, "id 28 is not in the table");
    if (p) {
        CHECK(p->kind == BisKind_Fs && R_FAILED(p->fs_rc) && !p->fs_mounted,
              "a refused mount was not recorded");
    }
    CHECK(t.fs_count == 0 && t.fs_total == 0, "a refused filesystem was counted");
}

static void test_bounce(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/big.bin", (s64)BIS_CHUNK_SIZE + 100, 29);
    shim_fs_set(PART_ID, g_fs_root);
    shim_unusable_over(BIS_CHUNK_SIZE); // the chunk buffer cannot be mapped
    CHECK(do_copy(&c, &r) == BisFs_Ok, "copy with the bounce fallback: %s", r.message);
    CHECK(shim_files_equal(out("/big.bin"), model("/big.bin")), "the bounce copy differs");
}

static void test_hidden_dot_entries(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/only.bin", 3, 30);
    shim_fs_set(PART_ID, g_fs_root);
    CHECK(do_copy(&c, &r) == BisFs_Ok, "copy: %s", r.message);
    CHECK(r.files == 1 && r.dirs == 0, "the dot entries were taken for entries: %d files, %d dirs",
          r.files, r.dirs);
    CHECK(fsize(out("/.")) < 0 && fsize(out("/..")) < 0, "a dot entry was written");
}

static void test_walk_failure(void) {
    Ctx c = { 0, -1, 0 };
    BisFsResult r;
    world();
    mkfile("/a.bin", 10, 31);
    shim_fs_set(PART_ID, g_fs_root);
    CHECK(do_copy(&c, &r) == BisFs_Ok, "the first copy failed: %s", r.message);

    // The mount succeeds (the shim does not look at the path until it is walked) but the walk
    // cannot read the root. Nothing an earlier copy left may be touched.
    shim_fs_set(PART_ID, model("/does-not-exist"));
    CHECK(do_copy(&c, &r) == BisFs_Error, "a failing walk passed");
    CHECK(strcmp(r.stage, "walk") == 0, "stage %s", r.stage);
    CHECK(bisfs_outputs_exist(&g_fs, OUT_DIR, PART_NAME), "the earlier copy was deleted");
    CHECK(fsize(out("/a.bin")) == 10, "the earlier copy was damaged");
}

int main(void) {
    struct { const char* name; void (*fn)(void); } tests[] = {
        { "flat", test_flat },
        { "nested", test_nested },
        { "mount refused", test_mount_refused },
        { "cancel counting", test_cancel_counting },
        { "cancel copy", test_cancel_copy },
        { "read failure", test_read_failure },
        { "create failure", test_create_failure },
        { "write corrupt", test_write_that_did_not_take },
        { "size mismatch", test_size_mismatch },
        { "oversize", test_oversize_skipped },
        { "path too long", test_path_too_long },
        { "too deep", test_too_deep },
        { "overwrite", test_overwrite },
        { "output helpers", test_output_helpers },
        { "measure and probe", test_measure_and_probe },
        { "unmounted row", test_unmounted_row },
        { "bounce", test_bounce },
        { "walk failure", test_walk_failure },
        { "dot entries", test_hidden_dot_entries },
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        const int before_checks = g_checks, before_failures = g_failures;
        tests[i].fn();
        printf("%-18s %s (%d checks)\n", tests[i].name,
               g_failures == before_failures ? "ok" : "FAILED", g_checks - before_checks);
    }
    printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
