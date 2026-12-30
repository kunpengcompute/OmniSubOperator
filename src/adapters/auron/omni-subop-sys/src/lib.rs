// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! Raw FFI surface of the OmniSubOperator micro-operator library.
//!
//! Everything here is generated from `src/kernel/extract_strings_batch.h` and
//! `src/adapters/auron/omni_subop_auron.h` by bindgen (see `build.rs`), and
//! the kernel together with the C++ half of the Auron adapter is compiled into
//! this crate as a static library: no shared object has to be deployed next to
//! the engine, and the headers / library / bindings cannot drift apart.
//!
//! This crate is deliberately thin - it exposes the C ABI as is. Engine
//! adapters (`omni-subop-auron`) build the safe layer on top of it.
//!
//! # Example
//!
//! ```ignore
//! let mut args = zeroed_args();
//! args.rows = rows.as_ptr();
//! args.numRows = rows.len() as i32;
//! args.accessor.getRun = Some(my_get_run);
//! args.sink.reserve = Some(my_reserve);
//! args.sink.emitOutOfLine = Some(my_emit);
//!
//! let (status, counters) = unsafe { extract_strings_batch(&args) };
//! assert_eq!(status, OMNI_SUBOP_OK);
//! ```

#![allow(non_camel_case_types)]
#![allow(non_snake_case)]
#![allow(non_upper_case_globals)]
#![allow(dead_code)]
#![allow(clippy::missing_safety_doc)]

include!(concat!(env!("OUT_DIR"), "/bindings.rs"));

/// ABI version this crate was built against (`OMNI_SUBOP_ABI_VERSION`).
pub const ABI_VERSION: u32 = OMNI_SUBOP_ABI_VERSION;

/// Extracts `args.numRows` strings, returning the status code and the kernel
/// counters. A non-zero status means "fall back to the engine implementation":
/// the output may have been partially written, so the caller must treat the
/// result as invalid.
///
/// # Safety
///
/// `args` must be a fully initialized `OmniSubOpExtractStringsArgs` whose
/// pointers and callbacks obey the contract in `extract_strings_batch.h`:
/// `rows`/`rowNumbers` must be readable for `args.numRows` entries, every row
/// pointer must address a readable row, and the accessor/sink callbacks must
/// be valid for the duration of the call (with `args.sink.ctx` pointing at
/// live state). The returned counters are initialized by this function.
pub unsafe fn extract_strings_batch(
    args: &OmniSubOpExtractStringsArgs,
) -> (i32, OmniSubOpExtractStringsResult) {
    // SAFETY: the counters struct accepts the zero bit pattern.
    let mut counters: OmniSubOpExtractStringsResult = unsafe { std::mem::zeroed() };
    // SAFETY: the caller upholds the contract above; the kernel only writes
    // into `counters` and the buffers reachable through `args.sink`.
    let status = unsafe { omni_subop_extract_strings_batch(args as *const _, &mut counters) };
    (status, counters)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::c_void;
    use std::os::raw::c_char;

    // arrow-row variable-length sentinels (see arrow-row/src/variable.rs).
    const NULL_SENTINEL: u8 = 0x00;
    const EMPTY_SENTINEL: u8 = 0x01;
    const NON_EMPTY_SENTINEL: u8 = 0x02;

    /// One encoded row: the full arrow-row bytes of one variable-length column
    /// value (sentinel + block payload) plus its decoded length.
    struct Row {
        bytes: Vec<u8>,
        decoded_len: u32,
    }

    /// Backing state shared with the C callbacks. All row bytes live in one
    /// arena so a row pointer can be mapped back to its metadata by offset.
    struct Ctx {
        arena: Vec<u8>,
        row_offsets: Vec<u32>,
        decoded_lens: Vec<u32>,
        reserved: Vec<u8>,
        offsets: Vec<i64>,
        sizes: Vec<u32>,
        nulls: Vec<bool>,
        reserve_calls: u32,
    }

    impl Ctx {
        fn new(rows: Vec<Row>) -> Self {
            let mut arena = Vec::new();
            let mut row_offsets = Vec::new();
            let mut decoded_lens = Vec::new();
            for row in &rows {
                row_offsets.push(arena.len() as u32);
                decoded_lens.push(row.decoded_len);
                arena.extend_from_slice(&row.bytes);
            }
            let len = rows.len();
            Self {
                arena,
                row_offsets,
                decoded_lens,
                reserved: Vec::new(),
                offsets: vec![-1; len],
                sizes: vec![0; len],
                nulls: vec![false; len],
                reserve_calls: 0,
            }
        }

        fn row_index(&self, row: *const u8) -> usize {
            let offset = row as usize - self.arena.as_ptr() as usize;
            match self.row_offsets.binary_search(&(offset as u32)) {
                Ok(index) => index,
                Err(_) => panic!("callback received a row pointer outside the arena"),
            }
        }

        /// Builds the row pointer array handed to the kernel.
        fn row_ptrs(&self) -> Vec<*const c_char> {
            self.row_offsets
                .iter()
                .map(|offset| {
                    // SAFETY: every offset points inside the arena.
                    unsafe { self.arena.as_ptr().add(*offset as usize) as *const c_char }
                })
                .collect()
        }
    }

    /// Encodes one value exactly like the C++ test helper / arrow-row writer;
    /// returns the full row bytes (sentinel included).
    fn encode_row(value: Option<&[u8]>, descending: bool) -> Row {
        let invert = |bytes: &[u8]| -> Vec<u8> { bytes.iter().map(|b| !b).collect() };
        let Some(value) = value else {
            // NULL sentinel depends on nulls_first only, never inverted.
            return Row {
                bytes: vec![NULL_SENTINEL],
                decoded_len: 0,
            };
        };
        if value.is_empty() {
            let sentinel = if descending {
                !EMPTY_SENTINEL
            } else {
                EMPTY_SENTINEL
            };
            return Row {
                bytes: vec![sentinel],
                decoded_len: 0,
            };
        }

        let mut payload: Vec<u8> = Vec::new();
        let append_block = |payload: &mut Vec<u8>, data: &[u8], block: usize, token: u8| {
            payload.extend_from_slice(data);
            payload.extend(std::iter::repeat_n(0u8, block - data.len()));
            payload.push(token);
        };
        if value.len() <= 32 {
            let mut off = 0;
            while off < value.len() {
                let avail = std::cmp::min(8, value.len() - off);
                let chunk = &value[off..off + avail];
                let token = if off + avail >= value.len() {
                    avail as u8
                } else {
                    0xFF
                };
                append_block(&mut payload, chunk, 8, token);
                off += avail;
            }
        } else {
            for block in 0..4 {
                append_block(&mut payload, &value[block * 8..block * 8 + 8], 8, 0xFF);
            }
            let mut off = 32;
            while off < value.len() {
                let avail = std::cmp::min(32, value.len() - off);
                let chunk = &value[off..off + avail];
                let token = if off + avail >= value.len() {
                    avail as u8
                } else {
                    0xFF
                };
                append_block(&mut payload, chunk, 32, token);
                off += avail;
            }
        }

        let mut row = Vec::with_capacity(1 + payload.len());
        row.push(if descending {
            !NON_EMPTY_SENTINEL
        } else {
            NON_EMPTY_SENTINEL
        });
        row.extend_from_slice(&payload);
        if descending {
            // Only the payload is inverted; the sentinel above is already the
            // inverted non-empty sentinel.
            let len = row.len();
            let inverted = invert(&row[1..len]);
            row[1..].copy_from_slice(&inverted);
        }
        Row {
            bytes: row,
            decoded_len: value.len() as u32,
        }
    }

    /// Block-encoded payload of a non-empty value, as the adapter would locate
    /// it: `(data, storageSize)` = (bytes after the sentinel, payload length).
    fn blocked_payload(ctx: &Ctx, index: usize) -> (*const c_char, u32) {
        let start = ctx.row_offsets[index] as usize + 1;
        let end = ctx
            .row_offsets
            .get(index + 1)
            .map(|next| *next as usize)
            .unwrap_or(ctx.arena.len());
        (
            // SAFETY: the span is inside the arena.
            unsafe { ctx.arena.as_ptr().add(start) as *const c_char },
            (end - start) as u32,
        )
    }

    unsafe extern "C" fn get_run(
        ctx: *mut c_void,
        rows: *const *const c_char,
        indices: *const i32,
        num_rows: i32,
        _offset: i32,
        out: *mut OmniSubOpStringRef,
    ) -> OmniSubOpStringKind {
        let ctx = unsafe { &mut *(ctx as *mut Ctx) };
        for k in 0..num_rows as usize {
            let row_ptr = unsafe { *rows.add(k) } as *const u8;
            let index = ctx.row_index(row_ptr);
            let sentinel = unsafe { *row_ptr };
            let slot = out.add(unsafe { *indices.add(k) } as usize);
            let sentinel_is_empty =
                sentinel == EMPTY_SENTINEL || sentinel == !EMPTY_SENTINEL;
            if sentinel_is_empty {
                *slot = OmniSubOpStringRef {
                    data: row_ptr as *const c_char,
                    size: 0,
                    storageSize: 0,
                    kind: OMNI_SUBOP_STRING_CONTIGUOUS,
                    reserved: 0,
                };
                continue;
            }
            let (data, storage_size) = blocked_payload(ctx, index);
            *slot = OmniSubOpStringRef {
                data,
                size: ctx.decoded_lens[index],
                storageSize: storage_size,
                kind: OMNI_SUBOP_STRING_BLOCKED,
                reserved: 0,
            };
        }
        OMNI_SUBOP_STRING_INLINE
    }

    unsafe extern "C" fn get_one(
        ctx: *mut c_void,
        row: *const c_char,
        _offset: i32,
        out: *mut OmniSubOpStringRef,
    ) -> OmniSubOpStringKind {
        let rows = [row];
        let indices = [0i32];
        unsafe { get_run(ctx, rows.as_ptr(), indices.as_ptr(), 1, 0, out) }
    }

    unsafe extern "C" fn is_null_run(
        ctx: *mut c_void,
        rows: *const *const c_char,
        _indices: *const i32,
        num_rows: i32,
        _offset: i32,
        nulls_out: *mut u8,
    ) -> i32 {
        let ctx = unsafe { &*(ctx as *mut Ctx) };
        for k in 0..num_rows as usize {
            let row_ptr = unsafe { *rows.add(k) } as *const u8;
            // Mapping the pointer also validates that the kernel only hands us
            // rows it resolved from args.rows.
            let _ = ctx.row_index(row_ptr);
            let is_null = unsafe { *row_ptr } == NULL_SENTINEL;
            unsafe { *nulls_out.add(k) = u8::from(is_null) };
        }
        0
    }

    unsafe extern "C" fn fill_not_null(ctx: *mut c_void, begin: i32, end: i32) {
        let ctx = unsafe { &mut *(ctx as *mut Ctx) };
        for index in begin..end {
            ctx.nulls[index as usize] = false;
        }
    }

    unsafe extern "C" fn set_null(ctx: *mut c_void, index: i32) {
        let ctx = unsafe { &mut *(ctx as *mut Ctx) };
        ctx.nulls[index as usize] = true;
    }

    unsafe extern "C" fn set_null_run(ctx: *mut c_void, first_index: i32, num_rows: i32) {
        let ctx = unsafe { &mut *(ctx as *mut Ctx) };
        for index in first_index..first_index + num_rows {
            ctx.nulls[index as usize] = true;
        }
    }

    unsafe extern "C" fn reserve(ctx: *mut c_void, total_bytes: u64) -> *mut c_char {
        let ctx = unsafe { &mut *(ctx as *mut Ctx) };
        ctx.reserve_calls += 1;
        // One allocation for the whole batch; nothing below may reallocate it.
        ctx.reserved = vec![0u8; total_bytes as usize];
        ctx.reserved.as_mut_ptr() as *mut c_char
    }

    unsafe extern "C" fn emit_out_of_line(
        ctx: *mut c_void,
        index: i32,
        dst: *const c_char,
        size: u32,
    ) {
        let ctx = unsafe { &mut *(ctx as *mut Ctx) };
        let base = ctx.reserved.as_ptr() as usize;
        ctx.offsets[index as usize] = dst as usize as i64 - base as i64;
        ctx.sizes[index as usize] = size;
    }

    unsafe extern "C" fn emit_out_of_line_run(
        ctx: *mut c_void,
        first_index: i32,
        first_dst: *const c_char,
        sizes: *const u32,
        num_rows: i32,
    ) {
        let mut dst = first_dst;
        for k in 0..num_rows {
            let size = unsafe { *sizes.add(k as usize) };
            unsafe { emit_out_of_line(ctx, first_index + k, dst, size) };
            dst = unsafe { dst.add(size as usize) };
        }
    }

    /// Zeroed args: null pointers, zero flags. A NULL callback is the documented
    /// "not provided" state of the C ABI.
    fn zeroed_args() -> OmniSubOpExtractStringsArgs {
        // SAFETY: every field accepts the zero bit pattern.
        unsafe { std::mem::zeroed() }
    }

    struct RunResult {
        status: i32,
        counters: OmniSubOpExtractStringsResult,
        decoded: Vec<Option<String>>,
        null_rows: Vec<usize>,
        reserve_calls: u32,
    }

    /// Runs one batch over `rows`; returns decoded values per row (None = null).
    fn run(rows: Vec<Row>, descending: bool) -> RunResult {
        let mut ctx = Ctx::new(rows);
        let row_ptrs = ctx.row_ptrs();
        let row_count = row_ptrs.len() as i32;
        let ctx_ptr = &mut ctx as *mut Ctx as *mut c_void;

        let mut args = zeroed_args();
        args.rows = row_ptrs.as_ptr();
        args.numRows = row_count;
        args.hasNulls = 0; // null detection goes through the accessor
        args.flags = if descending {
            OMNI_SUBOP_FLAG_BLOCKED_DESCENDING
        } else {
            0
        };
        args.accessor.ctx = ctx_ptr;
        args.accessor.get = Some(get_one);
        args.accessor.getRun = Some(get_run);
        args.accessor.isNull = Some(is_null_cb);
        args.accessor.isNullRun = Some(is_null_run);
        args.sink.ctx = ctx_ptr;
        args.sink.fillNotNull = Some(fill_not_null);
        args.sink.setNull = Some(set_null);
        args.sink.setNullRun = Some(set_null_run);
        args.sink.reserve = Some(reserve);
        args.sink.emitOutOfLine = Some(emit_out_of_line);
        args.sink.emitOutOfLineRun = Some(emit_out_of_line_run);

        // SAFETY: `args` points at `ctx` and the row arena, both of which
        // outlive the call, and all callbacks match the C ABI contract.
        let (status, counters) = unsafe { extract_strings_batch(&args) };

        let mut decoded = Vec::with_capacity(row_count as usize);
        let mut null_rows = Vec::new();
        for index in 0..row_count as usize {
            if ctx.nulls[index] {
                null_rows.push(index);
                decoded.push(None);
                continue;
            }
            let offset = ctx.offsets[index];
            let size = ctx.sizes[index] as usize;
            if size == 0 {
                decoded.push(Some(String::new()));
                continue;
            }
            assert!(offset >= 0, "row {index} was neither emitted nor null");
            let start = offset as usize;
            let bytes = &ctx.reserved[start..start + size];
            decoded.push(Some(String::from_utf8_lossy(bytes).into_owned()));
        }

        RunResult {
            status,
            counters,
            decoded,
            null_rows,
            reserve_calls: ctx.reserve_calls,
        }
    }

    unsafe extern "C" fn is_null_cb(
        _ctx: *mut c_void,
        row: *const c_char,
        _offset: i32,
    ) -> i32 {
        // Single-row fallback of is_null_run: the arrow-row NULL sentinel is
        // not inverted by descending sort options.
        i32::from(unsafe { *(row as *const u8) } == NULL_SENTINEL)
    }

    #[test]
    fn abi_constants_match_the_c_header() {
        assert_eq!(ABI_VERSION, 5);
        assert_eq!(OMNI_SUBOP_STRING_INLINE as i32, 0);
        assert_eq!(OMNI_SUBOP_STRING_CONTIGUOUS as i32, 1);
        assert_eq!(OMNI_SUBOP_STRING_MULTI_PIECE as i32, 2);
        assert_eq!(OMNI_SUBOP_STRING_BLOCKED as i32, 3);
        assert_eq!(OMNI_SUBOP_STRING_INVALID as i32, -1);
        assert_eq!(OMNI_SUBOP_FLAG_BLOCKED_DESCENDING, 1u32);
        assert_eq!(OMNI_SUBOP_OK as i32, 0);
        assert_eq!(OMNI_SUBOP_ERR_ACCESSOR as i32, -2);
    }

    #[test]
    fn blocked_row_round_trips_through_the_c_abi() {
        let value = b"Alice";
        let result = run(vec![encode_row(Some(value), false)], false);
        assert_eq!(result.status, OMNI_SUBOP_OK);
        assert_eq!(result.counters.blockedRows, 1);
        assert_eq!(result.counters.totalBytes, value.len() as u64);
        assert_eq!(result.reserve_calls, 1);
        assert_eq!(result.decoded, vec![Some("Alice".to_string())]);
    }

    #[test]
    fn blocked_rows_of_many_sizes_round_trip() {
        let values: Vec<String> = [1usize, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 65, 200]
            .iter()
            .map(|len| {
                (0..*len)
                    .map(|i| (b'a' + (i % 26) as u8) as char)
                    .collect()
            })
            .collect();
        for descending in [false, true] {
            let rows = values
                .iter()
                .map(|value| encode_row(Some(value.as_bytes()), descending))
                .collect();
            let result = run(rows, descending);
            assert_eq!(result.status, OMNI_SUBOP_OK, "descending={descending}");
            assert_eq!(
                result.counters.blockedRows,
                values.len() as u32,
                "descending={descending}"
            );
            let expected: Vec<Option<String>> =
                values.iter().cloned().map(Some).collect();
            assert_eq!(result.decoded, expected, "descending={descending}");
        }
    }

    #[test]
    fn nulls_and_empty_strings_are_routed_by_the_accessor() {
        let rows = vec![
            encode_row(Some(b"first"), false),
            encode_row(None, false),
            encode_row(Some(b""), false),
            encode_row(Some(b"last"), false),
        ];
        let result = run(rows, false);
        assert_eq!(result.status, OMNI_SUBOP_OK);
        assert_eq!(result.counters.nullRows, 1);
        assert_eq!(result.counters.blockedRows, 2);
        assert_eq!(result.counters.contiguousRows, 1); // the empty string
        assert_eq!(result.null_rows, vec![1]);
        assert_eq!(
            result.decoded,
            vec![
                Some("first".to_string()),
                None,
                Some(String::new()),
                Some("last".to_string())
            ]
        );
    }

    #[test]
    fn malformed_block_chain_is_rejected() {
        let mut row = encode_row(Some(b"0123456789abcdef"), false);
        row.bytes.pop(); // drop the last token
        let mut ctx = Ctx::new(vec![row]);
        let row_ptrs = ctx.row_ptrs();
        let ctx_ptr = &mut ctx as *mut Ctx as *mut c_void;
        let mut args = zeroed_args();
        args.rows = row_ptrs.as_ptr();
        args.numRows = 1;
        args.hasNulls = 0;
        args.accessor.ctx = ctx_ptr;
        args.accessor.get = Some(get_one);
        args.accessor.getRun = Some(get_run);
        args.sink.ctx = ctx_ptr;
        args.sink.setNull = Some(set_null);
        args.sink.reserve = Some(reserve);
        args.sink.emitOutOfLine = Some(emit_out_of_line);
        // SAFETY: as above, `args` borrows only live local buffers for the call.
        let (status, _) = unsafe { extract_strings_batch(&args) };
        assert_eq!(status, OMNI_SUBOP_ERR_ACCESSOR as i32);
    }

    #[test]
    fn auron_extract_keys_rejects_missing_out() {
        let rows = [std::ptr::null::<c_char>()];
        let spec = OmniSubOpAuronColumnSpec {
            kind: OMNI_SUBOP_AURON_STRING32 as i32,
            width: 0,
        };
        // SAFETY: `rows`, `spec` are live for the call and `row_lengths` is
        // optional for an all-string key; `out` is deliberately NULL.
        let status = unsafe {
            omni_subop_auron_extract_keys(
                rows.as_ptr(),
                std::ptr::null(),
                1,
                &spec,
                1,
                0,
                std::ptr::null_mut(),
            )
        };
        assert_eq!(status, OMNI_SUBOP_ERR_INVALID_ARG as i32);
    }
}
