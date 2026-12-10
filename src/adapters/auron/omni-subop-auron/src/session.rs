// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! One micro-operator call per string column of one arrow-row batch.
//!
//! This is the piece the Auron seam calls: it turns a batch of arrow-row keys
//! into the arrow array of one string column, or fails so the caller can fall
//! back to `RowConverter::convert_rows`.
//!
//! ```ignore
//! let Some(session) = SubOpSession::try_new(&layout, &keys) else { /* fallback */ };
//! let array = session.convert_column(0, &DataType::Utf8)?; // ArrayRef
//! ```

use std::os::raw::c_char;

use arrow_array::ArrayRef;
use arrow_schema::DataType;

use omni_subop_sys::{
    extract_strings_batch, OmniSubOpExtractStringsArgs, OMNI_SUBOP_FLAG_BLOCKED_DESCENDING,
    OMNI_SUBOP_OK,
};

use crate::accessor::Accessor;
use crate::row_format::{ColType, RowLayout};
use crate::sink::{ArrowStringSink, SinkError};

/// Why a column could not be converted; the caller logs it and falls back.
#[derive(Debug)]
pub enum SubOpError {
    /// The kernel rejected the batch (accessor error, malformed payload, sink
    /// capability mismatch, ...). Its error code is kept for the log.
    Kernel(i32),
    /// The output buffers or the kernel's emits did not add up.
    Sink(SinkError),
    /// The requested column is not a string column of this layout.
    NotAStringColumn(usize),
    /// The C++ half of the adapter rejected the batch; the status code of the
    /// C++ side is kept for the log.
    Adapter(i32),
    /// `data_types` does not list exactly the string columns of the layout,
    /// or the layout contains a column the C++ adapter cannot step over.
    UnsupportedLayout,
    /// The rows were encoded with "nulls last" sort options, which the C++
    /// half of the adapter does not read.
    UnsupportedSortOptions,
}

impl std::fmt::Display for SubOpError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            SubOpError::Kernel(code) => write!(f, "micro-operator kernel failed with code {code}"),
            SubOpError::Sink(error) => write!(f, "output assembly failed: {error}"),
            SubOpError::NotAStringColumn(col) => write!(f, "column {col} is not a string column"),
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
}

impl<'a> SubOpSession<'a> {
    /// Creates a session, or `None` when the batch is not worth converting.
    ///
    /// `keys` are the arrow-row encodings of the grouping keys; they must stay
    /// alive for as long as the session is used (the session only keeps raw
    /// pointers, exactly like the C adapters).
    pub fn try_new(layout: &'a RowLayout, keys: &'a [impl AsRef<[u8]>]) -> Option<Self> {
        if keys.is_empty() || !crate::applicable(layout) {
            return None;
        }
        Some(Self {
            layout,
            rows: keys
                .iter()
                .map(|key| key.as_ref().as_ptr() as *const c_char)
                .collect(),
        })
    }

    pub fn num_rows(&self) -> usize {
        self.rows.len()
    }

    pub fn layout(&self) -> &RowLayout {
        self.layout
    }

    /// Decodes every string column of the batch in one call and returns their
    /// arrow arrays, in column order. This is the path the seam uses.
    ///
    /// The parsing runs in the C++ half of the adapter (see [`crate::cxx`]),
    /// which drives the same kernel with callbacks compiled next to it; string
    /// columns that follow another string column are located in one walk over
    /// the rows instead of once per column.
    ///
    /// `data_types` lists the string columns in column order; each selects
    /// `Utf8`/`LargeUtf8`/`Binary`/`LargeBinary` for its column. The arrays
    /// borrow the buffers the C++ side filled, nothing is copied.
    pub fn convert_columns(&self, data_types: &[DataType]) -> Result<Vec<ArrayRef>, SubOpError> {
        // The C++ adapter reads the value sentinels the way a converter with
        // "nulls first" writes them.
        if !self.layout.sort().nulls_first {
            return Err(SubOpError::UnsupportedSortOptions);
        }
        let mut specs: Vec<i32> = Vec::with_capacity(self.layout.len());
        let mut string_types = data_types.iter();
        for col in self.layout.cols() {
            match *col {
                // A fixed-width column occupies its payload plus one sentinel.
                // A width of zero (the Null type) has no encoding of its own
                // in the column description, so it falls back.
                ColType::Fixed { width } => match i32::try_from(width) {
                    Ok(width) if width > 0 => specs.push(width),
                    _ => return Err(SubOpError::UnsupportedLayout),
                },
                ColType::Var => {
                    let wide = match string_types.next() {
                        Some(DataType::LargeUtf8 | DataType::LargeBinary) => true,
                        Some(DataType::Utf8 | DataType::Binary) => false,
                        Some(other) => {
                            return Err(SubOpError::Sink(SinkError::UnsupportedType(
                                other.clone(),
                            )))
                        }
                        None => return Err(SubOpError::UnsupportedLayout),
                    };
                    specs.push(if wide { crate::cxx::STRING64 } else { crate::cxx::STRING32 });
                }
            }
        }
        if string_types.next().is_some() {
            return Err(SubOpError::UnsupportedLayout);
        }
        let columns = crate::cxx::extract_strings(&self.rows, &specs, self.layout.sort().descending)
            .map_err(SubOpError::Adapter)?;
        columns
            .into_iter()
            .zip(data_types)
            .map(|(column, data_type)| column.into_array(data_type).map_err(SubOpError::Sink))
            .collect()
    }

    /// Runs the micro-operator for one string column and returns its arrow
    /// array. `data_type` selects `Utf8`/`LargeUtf8`/`Binary`/`LargeBinary`.
    ///
    /// This drives the kernel through the Rust callbacks ([`crate::accessor`],
    /// [`crate::sink`]); it is kept as the reference implementation that the
    /// tests and the benchmark compare against [`Self::convert_columns`].
    pub fn convert_column(
        &self,
        col: usize,
        data_type: &DataType,
    ) -> Result<ArrayRef, SubOpError> {
        if self.layout.cols().get(col) != Some(&crate::ColType::Var) {
            return Err(SubOpError::NotAStringColumn(col));
        }
        let sort = self.layout.sort();
        let mut accessor = Accessor::new(self.layout);
        let mut sink = ArrowStringSink::new(self.rows.len(), data_type).map_err(SubOpError::Sink)?;

        let mut args: OmniSubOpExtractStringsArgs = {
            // SAFETY: all fields accept the zero bit pattern; NULL callbacks are
            // the ABI's "not provided" state and every field used below is set.
            unsafe { std::mem::zeroed() }
        };
        args.rows = self.rows.as_ptr();
        args.numRows = self.rows.len() as i32;
        args.offset = col as i32; // for Auron this parameter means the column index
        args.hasNulls = 0; // nulls are reported by the accessor
        args.flags = if sort.descending {
            OMNI_SUBOP_FLAG_BLOCKED_DESCENDING
        } else {
            0
        };
        args.accessor = accessor.as_c();
        args.sink = sink.as_c();

        let (status, _counters) = extract_strings_batch(&args);
        if status != OMNI_SUBOP_OK as i32 {
            return Err(SubOpError::Kernel(status));
        }
        // The kernel has returned: it only wrote into the reserved buffers, so
        // the sink can now assemble the array.
        sink.finish(data_type).map_err(SubOpError::Sink)
    }
}