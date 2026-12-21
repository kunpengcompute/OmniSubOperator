// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//!
//! Wall-clock comparison of arrow's own row decoder against the micro-operator
//! path for string grouping keys.
//!
//! The micro-operator is timed on two paths that produce the same arrays:
//! `micro-op full` goes through the C++ half of the adapter (one call per
//! batch, the path the seam uses) and `micro-op rust callbacks` drives the
//! kernel through the Rust callbacks (the reference implementation). The
//! stage timings below are for the Rust callbacks.
//!
//! Both decoders are timed end to end for the same work: building the row
//! pointer table, decoding, and assembling the arrow arrays. The micro-operator's
//! `SubOpSession::try_new` used to sit outside the timed loop, which flattered
//! it (the real seam in `AggContext` builds a session for every batch).
//!
//! For every dataset the micro-operator path is additionally broken down into
//! its stages, so a regression can be attributed without a profiler:
//!
//! * `null check only`  - the `isNullRun` callback, in 64 row runs
//! * `classify only`    - the `getRun` callback, in 64 row runs
//! * `scan pass only`   - the kernel's first pass (callbacks, slot array),
//!                        stopped before the reservation
//! * `kernel only`      - both kernel passes with a sink that does nothing:
//!                        `full` minus this stage is the arrow sink's own cost
//! * `arrow sink only`  - the sink's reserve / emit / finish sequence, driven
//!                        by a plain loop instead of the kernel
//! * `session only`     - building the row pointer table, the per-batch fixed
//!                        cost shared by both micro-operator paths
//! * `full`             - null check + classify + reserve + copy + offsets
//!
//! Run with:
//!
//! ```text
//! cargo run --release --features arrow --example bench_agg_convert
//! BENCH_ROWS=8192 cargo run --release --features arrow --example bench_agg_convert
//! BENCH_LAYOUT=scatter cargo run ...   # every key in an allocation of its own (long keys in Auron)
//! BENCH_SHUFFLE=1 cargo run ...         # visit the rows in random order (hash table order in Auron)
//! ```
//!
//! On Linux, `perf record` + `perf report` attribute the time to functions
//! (`perf stat` is less useful here: several of its cache counters are not
//! supported on the target machine):
//!
//! ```text
//! perf record -e cycles -- target/release/examples/bench_agg_convert
//! perf report --no-children --sort sym
//! ```

use std::ffi::c_void;
use std::hint::black_box;
use std::os::raw::{c_char, c_int};
use std::sync::{mpsc, Arc, Barrier};
use std::time::Instant;

use arrow_array::{Array, ArrayRef, BooleanArray, Date32Array, Int32Array, Int64Array, StringArray};
use arrow_row::{RowConverter, Rows, SortField};
use arrow_schema::DataType;

use omni_subop_auron::{
    row_format::ColType, sink::ArrowStringSink, Accessor, RowLayout, Sort, SubOpSession,
};
use omni_subop_sys::{
    OmniSubOpExtractStringsArgs, OmniSubOpStringRef, OmniSubOpStringSink,
    OMNI_SUBOP_ERR_SINK_UNSUPPORTED,
};

/// Rows per measurement batch; override with `BENCH_ROWS`.
///
/// The default keeps the numbers of the design doc comparable. A smaller batch
/// is closer to what the `AggContext` seam sees: Auron bounds its batches by
/// its batch size, which is far below 65536.
fn batch_rows() -> usize {
    static ROWS: std::sync::OnceLock<usize> = std::sync::OnceLock::new();
    *ROWS.get_or_init(|| {
        std::env::var("BENCH_ROWS")
            .ok()
            .and_then(|value| value.parse().ok())
            .unwrap_or(65_536)
    })
}

/// Timed repetitions (one warm-up run is done first).
const ITERS: usize = 20;
/// Rows per accessor callback, the same run size the kernel uses.
const RUN: usize = 64;

const ASCENDING: Sort = Sort {
    descending: false,
    nulls_first: true,
};

struct Dataset {
    name: &'static str,
    shape: &'static str,
    values: Vec<Option<String>>,
}

/// Deterministic PRNG so runs are comparable.
struct Lcg(u64);

impl Lcg {
    fn next(&mut self) -> u64 {
        self.0 = self
            .0
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        self.0
    }

    fn pick<'a, T>(&mut self, items: &'a [T]) -> &'a T {
        &items[(self.next() >> 33) as usize % items.len()]
    }
}

fn make(
    rows: usize,
    distinct: usize,
    len: usize,
    null_every: Option<usize>,
) -> Vec<Option<String>> {
    let pool: Vec<String> = (0..distinct)
        .map(|i| {
            (0..len)
                .map(|k| {
                    let alphabet = b"abcdefghijklmnopqrstuvwxyz0123456789";
                    alphabet[(i * 31 + k * 17) % alphabet.len()] as char
                })
                .collect()
        })
        .collect();
    let mut rng = Lcg(0x5EED);
    (0..rows)
        .map(|r| {
            if let Some(every) = null_every {
                if every > 0 && r % every == 0 {
                    return None;
                }
            }
            Some(rng.pick(&pool).clone())
        })
        .collect()
}

fn string_array(values: &[Option<String>]) -> ArrayRef {
    Arc::new(StringArray::from(
        values
            .iter()
            .map(|value| value.as_deref())
            .collect::<Vec<_>>(),
    ))
}

fn datasets() -> Vec<Dataset> {
    vec![
        Dataset {
            name: "zip5",
            shape: "5B, 1000 distinct, no nulls",
            values: make(batch_rows(), 1_000, 5, None),
        },
        Dataset {
            name: "category",
            shape: "11B, 20 distinct",
            values: make(batch_rows(), 20, 11, None),
        },
        Dataset {
            name: "channel_null",
            shape: "6B, 8 distinct, every 4th row NULL",
            values: make(batch_rows(), 8, 6, Some(4)),
        },
        Dataset {
            name: "long40",
            shape: "40B (mini blocks + 32B block), 256 distinct",
            values: make(batch_rows(), 256, 40, None),
        },
        Dataset {
            name: "long128",
            shape: "128B, 64 distinct",
            values: make(batch_rows(), 64, 128, None),
        },
        // The key of the scenario tried on 2026-12-16 (see the performance
        // report): two numbers and 88 equal characters, 97 to 104 bytes, a
        // different value in every row.
        Dataset {
            name: "scenario_key",
            shape: "97-104B, digits + 88 equal chars, all distinct",
            values: (0..batch_rows())
                .map(|r| {
                    Some(format!(
                        "{}_{}_{}",
                        1_000_000 + (r * 7919) % 59_000_000,
                        1 + r % 99_991,
                        "x".repeat(88)
                    ))
                })
                .collect(),
        },
    ]
}

/// How the keys are laid out in memory; override with `BENCH_LAYOUT`.
///
/// - `arena` (default): every row is copied into one contiguous buffer.
/// - `scatter`: every row gets an allocation of its own, placed at a varying
///   offset so that the allocations do not end up next to each other.
///
/// Auron keeps grouping keys in a `Vec<OwnedKey>`, and `OwnedKey` is a
/// `SmallVec<u8, 24>`: a key of at most 24 bytes sits inline in that vector
/// (the `arena` case is the optimistic picture of it), while a longer key is
/// heap-allocated on its own, as in `scatter`. Use `scatter` for long keys.
fn scatter_layout() -> bool {
    static VALUE: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *VALUE.get_or_init(|| std::env::var("BENCH_LAYOUT").map(|v| v == "scatter").unwrap_or(false))
}

/// Returns the buffer holding the rows (`arena` layout), the per-row buffers
/// (`scatter` layout, empty otherwise) and, for every row, the start and end
/// of the row inside its buffer.
fn arena_of(rows: &Rows) -> (Vec<u8>, Vec<Vec<u8>>, Vec<(usize, usize)>) {
    let mut arena = Vec::new();
    let mut holders = Vec::new();
    let mut spans = Vec::with_capacity(rows.num_rows());
    let mut rng = Lcg(0x5CA7);
    for row in rows.iter() {
        let bytes = row.as_ref();
        if scatter_layout() {
            let offset = (rng.next() >> 33) as usize % 64;
            let mut holder = vec![0u8; offset + bytes.len()];
            holder[offset..offset + bytes.len()].copy_from_slice(bytes);
            spans.push((offset, offset + bytes.len()));
            holders.push(holder);
        } else {
            spans.push((arena.len(), arena.len() + bytes.len()));
            arena.extend_from_slice(bytes);
        }
    }
    (arena, holders, spans)
}

/// Row `index` as a byte slice; see `arena_of`.
fn key_at<'a>(index: usize, arena: &'a [u8], holders: &'a [Vec<u8>], spans: &[(usize, usize)]) -> &'a [u8] {
    let (start, end) = spans[index];
    if holders.is_empty() {
        &arena[start..end]
    } else {
        &holders[index][start..end]
    }
}

fn keys_of<'a>(arena: &'a [u8], holders: &'a [Vec<u8>], spans: &[(usize, usize)]) -> Vec<&'a [u8]> {
    (0..spans.len()).map(|index| key_at(index, arena, holders, spans)).collect()
}

/// Visit the rows in a random order; override with `BENCH_SHUFFLE=1`.
///
/// Auron reads the keys in the order of its hash table, which is unrelated to
/// the order in which the keys were allocated. With `scatter` and no shuffle
/// the rows are still visited in allocation order, i.e. sequentially in
/// memory, which hides the cost of reading a key a second time.
fn shuffled() -> bool {
    static VALUE: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *VALUE.get_or_init(|| std::env::var("BENCH_SHUFFLE").map(|v| v == "1").unwrap_or(false))
}

/// Runs `f` `ITERS` times and returns the best (and median) wall time per call.
fn measure(mut f: impl FnMut()) -> (f64, f64) {
    f(); // warm-up
    let mut samples = Vec::with_capacity(ITERS);
    for _ in 0..ITERS {
        let start = Instant::now();
        f();
        samples.push(start.elapsed().as_secs_f64());
    }
    samples.sort_by(|a, b| a.partial_cmp(b).expect("timing is never NaN"));
    (samples[0], samples[samples.len() / 2])
}

fn report(label: &str, seconds: (f64, f64), rows: usize, bytes: u64) {
    println!(
        "  {label:<26} best {:8.2} us  median {:8.2} us  {:7.1} Mrow/s  {:8.1} MiB/s",
        seconds.0 * 1e6,
        seconds.1 * 1e6,
        rows as f64 / seconds.0 / 1e6,
        bytes as f64 / seconds.0 / (1024.0 * 1024.0)
    );
}

/// Prints the relative speed of the micro-operator: arrow time / micro-op time.
/// Below 1.0 means the micro-operator is the slower one.
fn report_ratio(arrow: f64, micro: f64) {
    println!(
        "  -> micro-op speed relative to arrow: {:.2}x (arrow time / micro-op time; below 1.0 = slower)\n",
        arrow / micro
    );
}

fn measure_arrow(converter: &RowConverter, keys: &[&[u8]], bytes: u64) -> f64 {
    let seconds = measure(|| {
        let parser = converter.parser();
        let decoded = converter
            .convert_rows(keys.iter().map(|key| parser.parse(key)))
            .expect("convert rows");
        black_box(decoded);
    });
    report("arrow convert_rows", seconds, batch_rows(), bytes);
    seconds.0
}

/// Decodes every column of `keys` in one call into the C++ half of the
/// adapter, which is what the `AggContext` seam does.
/// Use the trusted C++ path when `BENCH_TRUSTED=1`; otherwise the checked path.
fn bench_trusted() -> bool {
    static VALUE: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *VALUE.get_or_init(|| std::env::var("BENCH_TRUSTED").map(|v| v == "1").unwrap_or(false))
}

fn convert_all(keys: &[&[u8]], data_types: &[DataType]) -> Vec<ArrayRef> {
    let layout = RowLayout::from_fields(data_types.iter().cloned(), ASCENDING).expect("layout");
    let session = if bench_trusted() {
        // SAFETY: every benchmark dataset builds its keys through RowConverter.
        unsafe { SubOpSession::try_new_trusted(&layout, keys) }
    } else {
        SubOpSession::try_new(&layout, keys)
    }
    .expect("applicable");
    session.convert_columns(data_types).expect("convert columns")
}

/// The reference path: the same session driving the kernel through the Rust
/// callbacks, one kernel call per column.
fn convert_all_rust_callbacks(keys: &[&[u8]], columns: usize) -> Vec<ArrayRef> {
    let layout = RowLayout::new(vec![ColType::Var; columns], ASCENDING);
    let session = SubOpSession::try_new(&layout, keys).expect("applicable");
    (0..columns)
        .map(|col| session.convert_column(col, &DataType::Utf8).expect("convert column"))
        .collect()
}

/// Stage timings of the micro-operator for string column `col` of `layout`.
///
/// Column 0 is the cheapest one: locating column `c` means walking columns
/// `0..c` of every row first, so later columns cost more.
fn breakdown(layout: &RowLayout, keys: &[&[u8]], col: usize) {
    let stage = |name: &str| format!("micro-op {name} [col {col}]");
    let mut pointers: Vec<*const c_char> = Vec::with_capacity(keys.len());
    let mut indices: Vec<c_int> = Vec::with_capacity(keys.len());
    for (index, key) in keys.iter().enumerate() {
        pointers.push(key.as_ptr() as *const c_char);
        indices.push(index as c_int);
    }
    let mut accessor = Accessor::new(layout);
    let callbacks = accessor.as_c();
    let is_null_run = callbacks.isNullRun.expect("accessor provides isNullRun");
    let get_run = callbacks.getRun.expect("accessor provides getRun");

    let mut nulls = vec![0u8; keys.len()];
    let seconds = measure(|| {
        // `isNullRun` writes its results parallel to the rows of the call, i.e.
        // to the first `rows.len()` entries it is given, so every run gets the
        // slice of the mask that belongs to it (the kernel uses one scratch
        // buffer per run instead).
        for (chunk, (rows, indices)) in pointers.chunks(RUN).zip(indices.chunks(RUN)).enumerate() {
            let nulls_out = unsafe { nulls.as_mut_ptr().add(chunk * RUN) };
            let status = unsafe {
                is_null_run(
                    callbacks.ctx,
                    rows.as_ptr(),
                    indices.as_ptr(),
                    rows.len() as c_int,
                    col as c_int,
                    nulls_out,
                )
            };
            assert!(status == 0, "null check failed in run {chunk}");
        }
    });
    report(&stage("null check only"), seconds, batch_rows(), 0);

    // The kernel hands `getRun` only the rows the null check kept, so the
    // classification is measured on the same subset.
    let live: Vec<usize> = (0..keys.len()).filter(|&k| nulls[k] == 0).collect();
    let live_pointers: Vec<*const c_char> = live.iter().map(|&k| pointers[k]).collect();
    let live_indices: Vec<c_int> = live.iter().map(|&k| k as c_int).collect();

    let mut slots: Vec<OmniSubOpStringRef> = Vec::with_capacity(keys.len());
    for _ in 0..keys.len() {
        // SAFETY: all fields accept the zero bit pattern.
        slots.push(unsafe { std::mem::zeroed() });
    }
    let seconds = measure(|| {
        for (rows, indices) in live_pointers.chunks(RUN).zip(live_indices.chunks(RUN)) {
            let kind = unsafe {
                get_run(
                    callbacks.ctx,
                    rows.as_ptr(),
                    indices.as_ptr(),
                    rows.len() as c_int,
                    col as c_int,
                    slots.as_mut_ptr(),
                )
            };
            if kind < 0 {
                // Outside the timed loop: name the first row the callback rejected.
                let get = callbacks.get.expect("accessor provides get");
                for (row, index) in rows.iter().zip(indices) {
                    let mut slot: OmniSubOpStringRef = unsafe { std::mem::zeroed() };
                    let single = unsafe { get(callbacks.ctx, *row, col as c_int, &mut slot) };
                    if single < 0 {
                        panic!("classification failed at row {index} although its null flag is {}", nulls[*index as usize]);
                    }
                }
                panic!("classification failed in a run of {} rows although every row passes on its own", rows.len());
            }
            black_box(kind);
        }
    });
    report(&stage("classify only"), seconds, live.len(), 0);

    // Scan pass only: the kernel stops right after pass 1 when the sink refuses
    // the reservation (OMNI_SUBOP_ERR_SINK_UNSUPPORTED), so no byte is copied.
    let sink = OmniSubOpStringSink {
        ctx: std::ptr::null_mut(),
        fillNotNull: None,
        setNull: Some(noop_set_null),
        reserve: Some(refuse_reserve),
        emitInline: None,
        emitOutOfLine: None,
        setNullRun: Some(noop_set_null_run),
        emitInlineRun: None,
        emitOutOfLineRun: None,
    };
    let mut args: OmniSubOpExtractStringsArgs = unsafe { std::mem::zeroed() };
    args.rows = pointers.as_ptr();
    args.numRows = keys.len() as c_int;
    args.offset = col as c_int;
    args.hasNulls = 0;
    args.accessor = callbacks;
    args.sink = sink;
    // `as_c` borrows the accessor through its address; the kernel is called
    // while the local `accessor` is alive.
    // SAFETY: `args` borrows only live locals of this function (keys, accessor,
    // sink callbacks) for the duration of each call.
    let (status, _counters) = unsafe { omni_subop_auron::extract_strings_batch(&args) };
    assert_eq!(
        status,
        OMNI_SUBOP_ERR_SINK_UNSUPPORTED as i32,
        "the scan-only sink must stop the kernel at the reservation"
    );
    let seconds = measure(|| {
        let (status, _counters) = unsafe { omni_subop_auron::extract_strings_batch(&args) };
        black_box(status);
    });
    report(&stage("scan pass only"), seconds, batch_rows(), 0);

    // Both kernel passes with a sink that does nothing: the reservation hands
    // out a buffer nothing is read from, and the emit callbacks are empty.
    let mut scratch: Box<Vec<u8>> = Box::new(Vec::new());
    *scratch = vec![0u8; keys.iter().map(|key| key.len()).sum::<usize>() + 64];
    let ctx: *mut c_void = &mut *scratch as *mut Vec<u8> as *mut c_void;
    args.sink = OmniSubOpStringSink {
        ctx,
        fillNotNull: None,
        setNull: Some(noop_set_null),
        reserve: Some(scratch_reserve),
        emitInline: None,
        emitOutOfLine: Some(noop_emit_out_of_line),
        setNullRun: Some(noop_set_null_run),
        emitInlineRun: None,
        emitOutOfLineRun: Some(noop_emit_out_of_line_run),
    };
    let seconds = measure(|| {
        // SAFETY: as above; `args` only references live locals of this function.
        let (status, _counters) = unsafe { omni_subop_auron::extract_strings_batch(&args) };
        black_box(status);
    });
    report(&stage("kernel only"), seconds, batch_rows(), 0);

    // The arrow sink on its own: reserve, one emitOutOfLineRun per 64 rows and
    // finish, which is the sequence the kernel drives it with.
    let live_sizes: Vec<u32> = live
        .iter()
        .map(|&k| slots[k].size)
        .collect();
    let total: u64 = live_sizes.iter().map(|&size| u64::from(size)).sum();
    let seconds = measure(|| {
        let mut sink = ArrowStringSink::new(keys.len(), &DataType::Utf8).expect("utf8 sink");
        let callbacks = sink.as_c();
        let reserve = callbacks.reserve.expect("sink provides reserve");
        let emit_run = callbacks.emitOutOfLineRun.expect("sink provides emitOutOfLineRun");
        let dst = unsafe { reserve(callbacks.ctx, total) };
        for (run, index) in live_sizes.chunks(RUN).zip(live_indices.chunks(RUN)) {
            unsafe {
                emit_run(
                    callbacks.ctx,
                    index[0],
                    dst,
                    run.as_ptr(),
                    run.len() as c_int,
                )
            };
        }
        let array = sink.finish(&DataType::Utf8).expect("finish");
        black_box(array);
    });
    report(&stage("arrow sink only"), seconds, batch_rows(), 0);
}

unsafe extern "C" fn noop_set_null(_ctx: *mut c_void, _index: c_int) {}

unsafe extern "C" fn noop_set_null_run(_ctx: *mut c_void, _first_index: c_int, _num_rows: c_int) {}

unsafe extern "C" fn refuse_reserve(_ctx: *mut c_void, _total_bytes: u64) -> *mut c_char {
    std::ptr::null_mut()
}

/// Returns the scratch buffer behind `ctx`; sized once, before the timing.
unsafe extern "C" fn scratch_reserve(ctx: *mut c_void, _total_bytes: u64) -> *mut c_char {
    let scratch = unsafe { &mut *(ctx as *mut Vec<u8>) };
    scratch.as_mut_ptr() as *mut c_char
}

unsafe extern "C" fn noop_emit_out_of_line(
    _ctx: *mut c_void,
    _index: c_int,
    _dst: *const c_char,
    _size: u32,
) {
}

unsafe extern "C" fn noop_emit_out_of_line_run(
    _ctx: *mut c_void,
    _first_index: c_int,
    _first_dst: *const c_char,
    _sizes: *const u32,
    _num_rows: c_int,
) {
}

/// One all-string schema: arrow decodes every column, the micro-operator
/// decodes every column.
fn all_string_dataset(name: &str, shape: &str, columns: &[Vec<Option<String>>], bytes: u64) {
    println!("{name}  ({shape}, {} rows, {:.1} MiB decoded)", batch_rows(), bytes as f64 / (1024.0 * 1024.0));

    let arrays: Vec<ArrayRef> = columns.iter().map(|c| string_array(c)).collect();
    let converter = RowConverter::new(
        (0..columns.len())
            .map(|_| SortField::new(DataType::Utf8))
            .collect(),
    )
    .expect("row converter");
    let rows = converter
        .convert_columns(&arrays)
        .expect("convert columns");
    let (arena, holders, spans) = arena_of(&rows);
    let mut keys: Vec<&[u8]> = keys_of(&arena, &holders, &spans);
    if shuffled() {
        let mut rng = Lcg(0x5710FF);
        for i in (1..keys.len()).rev() {
            let j = (rng.next() >> 33) as usize % (i + 1);
            keys.swap(i, j);
        }
    }

    let arrow = measure_arrow(&converter, &keys, bytes);
    let micro = measure(|| {
        let decoded = convert_all(&keys, &vec![DataType::Utf8; columns.len()]);
        black_box(decoded);
    });
    report("micro-op full", micro, batch_rows(), bytes);
    let rust_callbacks = measure(|| {
        let decoded = convert_all_rust_callbacks(&keys, columns.len());
        black_box(decoded);
    });
    report("micro-op rust callbacks", rust_callbacks, batch_rows(), bytes);

    // The per-batch fixed cost shared by both micro-op paths: building the row
    // pointer table. The standalone C++ benchmark (bench/ExtractStringsBench.cpp)
    // does not include it.
    let layout = RowLayout::new(vec![ColType::Var; columns.len()], ASCENDING);
    let session_only = measure(|| {
        let session = SubOpSession::try_new(&layout, &keys).expect("applicable");
        // The whole session, so that building the row table cannot be elided.
        black_box(&session);
    });
    report("micro-op session only", session_only, batch_rows(), 0);
    report_ratio(arrow, micro.0);

    let layout = RowLayout::new(vec![ColType::Var; columns.len()], ASCENDING);
    for col in 0..columns.len() {
        breakdown(&layout, &keys, col);
    }
}

/// A dataset of arbitrary columns: arrow and the micro-operator both decode
/// every column, so the two numbers are directly comparable.
fn key_dataset(name: &str, shape: &str, columns: &[ArrayRef]) {
    let data_types: Vec<DataType> = columns.iter().map(|column| column.data_type().clone()).collect();
    let converter = RowConverter::new(
        data_types
            .iter()
            .map(|data_type| SortField::new(data_type.clone()))
            .collect(),
    )
    .expect("row converter");
    let rows = converter
        .convert_columns(columns)
        .expect("convert columns");
    let (arena, holders, spans) = arena_of(&rows);
    let mut keys: Vec<&[u8]> = keys_of(&arena, &holders, &spans);
    if shuffled() {
        let mut rng = Lcg(0x5710FF);
        for i in (1..keys.len()).rev() {
            let j = (rng.next() >> 33) as usize % (i + 1);
            keys.swap(i, j);
        }
    }

    println!("{name}  ({shape}, {} rows)", batch_rows());
    let arrow = measure_arrow(&converter, &keys, 0);
    let micro = measure(|| {
        let decoded = convert_all(&keys, &data_types);
        black_box(decoded);
    });
    report("micro-op full", micro, batch_rows(), 0);
    report_ratio(arrow, micro.0);
}

fn stream_enabled() -> bool {
    static VALUE: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *VALUE.get_or_init(|| std::env::var("BENCH_STREAM").map(|v| v == "1").unwrap_or(false))
}

fn env_usize(name: &str, default: usize) -> usize {
    std::env::var(name)
        .ok()
        .and_then(|value| value.parse().ok())
        .unwrap_or(default)
}

/// One scattered key owned by the streaming benchmark: a single allocation with
/// a varying leading offset, like Auron's heap-backed `SmallVec<u8, 24>` keys.
struct StreamKey {
    buf: Box<[u8]>,
    start: usize,
    len: usize,
}

impl AsRef<[u8]> for StreamKey {
    fn as_ref(&self) -> &[u8] {
        &self.buf[self.start..self.start + self.len]
    }
}

struct StreamBatch {
    keys: Vec<StreamKey>,
}

#[derive(Clone, Copy)]
enum StreamMode {
    Arrow,
    MicroOp,
}

fn stream_data_types() -> [DataType; 1] {
    [DataType::Utf8]
}

fn make_stream_batches(batch_count: usize, rows: usize) -> Vec<StreamBatch> {
    let converter = RowConverter::new(vec![SortField::new(DataType::Utf8)])
        .expect("row converter");
    let mut rng = Lcg(0x5CA7_0001);
    let mut batches = Vec::with_capacity(batch_count);
    for batch_id in 0..batch_count {
        let values: Vec<String> = (0..rows)
            .map(|row| {
                let id = batch_id * rows + row;
                format!(
                    "{}_{}_{}",
                    1_000_000 + (id * 7919) % 59_000_000,
                    1 + id % 99_991,
                    "x".repeat(88)
                )
            })
            .collect();
        let refs: Vec<Option<&str>> = values.iter().map(|value| Some(value.as_str())).collect();
        let array: ArrayRef = Arc::new(StringArray::from(refs));
        let encoded = converter
            .convert_columns(&[array])
            .expect("encode stream rows");
        let mut keys = Vec::with_capacity(rows);
        for row in encoded.iter() {
            let bytes = row.as_ref();
            let offset = (rng.next() >> 33) as usize % 64;
            let mut holder = vec![0u8; offset + bytes.len()];
            holder[offset..offset + bytes.len()].copy_from_slice(bytes);
            keys.push(StreamKey {
                buf: holder.into_boxed_slice(),
                start: offset,
                len: bytes.len(),
            });
        }
        batches.push(StreamBatch { keys });
    }
    batches
}

fn decode_arrow_batch(converter: &RowConverter, keys: &[StreamKey]) -> Vec<ArrayRef> {
    let parser = converter.parser();
    converter
        .convert_rows(keys.iter().map(|key| parser.parse(key.as_ref())))
        .expect("arrow decode")
}

fn decode_micro_batch(
    layout: &RowLayout,
    keys: &[StreamKey],
    data_types: &[DataType],
    trusted: bool,
) -> Vec<ArrayRef> {
    let session = if trusted {
        // SAFETY: every stream key is built through the matching RowConverter.
        unsafe { SubOpSession::try_new_trusted(layout, keys) }
    } else {
        SubOpSession::try_new(layout, keys)
    }
    .expect("micro-op applicable");
    session
        .convert_columns(data_types)
        .expect("micro-op decode")
}

fn median(mut values: Vec<f64>) -> f64 {
    values.sort_by(|a, b| a.partial_cmp(b).expect("timing is never NaN"));
    values[values.len() / 2]
}

/// Runs one mode with several threads in the same process. Output arrays are
/// handed to a separate dropper thread, mirroring an executor consumer that
/// frees a downstream batch on another task thread.
fn run_stream_round(
    pool: &[StreamBatch],
    mode: StreamMode,
    threads: usize,
    passes: usize,
    trusted: bool,
    reverse: bool,
) -> (f64, usize) {
    let barrier = Arc::new(Barrier::new(threads + 1));
    let (sender, receiver) = mpsc::sync_channel::<Vec<ArrayRef>>(32);
    let mut total_rows = 0usize;
    let mut first_start: Option<Instant> = None;
    let mut last_end: Option<Instant> = None;

    std::thread::scope(|scope| {
        let dropper = scope.spawn(move || {
            while let Ok(decoded) = receiver.recv() {
                black_box(&decoded);
                drop(decoded);
            }
        });

        let mut handles = Vec::with_capacity(threads);
        for tid in 0..threads {
            let sender = sender.clone();
            let barrier = Arc::clone(&barrier);
            handles.push(scope.spawn(move || -> (usize, Instant, Instant) {
                let converter =
                    RowConverter::new(vec![SortField::new(DataType::Utf8)])
                        .expect("row converter");
                let data_types = stream_data_types();
                let layout =
                    RowLayout::from_fields(data_types.iter().cloned(), ASCENDING)
                        .expect("layout");
                barrier.wait();
                let started = Instant::now();

                let mut rows = 0usize;
                for pass in 0..passes {
                    let worker = (tid + pass * 17) % threads;
                    let mut indices: Vec<usize> =
                        (worker..pool.len()).step_by(threads).collect();
                    if reverse {
                        indices.reverse();
                    }
                    for index in indices {
                        let batch = &pool[index];
                        let decoded = match mode {
                            StreamMode::Arrow => decode_arrow_batch(&converter, &batch.keys),
                            StreamMode::MicroOp => decode_micro_batch(
                                &layout,
                                &batch.keys,
                                &data_types,
                                trusted,
                            ),
                        };
                        rows += batch.keys.len();
                        sender.send(decoded).expect("dropper alive");
                    }
                }
                (rows, started, Instant::now())
            }));
        }
        drop(sender);
        barrier.wait();

        for handle in handles {
            let (rows, started, ended) = handle.join().expect("stream worker");
            total_rows += rows;
            first_start = Some(match first_start {
                Some(value) => value.min(started),
                None => started,
            });
            last_end = Some(match last_end {
                Some(value) => value.max(ended),
                None => ended,
            });
        }
        dropper.join().expect("stream dropper");
    });

    let elapsed = last_end
        .expect("at least one worker")
        .duration_since(first_start.expect("at least one start"))
        .as_secs_f64();
    (elapsed, total_rows)
}
fn run_stream_bench() {
    let rows = env_usize("BENCH_ROWS", 10_000);
    let threads = env_usize("BENCH_STREAM_THREADS", 4);
    let batch_count = env_usize("BENCH_STREAM_BATCHES", 256);
    let passes = env_usize("BENCH_STREAM_PASSES", 32);
    let rounds = env_usize("BENCH_STREAM_ROUNDS", 3);
    let trusted = bench_trusted();
    assert!(threads > 0, "BENCH_STREAM_THREADS must be positive");
    assert!(passes > 0, "BENCH_STREAM_PASSES must be positive");
    assert!(rounds > 0, "BENCH_STREAM_ROUNDS must be positive");
    assert!(
        batch_count >= threads,
        "BENCH_STREAM_BATCHES must be at least BENCH_STREAM_THREADS"
    );

    println!(
        "stream benchmark: rows={rows} batches={batch_count} threads={threads} passes={passes} rounds={rounds} path={} layout=scatter shuffle=off",
        if trusted { "trusted" } else { "checked" }
    );
    println!(
        "building {} scattered batches ({} rows)...",
        batch_count,
        batch_count * rows
    );
    let pool = make_stream_batches(batch_count, rows);

    // One correctness check before timing.
    let converter = RowConverter::new(vec![SortField::new(DataType::Utf8)])
        .expect("row converter");
    let data_types = stream_data_types();
    let layout = RowLayout::from_fields(data_types.iter().cloned(), ASCENDING)
        .expect("layout");
    let arrow_check = decode_arrow_batch(&converter, &pool[0].keys);
    let micro_check = decode_micro_batch(&layout, &pool[0].keys, &data_types, trusted);
    let arrow_values = arrow_check[0]
        .as_any()
        .downcast_ref::<StringArray>()
        .expect("arrow utf8");
    let micro_values = micro_check[0]
        .as_any()
        .downcast_ref::<StringArray>()
        .expect("micro-op utf8");
    assert_eq!(arrow_values.len(), micro_values.len());
    for index in 0..arrow_values.len() {
        assert_eq!(arrow_values.is_null(index), micro_values.is_null(index));
        if !arrow_values.is_null(index) {
            assert_eq!(arrow_values.value(index), micro_values.value(index));
        }
    }
    drop(arrow_check);
    drop(micro_check);

    let expected_rows = batch_count * rows * passes;
    let mut arrow_samples = Vec::with_capacity(rounds);
    let mut micro_samples = Vec::with_capacity(rounds);
    for round in 0..rounds {
        let arrow_first = round % 2 == 0;
        let (arrow, micro) = if arrow_first {
            let arrow = run_stream_round(&pool, StreamMode::Arrow, threads, passes, trusted, false);
            let micro = run_stream_round(&pool, StreamMode::MicroOp, threads, passes, trusted, true);
            (arrow, micro)
        } else {
            let micro = run_stream_round(&pool, StreamMode::MicroOp, threads, passes, trusted, false);
            let arrow = run_stream_round(&pool, StreamMode::Arrow, threads, passes, trusted, true);
            (arrow, micro)
        };
        println!(
            "  round {}: arrow {:.3}s micro-op {:.3}s ratio {:.2}x",
            round + 1,
            arrow.0,
            micro.0,
            arrow.0 / micro.0
        );
        arrow_samples.push(arrow.0);
        micro_samples.push(micro.0);
        assert_eq!(arrow.1, expected_rows);
        assert_eq!(micro.1, expected_rows);
    }
    let arrow_median = median(arrow_samples);
    let micro_median = median(micro_samples);
    let ns_per_row = |seconds: f64| seconds * 1e9 * threads as f64 / expected_rows as f64;
    let mrows_per_s = |seconds: f64| expected_rows as f64 / seconds / 1e6;
    println!(
        "  median: arrow {:.3}s ({:.1} ns/row, {:.1} Mrow/s) micro-op {:.3}s ({:.1} ns/row, {:.1} Mrow/s) ratio {:.2}x",
        arrow_median,
        ns_per_row(arrow_median),
        mrows_per_s(arrow_median),
        micro_median,
        ns_per_row(micro_median),
        mrows_per_s(micro_median),
        arrow_median / micro_median
    );
}

fn int64_column(values: Vec<Option<i64>>) -> ArrayRef {
    Arc::new(Int64Array::from(values))
}

fn main() {
    if stream_enabled() {
        run_stream_bench();
        return;
    }

    println!(
        "rows per batch: {}, iterations: {ITERS}, reference: RowConverter::convert_rows\n", batch_rows()
    );

    for dataset in datasets() {
        let bytes: u64 = dataset
            .values
            .iter()
            .map(|value| value.as_ref().map_or(0, |value| value.len() as u64))
            .sum();
        all_string_dataset(dataset.name, dataset.shape, &[dataset.values], bytes);
    }

    // Three string columns: the micro-operator is called once per column and
    // every call walks the preceding columns again.
    let first = make(batch_rows(), 1_000, 5, None);
    let second = make(batch_rows(), 20, 11, None);
    let third = make(batch_rows(), 8, 6, Some(4));
    let bytes: u64 = [&first, &second, &third]
        .iter()
        .map(|column| {
            column
                .iter()
                .map(|value| value.as_ref().map_or(0, |value| value.len() as u64))
                .sum::<u64>()
        })
        .sum();
    all_string_dataset(
        "three_string_cols",
        "5B + 11B + 6B (every 4th row NULL)",
        &[first, second, third],
        bytes,
    );

    // Grouping keys with fixed-width columns: the micro-operator decodes the
    // integers and dates itself, so both sides decode the same columns.
    key_dataset(
        "mixed_zip5_int64",
        "string 5B + int64",
        &[
            string_array(&make(batch_rows(), 1_000, 5, None)),
            int64_column((0..batch_rows() as i64).map(|value| Some(value % 9_973)).collect()),
        ],
    );
    // The grouping key of TPC-DS q23a's large aggregation.
    key_dataset(
        "q23a_key",
        "string 30B + int64 + date32",
        &[
            string_array(&make(batch_rows(), 256, 30, None)),
            int64_column((0..batch_rows() as i64).map(|value| Some(value)).collect()),
            Arc::new(Date32Array::from(
                (0..batch_rows())
                    .map(|value| (value % 29 != 0).then_some(value as i32 % 2_000))
                    .collect::<Vec<_>>(),
            )),
        ],
    );
    // The grouping key of TPC-DS q67: strings and integers interleaved.
    key_dataset(
        "q67_key",
        "4 strings + 3 int32 + string + int64",
        &[
            string_array(&make(batch_rows(), 100, 5, None)),
            string_array(&make(batch_rows(), 50, 11, None)),
            string_array(&make(batch_rows(), 20, 20, None)),
            string_array(&make(batch_rows(), 12, 8, None)),
            Arc::new(Int32Array::from(
                (0..batch_rows()).map(|value| Some(1998 + value as i32 % 5)).collect::<Vec<_>>(),
            )),
            Arc::new(Int32Array::from(
                (0..batch_rows()).map(|value| Some(1 + value as i32 % 4)).collect::<Vec<_>>(),
            )),
            Arc::new(Int32Array::from(
                (0..batch_rows()).map(|value| Some(1 + value as i32 % 12)).collect::<Vec<_>>(),
            )),
            string_array(&make(batch_rows(), 30, 6, Some(7))),
            int64_column((0..batch_rows() as i64).map(|value| (value % 11 != 0).then_some(value)).collect()),
        ],
    );
    // The other key shapes of the TPC-DS queries that the micro-operator takes
    // over (counted in the sweep of 2026-12-12): strings of the lengths usual
    // in TPC-DS and small integers.
    let strings = |len: usize, distinct: usize| string_array(&make(batch_rows(), distinct, len, None));
    let int32_small = |modulo: i32| {
        Arc::new(Int32Array::from(
            (0..batch_rows())
                .map(|value| Some(1 + value as i32 % modulo))
                .collect::<Vec<_>>(),
        )) as ArrayRef
    };
    let int64_key = || int64_column((0..batch_rows() as i64).map(|value| Some(value)).collect()) as ArrayRef;
    key_dataset("shape_s2", "2 strings (11B, 25B)", &[strings(11, 50), strings(25, 200)]);
    key_dataset(
        "shape_s4_i1",
        "4 strings + int64 (q22)",
        &[strings(8, 1_000), strings(11, 50), strings(11, 50), strings(11, 20), int64_key()],
    );
    key_dataset(
        "shape_s5_i2",
        "5 strings + 2 int32",
        &[
            strings(8, 100),
            strings(11, 20),
            strings(20, 50),
            strings(11, 50),
            strings(25, 200),
            int32_small(5),
            int32_small(12),
        ],
    );
    key_dataset(
        "shape_s9_i1",
        "9 strings + int64 (q50)",
        &[
            strings(11, 50),
            strings(11, 50),
            strings(25, 200),
            strings(11, 20),
            strings(11, 50),
            strings(8, 100),
            strings(20, 50),
            strings(11, 12),
            strings(11, 8),
            int64_key(),
        ],
    );
    key_dataset(
        "shape_s1_i3",
        "string + int64 + date32 + int32 (q39a)",
        &[
            strings(25, 200),
            int64_key(),
            Arc::new(Date32Array::from(
                (0..batch_rows()).map(|value| Some(value as i32 % 365)).collect::<Vec<_>>(),
            )),
            int32_small(12),
        ],
    );
    key_dataset("shape_i1", "int64 only", &[int64_key()]);
    key_dataset(
        "shape_i2",
        "int32 + date32",
        &[
            int32_small(12),
            Arc::new(Date32Array::from(
                (0..batch_rows()).map(|value| Some(value as i32 % 365)).collect::<Vec<_>>(),
            )),
        ],
    );
    // No string column at all.
    key_dataset(
        "fixed_only",
        "int64 + date32 + boolean",
        &[
            int64_column((0..batch_rows() as i64).map(|value| Some(value)).collect()),
            Arc::new(Date32Array::from(
                (0..batch_rows()).map(|value| Some(value as i32)).collect::<Vec<_>>(),
            )),
            Arc::new(BooleanArray::from(
                (0..batch_rows()).map(|value| value % 3 != 0).collect::<Vec<bool>>(),
            )),
        ],
    );
}
