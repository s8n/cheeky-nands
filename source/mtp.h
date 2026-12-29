// Read-only MTP 1.1 responder exposing NAND partitions over USB (057E:201D).
//
// Exposes:
//   - partitions.txt          (same columns as net_pull.py list)
//   - <Name>.bin              (every openable BisKind_Raw partition, true 64-bit size)
//   - <Name>-fs/...           (every mounted BisKind_Fs partition tree, read-only)
//
// Strictly read-only towards NAND: raw partitions are opened only with fsOpenBisStorage /
// fsStorageRead / fsStorageGetSize, and filesystem partitions only with FsOpenMode_Read.
#pragma once
#include "bis.h"

#ifndef MTP_XFER_SIZE
#ifdef NBE_HOST_TEST
#define MTP_XFER_SIZE ((u32)BIS_CHUNK_SIZE)
#else
#define MTP_XFER_SIZE (4u << 20) // 4 MiB double-buffered transfer blocks on console
#endif
#endif

typedef struct {
    const char* name;
    u64 done;
    u64 total;
    u64 elapsed_ns;
} MtpProgress;

typedef struct {
    void* user;
    // Called after each chunk (and periodically while waiting). Return false to cancel.
    bool (*progress)(void* user, const MtpProgress* pg);
    // Optional short log callback.
    void (*log)(void* user, const char* text);
} MtpCallbacks;

// Allocate page-aligned transfer buffers and build the virtual object tree from `table`.
bool mtp_init(const BisTable* table, const MtpCallbacks* cb);
// Rebuild the virtual object tree after a partition rescan.
void mtp_rebuild(const BisTable* table);
// Forget the active MTP session (after disconnect or USB restart).
void mtp_reset(void);
// Free transfer buffers and virtual object entries.
void mtp_exit(void);
// Non-blocking poll run from the main loop while UsbMode_Mtp is active.
// Returns true when an MTP command was handled.
bool mtp_step(void);
// Handle one MTP command container received on Bulk OUT.
bool mtp_handle(const u8* data, u32 len);
