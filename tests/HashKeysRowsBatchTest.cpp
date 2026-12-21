/*
 * OmniSubOperator keyHasher micro-operator: row-form unit tests.
 *
 * Covers: row-form PACK_FIXED + PER_COLUMN, null via nullByte/nullMask,
 * column-vs-row consistency (same values must produce same hashes),
 * boundary cases.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel/common/keyhasher/hash_keys_rows_batch.h"
#include "kernel/common/keyhasher/hash_keys_batch.h"  /* For column-form comparison */
#include "kernel/common/keyhasher/hash_primitives.h"  /* For adapter-math replication in tests */

static int tests_run = 0;
static int tests_pass = 0;
static int tests_fail = 0;

#define TEST(name) \
    do { tests_run++; \
         if (name()) { tests_pass++; printf("  PASS %s\n", #name); } \
         else { tests_fail++; printf("  FAIL %s\n", #name); } } while(0)

/* Helper: build a mock row with int64 key at a given offset */
static void build_mock_row(char* row, size_t row_size, int64_t value,
                            int32_t offset, int32_t null_byte,
                            uint8_t null_mask, int is_null) {
    memset(row, 0, row_size);
    if (is_null) {
        row[null_byte] |= null_mask;
    } else {
        memcpy(row + offset, &value, sizeof(int64_t));
    }
}

/* ---- Test: single int64 key, row-form, no nulls ---- */
static int test_row_single_i64() {
    /* Row layout: 16 bytes total, key at offset 0, null flag at byte 8 */
    const int32_t NUM_ROWS = 4;
    char rows_data[NUM_ROWS][16];
    const char* rows[NUM_ROWS];
    uint64_t hashes[NUM_ROWS];
    int64_t values[NUM_ROWS] = {100, 200, 300, 400};

    OmniSubOpRowColInfo cols[1] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 8,
            .offset = 0,
            .null_byte = 8,
            .null_mask = 1,
        },
    };

    for (int i = 0; i < NUM_ROWS; i++) {
        build_mock_row(rows_data[i], 16, values[i], 0, 8, 1, 0);
        rows[i] = rows_data[i];
    }

    OmniSubOpHashRowsArgs args = {
        .rows = rows,
        .num_rows = NUM_ROWS,
        .num_keys = 1,
        .cols = cols,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_rows_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;
    if (result.packed_rows != NUM_ROWS) return 0;

    /* Different values -> different hashes */
    for (int i = 0; i < NUM_ROWS - 1; i++) {
        if (hashes[i] == hashes[i + 1]) return 0;
    }
    return 1;
}

/* ---- Test: row-form with nulls ---- */
static int test_row_nulls() {
    const int32_t NUM_ROWS = 4;
    char rows_data[NUM_ROWS][16];
    const char* rows[NUM_ROWS];
    uint64_t hashes[NUM_ROWS];
    int64_t values[NUM_ROWS] = {10, 20, 30, 40};
    int is_null[NUM_ROWS] = {0, 1, 0, 1};

    OmniSubOpRowColInfo cols[1] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 8,
            .offset = 0,
            .null_byte = 8,
            .null_mask = 1,
        },
    };

    for (int i = 0; i < NUM_ROWS; i++) {
        build_mock_row(rows_data[i], 16, values[i], 0, 8, 1, is_null[i]);
        rows[i] = rows_data[i];
    }

    OmniSubOpHashRowsArgs args = {
        .rows = rows,
        .num_rows = NUM_ROWS,
        .num_keys = 1,
        .cols = cols,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_rows_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;

    /* Null rows (1, 3) should have same hash */
    if (hashes[1] != hashes[3]) return 0;
    /* Non-null rows should differ from null */
    if (hashes[0] == hashes[1]) return 0;
    return 1;
}

/* ---- Test: column-vs-row consistency (golden baseline) ---- */
static int test_col_vs_row_consistency() {
    /* Same key values: compute via column-form and row-form, compare */
    const int32_t NUM_ROWS = 5;
    int64_t values[NUM_ROWS] = {1, 2, 3, 4, 5};
    uint64_t col_hashes[NUM_ROWS];
    uint64_t row_hashes[NUM_ROWS];

    /* Column form */
    OmniSubOpKeyColumn col = {
        .col_type = OMNI_SUBOP_COL_FIXED,
        .element_size = 8,
        .layout = OMNI_SUBOP_KEY_FLAT,
        .values = values,
        .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
    };
    OmniSubOpHashKeysArgs col_args = {
        .num_rows = NUM_ROWS,
        .active_rows = NULL,
        .keys = &col,
        .num_keys = 1,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = col_hashes,
    };
    OmniSubOpHashKeysResult col_result = {0};
    if (omni_subop_hash_keys_batch(&col_args, &col_result) != OMNI_SUBOP_OK)
        return 0;

    /* Row form: build mock rows with same values */
    char rows_data[NUM_ROWS][16];
    const char* rows[NUM_ROWS];
    OmniSubOpRowColInfo row_cols[1] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 8,
            .offset = 0,
            .null_byte = 8,
            .null_mask = 1,
        },
    };
    for (int i = 0; i < NUM_ROWS; i++) {
        build_mock_row(rows_data[i], 16, values[i], 0, 8, 1, 0);
        rows[i] = rows_data[i];
    }
    OmniSubOpHashRowsArgs row_args = {
        .rows = rows,
        .num_rows = NUM_ROWS,
        .num_keys = 1,
        .cols = row_cols,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .hashes = row_hashes,
    };
    OmniSubOpHashKeysResult row_result = {0};
    if (omni_subop_hash_keys_rows_batch(&row_args, &row_result) != OMNI_SUBOP_OK)
        return 0;

    /* Compare: every row must have identical hash */
    for (int i = 0; i < NUM_ROWS; i++) {
        if (col_hashes[i] != row_hashes[i]) {
            printf("    MISMATCH row %d: col=0x%lx row=0x%lx\n",
                   i, col_hashes[i], row_hashes[i]);
            return 0;
        }
    }
    return 1;
}

/* ---- Test: multi-column row-form ---- */
static int test_row_multi_col() {
    /* Row: 32 bytes, col0 int32 at offset 0, col1 int64 at offset 8,
     * null flags at bytes 4 and 24 respectively */
    const int32_t NUM_ROWS = 3;
    char rows_data[NUM_ROWS][32];
    const char* rows[NUM_ROWS];
    uint64_t hashes[NUM_ROWS];
    int32_t a[NUM_ROWS] = {100, 200, 300};
    int64_t b[NUM_ROWS] = {1000, 2000, 3000};

    OmniSubOpRowColInfo cols[2] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 4,
            .offset = 0,
            .null_byte = 4,
            .null_mask = 1,
        },
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 8,
            .offset = 8,
            .null_byte = 24,
            .null_mask = 1,
        },
    };

    for (int i = 0; i < NUM_ROWS; i++) {
        memset(rows_data[i], 0, 32);
        memcpy(rows_data[i] + 0, &a[i], 4);
        memcpy(rows_data[i] + 8, &b[i], 8);
        rows[i] = rows_data[i];
    }

    OmniSubOpHashRowsArgs args = {
        .rows = rows,
        .num_rows = NUM_ROWS,
        .num_keys = 2,
        .cols = cols,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_rows_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;

    /* Different (a, b) pairs should produce different hashes */
    if (hashes[0] == hashes[1] || hashes[1] == hashes[2] ||
        hashes[0] == hashes[2]) return 0;
    return 1;
}

/* ---- Test: zero rows ---- */
static int test_row_zero_rows() {
    OmniSubOpRowColInfo cols[1] = {
        { .col_type = OMNI_SUBOP_COL_FIXED, .element_size = 8,
          .offset = 0, .null_byte = 8, .null_mask = 1 },
    };
    OmniSubOpHashRowsArgs args = {
        .rows = NULL,
        .num_rows = 0,
        .num_keys = 1,
        .cols = cols,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .hashes = NULL,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_rows_batch(&args, &result);
    return ret == OMNI_SUBOP_OK && result.packed_rows == 0;
}

/* ---- Test: error handling ---- */
static int test_row_invalid_args() {
    OmniSubOpHashKeysResult result = {0};

    /* NULL args */
    if (omni_subop_hash_keys_rows_batch(NULL, &result) != OMNI_SUBOP_ERR_INVALID_ARG)
        return 0;

    /* NULL rows with num_rows > 0 */
    OmniSubOpRowColInfo cols[1] = {
        { .col_type = OMNI_SUBOP_COL_FIXED, .element_size = 8,
          .offset = 0, .null_byte = 8, .null_mask = 1 },
    };
    uint64_t hash_buf[1] = {0};
    OmniSubOpHashRowsArgs args = {};
    args.num_rows = 1;
    args.num_keys = 1;
    args.cols = cols;
    args.rows = NULL;
    args.hashes = hash_buf;
    args.algo = OMNI_SUBOP_HASH_XXH3;
    if (omni_subop_hash_keys_rows_batch(&args, &result) != OMNI_SUBOP_ERR_INVALID_ARG)
        return 0;

    return 1;
}

/* ---- Test: mixed schema (fixed + varlen) column-vs-row consistency
 * via the adapter pre-hash matrix (design §6.4.3: the adapter pre-hashes
 * varlen columns with the same XXH3-over-string-bytes math as the column
 * form's PER_COLUMN path). ---- */
static int test_row_mixed_matrix_consistency() {
    const int32_t NUM_ROWS = 4;
    int32_t a[NUM_ROWS] = {1, 2, 3, 4};
    const char* strs[NUM_ROWS] = {"alpha", "beta", "gamma", "delta"};
    size_t str_lens[NUM_ROWS] = {5, 4, 5, 5};
    uint64_t col_hashes[NUM_ROWS];
    uint64_t row_hashes[NUM_ROWS];

    /* Column form: PER_COLUMN with FIXED i32 + VARLEN StringRef columns */
    OmniSubOpStringRef refs[NUM_ROWS];
    for (int i = 0; i < NUM_ROWS; i++) {
        refs[i].data = strs[i];
        refs[i].size = (uint32_t)str_lens[i];
    }
    OmniSubOpKeyColumn cols[2] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 4,
            .layout = OMNI_SUBOP_KEY_FLAT,
            .values = a,
            .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
        },
        {
            .col_type = OMNI_SUBOP_COL_VARLEN,
            .element_size = 0,
            .layout = OMNI_SUBOP_KEY_FLAT,
            .values = refs,
            .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
        },
    };
    OmniSubOpHashKeysArgs col_args = {
        .num_rows = NUM_ROWS,
        .active_rows = NULL,
        .keys = cols,
        .num_keys = 2,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PER_COLUMN,
        .hashes = col_hashes,
    };
    OmniSubOpHashKeysResult col_result = {0};
    if (omni_subop_hash_keys_batch(&col_args, &col_result) != OMNI_SUBOP_OK)
        return 0;

    /* Row form: i32 at offset 0 (null byte 4), varlen at offset 8
     * (null byte 5, mask 1). The kernel reads the varlen column from the
     * adapter matrix; the row slot content is unused. */
    char rows_data[NUM_ROWS][16];
    const char* rows[NUM_ROWS];
    OmniSubOpRowColInfo row_cols[2] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 4,
            .offset = 0,
            .null_byte = 4,
            .null_mask = 1,
        },
        {
            .col_type = OMNI_SUBOP_COL_VARLEN,
            .element_size = 0,
            .offset = 8,
            .null_byte = 5,
            .null_mask = 1,
        },
    };
    /* Adapter pre-hash matrix: varlen entries = XXH3 over string bytes
     * (exactly what the velox adapter computes via contiguousString) */
    uint64_t matrix[NUM_ROWS * 2];
    for (int i = 0; i < NUM_ROWS; i++) {
        memset(rows_data[i], 0, 16);
        memcpy(rows_data[i] + 0, &a[i], 4);
        rows[i] = rows_data[i];
        matrix[i * 2 + 0] = 0;  /* unused for FIXED columns */
        matrix[i * 2 + 1] = omni_subop_xxh3_64(strs[i], str_lens[i]);
    }

    OmniSubOpHashRowsArgs row_args = {
        .rows = rows,
        .num_rows = NUM_ROWS,
        .num_keys = 2,
        .cols = row_cols,
        .prehashed = matrix,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .hashes = row_hashes,
    };
    OmniSubOpHashKeysResult row_result = {0};
    if (omni_subop_hash_keys_rows_batch(&row_args, &row_result) != OMNI_SUBOP_OK)
        return 0;

    for (int i = 0; i < NUM_ROWS; i++) {
        if (col_hashes[i] != row_hashes[i]) {
            printf("    MISMATCH row %d: col=0x%lx row=0x%lx\n",
                   i, col_hashes[i], row_hashes[i]);
            return 0;
        }
    }
    return 1;
}

/* ---- Test: non-FIXED column without the pre-hash matrix is refused
 * (covered tables must never receive a hash that cannot match the
 * column form — design §7 no-mixing). ---- */
static int test_row_varlen_requires_matrix() {
    const int32_t NUM_ROWS = 2;
    char rows_data[NUM_ROWS][16];
    const char* rows[NUM_ROWS];
    uint64_t hashes[NUM_ROWS];

    OmniSubOpRowColInfo cols[1] = {
        {
            .col_type = OMNI_SUBOP_COL_VARLEN,
            .element_size = 0,
            .offset = 0,
            .null_byte = 8,
            .null_mask = 1,
        },
    };
    for (int i = 0; i < NUM_ROWS; i++) {
        memset(rows_data[i], 0, 16);
        rows[i] = rows_data[i];
    }

    OmniSubOpHashRowsArgs args = {
        .rows = rows,
        .num_rows = NUM_ROWS,
        .num_keys = 1,
        .cols = cols,
        .prehashed = NULL,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_rows_batch(&args, &result);
    return ret == OMNI_SUBOP_ERR_INVALID_ARG;
}

/* ---- Test: wide all-fixed schema (total packed row > inline buffer)
 * keeps PACK_FIXED math identical to the column form. ---- */
static int test_row_wide_fixed_consistency() {
    /* 16 columns x (1B flag + 16B value) = 272 bytes > 256 inline buffer */
    enum { NCOLS = 16, ROW_SIZE = NCOLS * 17 };
    const int32_t NUM_ROWS = 3;
    static char rows_data[NUM_ROWS][ROW_SIZE];
    const char* rows[NUM_ROWS];
    uint64_t col_hashes[NUM_ROWS];
    uint64_t row_hashes[NUM_ROWS];
    /* Per-column row-major value arrays (FLAT layout reads values[i]) */
    static uint8_t col_values[NCOLS][NUM_ROWS][16];

    OmniSubOpKeyColumn cols[NCOLS];
    OmniSubOpRowColInfo row_cols[NCOLS];
    for (int c = 0; c < NCOLS; c++) {
        memset(&cols[c], 0, sizeof(cols[c]));
        cols[c].col_type = OMNI_SUBOP_COL_FIXED;
        cols[c].element_size = 16;
        cols[c].layout = OMNI_SUBOP_KEY_FLAT;
        cols[c].values = &col_values[c][0][0];

        memset(&row_cols[c], 0, sizeof(row_cols[c]));
        row_cols[c].col_type = OMNI_SUBOP_COL_FIXED;
        row_cols[c].element_size = 16;
        row_cols[c].offset = c * 17;
        row_cols[c].null_byte = c * 17 + 16;
        row_cols[c].null_mask = 1;
    }

    for (int i = 0; i < NUM_ROWS; i++) {
        memset(rows_data[i], 0, ROW_SIZE);
        for (int c = 0; c < NCOLS; c++) {
            /* deterministic distinct values per (row, col) */
            for (int b = 0; b < 16; b++) {
                col_values[c][i][b] = (uint8_t)(i * 31 + c * 7 + b);
            }
            memcpy(rows_data[i] + c * 17, col_values[c][i], 16);
        }
        rows[i] = rows_data[i];
    }

    OmniSubOpHashKeysArgs col_args = {
        .num_rows = NUM_ROWS,
        .active_rows = NULL,
        .keys = cols,
        .num_keys = NCOLS,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = col_hashes,
    };
    OmniSubOpHashKeysResult col_result = {0};
    if (omni_subop_hash_keys_batch(&col_args, &col_result) != OMNI_SUBOP_OK)
        return 0;

    OmniSubOpHashRowsArgs row_args = {
        .rows = rows,
        .num_rows = NUM_ROWS,
        .num_keys = NCOLS,
        .cols = row_cols,
        .prehashed = NULL,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .hashes = row_hashes,
    };
    OmniSubOpHashKeysResult row_result = {0};
    if (omni_subop_hash_keys_rows_batch(&row_args, &row_result) != OMNI_SUBOP_OK)
        return 0;

    for (int i = 0; i < NUM_ROWS; i++) {
        if (col_hashes[i] != row_hashes[i]) {
            printf("    MISMATCH row %d: col=0x%lx row=0x%lx\n",
                   i, col_hashes[i], row_hashes[i]);
            return 0;
        }
    }
    return 1;
}

/* ---- Main ---- */
int main(void) {
    printf("=== hash_keys_rows_batch_test ===\n");

    TEST(test_row_single_i64);
    TEST(test_row_nulls);
    TEST(test_col_vs_row_consistency);
    TEST(test_row_multi_col);
    TEST(test_row_zero_rows);
    TEST(test_row_invalid_args);
    TEST(test_row_mixed_matrix_consistency);
    TEST(test_row_varlen_requires_matrix);
    TEST(test_row_wide_fixed_consistency);

    printf("\n=== Results: %d/%d passed", tests_pass, tests_run);
    if (tests_fail > 0) printf(" (%d FAILED)", tests_fail);
    printf(" ===\n");
    return tests_fail > 0 ? 1 : 0;
}
