// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//! arrow-row (Apache Auron) row layout parsing.
//!
//! An arrow-row row is the concatenation of the encoded fields of one sort key:
//! fixed-width fields occupy `1 + width` bytes, variable-length fields occupy a
//! sentinel byte followed by a self-delimiting block chain (see
//! `arrow-row/src/variable.rs`). Locating column `C` therefore means walking
//! columns `0..C`, and every step is bounded by the encoding itself - which is
//! what lets the adapter work from a bare row pointer, exactly like the C
//! adapters do.
//!
//! The parser is deliberately free of arrow types so it can be unit tested
//! without building the arrow crates; `RowLayout::from_fields` (behind the
//! `arrow` feature) maps `DataType`s onto [`ColType`].

use std::fmt::{Display, Formatter};

/// Upper bound of bytes one column lookup may touch. Row encodings are far
/// smaller in practice; the cap only turns a corrupt row into an error instead
/// of a runaway scan.
pub const MAX_COLUMN_SCAN_BYTES: usize = 1 << 20;

/// arrow-row sentinels (see `arrow-row/src/{variable,fixed}.rs`).
const EMPTY_SENTINEL: u8 = 1;
const NON_EMPTY_SENTINEL: u8 = 2;
const BLOCK_CONTINUATION: u8 = 0xFF;
const MINI_BLOCK_SIZE: usize = 8;
const MINI_BLOCK_COUNT: usize = 4;
const BLOCK_SIZE: usize = 32;

/// Sort options of the row converter that produced the rows, as far as the
/// encoding cares: `descending` inverts the payload bytes, `nulls_first` decides
/// the NULL sentinel value.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Sort {
    pub descending: bool,
    pub nulls_first: bool,
}

impl Sort {
    /// The NULL sentinel is *not* inverted for descending sort options.
    fn null_sentinel(self) -> u8 {
        if self.nulls_first {
            0
        } else {
            BLOCK_CONTINUATION
        }
    }

    fn invert(self, byte: u8) -> u8 {
        if self.descending {
            !byte
        } else {
            byte
        }
    }
}

/// Encoding of one column of the sort key.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ColType {
    /// Primitive / boolean / fixed-size-binary: `1` sentinel byte plus a
    /// fixed-width payload.
    Fixed { width: u32 },
    /// `Utf8` / `LargeUtf8` / `Binary` / `LargeBinary`.
    Var,
}

impl ColType {
    /// Total encoded length of a fixed-width column.
    pub fn encoded_len(self) -> Option<usize> {
        match self {
            ColType::Fixed { width } => Some(1 + width as usize),
            ColType::Var => None,
        }
    }
}

/// Errors raised while locating a column inside a row.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RowError {
    /// The requested column does not exist in the layout.
    NoSuchColumn(usize),
    /// The layout has no string column at that position.
    NotAVarColumn(usize),
    /// The layout was built for a schema the adapter does not support.
    UnsupportedColumnType(usize),
    /// The row encoding does not terminate inside the scan budget, i.e. it is
    /// not a valid arrow-row encoding.
    InvalidEncoding,
}

impl Display for RowError {
    fn fmt(&self, f: &mut Formatter<'_>) -> std::fmt::Result {
        match self {
            RowError::NoSuchColumn(index) => write!(f, "no column {index} in the row layout"),
            RowError::NotAVarColumn(index) => {
                write!(f, "column {index} is not a variable-length column")
            }
            RowError::UnsupportedColumnType(index) => {
                write!(f, "column {index} has an unsupported type")
            }
            RowError::InvalidEncoding => write!(f, "row is not a valid arrow-row encoding"),
        }
    }
}

impl std::error::Error for RowError {}

/// Location and sizes of one non-empty string value inside a row.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VarLoc {
    /// First byte of the block-encoded payload (the sentinel is *not* included),
    /// i.e. what `OmniSubOpStringRef::data` must point at.
    pub payload: *const u8,
    /// Encoded payload length in bytes including the block tokens
    /// (`padded_length(decoded_len) - 1`).
    pub storage_size: u32,
    /// Decoded length in bytes, i.e. `OmniSubOpStringRef::size`.
    pub decoded_len: u32,
}

// The pointer is only ever dereferenced by the caller, which guarantees the row
// outlives the call; comparing locations is still useful in tests.
impl PartialOrd for VarLoc {
    fn partial_cmp(&self, other: &Self) -> Option<std::cmp::Ordering> {
        Some(self.cmp(other))
    }
}

impl Ord for VarLoc {
    fn cmp(&self, other: &Self) -> std::cmp::Ordering {
        // Compare every field, so `cmp == Equal` is equivalent to the derived
        // `PartialEq` (comparing only the pointer would violate the Ord
        // contract for two locations that share a payload but differ in size).
        (self.payload as usize, self.storage_size, self.decoded_len).cmp(&(
            other.payload as usize,
            other.storage_size,
            other.decoded_len,
        ))
    }
}

/// What one string column holds in one row.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum VarValue {
    Null,
    Empty,
    Value(VarLoc),
}

/// Column layout of one arrow-row encoder (one `RowConverter`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RowLayout {
    cols: Vec<ColType>,
    sort: Sort,
}

impl RowLayout {
    /// Builds a layout; the caller must have checked that every column is a
    /// supported type (see [`RowLayout::is_supported`]).
    pub fn new(cols: Vec<ColType>, sort: Sort) -> Self {
        Self { cols, sort }
    }

    pub fn sort(&self) -> Sort {
        self.sort
    }

    pub fn cols(&self) -> &[ColType] {
        &self.cols
    }

    pub fn len(&self) -> usize {
        self.cols.len()
    }

    pub fn is_empty(&self) -> bool {
        self.cols.is_empty()
    }

    /// Position of the first string column, if any.
    pub fn first_var_column(&self) -> Option<usize> {
        self.cols.iter().position(|col| *col == ColType::Var)
    }

    /// Byte offset of `col` inside a row, skipping the preceding columns.
    ///
    /// # Safety
    ///
    /// `row` must point at a valid arrow-row encoding of at least `col + 1`
    /// columns produced with this layout's sort options.
#[inline]
    pub unsafe fn column_offset(&self, row: *const u8, col: usize) -> Result<usize, RowError> {
        if col >= self.cols.len() {
            return Err(RowError::NoSuchColumn(col));
        }
        let mut pos = 0usize;
        for index in 0..col {
            pos += match self.cols[index] {
                ColType::Fixed { .. } => self.cols[index]
                    .encoded_len()
                    .ok_or(RowError::UnsupportedColumnType(index))?,
                ColType::Var => unsafe { self.var_span(row, pos)? },
            };
        }
        Ok(pos)
    }

    /// Resolves one variable-length column of one row.
    ///
    /// # Safety
    ///
    /// Same contract as [`RowLayout::column_offset`]; additionally `col` must
    /// be a [`ColType::Var`] column.
#[inline]
    pub unsafe fn var_value(&self, row: *const u8, col: usize) -> Result<VarValue, RowError> {
        if col >= self.cols.len() {
            return Err(RowError::NoSuchColumn(col));
        }
        if self.cols[col] != ColType::Var {
            return Err(RowError::NotAVarColumn(col));
        }
        let pos = unsafe { self.column_offset(row, col)? };
        // SAFETY: the caller guarantees `row` points at a valid encoding, and
        // `pos` is inside it (the walk above stayed within the encoding).
        let sentinel = unsafe { *row.add(pos) };
        if sentinel == self.sort.null_sentinel() {
            return Ok(VarValue::Null);
        }
        if sentinel == self.sort.invert(EMPTY_SENTINEL) {
            return Ok(VarValue::Empty);
        }
        if sentinel != self.sort.invert(NON_EMPTY_SENTINEL) {
            return Err(RowError::InvalidEncoding);
        }
        let payload = unsafe { row.add(pos + 1) };
        let span = unsafe { blocked_span(payload, self.sort.descending)? };
        Ok(VarValue::Value(VarLoc {
            payload,
            storage_size: span.encoded_len as u32,
            decoded_len: span.decoded_len as u32,
        }))
    }

    /// Whether the string column `col` of `row` is NULL.
    ///
    /// Same result and error cases as [`Self::var_value`] returning
    /// [`VarValue::Null`], but it stops at the value sentinel and never walks
    /// the block chain: the null check does not need the payload length, and
    /// walking the chain here would be a third scan of every string on top of
    /// the classification and the copy.
    ///
    /// # Safety
    ///
    /// Same contract as [`Self::column_offset`]; additionally `col` must be
    /// a [`ColType::Var`] column.
#[inline]
    pub unsafe fn var_is_null(&self, row: *const u8, col: usize) -> Result<bool, RowError> {
        if col >= self.cols.len() {
            return Err(RowError::NoSuchColumn(col));
        }
        if self.cols[col] != ColType::Var {
            return Err(RowError::NotAVarColumn(col));
        }
        let pos = unsafe { self.column_offset(row, col)? };
        // SAFETY: the caller guarantees `row` points at a valid encoding, and
        // `pos` is inside it (the walk above stayed within the encoding).
        let sentinel = unsafe { *row.add(pos) };
        if sentinel == self.sort.null_sentinel() {
            return Ok(true);
        }
        if sentinel != self.sort.invert(EMPTY_SENTINEL)
            && sentinel != self.sort.invert(NON_EMPTY_SENTINEL)
        {
            return Err(RowError::InvalidEncoding);
        }
        Ok(false)
    }

    /// Total encoded length of one variable-length column (sentinel included),
    /// used when skipping it.
    ///
    /// # Safety
    ///
    /// See [`RowLayout::column_offset`].
#[inline]
    unsafe fn var_span(&self, row: *const u8, pos: usize) -> Result<usize, RowError> {
        let sentinel = unsafe { *row.add(pos) };
        if sentinel == self.sort.null_sentinel()
            || sentinel == self.sort.invert(EMPTY_SENTINEL)
        {
            return Ok(1);
        }
        if sentinel != self.sort.invert(NON_EMPTY_SENTINEL) {
            return Err(RowError::InvalidEncoding);
        }
        let payload = unsafe { row.add(pos + 1) };
        let span = unsafe { blocked_span(payload, self.sort.descending)? };
        Ok(1 + span.encoded_len)
    }
}

/// Sizes of a block-encoded payload.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BlockedSpan {
    /// Encoded length in bytes, tokens included.
    pub encoded_len: usize,
    /// Decoded length in bytes.
    pub decoded_len: usize,
}

/// Walks the block chain of a non-empty variable-length payload.
///
/// `payload` points at the first block byte (the sentinel has been consumed).
/// The chain is self-delimiting: every block ends with a token that either
/// continues the chain (`0xFF`, or `0x00` for descending) or gives the number of
/// valid bytes of that (final) block.
///
/// # Safety
///
/// `payload` must point at the payload of a non-empty variable-length value of a
/// valid arrow-row encoding.
#[inline]
pub unsafe fn blocked_span(payload: *const u8, descending: bool) -> Result<BlockedSpan, RowError> {
    let continuation = if descending {
        !BLOCK_CONTINUATION
    } else {
        BLOCK_CONTINUATION
    };
    let block_len = |token: u8| -> usize {
        if descending {
            (!token) as usize
        } else {
            token as usize
        }
    };

    let mut pos = 0usize;
    let mut decoded = 0usize;
    for _ in 0..MINI_BLOCK_COUNT {
        if pos + MINI_BLOCK_SIZE + 1 > MAX_COLUMN_SCAN_BYTES {
            return Err(RowError::InvalidEncoding);
        }
        // SAFETY: inside the payload of a valid encoding (see the contract).
        let token = unsafe { *payload.add(pos + MINI_BLOCK_SIZE) };
        if token != continuation {
            let valid = block_len(token);
            if valid > MINI_BLOCK_SIZE {
                return Err(RowError::InvalidEncoding);
            }
            return Ok(BlockedSpan {
                encoded_len: pos + MINI_BLOCK_SIZE + 1,
                decoded_len: decoded + valid,
            });
        }
        decoded += MINI_BLOCK_SIZE;
        pos += MINI_BLOCK_SIZE + 1;
    }
    loop {
        if pos + BLOCK_SIZE + 1 > MAX_COLUMN_SCAN_BYTES {
            return Err(RowError::InvalidEncoding);
        }
        // SAFETY: as above.
        let token = unsafe { *payload.add(pos + BLOCK_SIZE) };
        if token != continuation {
            let valid = block_len(token);
            if valid > BLOCK_SIZE {
                return Err(RowError::InvalidEncoding);
            }
            return Ok(BlockedSpan {
                encoded_len: pos + BLOCK_SIZE + 1,
                decoded_len: decoded + valid,
            });
        }
        decoded += BLOCK_SIZE;
        pos += BLOCK_SIZE + 1;
    }
}

/// Encoded length of a value of `decoded_len` bytes, mimicking arrow-rs
/// `variable::padded_length` (sentinel excluded). Useful for validating the
/// parser against the writer formula in tests.
pub fn padded_payload_len(decoded_len: usize) -> usize {
    if decoded_len <= BLOCK_SIZE {
        1 + decoded_len.div_ceil(MINI_BLOCK_SIZE) * (MINI_BLOCK_SIZE + 1) - 1
    } else {
        MINI_BLOCK_COUNT + decoded_len.div_ceil(BLOCK_SIZE) * (BLOCK_SIZE + 1) - 1
    }
}

#[cfg(feature = "arrow")]
impl From<arrow_schema::SortOptions> for Sort {
    fn from(options: arrow_schema::SortOptions) -> Self {
        Self {
            descending: options.descending,
            nulls_first: options.nulls_first,
        }
    }
}

#[cfg(feature = "arrow")]
impl RowLayout {
    /// Maps a list of arrow data types onto a layout.
    ///
    /// Only the types the micro-operator can serve are accepted; anything else
    /// makes the caller fall back to `RowConverter::convert_rows`.
    pub fn from_fields(
        fields: impl IntoIterator<Item = arrow_schema::DataType>,
        sort: Sort,
    ) -> Result<Self, RowError> {
        let mut cols = Vec::new();
        for (index, data_type) in fields.into_iter().enumerate() {
            cols.push(col_type(&data_type).ok_or(RowError::UnsupportedColumnType(index))?);
        }
        Ok(Self::new(cols, sort))
    }
}

/// Encoding used for one arrow data type, or `None` when the adapter does not
/// support it.
#[cfg(feature = "arrow")]
pub fn col_type(data_type: &arrow_schema::DataType) -> Option<ColType> {
    use arrow_schema::DataType;
    match data_type {
        // A NULL-typed column still occupies its one-byte sentinel.
        DataType::Null => Some(ColType::Fixed { width: 0 }),
        DataType::Utf8 | DataType::LargeUtf8 | DataType::Binary | DataType::LargeBinary => {
            Some(ColType::Var)
        }
        DataType::Boolean => Some(ColType::Fixed { width: 1 }),
        DataType::FixedSizeBinary(size) => Some(ColType::Fixed {
            width: *size as u32,
        }),
        other => other
            .primitive_width()
            .map(|width| ColType::Fixed {
                width: width as u32,
            }),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Encodes one variable-length row the way arrow-row does, sentinel first.
    fn encode_var(value: Option<&[u8]>, sort: Sort) -> Vec<u8> {
        let mut out = Vec::new();
        let Some(value) = value else {
            out.push(sort.null_sentinel());
            return out;
        };
        if value.is_empty() {
            out.push(sort.invert(EMPTY_SENTINEL));
            return out;
        }
        out.push(sort.invert(NON_EMPTY_SENTINEL));
        let mut append = |data: &[u8], block: usize, token: u8| {
            out.extend_from_slice(data);
            out.extend(std::iter::repeat_n(0u8, block - data.len()));
            out.push(token);
        };
        if value.len() <= BLOCK_SIZE {
            let mut off = 0;
            while off < value.len() {
                let avail = std::cmp::min(MINI_BLOCK_SIZE, value.len() - off);
                let last = off + avail >= value.len();
                append(&value[off..off + avail], MINI_BLOCK_SIZE, if last {
                    avail as u8
                } else {
                    BLOCK_CONTINUATION
                });
                off += avail;
            }
        } else {
            for block in 0..MINI_BLOCK_COUNT {
                append(
                    &value[block * MINI_BLOCK_SIZE..(block + 1) * MINI_BLOCK_SIZE],
                    MINI_BLOCK_SIZE,
                    BLOCK_CONTINUATION,
                );
            }
            let mut off = BLOCK_SIZE;
            while off < value.len() {
                let avail = std::cmp::min(BLOCK_SIZE, value.len() - off);
                let last = off + avail >= value.len();
                append(&value[off..off + avail], BLOCK_SIZE, if last {
                    avail as u8
                } else {
                    BLOCK_CONTINUATION
                });
                off += avail;
            }
        }
        if sort.descending {
            // The sentinel is inverted at write time together with the payload.
            let len = out.len();
            let inverted: Vec<u8> = out[1..len].iter().map(|b| !b).collect();
            out[1..].copy_from_slice(&inverted);
        }
        out
    }

    fn parse(layout: &RowLayout, row: &[u8], col: usize) -> VarValue {
        unsafe { layout.var_value(row.as_ptr(), col).expect("valid row") }
    }

    fn decoded(layout: &RowLayout, value: VarValue) -> Vec<u8> {
        match value {
            VarValue::Null => Vec::new(),
            VarValue::Empty => Vec::new(),
            VarValue::Value(loc) => {
                // Decode through the same rules the kernel uses, so the test
                // proves the located span really is the payload.
                let span = unsafe { blocked_span(loc.payload, layout.sort().descending) }
                    .expect("valid payload");
                assert_eq!(span.encoded_len as u32, loc.storage_size);
                assert_eq!(span.decoded_len as u32, loc.decoded_len);
                let mut out = Vec::with_capacity(span.decoded_len);
                unsafe { copy_blocks(loc.payload, span, layout.sort().descending, &mut out) };
                out
            }
        }
    }

    /// Straightforward block-chain copy; the kernel has the optimized version.
    unsafe fn copy_blocks(
        payload: *const u8,
        span: BlockedSpan,
        descending: bool,
        out: &mut Vec<u8>,
    ) {
        let continuation = if descending {
            !BLOCK_CONTINUATION
        } else {
            BLOCK_CONTINUATION
        };
        let block_len = |token: u8| -> usize {
            if descending {
                (!token) as usize
            } else {
                token as usize
            }
        };
        let mut pos = 0;
        let mut copied = 0;
        let mut block = MINI_BLOCK_SIZE;
        let mut mini_left = MINI_BLOCK_COUNT;
        loop {
            let token = unsafe { *payload.add(pos + block) };
            let valid = if token == continuation {
                block
            } else {
                block_len(token)
            };
            for k in 0..valid {
                let byte = unsafe { *payload.add(pos + k) };
                out.push(if descending { !byte } else { byte });
            }
            copied += valid;
            pos += block + 1;
            if token != continuation {
                break;
            }
            if block == MINI_BLOCK_SIZE && mini_left > 0 {
                mini_left -= 1;
                if mini_left == 0 {
                    block = BLOCK_SIZE;
                }
            }
        }
        assert_eq!(copied, span.decoded_len);
        assert_eq!(pos, span.encoded_len);
    }

    const EXPECTED_SIZES: [usize; 12] = [1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 100];

    #[test]
    fn variable_column_round_trips() {
        for descending in [false, true] {
            for nulls_first in [true, false] {
                let sort = Sort {
                    descending,
                    nulls_first,
                };
                let layout = RowLayout::new(vec![ColType::Var], sort);
                let values: Vec<Vec<u8>> = EXPECTED_SIZES
                    .iter()
                    .map(|len| (0..*len).map(|i| b'a' + (i % 26) as u8).collect())
                    .collect();
                for value in &values {
                    let row = encode_var(Some(value), sort);
                    let parsed = parse(&layout, &row, 0);
                    assert_eq!(
                        decoded(&layout, parsed),
                        *value,
                        "descending={descending} nulls_first={nulls_first} len={}",
                        value.len()
                    );
                    // storageSize must match arrow's padded_length formula.
                    if let VarValue::Value(loc) = parsed {
                        assert_eq!(loc.storage_size as usize, padded_payload_len(value.len()));
                    }
                }
            }
        }
    }

    #[test]
    fn null_and_empty_are_distinguished() {
        for descending in [false, true] {
            for nulls_first in [true, false] {
                let sort = Sort {
                    descending,
                    nulls_first,
                };
                let layout = RowLayout::new(vec![ColType::Var], sort);
                assert_eq!(parse(&layout, &encode_var(None, sort), 0), VarValue::Null);
                assert_eq!(
                    parse(&layout, &encode_var(Some(b""), sort), 0),
                    VarValue::Empty
                );
            }
        }
    }

    #[test]
    fn null_check_agrees_with_the_full_parse() {
        let long = vec![b'x'; 100];
        for descending in [false, true] {
            for nulls_first in [true, false] {
                let sort = Sort {
                    descending,
                    nulls_first,
                };
                let layout = RowLayout::new(vec![ColType::Var], sort);
                for value in [None, Some(b"".to_vec()), Some(b"a".to_vec()), Some(long.clone())] {
                    let row = encode_var(value.as_deref(), sort);
                    let expected = parse(&layout, &row, 0) == VarValue::Null;
                    // SAFETY: `row` is a valid encoding of this layout.
                    let actual = unsafe { layout.var_is_null(row.as_ptr(), 0) };
                    assert_eq!(actual, Ok(expected), "{sort:?}, {value:?}");
                }
            }
        }

        let sort = Sort {
            descending: false,
            nulls_first: true,
        };
        let layout = RowLayout::new(vec![ColType::Var, ColType::Fixed { width: 8 }], sort);
        let row = encode_var(Some(b"a"), sort);
        // Same errors as `var_value`: the column must exist and be a string.
        // SAFETY: `row` is a valid encoding of the first column.
        unsafe {
            assert_eq!(layout.var_is_null(row.as_ptr(), 1), Err(RowError::NotAVarColumn(1)));
            assert_eq!(layout.var_is_null(row.as_ptr(), 2), Err(RowError::NoSuchColumn(2)));
        }
    }

    #[test]
    fn preceding_columns_are_skipped() {
        let sort = Sort {
            descending: false,
            nulls_first: true,
        };
        // int32 (5 bytes) | string | int64 (9 bytes) | string
        let layout = RowLayout::new(
            vec![
                ColType::Fixed { width: 4 },
                ColType::Var,
                ColType::Fixed { width: 8 },
                ColType::Var,
            ],
            sort,
        );
        let first = encode_var(Some(b"first"), sort);
        let second = encode_var(Some(b"second-string-longer-than-32-bytes-xx"), sort);
        let mut row = Vec::new();
        row.push(1u8); // int32 sentinel: valid
        row.extend_from_slice(&[0, 0, 0, 7]); // big-endian 7
        row.extend_from_slice(&first);
        row.push(1u8); // int64 sentinel
        row.extend_from_slice(&[0u8; 8]);
        row.extend_from_slice(&second);

        assert_eq!(decoded(&layout, parse(&layout, &row, 1)), b"first");
        assert_eq!(
            decoded(&layout, parse(&layout, &row, 3)),
            b"second-string-longer-than-32-bytes-xx"
        );
        // NULL in the first string column must not disturb the second one.
        let mut nulled = Vec::new();
        nulled.push(1u8);
        nulled.extend_from_slice(&[0, 0, 0, 7]);
        nulled.extend_from_slice(&encode_var(None, sort));
        nulled.push(1u8);
        nulled.extend_from_slice(&[0u8; 8]);
        nulled.extend_from_slice(&second);
        assert_eq!(parse(&layout, &nulled, 1), VarValue::Null);
        assert_eq!(
            decoded(&layout, parse(&layout, &nulled, 3)),
            b"second-string-longer-than-32-bytes-xx"
        );
    }

    #[test]
    fn fixed_only_layout_has_no_var_column() {
        let layout = RowLayout::new(
            vec![ColType::Fixed { width: 4 }, ColType::Fixed { width: 8 }],
            Sort {
                descending: false,
                nulls_first: true,
            },
        );
        assert_eq!(layout.first_var_column(), None);
        let row = [1u8, 0, 0, 0, 7, 1u8, 0, 0, 0, 0, 0, 0, 0, 42];
        unsafe {
            assert_eq!(layout.column_offset(row.as_ptr(), 0).unwrap(), 0);
            assert_eq!(layout.column_offset(row.as_ptr(), 1).unwrap(), 5);
        }
    }

    #[test]
    fn var_loc_order_agrees_with_equality() {
        let payload = [0u8; 8];
        let a = VarLoc {
            payload: payload.as_ptr(),
            storage_size: 9,
            decoded_len: 1,
        };
        let b = VarLoc {
            payload: payload.as_ptr(),
            storage_size: 18,
            decoded_len: 9,
        };
        // Same payload pointer, different sizes: not equal, so Ord must not
        // report Equal either (the contract required by Rust's Ord trait).
        assert_ne!(a, b);
        assert_ne!(a.cmp(&b), std::cmp::Ordering::Equal);
        assert_eq!(a.cmp(&a), std::cmp::Ordering::Equal);
    }

    #[test]
    fn padded_payload_len_matches_arrow() {
        // arrow-rs padded_length(len) - 1: the sentinel is not part of the payload.
        assert_eq!(padded_payload_len(1), 9);
        assert_eq!(padded_payload_len(8), 9);
        assert_eq!(padded_payload_len(9), 18);
        assert_eq!(padded_payload_len(16), 18);
        assert_eq!(padded_payload_len(32), 36);
        assert_eq!(padded_payload_len(33), 69);
        assert_eq!(padded_payload_len(64), 69);
        assert_eq!(padded_payload_len(65), 102);
    }
}