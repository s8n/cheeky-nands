// File-level copy of a BIS partition that FS only offers as a filesystem
// (OpenBisFileSystem, cmd 11), for partition ids the raw dump cannot reach.
//
// Read-only towards NAND: source files are opened FsOpenMode_Read only. The only writes go to
// the SD card, under the same output directory as the raw dumps.
#pragma once
#include "bis.h"

// What a walk of one partition's tree found.
typedef struct {
    int files;
    int dirs;
    s64 bytes;
} BisFsTree;

// What the copy is doing, for the progress callback. rel, phase and note are valid only for the
// duration of the call.
typedef struct {
    const BisPartition* part;
    const char* phase;  // "counting", "copying", "verifying"
    const char* rel;    // path inside the partition ("/dir/file"), or "" for the root
    int files;          // files handled so far in this pass
    int file_total;     // 0 while counting
    s64 done;           // bytes copied so far
    s64 total;          // 0 while counting
    u64 elapsed_ns;
} BisFsProgress;

typedef struct {
    void* user;
    // Called after every chunk (and every directory entry while counting). false cancels.
    bool (*progress)(void* user, const BisFsProgress* pg);
    // Called with short status text. May be NULL.
    void (*message)(void* user, const char* text);
} BisFsCallbacks;

typedef enum {
    BisFs_Ok = 0,
    BisFs_Cancelled, // user cancelled; a partial folder is removed again
    BisFs_Error,     // a call failed; a partial folder is removed again
} BisFsStatus;

typedef struct {
    BisFsStatus status;
    Result rc;          // failing call's result (0 if none)
    // Where it stopped: "plan", "mount", "walk", "replace", "create", "copy", "verify",
    // "tree", "sha256", "info", "done", or "progress" when cancelled.
    const char* stage;
    char rel[FS_MAX_PATH]; // the entry being handled ("/dir/file"), "" if none
    int files;          // files copied
    int dirs;           // directories created
    s64 size;           // bytes copied
    int skipped_paths;  // entries whose path did not fit FS_MAX_PATH
    int skipped_oversize; // files at or above BIS_PART_SIZE, not copied
    bool skipped;       // any of the above is nonzero: the copy is not complete
    bool used_bounce;   // FS could not map the chunk buffer; the slow path was used
    u64 elapsed_ns;
    char dir[FS_MAX_PATH]; // the output folder
    char message[192];
} BisFsResult;

// Mount every BisKind_Fs row of `t`, walk it, and record mount result, file/dir counts and bytes
// in the row (fs_rc, fs_files, fs_dirs, fs_bytes) plus fs_count/fs_total in the table. Called by
// bis_scan(); exported for the tests.
void bisfs_probe_table(BisTable* t);

// Mount one partition, walk it and close it again. Does not write anything.
Result bisfs_measure(const BisPartition* p, BisFsTree* out);

// true when any output this tool would write for `name` already exists.
bool bisfs_outputs_exist(FsFileSystem* sd, const char* out_dir, const char* name);

// Total length of those outputs (tree included), or -1 when one cannot be measured.
s64 bisfs_outputs_size(FsFileSystem* sd, const char* out_dir, const char* name);

// Delete the folder and its three side files. Missing ones are not an error.
Result bisfs_delete_outputs(FsFileSystem* sd, const char* out_dir, const char* name);

// Copy the tree of `p` to "<out_dir>/<name>-fs/", with "<name>-fs.sha256" (sha256sum -c format),
// "<name>-fs.tree.txt" and "<name>-fs.info" beside it. An earlier copy of the same name is
// replaced once the mount and the first walk succeeded; a copy that then fails or is cancelled
// leaves none of its own files behind.
BisFsStatus bisfs_copy(const BisPartition* p, FsFileSystem* sd, const char* out_dir,
                       const BisFsCallbacks* cb, BisFsResult* r);
