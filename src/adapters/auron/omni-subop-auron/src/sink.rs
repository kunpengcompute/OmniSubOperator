// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! arrow output sink: turns what the micro-operator produced into an arrow array.
//!
//! The kernel decodes every string in place: it reserves one buffer, writes the
//! decoded bytes of all rows back to back into it, and only reports
//! `(index, dst, size)` per row. The sink adds the two pieces arrow still needs
//! - the `offsets` chain and the validity bitmap - and builds the array.
//!
//! The emit path is written for minimal per-batch overhead, because the
//! benchmark (`examples/bench_agg_convert.rs`) shows this is where the
//! micro-operator was losing against `RowConverter::convert_rows`:
//!
//! * the reserved buffer is **not zero filled** (`with_capacity` + `set_len`,
//!   every byte is written by the kernel before it is read);
//! * offsets are built **while emitting** - no per-row `starts`/`sizes` arrays
//!   and no second pass over the batch in `finish`;
//! * the validity bitmap is allocated **lazily**, so a batch without nulls pays
//!   nothing for it;
//! * the decoded-bytes counter is maintained incrementally, so `finish` does not
//!   re-walk the rows to validate the reservation.
//!
//! Contract details that this file has to get right:
//!
//! * `reserve` is called once and the pointer it returns must stay valid for the
//!   whole emit phase: the buffer is allocated up front and never resized, all
//!   writes go through the raw pointer the kernel holds.
//! * Null rows do not advance the offsets chain, so `offsets[i + 1] ==
//!   offsets[i]` for them; the kernel only emits non-null rows, so a gap in the
//!   emitted indexes *is* the set of null rows.
//! * Offsets are `i32` for `Utf8`/`Binary` and `i64` for `LargeUtf8`/`LargeBinary`;
//!   the narrow form is range checked at `finish` instead of silently truncated.
//! * UTF-8 is *not* re-validated: the rows came from a `RowConverter`, so the
//!   input was already valid (see the design doc, "UTF-8 校验豁免").
//!
//! `emitInline`/`emitInlineRun` are left unset on purpose: arrow-row strings are
//! always out-of-line, so an INLINE row would mean the accessor is broken and the
//! kernel must fail (and the caller fall back) rather than write something
//! unexpected.

use std::ffi::c_void;
use std::mem::MaybeUninit;
use std::os::raw::c_char;

use arrow_array::{Array, ArrayRef};
use arrow_buffer::{BooleanBufferBuilder, Buffer, NullBuffer};
use arrow_data::ArrayDataBuilder;
use arrow_schema::DataType;

use omni_subop_sys::OmniSubOpStringSink;

/// Errors that make the caller fall back to `RowConverter::convert_rows`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SinkError {
    /// The kernel emitted a row out of order or twice.
    InconsistentEmit { index: usize },
    /// The decoded bytes do not add up to what `reserve` was asked for.
    ReservedSizeMismatch { reserved: u64, emitted: u64 },
    /// `Utf8`/`Binary` offsets overflowed `i32`; `Large*` must be used.
    OffsetOverflow,
    /// The sink was asked to build a type it does not produce.
    UnsupportedType(DataType),
    /// arrow rejected the assembled buffers (should not happen).
    Arrow(String),
}

impl std::fmt::Display for SinkError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            SinkError::InconsistentEmit { index } => {
                write!(f, "row {index} was emitted out of order or twice")
            }
            SinkError::ReservedSizeMismatch { reserved, emitted } => write!(
                f,
                "reserved {reserved} bytes but the kernel emitted {emitted}"
            ),
            SinkError::OffsetOverflow => write!(f, "offsets overflow i32, use LargeUtf8/LargeBinary"),
            SinkError::UnsupportedType(data_type) => {
                write!(f, "unsupported output type {data_type:?}")
            }
            SinkError::Arrow(message) => write!(f, "arrow rejected the buffers: {message}"),
        }
    }
}

impl std::error::Error for SinkError {}

/// Offsets buffer, sized for the output type.
enum Offsets {
    Narrow(Vec<i32>),
    Wide(Vec<i64>),
}

impl Offsets {
    /// Allocates the chain zeroed; the emit path overwrites every entry with
    /// the final offset before `finish` reads it.
    fn new(num_rows: usize, wide: bool) -> Self {
        let len = num_rows + 1;
        if wide {
            Offsets::Wide(vec![0; len])
        } else {
            Offsets::Narrow(vec![0; len])
        }
    }

    #[inline]
    fn set(&mut self, index: usize, value: i64) {
        match self {
            // `finish` rejects the batch when the total does not fit in i32, so
            // the cast cannot silently truncate.
            Offsets::Narrow(offsets) => offsets[index] = value as i32,
            Offsets::Wide(offsets) => offsets[index] = value,
        }
    }

    fn into_buffer(self) -> Buffer {
        match self {
            Offsets::Narrow(offsets) => Buffer::from_vec(offsets),
            Offsets::Wide(offsets) => Buffer::from_vec(offsets),
        }
    }
}

/// Sink state for one string column of one batch.
pub struct ArrowStringSink {
    num_rows: usize,
    wide: bool,
    /// Reserved output buffer; written by the kernel through a raw pointer.
    /// Held as `MaybeUninit<u8>` until `finish` knows every byte is written.
    values: Vec<MaybeUninit<u8>>,
    /// Bytes emitted so far == start offset of the next emitted row.
    written: u64,
    /// Next row whose offsets entry is not final yet.
    cursor: usize,
    offsets: Offsets,
    /// Allocated on the first null; batches without nulls never pay for it.
    nulls: Option<BooleanBufferBuilder>,
    /// First row the kernel reported out of order (a bug, never a valid batch).
    bad_emit: Option<usize>,
    reserved: bool,
    /// Rows marked null so far; handed to arrow so it does not count the bitmap.
    null_count: usize,
}

impl ArrowStringSink {
    /// Creates a sink for `num_rows` rows of the given output type.
    pub fn new(num_rows: usize, data_type: &DataType) -> Result<Self, SinkError> {
        let wide = match data_type {
            DataType::Utf8 | DataType::Binary => false,
            DataType::LargeUtf8 | DataType::LargeBinary => true,
            other => return Err(SinkError::UnsupportedType(other.clone())),
        };
        Ok(Self {
            num_rows,
            wide,
            values: Vec::new(),
            written: 0,
            cursor: 0,
            offsets: Offsets::new(num_rows, wide),
            nulls: None,
            bad_emit: None,
            reserved: false,
            null_count: 0,
        })
    }

    /// Builds the C ABI sink. `self` must outlive the kernel call.
    pub fn as_c(&mut self) -> OmniSubOpStringSink {
        OmniSubOpStringSink {
            ctx: self as *mut ArrowStringSink as *mut c_void,
            fillNotNull: Some(fill_not_null),
            setNull: Some(set_null),
            reserve: Some(reserve),
            // No emitInline: arrow-row strings are never INLINE, so leaving it
            // unset makes the kernel reject such a batch (and the caller falls
            // back) instead of writing something unexpected.
            emitInline: None,
            emitOutOfLine: Some(emit_out_of_line),
            setNullRun: Some(set_null_run),
            emitInlineRun: None,
            emitOutOfLineRun: Some(emit_out_of_line_run),
        }
    }

    /// Number of rows the sink can hold.
    pub fn num_rows(&self) -> usize {
        self.num_rows
    }

    /// Extends the offsets chain up to (and including) the start of `index`,
    /// which is the row about to be emitted.
    #[inline]
    fn advance_to(&mut self, index: usize) -> bool {
        if index < self.cursor || index >= self.num_rows {
            return false;
        }
        let start = self.written as i64;
        // Rows in [cursor, index) are null: their start and end offset is the
        // current write position; the same holds for the start of `index`.
        for slot in self.cursor..=index {
            self.offsets.set(slot, start);
        }
        true
    }

    #[inline]
    fn record(&mut self, index: usize, size: u32) -> bool {
        if !self.advance_to(index) {
            return false;
        }
        self.written += u64::from(size);
        self.offsets.set(index + 1, self.written as i64);
        self.cursor = index + 1;
        true
    }

    /// Fast path of [`Self::record`] for a run of consecutive emitted rows:
    /// closes the null gap in front of the run (if any) and appends `count`
    /// sizes straight into the 32-bit offsets buffer. Returns `false` (and
    /// writes nothing) when the run would go backwards or past the end of the
    /// array, or when the offsets are 64-bit; the caller then falls back to
    /// `record` row by row.
    #[inline]
    fn record_run(&mut self, first_index: i32, sizes: *const u32, count: i32) -> bool {
        if first_index < 0 || count < 0 {
            return false;
        }
        let first = first_index as usize;
        let count = count as usize;
        if first < self.cursor || first + count > self.num_rows {
            return false;
        }
        let narrow = match &mut self.offsets {
            Offsets::Narrow(offsets) => offsets,
            Offsets::Wide(_) => return false,
        };
        // SAFETY: the kernel passes `count` readable sizes.
        let sizes = unsafe { std::slice::from_raw_parts(sizes, count) };
        // Rows in [cursor, first) were not emitted, i.e. they are null: their
        // start and end offset is the current write position, which is also
        // the start of this run.
        for slot in &mut narrow[self.cursor..=first] {
            *slot = self.written as i32;
        }
        let mut end = self.written;
        for (slot, &size) in narrow[first + 1..first + 1 + count].iter_mut().zip(sizes) {
            end += u64::from(size);
            // A total above i32::MAX is rejected by `finish` (OffsetOverflow),
            // so the wrapped intermediate value is never handed to arrow.
            *slot = end as i32;
        }
        self.written = end;
        self.cursor = first + count;
        true
    }

    #[inline]
    fn mark_null(&mut self, index: usize) {
        let num_rows = self.num_rows;
        let nulls = self.nulls.get_or_insert_with(|| {
            let mut builder = BooleanBufferBuilder::new(num_rows);
            builder.append_n(num_rows, true);
            builder
        });
        nulls.set_bit(index, false);
        self.null_count += 1;
    }

    /// Assembles the arrow array.
    ///
    /// `data_type` must be one of `Utf8`, `LargeUtf8`, `Binary`, `LargeBinary`.
    pub fn finish(mut self, data_type: &DataType) -> Result<ArrayRef, SinkError> {
        let wide = match data_type {
            DataType::Utf8 | DataType::Binary => false,
            DataType::LargeUtf8 | DataType::LargeBinary => true,
            other => return Err(SinkError::UnsupportedType(other.clone())),
        };
        if wide != self.wide {
            return Err(SinkError::UnsupportedType(data_type.clone()));
        }
        if let Some(index) = self.bad_emit {
            return Err(SinkError::InconsistentEmit { index });
        }
        let emitted = self.written;
        if self.reserved && emitted != self.values.len() as u64 {
            return Err(SinkError::ReservedSizeMismatch {
                reserved: self.values.len() as u64,
                emitted,
            });
        }
        if !wide && emitted > i32::MAX as u64 {
            return Err(SinkError::OffsetOverflow);
        }
        // Rows after the last emitted one are null: they all end at `written`.
        let tail = emitted as i64;
        for slot in self.cursor..=self.num_rows {
            self.offsets.set(slot, tail);
        }
        // Only the bytes the kernel wrote are handed to arrow.
        self.values.truncate(emitted as usize);
        // The kernel has written every reserved byte (`emitted` was checked
        // against the buffer length above), so the uninitialised element type
        // can now be viewed as `u8`: the two have the same layout and neither
        // has drop glue.
        let mut raw_values = std::mem::ManuallyDrop::new(self.values);
        // SAFETY: every element up to `len` was written through the pointer
        // returned by `reserve`, and `len` is `emitted`.
        let values: Vec<u8> = unsafe {
            Vec::from_raw_parts(
                raw_values.as_mut_ptr().cast::<u8>(),
                raw_values.len(),
                raw_values.capacity(),
            )
        };

        let nulls = match self.nulls.take() {
            Some(mut builder) => {
                let buffer = NullBuffer::new(builder.finish());
                if buffer.null_count() == 0 {
                    None
                } else {
                    Some(buffer)
                }
            }
            None => None,
        };
        let null_bitmap: Option<Buffer> = nulls.map(|buffer| buffer.into_inner().into_inner());

        // No child arrays: primitives/strings/binary are leaf types.
        //
        // SAFETY: the buffers are assembled by this sink and checked above, so
        // they form a valid arrow array of `data_type`:
        // - `offsets` has `num_rows + 1` entries, every one written by
        //   `record`/`mark_null`/the tail loop, is monotonically non-decreasing
        //   and ends at `values.len()`;
        // - `values` holds exactly the bytes the kernel wrote (`emitted`);
        // - the validity bitmap has `num_rows` bits;
        // - the bytes are valid UTF-8 for string types: they are decoded from
        //   arrow-row rows that a `RowConverter` produced from string columns
        //   (the "no UTF-8 re-validation" decision, see the module docs).
        // `ArrayData::try_new` would re-validate all of this, including a full
        // UTF-8 scan of `values`; arrow's own row decoder builds its arrays
        // without validation for the same reason (`decode_binary`).
        let data = unsafe {
            ArrayDataBuilder::new(data_type.clone())
                .len(self.num_rows)
                .null_count(self.null_count)
                .null_bit_buffer(null_bitmap)
                .add_buffer(self.offsets.into_buffer())
                .add_buffer(Buffer::from_vec(values))
                .build_unchecked()
        };
        // Debug builds (and so the tests) still pay for the full validation.
        #[cfg(debug_assertions)]
        data.validate_full()
            .map_err(|e| SinkError::Arrow(e.to_string()))?;

        // make_array dispatches on the data type and handles Utf8/LargeUtf8/
        // Binary/LargeBinary; the type was validated above.
        let array = arrow_array::make_array(data);
        debug_assert_eq!(array.len(), self.num_rows);
        Ok(array)
    }
}

/* ----------------------------- C callbacks ----------------------------- */

unsafe extern "C" fn fill_not_null(_ctx: *mut c_void, _begin: i32, _end: i32) {
    // Rows are valid unless `setNull` says otherwise, and the bitmap is only
    // allocated once a null appears, so there is nothing to do here.
}

unsafe extern "C" fn set_null(ctx: *mut c_void, index: i32) {
    let sink = unsafe { &mut *(ctx as *mut ArrowStringSink) };
    sink.mark_null(index as usize);
}

unsafe extern "C" fn set_null_run(ctx: *mut c_void, first_index: i32, num_rows: i32) {
    let sink = unsafe { &mut *(ctx as *mut ArrowStringSink) };
    for index in first_index..first_index + num_rows {
        sink.mark_null(index as usize);
    }
}

unsafe extern "C" fn reserve(ctx: *mut c_void, total_bytes: u64) -> *mut c_char {
    let sink = unsafe { &mut *(ctx as *mut ArrowStringSink) };
    // One allocation for the whole column; the kernel writes through the
    // returned pointer, so the buffer must never be resized afterwards. The
    // bytes are intentionally *not* zeroed - the kernel fills all of them.
    let mut values: Vec<MaybeUninit<u8>> = Vec::with_capacity(total_bytes as usize);
    // SAFETY: `MaybeUninit<u8>` accepts uninitialised elements, and the kernel
    // writes exactly `total_bytes` bytes before `finish` reads any of them.
    unsafe { values.set_len(total_bytes as usize) };
    sink.values = values;
    sink.reserved = true;
    sink.values.as_mut_ptr() as *mut c_char
}

unsafe extern "C" fn emit_out_of_line(
    ctx: *mut c_void,
    index: i32,
    _dst: *const c_char,
    size: u32,
) {
    let sink = unsafe { &mut *(ctx as *mut ArrowStringSink) };
    // `_dst` is implied by the strictly ascending emit order: the row starts at
    // the current write position.
    sink.record(index as usize, size);
}

unsafe extern "C" fn emit_out_of_line_run(
    ctx: *mut c_void,
    first_index: i32,
    _first_dst: *const c_char,
    sizes: *const u32,
    num_rows: i32,
) {
    let sink = unsafe { &mut *(ctx as *mut ArrowStringSink) };
    if sink.record_run(first_index, sizes, num_rows) {
        return;
    }
    for k in 0..num_rows {
        let size = unsafe { *sizes.add(k as usize) };
        let index = first_index as usize + k as usize;
        if !sink.record(index, size) {
            sink.bad_emit = Some(index);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use arrow_array::cast::AsArray;

    /// Drives the sink the way the kernel does: one reservation, the null
    /// marks, then one `emitOutOfLineRun` per run. Every byte is `x`, so the
    /// strings tell through their lengths whether the offsets chain is right.
    fn assemble(
        data_type: &DataType,
        num_rows: usize,
        nulls: &[usize],
        runs: &[(i32, Vec<u32>)],
    ) -> ArrayRef {
        let total: u64 = runs
            .iter()
            .flat_map(|(_, sizes)| sizes)
            .map(|&size| u64::from(size))
            .sum();
        let mut sink = ArrowStringSink::new(num_rows, data_type).expect("supported type");
        let callbacks = sink.as_c();
        // SAFETY: the callbacks only touch `sink`, which outlives the calls,
        // and the sizes/bytes handed to them are consistent with each other.
        unsafe {
            let reserve = callbacks.reserve.expect("reserve");
            let set_null = callbacks.setNull.expect("setNull");
            let emit = callbacks.emitOutOfLineRun.expect("emitOutOfLineRun");
            let dst = reserve(callbacks.ctx, total);
            std::ptr::write_bytes(dst, b'x', total as usize);
            for &index in nulls {
                set_null(callbacks.ctx, index as i32);
            }
            for (first, sizes) in runs {
                emit(
                    callbacks.ctx,
                    *first,
                    dst,
                    sizes.as_ptr(),
                    sizes.len() as i32,
                );
            }
        }
        sink.finish(data_type).expect("finish")
    }

    /// Rows 1, 2, 4, 5 are emitted in two runs around the null row 3; rows 0
    /// and 6 are null as well, so both ends and the middle of the chain have a
    /// null gap.
    fn case() -> (usize, Vec<usize>, Vec<(i32, Vec<u32>)>) {
        (7, vec![0, 3, 6], vec![(1, vec![2, 1]), (4, vec![3, 1])])
    }

    #[test]
    fn runs_without_gaps_build_the_offsets_chain() {
        let array = assemble(&DataType::Utf8, 5, &[], &[(0, vec![1, 2, 0, 3, 1])]);
        let strings = array.as_string::<i32>();
        assert_eq!(strings.value_offsets(), &[0, 1, 3, 3, 6, 7]);
        assert_eq!(strings.value(0), "x");
        assert_eq!(strings.value(1), "xx");
        assert_eq!(strings.value(2), "");
        assert_eq!(strings.value(3), "xxx");
        assert!(strings.nulls().is_none());
    }

    #[test]
    fn null_gaps_close_at_the_next_run() {
        let (num_rows, nulls, runs) = case();
        let array = assemble(&DataType::Utf8, num_rows, &nulls, &runs);
        let strings = array.as_string::<i32>();
        assert_eq!(strings.value_offsets(), &[0, 0, 2, 3, 3, 6, 7, 7]);
        assert_eq!(strings.value(1), "xx");
        assert_eq!(strings.value(2), "x");
        assert_eq!(strings.value(4), "xxx");
        assert_eq!(strings.value(5), "x");
        let validity: Vec<bool> = (0..num_rows).map(|i| !strings.is_null(i)).collect();
        assert_eq!(validity, [false, true, true, false, true, true, false]);
    }

    #[test]
    fn wide_offsets_take_the_row_by_row_path() {
        let (num_rows, nulls, runs) = case();
        let narrow = assemble(&DataType::Utf8, num_rows, &nulls, &runs);
        let wide = assemble(&DataType::LargeUtf8, num_rows, &nulls, &runs);
        assert_eq!(wide.as_string::<i64>().value_offsets(), &[0, 0, 2, 3, 3, 6, 7, 7]);
        assert_eq!(
            (0..num_rows)
                .map(|i| wide.as_string::<i64>().value(i))
                .collect::<Vec<_>>(),
            (0..num_rows)
                .map(|i| narrow.as_string::<i32>().value(i))
                .collect::<Vec<_>>(),
        );
    }
}