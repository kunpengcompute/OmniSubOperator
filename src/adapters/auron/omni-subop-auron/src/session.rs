// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! One micro-operator call per batch of arrow-row grouping keys.
//!
//! This is the piece the Auron seam calls: it turns a batch of arrow-row keys
//! into the arrow arrays of all columns, or fails so the caller can fall back
//! to `RowConverter::convert_rows`.
//!
//! ```ignore
//! let Some(session) = SubOpSession::try_new(&layout, &keys) else { /* fallback */ };
//! let arrays = session.convert_columns(&data_types)?; // Vec<ArrayRef>
//! ```

use std::os::raw::c_char;

use arrow_array::ArrayRef;
use arrow_schema::DataType;

use crate::cxx::ArrayBuildError;
use crate::row_format::RowLayout;

/// Why a column could not be converted; the caller logs it and falls back.
#[derive(Debug)]
pub enum SubOpError {
    /// The C++ buffers could not be converted into valid Arrow arrays.
    Array(ArrayBuildError),
    /// The C++ half of the adapter rejected the batch; the status code of the
    /// C++ side is kept for the log.
    Adapter(i32),
    /// `data_types` does not list exactly the columns of the layout, or one
    /// of them is of a type the C++ adapter does not decode.
    UnsupportedLayout,
    /// The rows were encoded with "nulls last" sort options, which the C++
    /// half of the adapter does not read.
    UnsupportedSortOptions,
}

impl std::fmt::Display for SubOpError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            SubOpError::Array(error) => write!(f, "output array assembly failed: {error}"),
            SubOpError::Adapter(code) => write!(f, "the C++ adapter failed with status {code}"),
            SubOpError::UnsupportedLayout => {
                write!(f, "the row layout is not supported by the C++ adapter")
            }
            SubOpError::UnsupportedSortOptions => {
                write!(f, "rows encoded with nulls last are not supported")
            }
        }
    }
}

impl std::error::Error for SubOpError {}

/// Adapter session for one batch: the row pointers plus the layout to parse
/// them with.
pub struct SubOpSession<'a> {
    layout: &'a RowLayout,
    rows: Vec<*const c_char>,
    /// Length in bytes of every row; the C++ adapter uses them to bound every
    /// read of a fixed-width value and of a string sentinel / block chain.
    /// Empty on a trusted session.
    row_lengths: Vec<i32>,
    trusted: bool,
    total_key_bytes: u64,
}

impl<'a> SubOpSession<'a> {
    /// Creates a session, or `None` when the batch is not worth converting.
    ///
    /// `keys` are the arrow-row encodings of the grouping keys; they must stay
    /// alive for as long as the session is used (the session only keeps raw
    /// pointers, exactly like the C adapters). Returns `None` when the batch
    /// is not worth converting, or when a row is too long for the C++ side.
    pub fn try_new(layout: &'a RowLayout, keys: &'a [impl AsRef<[u8]>]) -> Option<Self> {
        if keys.is_empty() || !crate::applicable(layout) {
            return None;
        }
        // The C++ side takes the row count as i32; reject larger batches here
        // so the conversions below cannot truncate.
        i32::try_from(keys.len()).ok()?;
        let mut rows = Vec::with_capacity(keys.len());
        let mut row_lengths = Vec::with_capacity(keys.len());
        let mut total_key_bytes = 0u64;
        for key in keys {
            let bytes = key.as_ref();
            total_key_bytes = total_key_bytes.checked_add(bytes.len() as u64)?;
            rows.push(bytes.as_ptr() as *const c_char);
            // Every row's length is passed to the C++ side so it can bound
            // string sentinels and block chains as well as fixed-width reads.
            row_lengths.push(i32::try_from(bytes.len()).ok()?);
        }
        Some(Self {
            layout,
            rows,
            row_lengths,
            total_key_bytes,
            trusted: false,
        })
    }

    /// Creates a session for rows the caller has already established are valid
    /// arrow-row encodings for `layout`.
    ///
    /// # Safety
    ///
    /// Every element of `keys` must be a valid arrow-row encoding for `layout`
    /// as produced by a matching `RowConverter` (including complete string
    /// block chains and enough bytes for every fixed-width column). This
    /// constructor skips per-row bounds checks in the C++ fast path; passing
    /// truncated or malformed rows can cause out-of-bounds reads.
    pub unsafe fn try_new_trusted(
        layout: &'a RowLayout,
        keys: &'a [impl AsRef<[u8]>],
    ) -> Option<Self> {
        if keys.is_empty() || !crate::applicable(layout) {
            return None;
        }
        i32::try_from(keys.len()).ok()?;
        let mut rows = Vec::with_capacity(keys.len());
        let mut total_key_bytes = 0u64;
        for key in keys {
            let bytes = key.as_ref();
            total_key_bytes = total_key_bytes.checked_add(bytes.len() as u64)?;
            rows.push(bytes.as_ptr() as *const c_char);
        }
        Some(Self {
            layout,
            rows,
            row_lengths: Vec::new(),
            total_key_bytes,
            trusted: true,
        })
    }

    pub fn num_rows(&self) -> usize {
        self.rows.len()
    }

    pub fn layout(&self) -> &RowLayout {
        self.layout
    }

    /// Decodes every column of the batch in one call and returns their arrow
    /// arrays, in column order. This is the path the seam uses.
    ///
    /// The string columns go through the kernel with the callbacks written in
    /// C++ (see [`crate::cxx`]); fixed-width columns such as integers and
    /// dates are decoded by the C++ side while each row is walked once.
    ///
    /// `data_types` lists every column of the grouping key in column order.
    /// Each one selects how the column is decoded: `Utf8`/`LargeUtf8`/
    /// `Binary`/`LargeBinary` for string columns, and an integer, date, time,
    /// timestamp or boolean type for the others. The arrays borrow the
    /// buffers the C++ side filled, nothing is copied.
    pub fn convert_columns(&self, data_types: &[DataType]) -> Result<Vec<ArrayRef>, SubOpError> {
        // The rows were encoded with "nulls first" sort options as far as the
        // string columns are concerned.
        if !self.layout.sort().nulls_first {
            return Err(SubOpError::UnsupportedSortOptions);
        }
        if data_types.len() != self.layout.cols().len() {
            return Err(SubOpError::UnsupportedLayout);
        }
        let kinds: Vec<crate::cxx::ColumnKind> = data_types
            .iter()
            .map(|data_type| {
                crate::cxx::column_kind(data_type).ok_or(SubOpError::UnsupportedLayout)
            })
            .collect::<Result<_, _>>()?;
        let columns = if self.trusted {
            unsafe {
                crate::cxx::extract_keys_trusted(
                    &self.rows,
                    &kinds,
                    self.layout.sort().descending,
                    self.total_key_bytes,
                )
            }
        } else {
            crate::cxx::extract_keys(
                &self.rows,
                &self.row_lengths,
                &kinds,
                self.layout.sort().descending,
            )
        }
        .map_err(SubOpError::Adapter)?;
        columns
            .into_iter()
            .zip(data_types)
            .map(|(column, data_type)| column.into_array(data_type).map_err(SubOpError::Array))
            .collect()
    }
}
