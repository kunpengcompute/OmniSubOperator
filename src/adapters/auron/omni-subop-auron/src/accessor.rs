// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! C ABI accessor callbacks feeding arrow-row rows to the micro-operator kernel.
//!
//! The kernel calls these once per run of non-null rows (64 rows at a time) and
//! passes the column index through `args.offset` - for Auron that parameter
//! means "column index", since arrow-row rows have no fixed per-column offset.
//!
//! Every callback is `extern "C"` and therefore must not unwind: a panic is
//! converted into `OMNI_SUBOP_STRING_INVALID` so the kernel falls back to
//! `RowConverter::convert_rows` instead of crossing an unwind boundary.

use std::ffi::c_void;
use std::os::raw::c_char;
use std::panic::{catch_unwind, AssertUnwindSafe};

use omni_subop_sys::{
    OmniSubOpStringAccessor, OmniSubOpStringKind, OmniSubOpStringRef,
    OMNI_SUBOP_STRING_BLOCKED, OMNI_SUBOP_STRING_CONTIGUOUS, OMNI_SUBOP_STRING_INLINE,
    OMNI_SUBOP_STRING_INVALID,
};

use crate::row_format::{RowLayout, VarValue};

/// Accessor state: which row layout to parse. Lives on the caller's stack for
/// the duration of one kernel call.
#[derive(Clone, Copy, Debug)]
pub struct Accessor<'a> {
    layout: &'a RowLayout,
}

impl<'a> Accessor<'a> {
    pub fn new(layout: &'a RowLayout) -> Self {
        Self { layout }
    }

    pub fn layout(&self) -> &RowLayout {
        self.layout
    }

    /// Builds the C ABI accessor struct. `self` must stay in place and alive
    /// until the kernel call returns; the returned struct borrows it through a
    /// raw pointer (the usual C callback convention).
    pub fn as_c(&mut self) -> OmniSubOpStringAccessor {
        OmniSubOpStringAccessor {
            ctx: self as *mut Accessor<'a> as *mut c_void,
            get: Some(get),
            readMultiPiece: None,
            getRun: Some(get_run),
            isNull: Some(is_null),
            isNullRun: Some(is_null_run),
        }
    }
}

/// Fills one slot for a non-empty / empty value.
///
/// # Safety
///
/// `slot` must be a writable `OmniSubOpStringRef`, and `row` must point at a
/// valid arrow-row encoding.
unsafe fn fill_slot(layout: &RowLayout, row: *const u8, col: usize, slot: *mut OmniSubOpStringRef) -> bool {
    let value = unsafe { layout.var_value(row, col) };
    let Ok(value) = value else {
        return false;
    };
    let slot = unsafe { &mut *slot };
    match value {
        // Nulls are filtered by the kernel through isNull/isNullRun; seeing one
        // here means the two callbacks disagree.
        VarValue::Null => return false,
        VarValue::Empty => {
            slot.data = row as *const c_char;
            slot.size = 0;
            slot.storageSize = 0;
            slot.kind = OMNI_SUBOP_STRING_CONTIGUOUS;
            slot.reserved = 0;
        }
        VarValue::Value(loc) => {
            slot.data = loc.payload as *const c_char;
            slot.size = loc.decoded_len;
            slot.storageSize = loc.storage_size;
            slot.kind = OMNI_SUBOP_STRING_BLOCKED;
            slot.reserved = 0;
        }
    }
    true
}

/// Safety wrapper: converts a panic into the accessor error sentinel.
fn guarded(_what: &str, f: impl FnOnce() -> bool) -> OmniSubOpStringKind {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(true) => OMNI_SUBOP_STRING_INLINE,
        // Unwinding out of an extern "C" callback is undefined behaviour, so a
        // panic is turned into the accessor error the kernel understands.
        Ok(false) | Err(_) => OMNI_SUBOP_STRING_INVALID,
    }
}

/// A zeroed ref, used by tests: `OmniSubOpStringRef` has no `Default`.
#[cfg(test)]
fn zeroed_ref() -> OmniSubOpStringRef {
    // SAFETY: all fields accept the zero bit pattern.
    unsafe { std::mem::zeroed() }
}

unsafe extern "C" fn get(
    ctx: *mut c_void,
    row: *const c_char,
    col: i32,
    out: *mut OmniSubOpStringRef,
) -> OmniSubOpStringKind {
    if ctx.is_null() || row.is_null() || out.is_null() || col < 0 {
        return OMNI_SUBOP_STRING_INVALID;
    }
    let accessor = unsafe { &*(ctx as *const Accessor<'_>) };
    let layout = accessor.layout;
    guarded("get", || unsafe {
        fill_slot(layout, row as *const u8, col as usize, out)
    })
}

unsafe extern "C" fn get_run(
    ctx: *mut c_void,
    rows: *const *const c_char,
    indices: *const i32,
    num_rows: i32,
    col: i32,
    out: *mut OmniSubOpStringRef,
) -> OmniSubOpStringKind {
    if ctx.is_null() || rows.is_null() || indices.is_null() || out.is_null() || num_rows < 0
        || col < 0
    {
        return OMNI_SUBOP_STRING_INVALID;
    }
    let accessor = unsafe { &*(ctx as *const Accessor<'_>) };
    let layout = accessor.layout;
    guarded("get_run", || {
        for k in 0..num_rows as usize {
            // SAFETY: the kernel hands over `num_rows` valid entries; each row
            // pointer addresses a valid row of this layout.
            let row = unsafe { *rows.add(k) } as *const u8;
            let slot_index = unsafe { *indices.add(k) };
            if row.is_null() || slot_index < 0 {
                return false;
            }
            // Scatter into the kernel's slot array, as the ABI requires.
            let slot = unsafe { out.add(slot_index as usize) };
            if !unsafe { fill_slot(layout, row, col as usize, slot) } {
                return false;
            }
        }
        true
    })
}

unsafe extern "C" fn is_null(
    ctx: *mut c_void,
    row: *const c_char,
    col: i32,
) -> i32 {
    if ctx.is_null() || row.is_null() || col < 0 {
        return -1;
    }
    let accessor = unsafe { &*(ctx as *const Accessor<'_>) };
    let layout = accessor.layout;
    // `var_is_null` reads up to the value sentinel only. Going through
    // `var_value` instead would walk the whole block chain of every row just to
    // compare the result with `VarValue::Null`.
    match catch_unwind(AssertUnwindSafe(|| {
        unsafe { layout.var_is_null(row as *const u8, col as usize) }
    })) {
        Ok(Ok(true)) => 1,
        Ok(Ok(false)) => 0,
        Ok(Err(_)) | Err(_) => -1,
    }
}

unsafe extern "C" fn is_null_run(
    ctx: *mut c_void,
    rows: *const *const c_char,
    _indices: *const i32,
    num_rows: i32,
    col: i32,
    nulls_out: *mut u8,
) -> i32 {
    if ctx.is_null() || rows.is_null() || nulls_out.is_null() || num_rows < 0 || col < 0 {
        return -1;
    }
    let accessor = unsafe { &*(ctx as *const Accessor<'_>) };
    let layout = accessor.layout;
    let outcome = catch_unwind(AssertUnwindSafe(|| {
        for k in 0..num_rows as usize {
            // SAFETY: see get_run.
            let row = unsafe { *rows.add(k) } as *const u8;
            if row.is_null() {
                return false;
            }
            match unsafe { layout.var_is_null(row, col as usize) } {
                Ok(true) => unsafe { *nulls_out.add(k) = 1 },
                Ok(false) => unsafe { *nulls_out.add(k) = 0 },
                Err(_) => return false,
            }
        }
        true
    }));
    match outcome {
        Ok(true) => 0,
        Ok(false) | Err(_) => -1,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::row_format::{ColType, Sort};

    const SORT: Sort = Sort {
        descending: false,
        nulls_first: true,
    };

    /// Minimal encoder for tests: one variable-length column, then a second one.
    fn encode_var(value: Option<&[u8]>, sort: Sort) -> Vec<u8> {
        const CONT: u8 = 0xFF;
        let mut out = Vec::new();
        let value = match value {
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
        let append = |out: &mut Vec<u8>, data: &[u8], block: usize, token: u8| {
            out.extend_from_slice(data);
            out.extend(std::iter::repeat_n(0u8, block - data.len()));
            out.push(token);
        };
        if value.len() <= 32 {
            let mut off = 0;
            while off < value.len() {
                let avail = std::cmp::min(8, value.len() - off);
                let last = off + avail >= value.len();
                append(&mut out, &value[off..off + avail], 8, if last {
                    avail as u8
                } else {
                    CONT
                });
                off += avail;
            }
        } else {
            for block in 0..4 {
                append(&mut out, &value[block * 8..(block + 1) * 8], 8, CONT);
            }
            let mut off = 32;
            while off < value.len() {
                let avail = std::cmp::min(32, value.len() - off);
                let last = off + avail >= value.len();
                append(&mut out, &value[off..off + avail], 32, if last {
                    avail as u8
                } else {
                    CONT
                });
                off += avail;
            }
        }
        if sort.descending {
            // Descending stores the whole payload bit-inverted (data + tokens);
            // the sentinel pushed above is already the inverted one.
            let inverted: Vec<u8> = out[1..].iter().map(|byte| !byte).collect();
            out[1..].copy_from_slice(&inverted);
        }
        out
    }

    fn layout() -> RowLayout {
        RowLayout::new(vec![ColType::Var, ColType::Var], SORT)
    }

    #[test]
    fn get_run_classifies_null_empty_and_blocked() {
        let layout = layout();
        let mut accessor = Accessor::new(&layout);
        let c_accessor = accessor.as_c();
        assert!(c_accessor.get.is_some() && c_accessor.getRun.is_some());
        assert!(c_accessor.isNull.is_some() && c_accessor.isNullRun.is_some());

        let rows = [
            encode_var(Some(b"Alice"), SORT),
            encode_var(None, SORT),
            encode_var(Some(b""), SORT),
            encode_var(Some(&[b'x'; 40]), SORT),
        ];
        // The kernel filters nulls through isNull/isNullRun, so get_run only
        // ever sees live rows: hand it rows 0, 2 and 3 and scatter to the
        // matching slot indexes.
        let live = [0usize, 2, 3];
        let pointers: Vec<*const c_char> = live
            .iter()
            .map(|index| rows[*index].as_ptr() as *const c_char)
            .collect();
        let indices = [0i32, 2, 3];
        let mut slots = vec![zeroed_ref(); 4];

        let kind = unsafe {
            get_run(
                c_accessor.ctx,
                pointers.as_ptr(),
                indices.as_ptr(),
                3,
                0,
                slots.as_mut_ptr(),
            )
        };
        assert_eq!(kind, OMNI_SUBOP_STRING_INLINE);
        assert_eq!(slots[0].kind, OMNI_SUBOP_STRING_BLOCKED);
        assert_eq!(slots[0].size, 5);
        assert_eq!(slots[0].storageSize, 9);
        assert_eq!(slots[2].kind, OMNI_SUBOP_STRING_CONTIGUOUS);
        assert_eq!(slots[2].size, 0);
        assert_eq!(slots[3].kind, OMNI_SUBOP_STRING_BLOCKED);
        assert_eq!(slots[3].size, 40);
        assert_eq!(slots[3].storageSize, crate::row_format::padded_payload_len(40) as u32);

        // Defensive: a null row reaching get_run means the two null callbacks
        // disagree, and the accessor reports an error so the seam falls back.
        let with_null = [rows[0].as_ptr() as *const c_char, rows[1].as_ptr() as *const c_char];
        let null_indices = [0i32, 1];
        let kind = unsafe {
            get_run(
                c_accessor.ctx,
                with_null.as_ptr(),
                null_indices.as_ptr(),
                2,
                0,
                slots.as_mut_ptr(),
            )
        };
        assert_eq!(kind, OMNI_SUBOP_STRING_INVALID);
    }

    #[test]
    fn null_detection_matches_the_encoding() {
        let layout = layout();
        let mut accessor = Accessor::new(&layout);
        let c_accessor = accessor.as_c();
        let rows = [
            encode_var(Some(b"a"), SORT),
            encode_var(None, SORT),
            encode_var(Some(b""), SORT),
        ];
        let pointers: Vec<*const c_char> = rows.iter().map(|row| row.as_ptr() as *const c_char).collect();
        let mut nulls = [9u8; 3];
        let indices = [0i32, 1, 2];
        let rc = unsafe {
            is_null_run(
                c_accessor.ctx,
                pointers.as_ptr(),
                indices.as_ptr(),
                3,
                0,
                nulls.as_mut_ptr(),
            )
        };
        assert_eq!(rc, 0);
        assert_eq!(nulls, [0, 1, 0]);
        assert_eq!(unsafe { is_null(c_accessor.ctx, pointers[1], 0) }, 1);
        assert_eq!(unsafe { is_null(c_accessor.ctx, pointers[0], 0) }, 0);
    }

    #[test]
    fn unsupported_column_is_reported_as_an_error() {
        let layout = layout();
        let mut accessor = Accessor::new(&layout);
        let c_accessor = accessor.as_c();
        let row = encode_var(Some(b"abc"), SORT);
        let pointers = [row.as_ptr() as *const c_char];
        let indices = [0i32];
        let mut slots = [zeroed_ref(); 1];
        // Column 7 does not exist.
        let kind = unsafe {
            get_run(
                c_accessor.ctx,
                pointers.as_ptr(),
                indices.as_ptr(),
                1,
                7,
                slots.as_mut_ptr(),
            )
        };
        assert_eq!(kind, OMNI_SUBOP_STRING_INVALID);
        assert_eq!(unsafe { is_null(c_accessor.ctx, pointers[0], 7) }, -1);
    }
}