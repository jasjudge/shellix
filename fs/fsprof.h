#ifndef FS_FSPROF_H
#define FS_FSPROF_H
#include <stdint.h>
#include <stdatomic.h>
#include <stddef.h>
#include <time.h>

// Where the time of file operations goes, for /proc/shellix/fsprof: path lookups,
// filesystem operations (create, delete, rename, stat, ...), and how much of
// each was spent in the filesystem database. The rest of an operation is
// mostly the iOS file calls. A clock read costs tens of nanoseconds, against
// operations of tens of microseconds, so this is always on.
enum {
    FSPROF_LOOKUP,      // path_normalize, cache hits included
    FSPROF_LOOKUP_DB,   // database time inside lookups
    FSPROF_OP,          // the filesystem's own operation
    FSPROF_OP_DB,       // database time inside operations
    FSPROF_COMMIT,      // commits (part of the database times)
    FSPROF_COUNT,
};
extern _Atomic uint64_t fsprof_ns[FSPROF_COUNT];
extern _Atomic uint64_t fsprof_calls[FSPROF_COUNT];
extern __thread int fsprof_in_op;

static inline uint64_t fsprof_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
static inline void fsprof_add(int what, uint64_t start) {
    atomic_fetch_add_explicit(&fsprof_ns[what], fsprof_now() - start, memory_order_relaxed);
    atomic_fetch_add_explicit(&fsprof_calls[what], 1, memory_order_relaxed);
}

// Times one filesystem operation: FSPROF_OP(mount->fs->unlink(mount, path))
#define FSPROF_OP(expr) ({ \
    uint64_t _fsprof_start = fsprof_now(); \
    fsprof_in_op++; \
    __typeof__(expr) _fsprof_result = (expr); \
    fsprof_in_op--; \
    fsprof_add(FSPROF_OP, _fsprof_start); \
    _fsprof_result; \
})

void fsprof_describe(char *out, size_t size);
void fsprof_reset(void);

#endif
