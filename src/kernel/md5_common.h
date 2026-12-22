/*
 * Engine-independent MD5 micro-operator input, row map and output sink.
 */

#ifndef OMNI_SUBOP_KERNEL_MD5_COMMON_H
#define OMNI_SUBOP_KERNEL_MD5_COMMON_H

#include <stdint.h>

#include "common/error_code.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OmniSubOpMd5Input {
    const uint8_t* data;
    uint64_t size;
    int32_t is_null;
} OmniSubOpMd5Input;

typedef struct OmniSubOpMd5RowMap {
    const int32_t* source_rows;
    const int32_t* result_rows;
    int32_t result_base;
} OmniSubOpMd5RowMap;

typedef struct OmniSubOpMd5InputAccessor {
    void* ctx;

    int32_t (*get)(
        void* ctx,
        int32_t source_row,
        OmniSubOpMd5Input* out);

    int32_t (*get_run)(
        void* ctx,
        const int32_t* source_rows,
        int32_t count,
        OmniSubOpMd5Input* out);
} OmniSubOpMd5InputAccessor;

typedef struct OmniSubOpMd5OutputRow {
    int32_t result_row;
    uint32_t is_null;
    const char* hex;
} OmniSubOpMd5OutputRow;

typedef struct OmniSubOpMd5OutputSink {
    void* ctx;

    char* (*reserve_hex)(
        void* ctx,
        int32_t non_null_rows);

    int32_t (*commit_rows)(
        void* ctx,
        const OmniSubOpMd5OutputRow* rows,
        int32_t num_rows);

    int32_t (*finish)(void* ctx);
} OmniSubOpMd5OutputSink;

#ifdef __cplusplus
}
#endif

#endif // OMNI_SUBOP_KERNEL_MD5_COMMON_H
