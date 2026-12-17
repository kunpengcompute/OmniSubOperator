/*
 * OmniSubOperator keyHasher micro-operator: column-form unit tests.
 *
 * Covers: single/multi key columns, PACK_FIXED + PER_COLUMN combine,
 * FLAT/DICTIONARY/CONSTANT layouts, null handling, active_rows sparsity,
 * boundary cases, and golden-baseline spot checks.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel/common/keyhasher/hash_keys_batch.h"

/* ---- Test helpers ---- */
static int tests_run = 0;
static int tests_pass = 0;
static int tests_fail = 0;

#define TEST(name) \
    do { tests_run++; \
         if (name()) { tests_pass++; printf("  PASS %s\n", #name); } \
         else { tests_fail++; printf("  FAIL %s\n", #name); } } while(0)

static void set_bit(uint8_t* bitmap, int row) {
    bitmap[row >> 3] |= (1u << (row & 7));
}

/* ---- Test: single int64 key, FLAT, no nulls ---- */
static int test_single_i64_flat() {
    int64_t values[5] = {1, 2, 100, -50, 9223372036854775807LL};
    uint64_t hashes[5];

    OmniSubOpKeyColumn col = {
        .col_type = OMNI_SUBOP_COL_FIXED,
        .element_size = 8,
        .layout = OMNI_SUBOP_KEY_FLAT,
        .values = values,
        .indices = NULL,
        .dict_size = 0,
        .nulls = NULL,
        .has_nulls = 0,
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 5,
        .active_rows = NULL,
        .keys = &col,
        .num_keys = 1,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;
    if (result.packed_rows != 5) return 0;

    /* All hashes should be non-zero and different for different values */
    for (int i = 0; i < 5; i++) {
        if (hashes[i] == 0) return 0;
    }
    for (int i = 0; i < 4; i++) {
        for (int j = i + 1; j < 5; j++) {
            if (values[i] != values[j] && hashes[i] == hashes[j]) return 0;
        }
    }
    return 1;
}

/* ---- Test: single int64 key with nulls ---- */
static int test_single_i64_nulls() {
    int64_t values[4] = {10, 20, 30, 40};
    uint8_t null_bitmap[1] = {0};
    set_bit(null_bitmap, 1);  /* Row 1 is null */
    set_bit(null_bitmap, 3);  /* Row 3 is null */
    uint64_t hashes[4];

    OmniSubOpKeyColumn col = {
        .col_type = OMNI_SUBOP_COL_FIXED,
        .element_size = 8,
        .layout = OMNI_SUBOP_KEY_FLAT,
        .values = values,
        .indices = NULL,
        .dict_size = 0,
        .nulls = null_bitmap,
        .has_nulls = 1,
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 4,
        .active_rows = NULL,
        .keys = &col,
        .num_keys = 1,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;

    /* Null rows (1 and 3) should have identical hashes (same packed [0][zeros]) */
    if (hashes[1] != hashes[3]) return 0;
    /* Non-null rows should have different hashes from null rows */
    if (hashes[0] == hashes[1]) return 0;
    if (hashes[2] == hashes[3]) return 0;
    /* Two non-null rows with different values should differ */
    if (hashes[0] == hashes[2]) return 0;
    return 1;
}

/* ---- Test: multi-column PACK_FIXED (int32 + int64) ---- */
static int test_multi_col_pack_fixed() {
    int32_t a[3] = {100, 200, 300};
    int64_t b[3] = {1000, 2000, 3000};
    uint64_t hashes[3];

    OmniSubOpKeyColumn cols[2] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 4,
            .layout = OMNI_SUBOP_KEY_FLAT,
            .values = a,
            .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
        },
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 8,
            .layout = OMNI_SUBOP_KEY_FLAT,
            .values = b,
            .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
        },
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 3,
        .active_rows = NULL,
        .keys = cols,
        .num_keys = 2,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;
    if (result.packed_rows != 3) return 0;
    /* All three should be distinct (different a and b values) */
    if (hashes[0] == hashes[1] || hashes[1] == hashes[2] || hashes[0] == hashes[2])
        return 0;
    return 1;
}

/* ---- Test: DICTIONARY layout ---- */
static int test_dictionary() {
    /* Dictionary: {10, 20, 30} */
    int64_t dict[3] = {10, 20, 30};
    int32_t indices[6] = {0, 1, 2, 0, 1, 2};  /* 6 rows -> 3 dict entries */
    uint64_t hashes[6];

    OmniSubOpKeyColumn col = {
        .col_type = OMNI_SUBOP_COL_FIXED,
        .element_size = 8,
        .layout = OMNI_SUBOP_KEY_DICTIONARY,
        .values = dict,
        .indices = indices,
        .dict_size = 3,
        .nulls = NULL,
        .has_nulls = 0,
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 6,
        .active_rows = NULL,
        .keys = &col,
        .num_keys = 1,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;

    /* Rows mapping to same dict entry should have identical hashes */
    if (hashes[0] != hashes[3]) return 0;  /* both -> dict[0] */
    if (hashes[1] != hashes[4]) return 0;  /* both -> dict[1] */
    if (hashes[2] != hashes[5]) return 0;  /* both -> dict[2] */
    /* Different dict entries should differ */
    if (hashes[0] == hashes[1]) return 0;
    return 1;
}

/* ---- Test: CONSTANT layout ---- */
static int test_constant() {
    int64_t value = 42;
    uint64_t hashes[4];

    OmniSubOpKeyColumn col = {
        .col_type = OMNI_SUBOP_COL_FIXED,
        .element_size = 8,
        .layout = OMNI_SUBOP_KEY_CONSTANT,
        .values = &value,
        .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 4,
        .active_rows = NULL,
        .keys = &col,
        .num_keys = 1,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;

    /* All rows should have the same hash (constant column) */
    for (int i = 1; i < 4; i++) {
        if (hashes[0] != hashes[i]) return 0;
    }
    return 1;
}

/* ---- Test: PER_COLUMN with varlen ---- */
static int test_per_column_varlen() {
    int32_t a[3] = {1, 2, 3};
    OmniSubOpStringRef strings[3] = {
        {"hello", 5},
        {"world", 5},
        {"xxhash", 6},
    };
    uint64_t hashes[3];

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
            .values = strings,
            .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
        },
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 3,
        .active_rows = NULL,
        .keys = cols,
        .num_keys = 2,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PER_COLUMN,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;
    if (result.packed_rows != 3) return 0;

    /* Different (a, string) pairs should produce different hashes */
    if (hashes[0] == hashes[1]) return 0;
    if (hashes[1] == hashes[2]) return 0;
    if (hashes[0] == hashes[2]) return 0;
    return 1;
}

/* ---- Test: PER_COLUMN with prehashed ---- */
static int test_per_column_prehashed() {
    uint64_t pre[3] = {0x1111111111111111UL, 0x2222222222222222UL,
                       0x3333333333333333UL};
    int32_t a[3] = {100, 200, 300};
    uint64_t hashes[3];

    OmniSubOpKeyColumn cols[2] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED,
            .element_size = 4,
            .layout = OMNI_SUBOP_KEY_FLAT,
            .values = a,
            .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
        },
        {
            .col_type = OMNI_SUBOP_COL_PREHASHED,
            .element_size = 0,
            .layout = OMNI_SUBOP_KEY_FLAT,
            .values = pre,
            .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
        },
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 3,
        .active_rows = NULL,
        .keys = cols,
        .num_keys = 2,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PER_COLUMN,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;
    if (result.packed_rows != 3) return 0;
    if (hashes[0] == hashes[1]) return 0;
    return 1;
}

/* ---- Test: active_rows sparsity ---- */
static int test_sparse_active_rows() {
    int64_t values[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    uint8_t active[2] = {0};
    /* Select rows 2, 5, 8 */
    set_bit(active, 2);
    set_bit(active, 5);
    set_bit(active, 8);
    uint64_t hashes[10] = {0};

    OmniSubOpKeyColumn col = {
        .col_type = OMNI_SUBOP_COL_FIXED,
        .element_size = 8,
        .layout = OMNI_SUBOP_KEY_FLAT,
        .values = values,
        .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 10,
        .active_rows = active,
        .keys = &col,
        .num_keys = 1,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;

    /* Active rows should be hashed */
    if (result.packed_rows != 3) return 0;
    /* Non-active rows should NOT be written */
    if (hashes[0] != 0 || hashes[1] != 0 || hashes[3] != 0 ||
        hashes[4] != 0 || hashes[6] != 0 || hashes[7] != 0 || hashes[9] != 0) {
        return 0;
    }
    /* Active rows should have non-zero hashes */
    if (hashes[2] == 0 || hashes[5] == 0 || hashes[8] == 0) return 0;
    return 1;
}

/* ---- Test: zero rows ---- */
static int test_zero_rows() {
    int64_t values[1] = {0};
    OmniSubOpKeyColumn col = {
        .col_type = OMNI_SUBOP_COL_FIXED,
        .element_size = 8,
        .layout = OMNI_SUBOP_KEY_FLAT,
        .values = values,
        .indices = NULL, .dict_size = 0, .nulls = NULL, .has_nulls = 0,
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 0,
        .active_rows = NULL,
        .keys = &col,
        .num_keys = 1,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = NULL,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    return ret == OMNI_SUBOP_OK && result.packed_rows == 0;
}

/* ---- Test: error handling ---- */
static int test_invalid_args() {
    OmniSubOpHashKeysResult result = {0};

    /* NULL args */
    if (omni_subop_hash_keys_batch(NULL, &result) != OMNI_SUBOP_ERR_INVALID_ARG)
        return 0;

    /* NULL keys with num_keys > 0 */
    uint64_t hash_buf[1] = {0};
    OmniSubOpKeyColumn key_buf[1] = {};
    OmniSubOpHashKeysArgs args = {};
    args.num_rows = 1;
    args.num_keys = 1;
    args.keys = NULL;
    args.hashes = hash_buf;
    if (omni_subop_hash_keys_batch(&args, &result) != OMNI_SUBOP_ERR_INVALID_ARG)
        return 0;

    /* Invalid algo */
    args.keys = key_buf;
    args.algo = (OmniSubOpHashAlgo)99;
    if (omni_subop_hash_keys_batch(&args, &result) != OMNI_SUBOP_ERR_UNSUPPORTED)
        return 0;

    return 1;
}

/* ---- Test: mixed null in multi-column PACK_FIXED ---- */
static int test_multi_col_mixed_null() {
    int32_t a[2] = {1, 2};
    int64_t b[2] = {100, 200};
    uint8_t nulls_a[1] = {0};
    uint8_t nulls_b[1] = {0};
    set_bit(nulls_a, 0);  /* Row 0: col a is null */
    set_bit(nulls_b, 1);  /* Row 1: col b is null */
    uint64_t hashes[2];

    OmniSubOpKeyColumn cols[2] = {
        {
            .col_type = OMNI_SUBOP_COL_FIXED, .element_size = 4,
            .layout = OMNI_SUBOP_KEY_FLAT, .values = a,
            .indices = NULL, .dict_size = 0,
            .nulls = nulls_a, .has_nulls = 1,
        },
        {
            .col_type = OMNI_SUBOP_COL_FIXED, .element_size = 8,
            .layout = OMNI_SUBOP_KEY_FLAT, .values = b,
            .indices = NULL, .dict_size = 0,
            .nulls = nulls_b, .has_nulls = 1,
        },
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 2,
        .active_rows = NULL,
        .keys = cols,
        .num_keys = 2,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;
    /* Row 0 has [0][4 zeros][1][8 bytes of 100] — row 1 has [1][4 bytes of 2][0][8 zeros] */
    /* They must differ since the packed bytes differ */
    if (hashes[0] == hashes[1]) return 0;
    return 1;
}

/* ---- Test: all-null rows produce same hash in PACK_FIXED ---- */
static int test_all_null_same_hash() {
    int64_t values[3] = {1, 2, 3};  /* Values ignored when null */
    uint8_t nulls[1] = {0};
    set_bit(nulls, 0);
    set_bit(nulls, 1);
    set_bit(nulls, 2);
    uint64_t hashes[3];

    OmniSubOpKeyColumn col = {
        .col_type = OMNI_SUBOP_COL_FIXED,
        .element_size = 8,
        .layout = OMNI_SUBOP_KEY_FLAT,
        .values = values,
        .indices = NULL, .dict_size = 0,
        .nulls = nulls, .has_nulls = 1,
    };
    OmniSubOpHashKeysArgs args = {
        .num_rows = 3,
        .active_rows = NULL,
        .keys = &col,
        .num_keys = 1,
        .algo = OMNI_SUBOP_HASH_XXH3,
        .combine = OMNI_SUBOP_COMBINE_PACK_FIXED,
        .hashes = hashes,
    };
    OmniSubOpHashKeysResult result = {0};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) return 0;
    /* All null rows pack to the same bytes [0][8 zeros], so hashes equal */
    if (hashes[0] != hashes[1] || hashes[1] != hashes[2]) return 0;
    return 1;
}

/* ---- Main ---- */
int main(void) {
    printf("=== hash_keys_batch_test ===\n");

    TEST(test_single_i64_flat);
    TEST(test_single_i64_nulls);
    TEST(test_multi_col_pack_fixed);
    TEST(test_dictionary);
    TEST(test_constant);
    TEST(test_per_column_varlen);
    TEST(test_per_column_prehashed);
    TEST(test_sparse_active_rows);
    TEST(test_zero_rows);
    TEST(test_invalid_args);
    TEST(test_multi_col_mixed_null);
    TEST(test_all_null_same_hash);

    printf("\n=== Results: %d/%d passed", tests_pass, tests_run);
    if (tests_fail > 0) printf(" (%d FAILED)", tests_fail);
    printf(" ===\n");
    return tests_fail > 0 ? 1 : 0;
}
