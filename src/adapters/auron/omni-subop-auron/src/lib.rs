// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! Apache Auron adapter for the OmniSubOperator string micro-operator.
//!
//! Layer map (see `docs/微算子框架Auron适配设计方案.md`):
//!
//! * [`row_format`] - parses arrow-row rows: skips the preceding key columns and
//!   locates the block-encoded payload of a string column. No arrow dependency,
//!   so the encoding rules can be tested on their own.
//! * [`accessor`] - the `extern "C"` callbacks the kernel calls back into; they
//!   turn located spans into `OmniSubOpStringRef`s.
//! * [`sink`] (feature `arrow`) - the other direction: writes the kernel's
//!   output into arrow builders.
//!
//! The callbacks also exist in C++ ([`cxx`]): `omni_subop_auron_extract_strings`
//! is compiled together with the kernel and decodes every string column of a
//! batch in one call from Rust, which is the path the seam uses
//! (`SubOpSession::convert_columns`). The Rust callbacks above are kept as the
//! reference implementation.
//!
//! What is *not* here on purpose: the seam itself. `AggContext` lives in the
//! Auron repository and only calls
//! [`applicable`] + [`accessor::Accessor`] when the `subop` cargo feature is on,
//! so this crate stays a leaf with no dependency on Auron internals.

pub mod accessor;
pub mod row_format;

// arrow glue: building the output array (sink) and driving one column end to end
// (session). Inside Auron these resolve through its own arrow-rs pin.
#[cfg(feature = "arrow")]
pub mod cxx;
#[cfg(feature = "arrow")]
pub mod session;
#[cfg(feature = "arrow")]
pub mod sink;

pub use accessor::Accessor;
pub use row_format::{BlockedSpan, ColType, RowError, RowLayout, Sort, VarLoc, VarValue};

#[cfg(feature = "arrow")]
pub use session::{SubOpError, SubOpSession};
#[cfg(feature = "arrow")]
pub use sink::{ArrowStringSink, SinkError};

/// Whether the micro-operator can serve a grouping-key layout.
///
/// The kernel handles string columns; a layout with no variable-length column
/// has nothing to accelerate, and the caller must fall back to
/// `RowConverter::convert_rows` (which is also the fallback for every runtime
/// error).
pub fn applicable(layout: &RowLayout) -> bool {
    layout.first_var_column().is_some()
}

/// Re-exported so the seam does not have to depend on the FFI crate directly.
pub use omni_subop_sys::{
    OmniSubOpExtractStringsArgs, OmniSubOpExtractStringsResult, OmniSubOpStringRef,
    OMNI_SUBOP_OK,
};

/// Convenience wrapper mirroring the C entry point (see
/// [`omni_subop_sys::extract_strings_batch`]).
pub fn extract_strings_batch(
    args: &OmniSubOpExtractStringsArgs,
) -> (i32, OmniSubOpExtractStringsResult) {
    omni_subop_sys::extract_strings_batch(args)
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
        assert!(!applicable(&RowLayout::new(
            vec![ColType::Fixed { width: 4 }],
            sort
        )));
    }
}