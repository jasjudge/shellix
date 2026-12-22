#ifndef FS_FAKEFS_API_H
#define FS_FAKEFS_API_H

#include <sqlite3.h>
#include "fs/fix_path.h"
#include "misc.h"
#include <stdatomic.h>
#include <pthread.h>
#include <stdbool.h>

struct fakefs_db {
    sqlite3 *db;
    struct {
        sqlite3_stmt *begin_deferred;
        sqlite3_stmt *begin_immediate;
        sqlite3_stmt *commit;
        sqlite3_stmt *rollback;
        sqlite3_stmt *path_get_inode;
        sqlite3_stmt *path_read_stat;
        sqlite3_stmt *path_create_stat;
        sqlite3_stmt *path_create_path;
        sqlite3_stmt *inode_read_stat;
        sqlite3_stmt *inode_write_stat;
        sqlite3_stmt *path_link;
        sqlite3_stmt *path_unlink;
        sqlite3_stmt *path_rename;
        sqlite3_stmt *path_rename_one;
        sqlite3_stmt *path_has_children;
        sqlite3_stmt *path_from_inode;
        sqlite3_stmt *try_cleanup_inode;
        sqlite3_stmt *orphan_note;
        sqlite3_stmt *orphan_clear;
    } stmt;
    // Taken in turn (fair): SQLite's own mutex isn't, so a program doing
    // renames or stats in a loop got it back right after letting it go, and
    // other programs' path operations waited up to ~100 ms each.
    pthread_mutex_t lock;

    // A read transaction is only begun when a query really runs: a lookup
    // that the cache answers doesn't touch SQLite at all.
    bool read_pending; // db_begin_read was called, BEGIN not run yet
    bool writing; // inside db_begin_write
    // Memory cache of what's in the database, see fake-db.c. NULL if none.
    struct fake_cache *cache;
    int change_token; // Darwin notification token, -1 if none
    // Copies the journal into the database in the background, see fake-db.c
    struct fake_checkpointer *checkpointer;
};

// Set by the Files extension: after each write it commits, it tells the app,
// which empties its cache. Changes made by the app itself keep it up to date.
extern bool fake_db_announce_changes;

// Set while the app is in the background: the background journal copy waits,
// so it never holds a lock on the database (in the shared app group folder)
// when iOS pauses the app, which iOS punishes by ending it (0xdead10cc).
// Commits still copy the journal themselves if it gets very large.
extern _Atomic bool fake_db_in_background;
void fake_db_set_background(bool background);

int fake_db_init(struct fakefs_db *fs, const char *db_path, int root_fd);
int fake_db_deinit(struct fakefs_db *fs);

void db_begin_read(struct fakefs_db *fs);
void db_begin_write(struct fakefs_db *fs);
void db_commit(struct fakefs_db *fs);
void db_rollback(struct fakefs_db *fs);

bool db_exec(struct fakefs_db *fs, sqlite3_stmt *stmt);
void db_reset(struct fakefs_db *fs, sqlite3_stmt *stmt);
void db_exec_reset(struct fakefs_db *fs, sqlite3_stmt *stmt);

struct shellix_stat {
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
};

typedef uint64_t inode_t;

inode_t path_get_inode(struct fakefs_db *fs, const char *path);
bool path_read_stat(struct fakefs_db *fs, const char *path, struct shellix_stat *stat, uint64_t *inode);
inode_t path_create(struct fakefs_db *fs, const char *path, struct shellix_stat *stat);

bool inode_read_stat_if_exist(struct fakefs_db *fs, inode_t inode, struct shellix_stat *stat);
void inode_read_stat_or_die(struct fakefs_db *fs, inode_t inode, struct shellix_stat *stat);
void inode_write_stat(struct fakefs_db *fs, inode_t inode, struct shellix_stat *stat);

void path_link(struct fakefs_db *fs, const char *src, const char *dst);
void path_link_inode(struct fakefs_db *fs, inode_t inode, const char *dst);
// Ignores children with names longer than NAME_MAX, because those can't be used
bool path_has_children(struct fakefs_db *fs, const char *path);
inode_t path_unlink(struct fakefs_db *fs, const char *path);
// Inside a write transaction: remember that `inode` may just have lost its
// last path, so a crash before its cleanup is caught at the next mount.
void inode_note_orphan(struct fakefs_db *fs, inode_t inode);
// After the cleanup of `inode` ran (whether or not it deleted the stats row).
void inode_clear_orphan(struct fakefs_db *fs, inode_t inode);
void path_rename(struct fakefs_db *fs, const char *src, const char *dst);
// The same for something that can't have anything under it (not a folder):
// one row changes, and only those two names leave the cache
void path_rename_one(struct fakefs_db *fs, const char *src, const char *dst);
// After a statement that the functions above don't know about changed `inode`
void fake_cache_forget_inode(struct fakefs_db *fs, inode_t inode);

// The database lock, for code outside fake-db.c that has to keep the
// database and the files in step (the Files extension)
void fake_db_lock(struct fakefs_db *fs);
void fake_db_unlock(struct fakefs_db *fs);

#endif
