#include <stdio.h>
#include "fs/fsprof.h"

_Atomic uint64_t fsprof_ns[FSPROF_COUNT];
_Atomic uint64_t fsprof_calls[FSPROF_COUNT];
__thread int fsprof_in_op;

void fsprof_reset(void) {
    for (int i = 0; i < FSPROF_COUNT; i++) {
        atomic_store(&fsprof_ns[i], 0);
        atomic_store(&fsprof_calls[i], 0);
    }
}

static double us_each(int what, int per) {
    uint64_t n = atomic_load(&fsprof_calls[per]);
    return n ? atomic_load(&fsprof_ns[what]) / 1000.0 / n : 0;
}
static double ms(int what) {
    return atomic_load(&fsprof_ns[what]) / 1e6;
}

void fsprof_describe(char *out, size_t size) {
    double op = ms(FSPROF_OP), op_db = ms(FSPROF_OP_DB);
    double lookup = ms(FSPROF_LOOKUP), lookup_db = ms(FSPROF_LOOKUP_DB);
    snprintf(out, size,
        "lookups:    %llu, %.1f ms (%.2f us each), database %.1f ms (%.2f us each)\n"
        "operations: %llu, %.1f ms (%.2f us each), database %.1f ms (%.2f us each), other (mostly iOS file calls) %.1f ms (%.2f us each)\n"
        "commits:    %llu, %.1f ms (%.2f us each)\n"
        "write anything here to start over\n",
        (unsigned long long) fsprof_calls[FSPROF_LOOKUP], lookup, us_each(FSPROF_LOOKUP, FSPROF_LOOKUP),
        lookup_db, us_each(FSPROF_LOOKUP_DB, FSPROF_LOOKUP),
        (unsigned long long) fsprof_calls[FSPROF_OP], op, us_each(FSPROF_OP, FSPROF_OP),
        op_db, us_each(FSPROF_OP_DB, FSPROF_OP),
        op - op_db, fsprof_calls[FSPROF_OP] ? (op - op_db) * 1000 / fsprof_calls[FSPROF_OP] : 0,
        (unsigned long long) fsprof_calls[FSPROF_COMMIT], ms(FSPROF_COMMIT), us_each(FSPROF_COMMIT, FSPROF_COMMIT));
}
