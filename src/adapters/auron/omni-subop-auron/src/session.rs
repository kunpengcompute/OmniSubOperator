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
use crate::row_format::RowLayout;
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
}

impl std::fmt::Display for SubOpError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            SubOpError::Kernel(code) => write!(f, "micro-operator kernel failed with code {code}"),
            SubOpError::Sink(error) => write!(f, "output assembly failed: {error}"),
            SubOpError::NotAStringColumn(col) => write!(f, "column {col} is not a string column"),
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

    /// Runs the micro-operator for one string column and returns its arrow
    /// array. `data_type` selects `Utf8`/`LargeUtf8`/`Binary`/`LargeBinary`.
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