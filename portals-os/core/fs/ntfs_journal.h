/*
 * ntfs_journal.h - our own write-ahead journal for NTFS metadata, kept in the
 * body of $LogFile (see ntfs_journal.c for the format and why it is there).
 * Internal to fs/ntfs.c.
 */
#ifndef PORTALS_NTFS_JOURNAL_H
#define PORTALS_NTFS_JOURNAL_H
#include "../drivers/storage/blk.h"

typedef struct nj_sec nj_sec;
typedef struct nj_undo nj_undo;
typedef struct { u64 lcn, len; } nj_run;

#define NJ_HASH 1024
typedef struct {
    blkdev *dev;
    u64 serial;
    u32 csize;
    nj_run *runs; int nruns;                   /* $LogFile's clusters */
    u64 log_blocks;                            /* its size in 4 KB blocks */
    u32 cap;                                   /* most sectors one transaction can hold */
    int state;                                 /* NJ_* below */
    int need_wipe;                             /* the log must be emptied before the first use */
    int failed;                                /* a write failed: nothing is written any more */
    /* the volume flag record ($Volume), whose dirty bit brackets our changes */
    u64 flag_off; u32 flag_len;
    /* the session (from "dirty" to "clean" again) */
    int open;
    u64 id, seq;
    u32 used_blocks;
    /* sectors changed since the last commit: the only place their new contents exist */
    nj_sec *hash[NJ_HASH], *list;
    u32 count;
    int in_op; u32 op;
    nj_undo *undo;
} njournal;

enum { NJ_NONE,        /* $LogFile is not ours to touch (Windows' own, not clean, or damaged) */
       NJ_EMPTY,       /* never used, or emptied: all 0xFF where Windows looks */
       NJ_WINDOWS,     /* Windows' restart pages: usable once the caller has found them clean */
       NJ_OURS };      /* we stopped in the middle: nj_recover */

/* Classes for nj_write: bcache's BC_* order, plus the volume flags (always first). */
#define NJ_FLAG 7

int  nj_open(njournal *j, blkdev *dev, u64 serial, u32 csize, nj_run *runs, int nruns, u64 log_size, u64 flag_off, u32 flag_len);
void nj_close(njournal *j);                    /* forgets what was not committed; frees memory */
int  nj_read(njournal *j, u64 off, void *buf, u32 len);
int  nj_write(njournal *j, u64 off, const void *buf, u32 len, int cls);
int  nj_forget(njournal *j, u64 off, u64 len); /* clusters were freed */
void nj_begin(njournal *j);                    /* an operation: all of its writes ... */
int  nj_end(njournal *j, int ok);              /* ... stay, or none (-1: it was too big, and is undone) */
int  nj_commit(njournal *j);                   /* data, then the journal, then the changes in place */
int  nj_wipe(njournal *j);                     /* the journal is empty again (after the volume is clean) */
/* 0: nothing to do or done; 1: not ours any more (the volume was changed since); 2: needed, but the
 * disk may not be written: the changes are held in memory only; 3: done, but the volume was not
 * marked dirty by us (nothing had been changed yet, or it was already clean again); -1: I/O error. */
int  nj_recover(njournal *j, int may_write);
extern u32 nj_pending;                         /* changed sectors not yet committed, all volumes */
extern u64 nj_commits, nj_replays;             /* statistics, tests */
#endif
