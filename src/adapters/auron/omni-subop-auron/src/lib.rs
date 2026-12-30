// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! Apache Auron adapter for the OmniSubOperator string micro-operator.
//!
//! Layer map (see `docs/微算子框架Auron适配设计方案.md`):
//!
//! * [`row_format`] - parses/validates the arrow-row layout of grouping keys;
//!   no arrow dependency, so the encoding rules can be tested on their own.
//! * [`cxx`] (feature `arrow`) - the production path: one call into the C++
//!   Auron adapter (`omni_subop_auron_extract_keys[_trusted]`), then wraps the
//!   returned buffers as Arrow arrays without copying.
//! * [`session`] (feature `arrow`) - owns one batch's row pointers, checked or
//!   trusted metadata, and calls [`session::SubOpSession::convert_columns`].
//!
//! The C++ adapter implements the kernel's accessor/sink callbacks and the
//! single-string fused decoder internally; the old Rust callback reference
//! implementation was removed in the 2026-12-21 cleanup.
//!
//! What is *not* here on purpose: the seam itself. `AggContext` lives in the
//! Auron repository and calls [`applicable`] + [`SubOpSession`] when the `subop`
//! cargo feature is on, so this crate stays a leaf with no dependency on Auron
//! internals.

pub mod row_format;

#[cfg(feature = "arrow")]
pub mod cxx;
#[cfg(feature = "arrow")]
pub mod session;

pub use row_format::{BlockedSpan, ColType, RowError, RowLayout, Sort, VarLoc, VarValue};

#[cfg(feature = "arrow")]
pub use cxx::{column_kind, ArrayBuildError, ColumnKind};
#[cfg(feature = "arrow")]
pub use session::{SubOpError, SubOpSession};

/// Whether the micro-operator can serve a grouping-key layout.
///
/// String columns are decoded through the kernel and fixed-width columns by
/// the C++ half of the adapter, so every layout with at least one column can
/// be served; whether each column's type is handled is checked per call by
/// [`column_kind`] (the caller then falls back to `RowConverter::convert_rows`,
/// which is also the fallback for every runtime error).
pub fn applicable(layout: &RowLayout) -> bool {
    !layout.is_empty()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::row_format::ColType;

    #[test]
    fn applicability_requires_a_string_column() {
        let sort = Sort {
            descending: false,
            nulls_first: true,
        };
        assert!(applicable(&RowLayout::new(vec![ColType::Var], sort)));
        assert!(applicable(&RowLayout::new(
            vec![ColType::Fixed { width: 4 }, ColType::Var],
            sort
        )));
        // Keys made of fixed-width columns only are served as well.
        assert!(applicable(&RowLayout::new(
            vec![ColType::Fixed { width: 4 }],
            sort
        )));
        assert!(!applicable(&RowLayout::new(vec![], sort)));
    }
}