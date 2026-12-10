// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! The C++ half of the Auron adapter.
//!
//! The kernel reads rows and writes its output through callbacks. With the
//! callbacks written in Rust (see [`crate::accessor`] and [`crate::sink`]) a
//! batch costs two calls across the language boundary per 64 rows, and every
//! row is parsed inside those callbacks. `omni_subop_auron_extract_strings()`
//! is the alternative: the callbacks are C++ functions compiled together with
//! the kernel, and Rust makes one call per batch.
//!
//! This module is the thin Rust side of that call. It turns the row layout
//! into the column description the C++ adapter expects, hands over the row
//! pointers, and wraps the buffers it gets back into arrow arrays without
//! copying them: each buffer stays where the C++ side allocated it and is
//! released through `omni_subop_auron_free()` when arrow drops it.
//!
//! The Rust callbacks are kept as the reference implementation: the tests
//! compare both paths against arrow's own decoder, and the benchmark times
//! them side by side.

use std::ffi::c_void;
use std::os::raw::c_char;
use std::ptr::NonNull;
use std::sync::Arc;

use arrow_array::{make_array, ArrayRef};
use arrow_buffer::Buffer;
use arrow_data::ArrayDataBuilder;
use arrow_schema::DataType;

use omni_subop_sys::{
    omni_subop_auron_extract_strings, omni_subop_auron_free, OmniSubOpAuronColumn,
    OMNI_SUBOP_OK,
};

use crate::sink::SinkError;

/* Column descriptions accepted by `extract_strings`, i.e. the values of a
 * `column_specs` entry (OMNI_SUBOP_AURON_STRING32 / STRING64 in the header). */
/// A string column decoded with 32-bit offsets (`Utf8`, `Binary`).
pub const STRING32: i32 = 0;
/// A string column decoded with 64-bit offsets (`LargeUtf8`, `LargeBinary`).
pub const STRING64: i32 = -1;

/// Alignment of the buffers the C++ adapter hands out, which is also the
/// granularity their lengths are rounded up to where the contents allow it.
const ALIGNMENT: usize = 64;

/// One decoded string column, backed by memory the C++ adapter allocated.
///
/// The buffers are handed to arrow one at a time by [`Self::into_array`]; a
/// buffer that is not handed over is released when this value is dropped.
pub struct CxxColumn {
    values: Option<NonNull<u8>>,
    values_len: usize,
    offsets: Option<NonNull<u8>>,
    wide: bool,
    nulls: Option<NonNull<u8>>,
    num_rows: usize,
    null_count: usize,
}

/// Owns one buffer of the C++ adapter on arrow's behalf.
struct CxxAllocation(NonNull<u8>);

// SAFETY: the pointer refers to memory that only this object releases, and
// `omni_subop_auron_free` (std::free) may be called from any thread.
unsafe impl Send for CxxAllocation {}
unsafe impl Sync for CxxAllocation {}

impl Drop for CxxAllocation {
    fn drop(&mut self) {
        // SAFETY: the pointer was returned by `omni_subop_auron_extract_strings`
        // and is released exactly once, here.
        unsafe { omni_subop_auron_free(self.0.as_ptr().cast::<c_void>()) }
    }
}

/// Length of the validity bitmap the C++ adapter allocates for `num_rows` rows.
fn nulls_len(num_rows: usize) -> usize {
    let bits = (num_rows + 7) / 8;
    bits.div_ceil(ALIGNMENT) * ALIGNMENT
}

fn wrap(pointer: NonNull<u8>, len: usize) -> Buffer {
    // SAFETY: `pointer` refers to `len` initialized bytes that stay allocated
    // for as long as the `CxxAllocation` in the returned buffer is alive.
    unsafe { Buffer::from_custom_allocation(pointer, len, Arc::new(CxxAllocation(pointer))) }
}

/// Calls the C++ adapter for a batch.
///
/// `rows` holds the arrow-row encodings (a NULL pointer is a row that is null
/// in every column); `column_specs` describes every column of the row layout
/// in order: a positive number is a fixed-width column of that many payload
/// bytes, [`STRING32`] / [`STRING64`] a string column. The result has one
/// entry per string column, in column order. `Err` carries the status code of
/// the C++ side and must make the caller fall back.
pub fn extract_strings(
    rows: &[*const c_char],
    column_specs: &[i32],
    descending: bool,
) -> Result<Vec<CxxColumn>, i32> {
    let invalid_arg = || omni_subop_sys::OMNI_SUBOP_ERR_INVALID_ARG as i32;
    let Ok(num_rows) = i32::try_from(rows.len()) else {
        return Err(invalid_arg());
    };
    let Ok(num_columns) = i32::try_from(column_specs.len()) else {
        return Err(invalid_arg());
    };
    let wide_flags: Vec<bool> = column_specs
        .iter()
        .filter(|&&spec| spec <= 0)
        .map(|&spec| spec == STRING64)
        .collect();
    let mut out: Vec<OmniSubOpAuronColumn> = Vec::new();
    for _ in 0..wide_flags.len() {
        // SAFETY: all fields accept the zero bit pattern.
        out.push(unsafe { std::mem::zeroed() });
    }
    // SAFETY: `out` has one entry per string column, as the contract requires,
    // and the slices stay alive for the call. On success every pointer in `out`
    // is either NULL or owned by this call.
    let status = unsafe {
        omni_subop_auron_extract_strings(
            rows.as_ptr(),
            num_rows,
            column_specs.as_ptr(),
            num_columns,
            i32::from(descending),
            out.as_mut_ptr(),
        )
    };
    if status != OMNI_SUBOP_OK as i32 {
        return Err(status);
    }
    Ok(out
        .into_iter()
        .zip(wide_flags)
        .map(|(column, wide)| CxxColumn {
            values: NonNull::new(column.values as *mut u8),
            values_len: column.values_len as usize,
            offsets: NonNull::new(column.offsets as *mut u8),
            wide,
            nulls: NonNull::new(column.nulls),
            num_rows: column.num_rows as usize,
            null_count: column.null_count as usize,
        })
        .collect())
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

impl CxxColumn {
    /// Wraps the column into an arrow array of `data_type`, which must be one
    /// of `Utf8`, `LargeUtf8`, `Binary`, `LargeBinary` and match the column
    /// description the adapter was given.
    pub fn into_array(mut self, data_type: &DataType) -> Result<ArrayRef, SinkError> {
        let wide = match data_type {
            DataType::Utf8 | DataType::Binary => false,
            DataType::LargeUtf8 | DataType::LargeBinary => true,
            other => return Err(SinkError::UnsupportedType(other.clone())),
        };
        if wide != self.wide {
            return Err(SinkError::UnsupportedType(data_type.clone()));
        }
        if self.num_rows == 0 {
            return Ok(arrow_array::array::new_empty_array(data_type));
        }
        let width = if wide { 8 } else { 4 };
        let offsets = wrap(
            self.offsets.take().expect("a non-empty column has offsets"),
            (self.num_rows + 1) * width,
        );
        // No bytes were decoded: the C++ side does not allocate a buffer then.
        let values = match self.values.take() {
            Some(pointer) => wrap(pointer, self.values_len),
            None => Buffer::from_vec(Vec::<u8>::new()),
        };
        let nulls = self
            .nulls
            .take()
            .map(|pointer| wrap(pointer, nulls_len(self.num_rows)));
        // SAFETY: the buffers were filled by the C++ adapter, which drives the
        // same kernel as the Rust sink and checks the same invariants:
        // `offsets` has `num_rows + 1` monotonically increasing entries ending
        // at `values.len()`; the validity bitmap has `num_rows` bits (set =
        // valid) and `null_count` of them cleared; and the bytes are valid
        // UTF-8 for string types, as they were decoded from rows a
        // `RowConverter` produced from string columns.
        let data = unsafe {
            ArrayDataBuilder::new(data_type.clone())
                .len(self.num_rows)
                .null_count(self.null_count)
                .null_bit_buffer(nulls)
                .add_buffer(offsets)
                .add_buffer(values)
                .build_unchecked()
        };
        // Debug builds (and so the tests) still pay for the full validation.
        #[cfg(debug_assertions)]
        data.validate_full()
            .map_err(|error| SinkError::Arrow(error.to_string()))?;
        Ok(make_array(data))
    }
}