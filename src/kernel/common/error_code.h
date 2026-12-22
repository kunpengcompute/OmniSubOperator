/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: micro-operator shared error codes
 *
 * Every micro-operator returns an int32_t status built from these codes, so
 * that engines can classify and handle failures uniformly across operators.
 * The enumerators live at global scope and are part of the C ABI: their names
 * and values must stay stable.
 *
 * This header is engine-agnostic and dependency free, so it can be included by
 * kernels, adapters and engine-side integration code alike.
 */

#ifndef OMNI_SUBOP_ERROR_CODE_H
#define OMNI_SUBOP_ERROR_CODE_H

/* Return codes. All negative values are errors. */
enum {
    OMNI_SUBOP_OK = 0,
    /* Success, but the ISA-L multi-buffer path failed for this batch and the
     * kernel recomputed the affected rows with the scalar core. The output is
     * correct: callers treat every non-negative status as success and are
     * expected to log a warning for this value. Only produced by builds that
     * have OMNI_HAVE_ISAL_CRYPTO_MD5. */
    OMNI_SUBOP_OK_ISAL_FALLBACK = 1,
    /* One of: NULL args, negative numRows/resultOffset, missing rows or
     * accessor.get. */
    OMNI_SUBOP_ERR_INVALID_ARG = -1,
    /* The accessor returned an unknown kind or a negative error. */
    OMNI_SUBOP_ERR_ACCESSOR = -2,
    /* The sink cannot represent the rows encountered (e.g. inline strings
     * without emitInline, out-of-line bytes without reserve, null rows
     * without setNull). */
    OMNI_SUBOP_ERR_SINK_UNSUPPORTED = -3,
    /* readMultiPiece returned a non-zero status. */
    OMNI_SUBOP_ERR_READ_FAILED = -4,
    /* Defensive: an adapter's coverage decision was wrong and the kernel
     * cannot process the handed-over columns (keyHasher). */
    OMNI_SUBOP_ERR_UNSUPPORTED = -5,
    /* MD5 core detected an internal inconsistency that is not attributable to
     * the caller or the accessor/sink. Added incrementally; the codes above
     * keep their published names and values. */
    OMNI_SUBOP_ERR_INTERNAL = -6,
};

#endif // OMNI_SUBOP_ERROR_CODE_H
