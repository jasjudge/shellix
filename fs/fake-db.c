#if defined(__APPLE__)
#include <notify.h> // before the project's headers, whose macros it trips over
#endif
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/errno.h"
#include "debug.h"
#include "misc.h"
#include "fs/fake-db.h"
#include "fs/fsprof.h"
#include "util/signpost.h"

// Memory cache in front of the database. Every path operation looked a path up
// with SQLite, which took most of the ~13 us that stat() cost: a read
// transaction (with locks on the WAL's shared memory) and the page cache. Two
// direct-mapped tables answer most lookups instead: path -> inode, and inode ->
// stat. Only what's in the database is cached, never that a path is missing.
//
// Changes made through this file keep the tables right. Everything is
// forgotten when a write transaction is rolled back, and when the Files
// extension (another process) says it changed the database.
//
// Each name can go in any of 4 slots of its set, so a few thousand files in one
// folder don't keep pushing each other out (with one slot per name, about a
// third of 4000 names collided, and each miss cost a SQLite read).
#define FAKE_CACHE_WAYS 4
#define FAKE_CACHE_PATHS 16384
#define FAKE_CACHE_INODES 16384
struct fake_cache_path {
    char *path; // NULL = empty
    uint32_t hash; // to skip most strcmps
    inode_t inode;
};
struct fake_cache_inode {
    inode_t inode; // 0 = empty
    struct shellix_stat stat;
};
struct fake_cache {
    struct fake_cache_path paths[FAKE_CACHE_PATHS];
    struct fake_cache_inode inodes[FAKE_CACHE_INODES];
};

bool fake_db_announce_changes = false;
#define FAKE_DB_CHANGED "group.com.jasjudge.shellix.fakefs-changed"

static uint64_t hash_path(const char *path) {
    uint64_t h = 1469598103934665603ull; // FNV-1a
    for (const unsigned char *c = (const unsigned char *) path; *c; c++)
        h = (h ^ *c) * 1099511628211ull;
    return h;
}

static void cache_clear(struct fakefs_db *fs) {
    struct fake_cache *cache = fs->cache;
    if (cache == NULL)
        return;
    for (int i = 0; i < FAKE_CACHE_PATHS; i++) {
        free(cache->paths[i].path);
        cache->paths[i].path = NULL;
    }
    memset(cache->inodes, 0, sizeof(cache->inodes));
}

// Before using the cache: did the Files extension change the database?
static void cache_check_outside(struct fakefs_db *fs) {
#if defined(__APPLE__)
    if (fs->cache == NULL || fs->change_token < 0)
        return;
    int changed = 0;
    if (notify_check(fs->change_token, &changed) != NOTIFY_STATUS_OK || changed)
        cache_clear(fs);
#endif
}

// The set a path goes in; *hash is set to compare against fake_cache_path.hash
static struct fake_cache_path *cache_path_set(struct fakefs_db *fs, const char *path, uint32_t *hash) {
    uint64_t h = hash_path(path);
    *hash = (uint32_t) (h >> 32);
    return &fs->cache->paths[(h & (FAKE_CACHE_PATHS / FAKE_CACHE_WAYS - 1)) * FAKE_CACHE_WAYS];
}
static struct fake_cache_path *cache_path_find(struct fakefs_db *fs, const char *path) {
    uint32_t hash;
    struct fake_cache_path *set = cache_path_set(fs, path, &hash);
    for (int i = 0; i < FAKE_CACHE_WAYS; i++) {
        if (set[i].path != NULL && set[i].hash == hash && strcmp(set[i].path, path) == 0)
            return &set[i];
    }
    return NULL;
}
static bool cache_get_path(struct fakefs_db *fs, const char *path, inode_t *inode) {
    if (fs->cache == NULL)
        return false;
    struct fake_cache_path *slot = cache_path_find(fs, path);
    if (slot == NULL)
        return false;
    *inode = slot->inode;
    return true;
}
static void cache_put_path(struct fakefs_db *fs, const char *path, inode_t inode) {
    if (fs->cache == NULL)
        return;
    struct fake_cache_path *slot = cache_path_find(fs, path);
    if (slot != NULL) {
        slot->inode = inode;
        return;
    }
    char *copy = strdup(path);
    if (copy == NULL)
        return;
    uint32_t hash;
    struct fake_cache_path *set = cache_path_set(fs, path, &hash);
    // an empty slot, or else one picked by the hash's low bits
    slot = &set[hash & (FAKE_CACHE_WAYS - 1)];
    for (int i = 0; i < FAKE_CACHE_WAYS; i++) {
        if (set[i].path == NULL) {
            slot = &set[i];
            break;
        }
    }
    free(slot->path);
    slot->path = copy;
    slot->hash = hash;
    slot->inode = inode;
}
static void cache_forget_path(struct fakefs_db *fs, const char *path) {
    if (fs->cache == NULL)
        return;
    struct fake_cache_path *slot = cache_path_find(fs, path);
    if (slot != NULL) {
        free(slot->path);
        slot->path = NULL;
    }
}
static struct fake_cache_inode *cache_inode_set(struct fakefs_db *fs, inode_t inode) {
    uint64_t h = inode * 0x9E3779B97F4A7C15ull;
    return &fs->cache->inodes[((h >> 40) & (FAKE_CACHE_INODES / FAKE_CACHE_WAYS - 1)) * FAKE_CACHE_WAYS];
}
static struct fake_cache_inode *cache_inode_find(struct fakefs_db *fs, inode_t inode) {
    struct fake_cache_inode *set = cache_inode_set(fs, inode);
    for (int i = 0; i < FAKE_CACHE_WAYS; i++) {
        if (set[i].inode == inode)
            return &set[i];
    }
    return NULL;
}
static bool cache_get_stat(struct fakefs_db *fs, inode_t inode, struct shellix_stat *stat) {
    if (fs->cache == NULL || inode == 0)
        return false;
    struct fake_cache_inode *slot = cache_inode_find(fs, inode);
    if (slot == NULL)
        return false;
    *stat = slot->stat;
    return true;
}
static void cache_put_stat(struct fakefs_db *fs, inode_t inode, const struct shellix_stat *stat) {
    if (fs->cache == NULL || inode == 0)
        return;
    struct fake_cache_inode *slot = cache_inode_find(fs, inode);
    if (slot == NULL) {
        struct fake_cache_inode *set = cache_inode_set(fs, inode);
        slot = &set[(inode * 0x9E3779B97F4A7C15ull >> 20) & (FAKE_CACHE_WAYS - 1)];
        for (int i = 0; i < FAKE_CACHE_WAYS; i++) {
            if (set[i].inode == 0) {
                slot = &set[i];
                break;
            }
        }
    }
    slot->inode = inode;
    slot->stat = *stat;
}
void fake_cache_forget_inode(struct fakefs_db *fs, inode_t inode) {
    if (fs->cache == NULL)
        return;
    struct fake_cache_inode *slot = cache_inode_find(fs, inode);
    if (slot != NULL)
        slot->inode = 0;
}

static void cache_init(struct fakefs_db *fs) {
    fs->cache = NULL;
    fs->change_token = -1;
    // The Files extension doesn't cache: nothing tells it about the app's changes
    if (fake_db_announce_changes)
        return;
    fs->cache = calloc(1, sizeof(struct fake_cache));
#if defined(__APPLE__)
    if (fs->cache != NULL &&
            notify_register_check(FAKE_DB_CHANGED, &fs->change_token) != NOTIFY_STATUS_OK) {
        // without a way to hear about its changes, caching would be wrong
        free(fs->cache);
        fs->cache = NULL;
        fs->change_token = -1;
    }
#endif
}
static void cache_deinit(struct fakefs_db *fs) {
    cache_clear(fs);
    free(fs->cache);
    fs->cache = NULL;
#if defined(__APPLE__)
    if (fs->change_token >= 0)
        notify_cancel(fs->change_token);
#endif
    fs->change_token = -1;
}

static void db_check_error(struct fakefs_db *fs) {
    int errcode = sqlite3_errcode(fs->db);
    switch (errcode) {
        case SQLITE_OK:
        case SQLITE_ROW:
        case SQLITE_DONE:
            break;

        default:
            die("sqlite error: %d %#x %s", errcode, sqlite3_extended_errcode(fs->db), sqlite3_errmsg(fs->db));
    }
}

// Retry-aware variants that handle SQLITE_BUSY/SQLITE_LOCKED instead of aborting.
#define DB_RETRY_MAX 50
#define DB_RETRY_DELAY_US 20000  /* 20ms between retries = up to 1s total */

static bool db_exec_retry_untimed(struct fakefs_db *fs, sqlite3_stmt *stmt);
static bool db_exec_retry(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    uint64_t start = fsprof_now();
    bool row = db_exec_retry_untimed(fs, stmt);
    uint64_t took = fsprof_now() - start;
    atomic_fetch_add_explicit(&fsprof_ns[fsprof_in_op ? FSPROF_OP_DB : FSPROF_LOOKUP_DB], took, memory_order_relaxed);
    if (stmt == fs->stmt.commit) {
        atomic_fetch_add_explicit(&fsprof_ns[FSPROF_COMMIT], took, memory_order_relaxed);
        atomic_fetch_add_explicit(&fsprof_calls[FSPROF_COMMIT], 1, memory_order_relaxed);
    }
    return row;
}
static bool db_exec_retry_untimed(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        int err = sqlite3_step(stmt);
        if (err == SQLITE_ROW || err == SQLITE_DONE || err == SQLITE_OK)
            return err == SQLITE_ROW;
        int errcode = sqlite3_errcode(fs->db);
        if (errcode == SQLITE_BUSY || errcode == SQLITE_LOCKED) {
            sqlite3_reset(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        db_check_error(fs);
        return false;
    }
    printk("WARNING: db_exec_retry exhausted %d attempts, proceeding\n", DB_RETRY_MAX);
    return false;
}

static void db_reset_retry(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        sqlite3_reset(stmt);
        int errcode = sqlite3_errcode(fs->db);
        if (errcode == SQLITE_OK || errcode == SQLITE_ROW || errcode == SQLITE_DONE)
            return;
        if (errcode == SQLITE_BUSY || errcode == SQLITE_LOCKED) {
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        db_check_error(fs);
        return;
    }
    printk("WARNING: db_reset_retry exhausted %d attempts\n", DB_RETRY_MAX);
}

// [T-fakefs-db-init-no-die] Init-phase variants that DO NOT abort the whole app
// on a SQLite error. fake_db_init() runs every time a fakefs mount is opened
// (incl. dynamic bind-mounts while the app is running); on iOS 27 betas these
// prepare/step calls were hitting SQLITE_BUSY/LOCKED/IOERR and the old
// db_check_error() → die() path killed the entire process (Abort trap 6 on a
// node-* thread, symbolicated to fake_db_init.cold.1). Instead: retry transient
// lock contention, log the full error, and return the SQLite error code so
// fake_db_init() can fail the mount gracefully (the caller already handles a
// negative return). Returns SQLITE_OK on success.
static int db_log_error(struct fakefs_db *fs, const char *what, const char *sql) {
    int errcode = sqlite3_errcode(fs->db);
    printk("fakefs db init error: %s%s%s — code=%d ext=%#x msg=%s\n",
           what, sql ? " sql=" : "", sql ? sql : "",
           errcode, sqlite3_extended_errcode(fs->db), sqlite3_errmsg(fs->db));
    return errcode;
}

// Prepare a statement, retrying transient BUSY/LOCKED. On terminal failure logs
// and returns the SQLite error code (caller must check); *out is set to the
// statement (NULL on failure).
static int db_prepare_checked(struct fakefs_db *fs, const char *sql, sqlite3_stmt **out) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        sqlite3_stmt *stmt = NULL;
        int rc = sqlite3_prepare_v2(fs->db, sql, strlen(sql) + 1, &stmt, NULL);
        if (rc == SQLITE_OK) {
            *out = stmt;
            return SQLITE_OK;
        }
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
            if (stmt) sqlite3_finalize(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        if (stmt) sqlite3_finalize(stmt);
        *out = NULL;
        return db_log_error(fs, "prepare", sql);
    }
    *out = NULL;
    printk("fakefs db init: prepare exhausted %d retries: %s\n", DB_RETRY_MAX, sql);
    return SQLITE_BUSY;
}

// Step a statement to completion, retrying transient BUSY/LOCKED. Returns
// SQLITE_DONE/SQLITE_ROW on success, or the error code on terminal failure.
static int db_step_checked(struct fakefs_db *fs, sqlite3_stmt *stmt, const char *sql) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE || rc == SQLITE_ROW || rc == SQLITE_OK)
            return rc;
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
            sqlite3_reset(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        return db_log_error(fs, "step", sql);
    }
    printk("fakefs db init: step exhausted %d retries: %s\n", DB_RETRY_MAX, sql);
    return SQLITE_BUSY;
}

// Convenience: prepare + step + finalize a one-shot statement (pragmas, etc.),
// retrying transient lock contention. Returns SQLITE_OK or the error code.
static int db_exec_oneshot(struct fakefs_db *fs, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    int rc = db_prepare_checked(fs, sql, &stmt);
    if (rc != SQLITE_OK)
        return rc;
    rc = db_step_checked(fs, stmt, sql);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE || rc == SQLITE_ROW || rc == SQLITE_OK) ? SQLITE_OK : rc;
}

// Runs the BEGIN that db_begin_read put off, before the first real query
static void db_start_pending_read(struct fakefs_db *fs) {
    if (!fs->read_pending)
        return;
    fs->read_pending = false;
    db_exec_retry(fs, fs->stmt.begin_deferred);
    db_reset_retry(fs, fs->stmt.begin_deferred);
}

bool db_exec(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_start_pending_read(fs);
    SHELLIX_SIGNPOST_SCOPE_BEGIN(fs, "db_exec", _dbe_spid);
    bool r = db_exec_retry(fs, stmt);
    SHELLIX_SIGNPOST_SCOPE_END(fs, "db_exec", _dbe_spid);
    return r;
}
void db_reset(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_reset_retry(fs, stmt);
}
void db_exec_reset(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_exec(fs, stmt);
    db_reset(fs, stmt);
}

void fake_db_lock(struct fakefs_db *fs) {
    pthread_mutex_lock(&fs->lock);
}
void fake_db_unlock(struct fakefs_db *fs) {
    pthread_mutex_unlock(&fs->lock);
}

void db_begin_read(struct fakefs_db *fs) {
    fake_db_lock(fs);
    cache_check_outside(fs);
    fs->read_pending = true;
}
void db_begin_write(struct fakefs_db *fs) {
    fake_db_lock(fs);
    cache_check_outside(fs);
    fs->read_pending = false;
    db_exec_reset(fs, fs->stmt.begin_immediate);
    fs->writing = true;
}
static void checkpointer_note_write(struct fakefs_db *fs);
static void db_end(struct fakefs_db *fs, sqlite3_stmt *end) {
    bool wrote = fs->writing;
    fs->writing = false;
    if (fs->read_pending) {
        // nothing was asked of SQLite, so there's no transaction to end
        fs->read_pending = false;
    } else {
        db_exec_reset(fs, end);
    }
    if (wrote && end == fs->stmt.rollback)
        cache_clear(fs); // the cache may have what was just undone
#if defined(__APPLE__)
    if (wrote && fake_db_announce_changes)
        notify_post(FAKE_DB_CHANGED);
#endif
    if (wrote && end == fs->stmt.commit)
        checkpointer_note_write(fs);
    fake_db_unlock(fs);
}
void db_commit(struct fakefs_db *fs) {
    db_end(fs, fs->stmt.commit);
}
void db_rollback(struct fakefs_db *fs) {
    db_end(fs, fs->stmt.rollback);
}

static void bind_path(sqlite3_stmt *stmt, int i, const char *path) {
    sqlite3_bind_blob(stmt, i, path, strlen(path), SQLITE_TRANSIENT);
}

inode_t path_get_inode(struct fakefs_db *fs, const char *path) {
    inode_t inode = 0;
    if (cache_get_path(fs, path, &inode))
        return inode;
    // select inode from paths where path = ?
    bind_path(fs->stmt.path_get_inode, 1, path);
    if (db_exec(fs, fs->stmt.path_get_inode))
        inode = sqlite3_column_int64(fs->stmt.path_get_inode, 0);
    db_reset(fs, fs->stmt.path_get_inode);
    if (inode != 0)
        cache_put_path(fs, path, inode);
    return inode;
}
bool path_read_stat(struct fakefs_db *fs, const char *path, struct shellix_stat *stat, inode_t *inode) {
    inode_t cached_inode;
    struct shellix_stat cached_stat;
    if (cache_get_path(fs, path, &cached_inode) && cache_get_stat(fs, cached_inode, &cached_stat)) {
        if (inode)
            *inode = cached_inode;
        if (stat)
            *stat = cached_stat;
        return true;
    }
    // select inode, stat from stats natural join paths where path = ?
    bind_path(fs->stmt.path_read_stat, 1, path);
    bool exists = db_exec(fs, fs->stmt.path_read_stat);
    if (exists) {
        inode_t found = sqlite3_column_int64(fs->stmt.path_read_stat, 0);
        struct shellix_stat found_stat = *(struct shellix_stat *) sqlite3_column_blob(fs->stmt.path_read_stat, 1);
        if (inode)
            *inode = found;
        if (stat)
            *stat = found_stat;
        cache_put_path(fs, path, found);
        cache_put_stat(fs, found, &found_stat);
    }
    db_reset(fs, fs->stmt.path_read_stat);
    return exists;
}
inode_t path_create(struct fakefs_db *fs, const char *path, struct shellix_stat *stat) {
    // insert into stats (stat) values (?)
    sqlite3_bind_blob(fs->stmt.path_create_stat, 1, stat, sizeof(*stat), SQLITE_TRANSIENT);
    db_exec_reset(fs, fs->stmt.path_create_stat);
    inode_t inode = sqlite3_last_insert_rowid(fs->db);
    // insert or replace into paths values (?, last_insert_rowid())
    bind_path(fs->stmt.path_create_path, 1, path);
    db_exec_reset(fs, fs->stmt.path_create_path);
    cache_put_path(fs, path, inode);
    cache_put_stat(fs, inode, stat);
    return inode;
}

void inode_read_stat_or_die(struct fakefs_db *fs, inode_t inode, struct shellix_stat *stat) {
    if (!inode_read_stat_if_exist(fs, inode, stat))
        die("inode_read_stat(%llu): missing inode", (unsigned long long) inode);
}
bool inode_read_stat_if_exist(struct fakefs_db *fs, inode_t inode, struct shellix_stat *stat) {
    if (cache_get_stat(fs, inode, stat))
        return true;
    // select stat from stats where inode = ?
    sqlite3_bind_int64(fs->stmt.inode_read_stat, 1, inode);
    bool exist = db_exec(fs, fs->stmt.inode_read_stat);
    if (exist) {
        *stat = *(struct shellix_stat *) sqlite3_column_blob(fs->stmt.inode_read_stat, 0);
        cache_put_stat(fs, inode, stat);
    }
    db_reset(fs, fs->stmt.inode_read_stat);
    return exist;
}
void inode_write_stat(struct fakefs_db *fs, inode_t inode, struct shellix_stat *stat) {
    // update stats set stat = ? where inode = ?
    sqlite3_bind_blob(fs->stmt.inode_write_stat, 1, stat, sizeof(*stat), SQLITE_TRANSIENT);
    sqlite3_bind_int64(fs->stmt.inode_write_stat, 2, inode);
    db_exec_reset(fs, fs->stmt.inode_write_stat);
    // updating a row that isn't there changes nothing, so don't cache it then
    if (sqlite3_changes(fs->db) > 0)
        cache_put_stat(fs, inode, stat);
    else
        fake_cache_forget_inode(fs, inode);
}

void path_link(struct fakefs_db *fs, const char *src, const char *dst) {
    inode_t inode = path_get_inode(fs, src);
    if (inode == 0)
        die("fakefs link(%s, %s): nonexistent src path", src, dst);
    path_link_inode(fs, inode, dst);
}
void path_link_inode(struct fakefs_db *fs, inode_t inode, const char *dst) {
    // insert or replace into paths (path, inode) values (?, ?)
    bind_path(fs->stmt.path_link, 1, dst);
    sqlite3_bind_int64(fs->stmt.path_link, 2, inode);
    db_exec_reset(fs, fs->stmt.path_link);
    cache_put_path(fs, dst, inode);
}
bool path_has_children(struct fakefs_db *fs, const char *path) {
    // select 1 from paths where path >= ? [path plus /] and path < ? [path plus 0]
    //  and length(path) <= ? [length of path plus / plus the longest name] limit 1
    size_t len = strlen(path);
    char extra[len + 1];
    memcpy(extra, path, len);
    extra[len] = '/';
    sqlite3_bind_blob(fs->stmt.path_has_children, 1, extra, len + 1, SQLITE_TRANSIENT);
    extra[len] = '0';
    sqlite3_bind_blob(fs->stmt.path_has_children, 2, extra, len + 1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(fs->stmt.path_has_children, 3, len + 1 + 255);
    bool exists = db_exec(fs, fs->stmt.path_has_children);
    db_reset(fs, fs->stmt.path_has_children);
    return exists;
}
inode_t path_unlink(struct fakefs_db *fs, const char *path) {
    inode_t inode = path_get_inode(fs, path);
    if (inode == 0)
        return 0;  // Path not in meta.db — already gone or never tracked
    // delete from paths where path = ?
    bind_path(fs->stmt.path_unlink, 1, path);
    db_exec_reset(fs, fs->stmt.path_unlink);
    cache_forget_path(fs, path);
    inode_note_orphan(fs, inode);
    return inode;
}

void inode_note_orphan(struct fakefs_db *fs, inode_t inode) {
    sqlite3_bind_int64(fs->stmt.orphan_note, 1, inode);
    db_exec_reset(fs, fs->stmt.orphan_note);
}

void inode_clear_orphan(struct fakefs_db *fs, inode_t inode) {
    sqlite3_bind_int64(fs->stmt.orphan_clear, 1, inode);
    db_exec_reset(fs, fs->stmt.orphan_clear);
}
void path_rename(struct fakefs_db *fs, const char *src, const char *dst) {
    // update or replace paths set path = change_prefix(path, ? [len(src)], ? [dst])
    //  where (path >= ? [src plus /] and path < [src plus 0]) or path = ? [src]
    // arguments:
    // 1. length of src
    // 2. dst
    // 3. src plus /
    // 4. src plus 0
    // 5. src
    size_t src_len = strlen(src);
    sqlite3_bind_int64(fs->stmt.path_rename, 1, src_len);
    bind_path(fs->stmt.path_rename, 2, dst);
    char src_extra[src_len + 1];
    memcpy(src_extra, src, src_len);
    src_extra[src_len] = '/';
    sqlite3_bind_blob(fs->stmt.path_rename, 3, src_extra, src_len + 1, SQLITE_TRANSIENT);
    src_extra[src_len] = '0';
    sqlite3_bind_blob(fs->stmt.path_rename, 4, src_extra, src_len + 1, SQLITE_TRANSIENT);
    sqlite3_bind_blob(fs->stmt.path_rename, 5, src_extra, src_len, SQLITE_TRANSIENT);
    db_exec_reset(fs, fs->stmt.path_rename);
    // Everything under src moved, and whatever was at dst is replaced. Paths
    // aren't kept in order, so forget them all; the inodes stay right.
    if (fs->cache != NULL) {
        for (int i = 0; i < FAKE_CACHE_PATHS; i++) {
            free(fs->cache->paths[i].path);
            fs->cache->paths[i].path = NULL;
        }
    }
}

void path_rename_one(struct fakefs_db *fs, const char *src, const char *dst) {
    bind_path(fs->stmt.path_rename_one, 1, dst);
    bind_path(fs->stmt.path_rename_one, 2, src);
    db_exec_reset(fs, fs->stmt.path_rename_one);
    cache_forget_path(fs, src);
    cache_forget_path(fs, dst);
}

#if DEBUG_sql
static int trace_callback(unsigned UNUSED(why), void *UNUSED(fuck), void *stmt, void *_sql) {
    char *sql = _sql;
    printk("%d sql trace: %s %s\n", current ? current->pid : -1, sqlite3_expanded_sql(stmt), sql[0] == '-' ? sql : "");
    return 0;
}
#endif

static void sqlite_func_change_prefix(sqlite3_context *context, int argc, sqlite3_value **args) {
    assert(argc == 3);
    const void *in_blob = sqlite3_value_blob(args[0]);
    size_t in_size = sqlite3_value_bytes(args[0]);
    size_t start = sqlite3_value_int64(args[1]);
    const void *replacement = sqlite3_value_blob(args[2]);
    size_t replacement_size = sqlite3_value_bytes(args[2]);
    size_t out_size = in_size - start + replacement_size;
    char *out_blob = sqlite3_malloc(out_size);
    memcpy(out_blob, replacement, replacement_size);
    memcpy(out_blob + replacement_size, in_blob + start, in_size - start);
    sqlite3_result_blob(context, out_blob, out_size, sqlite3_free);
}

// SQLite copies its journal (the WAL) into the database every 1000 pages, in
// whichever commit crosses that line, and waits for the disk there. That was
// about a tenth of the time of `git add` or `npm install`, in the program
// that happened to write. A thread with its own connection does it once a
// second instead, without blocking anyone (PASSIVE), and the commit only does
// it itself as a safety net if the journal grows very large.
struct fake_checkpointer {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    bool stop;
    bool dirty; // something was committed since the last copy
    char *db_path;
};

static void checkpointer_note_write(struct fakefs_db *fs) {
    struct fake_checkpointer *cp = fs->checkpointer;
    if (cp == NULL)
        return;
    pthread_mutex_lock(&cp->lock);
    if (!cp->dirty) {
        cp->dirty = true;
        pthread_cond_signal(&cp->wake);
    }
    pthread_mutex_unlock(&cp->lock);
}

_Atomic bool fake_db_in_background = false;
void fake_db_set_background(bool background) {
    atomic_store(&fake_db_in_background, background);
}

static void *checkpointer_thread(void *arg) {
    struct fake_checkpointer *cp = arg;
    pthread_setname_np("fakefs checkpoint");
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(cp->db_path, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        db = NULL;
    }
    pthread_mutex_lock(&cp->lock);
    while (!cp->stop) {
        // nothing to do until something is written, so an idle Shellix
        // doesn't wake up for this
        while (!cp->dirty && !cp->stop)
            pthread_cond_wait(&cp->wake, &cp->lock);
        // then let writes pile up for a second and copy them in one go
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 1;
        while (!cp->stop && pthread_cond_timedwait(&cp->wake, &cp->lock, &until) == 0)
            ;
        if (cp->stop || db == NULL)
            continue;
        if (atomic_load(&fake_db_in_background)) {
            // try again later; dirty stays set
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_sec += 5;
            pthread_cond_timedwait(&cp->wake, &cp->lock, &until);
            continue;
        }
        cp->dirty = false;
        pthread_mutex_unlock(&cp->lock);
        int log_frames = 0, done_frames = 0;
        sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE, &log_frames, &done_frames);
        pthread_mutex_lock(&cp->lock);
    }
    pthread_mutex_unlock(&cp->lock);
    if (db != NULL)
        sqlite3_close(db);
    return NULL;
}

static void checkpointer_start(struct fakefs_db *fs, const char *db_path) {
    fs->checkpointer = NULL;
    struct fake_checkpointer *cp = calloc(1, sizeof(*cp));
    if (cp == NULL || (cp->db_path = strdup(db_path)) == NULL) {
        free(cp);
        return;
    }
    pthread_mutex_init(&cp->lock, NULL);
    pthread_cond_init(&cp->wake, NULL);
    if (pthread_create(&cp->thread, NULL, checkpointer_thread, cp) != 0) {
        free(cp->db_path);
        free(cp);
        return;
    }
    fs->checkpointer = cp;
    // the safety net: 8000 pages is about 32 MB of journal
    db_exec_oneshot(fs, "pragma wal_autocheckpoint=8000");
}

static void checkpointer_stop(struct fakefs_db *fs) {
    struct fake_checkpointer *cp = fs->checkpointer;
    if (cp == NULL)
        return;
    pthread_mutex_lock(&cp->lock);
    cp->stop = true;
    pthread_cond_signal(&cp->wake);
    pthread_mutex_unlock(&cp->lock);
    pthread_join(cp->thread, NULL);
    pthread_mutex_destroy(&cp->lock);
    pthread_cond_destroy(&cp->wake);
    free(cp->db_path);
    free(cp);
    fs->checkpointer = NULL;
}

extern int fakefs_rebuild(struct fakefs_db *fs, int root_fd);
extern int fakefs_migrate(struct fakefs_db *fs, int root_fd);

int fake_db_init(struct fakefs_db *fs, const char *db_path, int root_fd) {
    fs->cache = NULL;
    fs->checkpointer = NULL;
    fs->change_token = -1;
    fs->read_pending = fs->writing = false;
    int err = sqlite3_open_v2(db_path, &fs->db, SQLITE_OPEN_READWRITE, NULL);
    if (err != SQLITE_OK) {
        printk("error opening database: %s\n", sqlite3_errmsg(fs->db));
        sqlite3_close(fs->db);
        return _EINVAL;
    }
    sqlite3_busy_timeout(fs->db, 5000);
    sqlite3_create_function(fs->db, "change_prefix", 3, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, sqlite_func_change_prefix, NULL, NULL);

    // [T-fakefs-db-init-no-die] Every prepare/step below now fails the mount
    // (return _EIO) instead of die()-ing the whole app on a SQLite error. The
    // caller (fakefs mount) already handles a negative return gracefully.
    if (db_exec_oneshot(fs, "pragma journal_mode=wal") != SQLITE_OK) goto init_fail;
    if (db_exec_oneshot(fs, "pragma foreign_keys=true") != SQLITE_OK) goto init_fail;

    // N18: Apple-friendly sqlite tuning. The fakefs db is read-mostly
    // during normal use (writes happen for chmod / chown / mknod / new
    // files). N17 signpost data showed 78K db_exec calls totaling
    // 122ms = 8% of npm --version user CPU. Three knobs help on macOS:
    //
    //  - PRAGMA mmap_size: lets sqlite read pages directly through
    //    mmap instead of read() syscalls. The OS's unified buffer
    //    cache then serves repeated reads at memcpy speed.
    //  - PRAGMA cache_size (negative => KB of in-process page cache):
    //    sqlite default is 2 MB; bump to 64 MB so the working set fits.
    //  - PRAGMA synchronous=NORMAL: WAL with NORMAL is durable across
    //    process crashes (like FULL) but skips an fsync per commit,
    //    cheap when fakefs writes are infrequent.
    //  - PRAGMA temp_store=MEMORY: keeps sort/temp tables off disk.
    static const char *tuning[] = {
        "pragma mmap_size=268435456",   // 256 MB
        "pragma cache_size=-65536",     // 64 MB in-process page cache
        "pragma synchronous=NORMAL",
        "pragma temp_store=MEMORY",
    };
    for (size_t ti = 0; ti < sizeof(tuning)/sizeof(tuning[0]); ti++) {
        // Tuning pragmas are best-effort: a failure here only loses a perf knob,
        // not correctness, so log and continue rather than fail the mount.
        if (db_exec_oneshot(fs, tuning[ti]) != SQLITE_OK)
            printk("fakefs db init: tuning pragma failed (continuing): %s\n", tuning[ti]);
    }

#if DEBUG_sql
    sqlite3_trace_v2(mount->db, SQLITE_TRACE_STMT, trace_callback, NULL);
#endif

    err = fakefs_migrate(fs, root_fd);
    if (err < 0)
        return err;

    // after the filesystem is compressed, transmitted, and uncompressed, the
    // inode numbers will be different. to detect this, the inode of the
    // database file is stored inside the database and compared with the actual
    // database file inode, and if they're different we rebuild the database.
    struct stat statbuf;
    if (stat(db_path, &statbuf) < 0) ERRNO_DIE("stat database");
    ino_t db_inode = statbuf.st_ino;
    sqlite3_stmt *statement = NULL;
    if (db_prepare_checked(fs, "select db_inode from meta", &statement) != SQLITE_OK) goto init_fail;
    if (db_step_checked(fs, statement, "select db_inode from meta") == SQLITE_ROW) {
        if ((uint64_t) sqlite3_column_int64(statement, 0) != db_inode) {
            sqlite3_finalize(statement);
            statement = NULL;
            int err = fakefs_rebuild(fs, root_fd);
            if (err < 0) {
                return err;
            }
        }
    }
    if (statement != NULL)
        sqlite3_finalize(statement);

    // save current inode
    if (db_prepare_checked(fs, "update meta set db_inode = ?", &statement) != SQLITE_OK) goto init_fail;
    sqlite3_bind_int64(statement, 1, (int64_t) db_inode);
    int meta_rc = db_step_checked(fs, statement, "update meta set db_inode = ?");
    if (meta_rc != SQLITE_DONE && meta_rc != SQLITE_ROW && meta_rc != SQLITE_OK) {
        sqlite3_finalize(statement);
        goto init_fail;
    }
    sqlite3_finalize(statement);

    // [T-shellix-fakefs-mount-orphans] Delete orphaned stats. Only inodes that lost
    // a path and whose cleanup never ran (the process died while the file was
    // still open) can be orphans, and those are listed in `orphans` -- the
    // full-table `not exists` sweep this replaces cost ~0.3 s per mount on a
    // 1.5M-row stats table. Migration 4 did one last full sweep.
    if (db_exec_oneshot(fs, "delete from stats where inode in (select inode from orphans) "
                            "and not exists (select 1 from paths where inode = stats.inode)") != SQLITE_OK)
        goto init_fail;
    if (db_exec_oneshot(fs, "delete from orphans") != SQLITE_OK)
        goto init_fail;

    pthread_mutexattr_t lock_attr;
    pthread_mutexattr_init(&lock_attr);
#if defined(__APPLE__)
    // Apple's default mutex lets the thread that just unlocked take it again
    // ahead of the ones waiting; fairshare hands it to them in turn
    pthread_mutexattr_setpolicy_np(&lock_attr, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
#endif
    pthread_mutex_init(&fs->lock, &lock_attr);
    pthread_mutexattr_destroy(&lock_attr);
    // [T-fakefs-db-init-no-die] Each cached statement must prepare successfully;
    // a NULL would crash later at runtime. On any failure, fail the mount.
#define PREPARE_OR_FAIL(field, sql) \
    if (db_prepare_checked(fs, (sql), &fs->stmt.field) != SQLITE_OK) goto init_fail
    PREPARE_OR_FAIL(begin_deferred, "begin deferred");
    PREPARE_OR_FAIL(begin_immediate, "begin immediate");
    PREPARE_OR_FAIL(commit, "commit");
    PREPARE_OR_FAIL(rollback, "rollback");
    PREPARE_OR_FAIL(path_get_inode, "select inode from paths where path = ?");
    PREPARE_OR_FAIL(path_read_stat, "select inode, stat from stats natural join paths where path = ?");
    PREPARE_OR_FAIL(path_create_stat, "insert into stats (stat) values (?)");
    PREPARE_OR_FAIL(path_create_path, "insert or replace into paths values (?, last_insert_rowid())");
    PREPARE_OR_FAIL(inode_read_stat, "select stat from stats where inode = ?");
    PREPARE_OR_FAIL(inode_write_stat, "update stats set stat = ? where inode = ?");
    PREPARE_OR_FAIL(path_link, "insert or replace into paths (path, inode) values (?, ?)");
    PREPARE_OR_FAIL(path_unlink, "delete from paths where path = ?");
    PREPARE_OR_FAIL(path_rename, "update or replace paths set path = change_prefix(path, ?, ?) "
            "where (path >= ? and path < ?) or path = ?");
    PREPARE_OR_FAIL(path_rename_one, "update or replace paths set path = ? where path = ?");
    PREPARE_OR_FAIL(path_has_children, "select 1 from paths where path >= ? and path < ? and length(path) <= ? limit 1");
    PREPARE_OR_FAIL(path_from_inode, "select path from paths where inode = ?");
    PREPARE_OR_FAIL(try_cleanup_inode, "delete from stats where inode = ? and not exists (select 1 from paths where inode = stats.inode)");
    PREPARE_OR_FAIL(orphan_note, "insert or ignore into orphans (inode) values (?)");
    PREPARE_OR_FAIL(orphan_clear, "delete from orphans where inode = ?");
#undef PREPARE_OR_FAIL
    cache_init(fs);
    // The Files extension runs briefly; it leaves this to SQLite
    if (!fake_db_announce_changes)
        checkpointer_start(fs, db_path);
    return 0;

init_fail:
    // [T-fakefs-db-init-no-die] A SQLite error during init no longer aborts the
    // whole app. Close the half-open db and return an error so the fakefs mount
    // fails gracefully (the caller handles a negative return).
    printk("fakefs db init: FAILED for %s — mount aborted (app kept alive)\n", db_path);
    if (fs->db) {
        sqlite3_close(fs->db);
        fs->db = NULL;
    }
    return _EIO;
}

int fake_db_deinit(struct fakefs_db *fs) {
    checkpointer_stop(fs);
    cache_deinit(fs);
    if (fs->db) {
        sqlite3_finalize(fs->stmt.begin_deferred);
        sqlite3_finalize(fs->stmt.begin_immediate);
        sqlite3_finalize(fs->stmt.commit);
        sqlite3_finalize(fs->stmt.rollback);
        sqlite3_finalize(fs->stmt.path_get_inode);
        sqlite3_finalize(fs->stmt.path_read_stat);
        sqlite3_finalize(fs->stmt.path_create_stat);
        sqlite3_finalize(fs->stmt.path_create_path);
        sqlite3_finalize(fs->stmt.inode_read_stat);
        sqlite3_finalize(fs->stmt.inode_write_stat);
        sqlite3_finalize(fs->stmt.path_link);
        sqlite3_finalize(fs->stmt.path_unlink);
        sqlite3_finalize(fs->stmt.path_rename);
        sqlite3_finalize(fs->stmt.path_rename_one);
        sqlite3_finalize(fs->stmt.path_has_children);
        sqlite3_finalize(fs->stmt.path_from_inode);
        sqlite3_finalize(fs->stmt.try_cleanup_inode);
        sqlite3_finalize(fs->stmt.orphan_note);
        sqlite3_finalize(fs->stmt.orphan_clear);
        return sqlite3_close(fs->db);
    }
    return SQLITE_OK;
}
