// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! The C++ half of the Auron adapter.
//!
//! The C++ adapter (`omni_subop_auron.cpp`) implements the kernel's
//! accessor/sink callbacks and the single-string fused decoder, compiled
//! together with the kernel. String columns go through the kernel; fixed-width
//! columns (integers, dates, timestamps, booleans) are decoded by the C++ side
//! while each row is walked once. Rust makes one call per batch.
//!
//! This module is the thin Rust side of that call. It turns the column types
//! into the description the C++ adapter expects, hands over the row pointers
//! and lengths, and wraps the buffers it gets back into arrow arrays without
//! copying them: each buffer stays where the C++ side allocated it and is
//! released through `omni_subop_auron_free()` when arrow drops it.
//!
//! The old Rust callbacks (`accessor.rs` / `sink.rs`) were removed in the
//! 2026-12-21 cleanup; the C++ adapter is the only implementation now.

use std::ffi::c_void;
use std::os::raw::c_char;
use std::ptr::NonNull;
use std::sync::Arc;

use arrow_array::{make_array, ArrayRef};
use arrow_buffer::Buffer;
use arrow_data::ArrayDataBuilder;
use arrow_schema::DataType;

use omni_subop_sys::{
    omni_subop_auron_extract_keys, omni_subop_auron_extract_keys_trusted, omni_subop_auron_free, OmniSubOpAuronColumn,
    OmniSubOpAuronColumnSpec, OMNI_SUBOP_OK,
};

/* Column kinds of the C++ adapter (OMNI_SUBOP_AURON_* in its header). */
const STRING32: i32 = 0;
const STRING64: i32 = -1;
const SIGNED: i32 = 1;
const UNSIGNED: i32 = 2;
const BOOL: i32 = 3;

/// Alignment of the buffers the C++ adapter hands out, which is also the
/// granularity their lengths are rounded up to where the contents allow it.
const ALIGNMENT: usize = 64;

/// How one column of a grouping key is decoded.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ColumnKind {
    /// A string column; `wide` selects 64-bit offsets.
    String { wide: bool },
    /// An integer of `width` bytes; dates, times and timestamps are stored
    /// as integers in the rows and use this kind as well. `signed` selects
    /// the order-preserving transform of signed integers.
    Integer { width: usize, signed: bool },
    /// A boolean.
    Boolean,
}

impl ColumnKind {
    fn spec(self) -> OmniSubOpAuronColumnSpec {
        let (kind, width) = match self {
            ColumnKind::String { wide } => (if wide { STRING64 } else { STRING32 }, 0),
            ColumnKind::Integer { width, signed } => (if signed { SIGNED } else { UNSIGNED }, width as i32),
            ColumnKind::Boolean => (BOOL, 1),
        };
        OmniSubOpAuronColumnSpec { kind, width }
    }
}

/// How a column of a grouping key is decoded, or `None` for a type the
/// adapter does not handle (the caller then falls back to arrow).
pub fn column_kind(data_type: &DataType) -> Option<ColumnKind> {
    use DataType::*;
    match data_type {
        Utf8 | Binary => Some(ColumnKind::String { wide: false }),
        LargeUtf8 | LargeBinary => Some(ColumnKind::String { wide: true }),
        Int8 => Some(ColumnKind::Integer { width: 1, signed: true }),
        Int16 => Some(ColumnKind::Integer { width: 2, signed: true }),
        Int32 | Date32 | Time32(_) => Some(ColumnKind::Integer { width: 4, signed: true }),
        Int64 | Date64 | Time64(_) | Timestamp(_, _) | Duration(_) => {
            Some(ColumnKind::Integer { width: 8, signed: true })
        }
        UInt8 => Some(ColumnKind::Integer { width: 1, signed: false }),
        UInt16 => Some(ColumnKind::Integer { width: 2, signed: false }),
        UInt32 => Some(ColumnKind::Integer { width: 4, signed: false }),
        UInt64 => Some(ColumnKind::Integer { width: 8, signed: false }),
        Boolean => Some(ColumnKind::Boolean),
        _ => None,
    }
}

/// Errors that occur while turning C++-produced buffers into Arrow arrays.
/// The caller treats them as fallback triggers.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ArrayBuildError {
    /// The C++ column reported a type the adapter does not produce.
    UnsupportedType(DataType),
    /// Arrow rejected the assembled buffers.
    Arrow(String),
}

impl std::fmt::Display for ArrayBuildError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            ArrayBuildError::UnsupportedType(data_type) => {
                write!(f, "unsupported output type {data_type:?}")
            }
            ArrayBuildError::Arrow(message) => write!(f, "arrow rejected the buffers: {message}"),
        }
    }
}

impl std::error::Error for ArrayBuildError {}

/// One decoded column, backed by memory the C++ adapter allocated.
///
/// The buffers are handed to arrow one at a time by [`Self::into_array`]; a
/// buffer that is not handed over is released when this value is dropped.
pub struct CxxColumn {
    values: Option<NonNull<u8>>,
    values_len: usize,
    offsets: Option<NonNull<u8>>,
    kind: ColumnKind,
    nulls: Option<NonNull<u8>>,
    num_rows: usize,
    null_count: usize,
}

/// Owns one buffer of the C++ adapter on arrow's behalf.
struct CxxAllocation(NonNull<u8>);

// SAFETY: the pointer refers to memory that only this object releases, and
// `omni_subop_auron_free` may be called from any thread.
unsafe impl Send for CxxAllocation {}
unsafe impl Sync for CxxAllocation {}

impl Drop for CxxAllocation {
    fn drop(&mut self) {
        // SAFETY: the pointer was returned by `omni_subop_auron_extract_keys`
        // and is released exactly once, here.
        unsafe { omni_subop_auron_free(self.0.as_ptr().cast::<c_void>()) }
    }
}

/// Length of the validity bitmap the C++ adapter allocates for `num_rows` rows.
fn nulls_len(num_rows: usize) -> usize {
    ((num_rows + 7) / 8).div_ceil(ALIGNMENT) * ALIGNMENT
}

/// Length of the value bitmap the C++ adapter allocates for `num_rows` booleans.
fn bits_len(num_rows: usize) -> usize {
    nulls_len(num_rows)
}

fn wrap(pointer: NonNull<u8>, len: usize) -> Buffer {
    // SAFETY: `pointer` refers to `len` initialized bytes that stay allocated
    // for as long as the `CxxAllocation` in the returned buffer is alive.
    unsafe { Buffer::from_custom_allocation(pointer, len, Arc::new(CxxAllocation(pointer))) }
}

/// Calls the C++ adapter for a batch of grouping keys.
///
/// `rows` holds the arrow-row encodings (a NULL pointer is a row that is null
/// in every column) and `row_lengths` their lengths in bytes. When non-empty,
/// it bounds every read of the C++ side, including string sentinels and block
/// chains. It may be empty only for all-string keys whose encodings are
/// already trusted; the 1 MiB per-column scan cap still applies. `kinds`
/// describes every column of the key in order. The result has one entry per
/// column, in the same order. `Err` carries the status code of the C++ side
/// and must make the caller fall back. input_bytes_hint is the sum of the
/// encoded row lengths, used to size the single-string fused output buffer.

fn extract_keys_impl(
    rows: &[*const c_char],
    row_lengths: Option<&[i32]>,
    kinds: &[ColumnKind],
    descending: bool,
    trusted: bool,
    input_bytes_hint: u64,
) -> Result<Vec<CxxColumn>, i32> {
    let invalid_arg = || omni_subop_sys::OMNI_SUBOP_ERR_INVALID_ARG as i32;
    if let Some(lengths) = row_lengths {
        if rows.len() != lengths.len() {
            return Err(invalid_arg());
        }
    }
    let Ok(num_rows) = i32::try_from(rows.len()) else {
        return Err(invalid_arg());
    };
    let Ok(num_columns) = i32::try_from(kinds.len()) else {
        return Err(invalid_arg());
    };
    let specs: Vec<OmniSubOpAuronColumnSpec> = kinds.iter().map(|kind| kind.spec()).collect();
    let mut out: Vec<OmniSubOpAuronColumn> = Vec::new();
    for _ in 0..kinds.len() {
        // SAFETY: all fields accept the zero bit pattern.
        out.push(unsafe { std::mem::zeroed() });
    }
    // SAFETY: `out` has one entry per column, as the contract requires, and
    // the slices stay alive for the call. On success every pointer in `out`
    // is either NULL or owned by this call.
    let status = unsafe {
        if trusted {
            omni_subop_auron_extract_keys_trusted(
                rows.as_ptr(),
                num_rows,
                specs.as_ptr(),
                num_columns,
                i32::from(descending),
                input_bytes_hint,
                out.as_mut_ptr(),
            )
        } else {
            omni_subop_auron_extract_keys(
                rows.as_ptr(),
                row_lengths.map_or(std::ptr::null(), |lengths| lengths.as_ptr()),
                num_rows,
                specs.as_ptr(),
                num_columns,
                i32::from(descending),
                out.as_mut_ptr(),
            )
        }
    };
    if status != OMNI_SUBOP_OK as i32 {
        return Err(status);
    }
    Ok(out
        .into_iter()
        .zip(kinds)
        .map(|(column, &kind)| CxxColumn {
            values: NonNull::new(column.values as *mut u8),
            values_len: column.values_len as usize,
            offsets: NonNull::new(column.offsets as *mut u8),
            kind,
            nulls: NonNull::new(column.nulls),
            num_rows: column.num_rows as usize,
            null_count: column.null_count as usize,
        })
        .collect())
}

/// Calls the checked C++ adapter for a batch of grouping keys.
///
/// `rows` holds the arrow-row encodings (a NULL pointer is a row that is null
/// in every column) and `row_lengths` their lengths in bytes. When non-empty,
/// it bounds every read of the C++ side, including string sentinels and block
/// chains. It may be empty only for all-string keys whose encodings are
/// already trusted; the 1 MiB per-column scan cap still applies. `kinds`
/// describes every column of the key in order. The result has one entry per
/// column, in the same order. `Err` carries the status code of the C++ side
/// and must make the caller fall back.
pub fn extract_keys(
    rows: &[*const c_char],
    row_lengths: &[i32],
    kinds: &[ColumnKind],
    descending: bool,
) -> Result<Vec<CxxColumn>, i32> {
    extract_keys_impl(
        rows,
        if row_lengths.is_empty() {
            None
        } else {
            Some(row_lengths)
        },
        kinds,
        descending,
        false,
        0,
    )
}

/// Calls the trusted C++ fast path for a batch of grouping keys.
///
/// # Safety
///
/// `rows` must contain valid arrow-row encodings for `kinds`, as produced by
/// the matching Arrow `RowConverter`. No per-row bounds checks are performed;
/// callers with arbitrary or truncated rows must use [`extract_keys`].
pub unsafe fn extract_keys_trusted(
    rows: &[*const c_char],
    kinds: &[ColumnKind],
    descending: bool,
    input_bytes_hint: u64,
) -> Result<Vec<CxxColumn>, i32> {
    extract_keys_impl(rows, None, kinds, descending, true, input_bytes_hint)
}

impl Drop for CxxColumn {
    fn drop(&mut self) {
        for pointer in [self.values, self.offsets, self.nulls].into_iter().flatten() {
            // SAFETY: see `CxxAllocation::drop`; `take` in `into_array` makes
            // sure a buffer that was handed to arrow is not released here.
            unsafe { omni_subop_auron_free(pointer.as_ptr().cast::<c_void>()) }
        }
    }
}

/// Reads one offset from the C++ output buffer.
///
/// # Safety
/// `offsets` must point to `num_rows + 1` readable entries of the selected
/// width and `index` must be within them.
#[inline]
unsafe fn offset_at(offsets: NonNull<u8>, index: usize, wide: bool) -> i64 {
    // SAFETY: the caller guarantees the index and buffer width.
    unsafe {
        if wide {
            *offsets.as_ptr().cast::<i64>().add(index)
        } else {
            i64::from(*offsets.as_ptr().cast::<i32>().add(index))
        }
    }
}

/// Checks the O(1) endpoints of the offsets chain in release builds. The C++
/// sink writes offsets monotonically and reports any failure through its
/// return status; a full monotonicity scan is kept for debug/test builds.
///
/// # Safety
/// `offsets` must point to `num_rows + 1` readable entries of the selected
/// width.
unsafe fn check_offsets_bounds(
    offsets: NonNull<u8>,
    num_rows: usize,
    wide: bool,
    values_len: usize,
) -> Result<(), ArrayBuildError> {
    if num_rows == 0 {
        return Ok(());
    }
    // SAFETY: offsets has num_rows + 1 entries.
    let first = unsafe { offset_at(offsets, 0, wide) };
    // SAFETY: offsets has num_rows + 1 entries.
    let last = unsafe { offset_at(offsets, num_rows, wide) };
    if first != 0 || last < 0 || last as u64 != values_len as u64 {
        return Err(ArrayBuildError::Arrow(format!(
            "offsets endpoints {first}..{last} do not match {values_len} value bytes"
        )));
    }
    Ok(())
}

/// Full monotonicity validation, compiled only when debug assertions are on.
///
/// # Safety
/// `offsets` must point to `num_rows + 1` readable entries of the selected
/// width.
#[cfg(debug_assertions)]
unsafe fn check_offsets_full(
    offsets: NonNull<u8>,
    num_rows: usize,
    wide: bool,
    values_len: usize,
) -> Result<(), ArrayBuildError> {
    let count = num_rows + 1;
    let mut previous: i64 = 0;
    for index in 0..count {
        // SAFETY: the caller guarantees count readable entries.
        let current = unsafe { offset_at(offsets, index, wide) };
        if current < previous {
            return Err(ArrayBuildError::Arrow(format!(
                "offset {index} ({current}) is smaller than the previous offset ({previous})"
            )));
        }
        previous = current;
    }
    if previous as u64 != values_len as u64 {
        return Err(ArrayBuildError::Arrow(format!(
            "last offset {previous} does not match {values_len} value bytes"
        )));
    }
    Ok(())
}

impl CxxColumn {
    /// Wraps the column into an arrow array of `data_type`.
    ///
    /// `data_type` must be a type [`column_kind`] maps to the kind this
    /// column was decoded with; anything else is rejected.
    pub fn into_array(mut self, data_type: &DataType) -> Result<ArrayRef, ArrayBuildError> {
        if column_kind(data_type) != Some(self.kind) {
            return Err(ArrayBuildError::UnsupportedType(data_type.clone()));
        }
        if self.num_rows == 0 {
            return Ok(arrow_array::array::new_empty_array(data_type));
        }
        let width = match self.kind {
            ColumnKind::String { wide } => if wide { 8 } else { 4 },
            ColumnKind::Integer { width, .. } => width,
            ColumnKind::Boolean => 0,
        };
        // Cheap checks that also run in release builds: the C++ adapter is a
        // raw pointer producer, so a broken offsets chain or wrong buffer
        // length must fail here instead of reaching arrow's unchecked builder.
        if self.null_count > self.num_rows {
            return Err(ArrayBuildError::Arrow(format!(
                "null count {} exceeds {} rows",
                self.null_count, self.num_rows
            )));
        }
        if self.null_count > 0 && self.nulls.is_none() {
            return Err(ArrayBuildError::Arrow(
                "column reports nulls but has no validity bitmap".to_string(),
            ));
        }
        match self.kind {
            ColumnKind::String { wide } => {
                let Some(offsets) = self.offsets else {
                    return Err(ArrayBuildError::Arrow(
                        "string column has no offsets buffer".to_string(),
                    ));
                };
                if self.values_len != 0 && self.values.is_none() {
                    return Err(ArrayBuildError::Arrow(
                        "string column has bytes but no values buffer".to_string(),
                    ));
                }
                // SAFETY: `offsets` points to `self.num_rows + 1` entries of
                // the width the C++ adapter allocated for this column.
                unsafe { check_offsets_bounds(offsets, self.num_rows, wide, self.values_len)? };
                #[cfg(debug_assertions)]
                unsafe { check_offsets_full(offsets, self.num_rows, wide, self.values_len)? };
            }
            ColumnKind::Integer { width, .. } => {
                let expected = self.num_rows.checked_mul(width).ok_or_else(|| {
                    ArrayBuildError::Arrow("value buffer length overflow".to_string())
                })?;
                if self.values.is_none() || self.values_len != expected {
                    return Err(ArrayBuildError::Arrow(format!(
                        "integer column has {} value bytes, expected {expected}",
                        self.values_len
                    )));
                }
            }
            ColumnKind::Boolean => {
                let expected = bits_len(self.num_rows);
                if self.values.is_none() || self.values_len != expected {
                    return Err(ArrayBuildError::Arrow(format!(
                        "boolean column has {} value bytes, expected {expected}",
                        self.values_len
                    )));
                }
            }
        }
        // SAFETY: the buffers were filled by the C++ adapter, which drives the
        // same kernel as the Rust sink and checks the same invariants:
        // - a string column has `num_rows + 1` monotonically increasing
        //   offsets ending at `values.len()`, and its bytes are valid UTF-8
        //   for string types because they were decoded from rows a
        //   `RowConverter` produced from string columns;
        // - an integer column has `num_rows * width` bytes in the machine's
        //   byte order, a boolean column one bit per row;
        // - every validity bitmap has `num_rows` bits (set = valid) and
        //   `null_count` of them cleared.
        let data = unsafe {
            let mut builder = ArrayDataBuilder::new(data_type.clone())
                .len(self.num_rows)
                .null_count(self.null_count);
            if let Some(offsets) = self.offsets.take() {
                builder = builder.add_buffer(wrap(offsets, (self.num_rows + 1) * width));
            }
            let values = match self.values.take() {
                Some(pointer) => {
                    let len = if width == 0 { bits_len(self.num_rows) } else { self.values_len };
                    wrap(pointer, len)
                }
                // No bytes were decoded: the C++ side does not allocate a buffer then.
                None => Buffer::from_vec(Vec::<u8>::new()),
            };
            builder = builder.add_buffer(values);
            if let Some(nulls) = self.nulls.take() {
                builder = builder.null_bit_buffer(Some(wrap(nulls, nulls_len(self.num_rows))));
            }
            builder.build_unchecked()
        };
        // Debug builds (and so the tests) still pay for the full validation.
        #[cfg(debug_assertions)]
        data.validate_full()
            .map_err(|error| ArrayBuildError::Arrow(error.to_string()))?;
        Ok(make_array(data))
    }
}
