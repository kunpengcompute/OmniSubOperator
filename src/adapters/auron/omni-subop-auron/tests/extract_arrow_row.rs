// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//!
//! End-to-end test of the Auron adapter: a Rust accessor parses arrow-row rows,
//! the vendored C kernel decodes the blocked payloads, and the results come back
//! through a sink. No arrow dependency, no engine: this is exactly the path the
//! `AggContext` seam uses, minus the arrow array building.

use std::ffi::c_void;
use std::mem;
use std::os::raw::c_char;

use omni_subop_auron::row_format::{ColType, RowLayout, Sort};
use omni_subop_auron::{extract_strings_batch, Accessor, OmniSubOpExtractStringsArgs, OmniSubOpStringRef};
use omni_subop_sys::{OMNI_SUBOP_FLAG_BLOCKED_DESCENDING, OMNI_SUBOP_OK};

const SORT: Sort = Sort {
    descending: false,
    nulls_first: true,
};

/// Records what the kernel emits for one string column.
struct Sink {
    reserved: Vec<u8>,
    offsets: Vec<i64>,
    sizes: Vec<u32>,
    nulls: Vec<bool>,
    reserve_calls: u32,
}

impl Sink {
    fn new(rows: usize) -> Self {
        Self {
            reserved: Vec::new(),
            offsets: vec![-1; rows],
            sizes: vec![0; rows],
            nulls: vec![false; rows],
            reserve_calls: 0,
        }
    }
}

unsafe extern "C" fn reserve(ctx: *mut c_void, total_bytes: u64) -> *mut c_char {
    let sink = unsafe { &mut *(ctx as *mut Sink) };
    sink.reserve_calls += 1;
    sink.reserved = vec![0u8; total_bytes as usize];
    sink.reserved.as_mut_ptr() as *mut c_char
}

unsafe extern "C" fn emit_out_of_line(
    ctx: *mut c_void,
    index: i32,
    dst: *const c_char,
    size: u32,
) {
    let sink = unsafe { &mut *(ctx as *mut Sink) };
    let base = sink.reserved.as_ptr() as i64;
    sink.offsets[index as usize] = dst as i64 - base;
    sink.sizes[index as usize] = size;
}

unsafe extern "C" fn set_null(ctx: *mut c_void, index: i32) {
    let sink = unsafe { &mut *(ctx as *mut Sink) };
    sink.nulls[index as usize] = true;
}

/// Encodes one variable-length value like arrow-row does (sentinel included).
fn encode_var(value: Option<&[u8]>, sort: Sort) -> Vec<u8> {
    const CONT: u8 = 0xFF;
    let mut out = Vec::new();
    let value = match value {
        // The NULL sentinel depends on nulls_first only and is never inverted.
        None => {
            out.push(if sort.nulls_first { 0 } else { 0xFF });
            return out;
        }
        Some(empty) if empty.is_empty() => {
            out.push(if sort.descending { !1u8 } else { 1u8 });
            return out;
        }
        Some(value) => value,
    };
    out.push(if sort.descending { !2u8 } else { 2u8 });
    let mut payload: Vec<u8> = Vec::new();
    let append = |payload: &mut Vec<u8>, data: &[u8], block: usize, token: u8| {
        payload.extend_from_slice(data);
        payload.extend(std::iter::repeat_n(0u8, block - data.len()));
        payload.push(token);
    };
    if value.len() <= 32 {
        let mut off = 0;
        while off < value.len() {
            let avail = std::cmp::min(8, value.len() - off);
            let last = off + avail >= value.len();
            append(&mut payload, &value[off..off + avail], 8, if last {
                avail as u8
            } else {
                CONT
            });
            off += avail;
        }
    } else {
        for block in 0..4 {
            append(&mut payload, &value[block * 8..(block + 1) * 8], 8, CONT);
        }
        let mut off = 32;
        while off < value.len() {
            let avail = std::cmp::min(32, value.len() - off);
            let last = off + avail >= value.len();
            append(&mut payload, &value[off..off + avail], 32, if last {
                avail as u8
            } else {
                CONT
            });
            off += avail;
        }
    }
    if sort.descending {
        // Descending stores the whole payload bit-inverted (data and tokens);
        // the sentinel pushed above is already the inverted one.
        payload.iter_mut().for_each(|byte| *byte = !*byte);
    }
    out.extend_from_slice(&payload);
    out
}

/// int32 column encoding: `1` sentinel byte plus big-endian payload. A null
/// value still occupies the full fixed width, only the sentinel differs.
fn encode_int(value: Option<i32>, sort: Sort) -> Vec<u8> {
    let mut out = Vec::with_capacity(5);
    match value {
        None => {
            out.push(if sort.nulls_first { 0 } else { 0xFF });
            out.extend_from_slice(&[0u8; 4]);
        }
        Some(value) => {
            out.push(1);
            let mut bytes = value.to_be_bytes();
            if sort.descending {
                bytes.iter_mut().for_each(|b| *b = !*b);
            }
            out.extend_from_slice(&bytes);
        }
    }
    out
}

/// Runs the kernel over `rows` (arrow-row encodings) for column `col`.
fn run(rows: &[Vec<u8>], layout: &RowLayout, col: usize, descending: bool) -> (i32, Vec<Option<String>>, u32) {
    let mut sink = Sink::new(rows.len());
    let mut accessor = Accessor::new(layout);
    let pointers: Vec<*const c_char> = rows.iter().map(|row| row.as_ptr() as *const c_char).collect();
    let sink_ptr = &mut sink as *mut Sink as *mut c_void;
    let c_accessor = accessor.as_c();

    let mut args: OmniSubOpExtractStringsArgs = unsafe { mem::zeroed() };
    args.rows = pointers.as_ptr();
    args.numRows = rows.len() as i32;
    args.offset = col as i32; // for Auron: the column index
    args.hasNulls = 0; // nulls come from the accessor
    args.flags = if descending {
        OMNI_SUBOP_FLAG_BLOCKED_DESCENDING
    } else {
        0
    };
    args.accessor = c_accessor;
    args.sink.ctx = sink_ptr;
    args.sink.setNull = Some(set_null);
    args.sink.reserve = Some(reserve);
    args.sink.emitOutOfLine = Some(emit_out_of_line);

    // SAFETY: `args` only references the live `rows`/`sink`/`accessor` locals.
    let (status, counters) = unsafe { extract_strings_batch(&args) };
    assert_eq!(status, OMNI_SUBOP_OK as i32, "kernel rejected the batch");

    let decoded = (0..rows.len())
        .map(|index| {
            if sink.nulls[index] {
                return None;
            }
            let size = sink.sizes[index] as usize;
            if size == 0 {
                return Some(String::new());
            }
            let start = sink.offsets[index] as usize;
            Some(String::from_utf8_lossy(&sink.reserved[start..start + size]).into_owned())
        })
        .collect();
    // Keep `counters` meaningful for the caller.
    (counters.blockedRows as i32, decoded, sink.reserve_calls)
}

fn layout() -> RowLayout {
    // Grouping key: string column, then an int32 column, then a second string.
    RowLayout::new(
        vec![
            ColType::Var,
            ColType::Fixed { width: 4 },
            ColType::Var,
        ],
        SORT,
    )
}

#[test]
fn string_column_is_decoded_through_the_kernel() {
    let layout = layout();
    let values: Vec<&[u8]> = vec![
        b"Alice",
        b"a-fairly-long-string-exceeding-thirty-two-bytes",
        b"x",
        b"",
    ];
    let rows: Vec<Vec<u8>> = values
        .iter()
        .map(|value| {
            let mut row = encode_var(Some(value), SORT);
            row.extend_from_slice(&encode_int(Some(42), SORT));
            row.extend_from_slice(&encode_var(Some(b"tail"), SORT));
            row
        })
        .collect();
    let (blocked, decoded, reserve_calls) = run(&rows, &layout, 0, false);
    assert_eq!(blocked, 3, "empty string is reported as CONTIGUOUS");
    assert_eq!(reserve_calls, 1, "one reservation for the whole batch");
    assert_eq!(
        decoded,
        values
            .iter()
            .map(|value| Some(String::from_utf8_lossy(value).into_owned()))
            .collect::<Vec<_>>()
    );
}

#[test]
fn second_string_column_is_located_after_other_columns() {
    let layout = layout();
    let rows: Vec<Vec<u8>> = (0..8)
        .map(|index| {
            let head = format!("head-{index}");
            let tail = format!("tail-value-{index}-{}", "z".repeat(index * 5));
            let mut row = encode_var(Some(head.as_bytes()), SORT);
            row.extend_from_slice(&encode_int(Some(index as i32), SORT));
            row.extend_from_slice(&encode_var(Some(tail.as_bytes()), SORT));
            row
        })
        .collect();
    let expected: Vec<Option<String>> = (0..8)
        .map(|index| Some(format!("tail-value-{index}-{}", "z".repeat(index * 5))))
        .collect();
    let (_, decoded, _) = run(&rows, &layout, 2, false);
    assert_eq!(decoded, expected);
}

#[test]
fn nulls_are_detected_by_the_accessor() {
    let layout = layout();
    let rows: Vec<Vec<u8>> = vec![
        {
            let mut row = encode_var(Some(b"first"), SORT);
            row.extend_from_slice(&encode_int(Some(1), SORT));
            row.extend_from_slice(&encode_var(Some(b"a"), SORT));
            row
        },
        {
            let mut row = encode_var(None, SORT);
            row.extend_from_slice(&encode_int(None, SORT));
            row.extend_from_slice(&encode_var(Some(b"b"), SORT));
            row
        },
        {
            let mut row = encode_var(Some(b"third"), SORT);
            row.extend_from_slice(&encode_int(Some(3), SORT));
            row.extend_from_slice(&encode_var(None, SORT));
            row
        },
    ];
    let (_, decoded, _) = run(&rows, &layout, 0, false);
    assert_eq!(
        decoded,
        vec![Some("first".to_string()), None, Some("third".to_string())]
    );
    // The null row must not disturb the column after it.
    let (_, decoded, _) = run(&rows, &layout, 2, false);
    assert_eq!(
        decoded,
        vec![Some("a".to_string()), Some("b".to_string()), None]
    );
}

#[test]
fn descending_payloads_are_decoded() {
    let sort = Sort {
        descending: true,
        nulls_first: true,
    };
    let layout = RowLayout::new(vec![ColType::Var], sort);
    let values: Vec<&[u8]> = vec![
        b"short",
        b"a-string-that-needs-more-than-four-mini-blocks-to-encode",
        b"q",
    ];
    let rows: Vec<Vec<u8>> = values.iter().map(|value| encode_var(Some(value), sort)).collect();
    let (_, decoded, _) = run(&rows, &layout, 0, true);
    assert_eq!(
        decoded,
        values
            .iter()
            .map(|value| Some(String::from_utf8_lossy(value).into_owned()))
            .collect::<Vec<_>>()
    );
}

#[test]
fn out_of_range_column_falls_back() {
    let layout = layout();
    let rows = vec![encode_var(Some(b"only"), SORT)];
    let mut sink = Sink::new(rows.len());
    let mut accessor = Accessor::new(&layout);
    let pointers = [rows[0].as_ptr() as *const c_char];
    let c_accessor = accessor.as_c();
    let mut args: OmniSubOpExtractStringsArgs = unsafe { mem::zeroed() };
    args.rows = pointers.as_ptr();
    args.numRows = 1;
    args.offset = 9; // no such column
    args.accessor = c_accessor;
    args.sink.ctx = &mut sink as *mut Sink as *mut c_void;
    args.sink.setNull = Some(set_null);
    // SAFETY: `args` only references the live local row/sink/accessor state.
    let (status, _) = unsafe { extract_strings_batch(&args) };
    // The kernel maps any accessor error to ERR_ACCESSOR: the seam then falls
    // back to RowConverter::convert_rows.
    assert_ne!(status, OMNI_SUBOP_OK as i32);
}

#[test]
fn refs_expose_the_blocked_payload_span() {
    // Sanity-check the ABI contract the kernel relies on: `data` points at the
    // block payload, `storageSize` is its encoded length, `size` the decoded one.
    let layout = layout();
    let value = b"0123456789abcdef0123456789abcdef-extended-past-32-bytes";
    let row = encode_var(Some(value), SORT);
    let mut accessor = Accessor::new(&layout);
    let c_accessor = accessor.as_c();
    let mut slot: OmniSubOpStringRef = unsafe { mem::zeroed() };
    let pointers = [row.as_ptr() as *const c_char];
    let indices = [0i32];
    let kind = unsafe {
        (c_accessor.getRun.unwrap())(
            c_accessor.ctx,
            pointers.as_ptr(),
            indices.as_ptr(),
            1,
            0,
            &mut slot,
        )
    };
    assert_eq!(kind, omni_subop_sys::OMNI_SUBOP_STRING_INLINE);
    assert_eq!(slot.kind, omni_subop_sys::OMNI_SUBOP_STRING_BLOCKED);
    assert_eq!(slot.size as usize, value.len());
    assert_eq!(
        slot.storageSize as usize,
        omni_subop_auron::row_format::padded_payload_len(value.len())
    );
    // The payload starts right after the sentinel inside the row buffer.
    assert_eq!(slot.data as usize, row.as_ptr() as usize + 1);
}