// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//!
//! Acceptance tests of the C++ half of the Auron adapter for grouping keys
//! with fixed-width columns. Every supported type is encoded by arrow's own
//! `RowConverter`, decoded again through `SubOpSession::convert_columns`, and
//! compared with the array we started from.

#![cfg(feature = "arrow")]

use std::sync::Arc;

use arrow_array::{
    Array, ArrayRef, ArrowPrimitiveType, BooleanArray, LargeStringArray, PrimitiveArray,
    StringArray,
};
use arrow_row::{RowConverter, SortField};
use arrow_schema::{DataType, SortOptions};

use omni_subop_auron::row_format::{RowLayout, Sort};
use omni_subop_auron::SubOpSession;

fn sort_options(descending: bool) -> SortOptions {
    SortOptions {
        descending,
        nulls_first: true,
    }
}

fn encode_rows(columns: &[ArrayRef], sort: SortOptions) -> Vec<Vec<u8>> {
    let fields: Vec<SortField> = columns
        .iter()
        .map(|column| SortField::new_with_options(column.data_type().clone(), sort))
        .collect();
    let converter = RowConverter::new(fields).expect("row converter");
    let rows = converter.convert_columns(columns).expect("convert columns");
    rows.iter().map(|row| row.as_ref().to_vec()).collect()
}

/// The rows are leaked so that the session, which only borrows them, can be
/// returned from this helper; a test never needs them back.
fn session_for(columns: &[ArrayRef], sort: SortOptions) -> SubOpSession<'static> {
    let rows: &'static [Vec<u8>] = Box::leak(encode_rows(columns, sort).into_boxed_slice());
    let layout: &'static RowLayout = Box::leak(
        RowLayout::from_fields(
            columns.iter().map(|column| column.data_type().clone()),
            Sort::from(sort),
        )
        .expect("layout")
        .into(),
    );
    SubOpSession::try_new(layout, rows).expect("applicable")
}

fn primitive<T: ArrowPrimitiveType>(values: Vec<Option<T::Native>>) -> ArrayRef {
    Arc::new(PrimitiveArray::<T>::from_iter(values))
}

fn string_column(values: Vec<Option<String>>) -> ArrayRef {
    let borrowed: Vec<Option<&str>> = values.iter().map(|value| value.as_deref()).collect();
    Arc::new(StringArray::from(borrowed))
}

/// Compares two arrays of the same type value by value. Null values are only
/// compared as nulls: their bytes are undefined on both sides.
fn assert_same(actual: &ArrayRef, expected: &ArrayRef) {
    assert_eq!(actual.data_type(), expected.data_type());
    assert_eq!(actual.len(), expected.len(), "length");
    macro_rules! compare {
        ($array:ty) => {{
            if let Some(a) = actual.as_any().downcast_ref::<$array>() {
                let e = expected.as_any().downcast_ref::<$array>().expect("array type");
                for index in 0..a.len() {
                    assert_eq!(a.is_null(index), e.is_null(index), "null at row {index}");
                    if !a.is_null(index) {
                        assert_eq!(a.value(index), e.value(index), "value at row {index}");
                    }
                }
                return;
            }
        }};
    }
    compare!(StringArray);
    compare!(LargeStringArray);
    compare!(BooleanArray);
    compare!(PrimitiveArray<arrow_array::types::Int8Type>);
    compare!(PrimitiveArray<arrow_array::types::Int16Type>);
    compare!(PrimitiveArray<arrow_array::types::Int32Type>);
    compare!(PrimitiveArray<arrow_array::types::Int64Type>);
    compare!(PrimitiveArray<arrow_array::types::UInt8Type>);
    compare!(PrimitiveArray<arrow_array::types::UInt16Type>);
    compare!(PrimitiveArray<arrow_array::types::UInt32Type>);
    compare!(PrimitiveArray<arrow_array::types::UInt64Type>);
    compare!(PrimitiveArray<arrow_array::types::Date32Type>);
    compare!(PrimitiveArray<arrow_array::types::Date64Type>);
    compare!(PrimitiveArray<arrow_array::types::Time32SecondType>);
    compare!(PrimitiveArray<arrow_array::types::Time32MillisecondType>);
    compare!(PrimitiveArray<arrow_array::types::Time64MicrosecondType>);
    compare!(PrimitiveArray<arrow_array::types::Time64NanosecondType>);
    compare!(PrimitiveArray<arrow_array::types::TimestampSecondType>);
    compare!(PrimitiveArray<arrow_array::types::TimestampMicrosecondType>);
    compare!(PrimitiveArray<arrow_array::types::DurationSecondType>);
    panic!("unexpected array type {:?}", actual.data_type());
}

fn round_trip(columns: Vec<ArrayRef>, descending: bool) {
    let data_types: Vec<DataType> = columns.iter().map(|column| column.data_type().clone()).collect();
    let session = session_for(&columns, sort_options(descending));
    let actual = session.convert_columns(&data_types).expect("convert columns");
    assert_eq!(actual.len(), columns.len());
    for (actual, expected) in actual.iter().zip(&columns) {
        assert_same(actual, expected);
    }
}

fn round_trip_both_orders(columns: Vec<ArrayRef>) {
    round_trip(columns.clone(), false);
    round_trip(columns, true);
}

#[test]
fn integer_types_round_trip() {
    use arrow_array::types::*;
    let cases: Vec<ArrayRef> = vec![
        primitive::<Int8Type>(vec![Some(i8::MIN), Some(i8::MAX), Some(0), Some(-1), None, Some(1)]),
        primitive::<Int16Type>(vec![Some(i16::MIN), Some(i16::MAX), Some(0), Some(-1), None, Some(1)]),
        primitive::<Int32Type>(vec![Some(i32::MIN), Some(i32::MAX), Some(0), Some(-1), None, Some(1)]),
        primitive::<Int64Type>(vec![Some(i64::MIN), Some(i64::MAX), Some(0), Some(-1), None, Some(1)]),
        primitive::<UInt8Type>(vec![Some(u8::MIN), Some(u8::MAX), Some(1), None]),
        primitive::<UInt16Type>(vec![Some(u16::MIN), Some(u16::MAX), Some(1), None]),
        primitive::<UInt32Type>(vec![Some(u32::MIN), Some(u32::MAX), Some(1), None]),
        primitive::<UInt64Type>(vec![Some(u64::MIN), Some(u64::MAX), Some(1), None]),
    ];
    for case in cases {
        round_trip_both_orders(vec![case]);
    }
}

#[test]
fn date_time_and_timestamp_types_round_trip() {
    use arrow_array::types::*;
    let cases: Vec<ArrayRef> = vec![
        primitive::<Date32Type>(vec![Some(0), Some(-1), Some(i32::MIN), Some(i32::MAX), None]),
        primitive::<Date64Type>(vec![Some(0), Some(-1), Some(i64::MAX), None]),
        primitive::<Time32SecondType>(vec![Some(0), Some(86_399), Some(-1), None]),
        primitive::<Time32MillisecondType>(vec![Some(0), Some(86_399_999), None]),
        primitive::<Time64MicrosecondType>(vec![Some(0), Some(86_399_999_999), Some(-1), None]),
        primitive::<Time64NanosecondType>(vec![Some(0), Some(86_399_999_999_999), None]),
        primitive::<TimestampSecondType>(vec![Some(0), Some(1_700_000_000), Some(-1), None]),
        primitive::<TimestampMicrosecondType>(vec![Some(0), Some(1_700_000_000_000_000), None]),
        primitive::<DurationSecondType>(vec![Some(0), Some(-1), None]),
    ];
    for case in cases {
        round_trip_both_orders(vec![case]);
    }
}

#[test]
fn booleans_round_trip() {
    let values: Vec<Option<bool>> = (0..70)
        .map(|i| match i % 3 {
            0 => Some(true),
            1 => Some(false),
            _ => None,
        })
        .collect();
    // More than 64 rows, so the bitmap has a second word.
    round_trip_both_orders(vec![Arc::new(BooleanArray::from(values))]);
}

#[test]
fn mixed_key_round_trips() {
    // Strings between fixed-width columns: the position of every later
    // column depends on the lengths of the strings in front of it.
    let strings: Vec<Option<String>> = (0..40)
        .map(|i| match i % 5 {
            0 => None,
            1 => Some(String::new()),
            _ => Some("s".repeat(i % 30)),
        })
        .collect();
    let columns = vec![
        string_column(strings.clone()),
        primitive::<arrow_array::types::Int64Type>((0..40).map(|i| Some(i as i64 - 20)).collect()),
        string_column(strings.clone()),
        Arc::new(BooleanArray::from((0..40).map(|i| i % 7 != 0).collect::<Vec<bool>>())),
        primitive::<arrow_array::types::Date32Type>((0..40).map(|i| Some(i as i32 * 31)).collect()),
        string_column(strings),
    ];
    round_trip_both_orders(columns);
}

#[test]
fn key_without_string_columns_round_trips() {
    let columns = vec![
        primitive::<arrow_array::types::Int64Type>((0..100).map(|i| Some(i as i64)).collect()),
        primitive::<arrow_array::types::Date32Type>((0..100).map(|i| (i % 11 != 0).then_some(i as i32)).collect()),
        Arc::new(BooleanArray::from((0..100).map(|i| i % 3 == 0).collect::<Vec<bool>>())),
    ];
    round_trip_both_orders(columns);
}

#[test]
fn random_keys_match_arrow() {
    /// Deterministic generator, so a failure can be reproduced.
    struct Lcg(u64);
    impl Lcg {
        fn next(&mut self) -> u64 {
            self.0 = self.0.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            self.0
        }
    }
    let mut rng = Lcg(0x5EED_2026);
    let count = 3000;
    let columns = vec![
        string_column((0..count)
            .map(|_| {
                let keep = rng.next() % 7 != 0;
                let value = rng.next() % (1u64 << 40);
                keep.then(|| format!("{value:x}"))
            })
            .collect()),
        primitive::<arrow_array::types::Int64Type>((0..count).map(|_| (rng.next() % 13 != 0).then_some(rng.next() as i64)).collect()),
        primitive::<arrow_array::types::UInt32Type>((0..count).map(|_| Some(rng.next() as u32)).collect()),
        primitive::<arrow_array::types::Date32Type>(
            (0..count).map(|_| (rng.next() % 5 != 0).then_some((rng.next() % 100_000) as i32)).collect(),
        ),
        Arc::new(BooleanArray::from((0..count).map(|_| rng.next() % 2 == 0).collect::<Vec<bool>>())),
    ];
    round_trip_both_orders(columns);
}

#[test]
fn truncated_row_is_rejected() {
    let columns = vec![
        string_column(vec![Some("abcdef".to_string()), Some("x".to_string())]),
        primitive::<arrow_array::types::Int64Type>(vec![Some(1), Some(2)]),
    ];
    let mut rows = encode_rows(&columns, sort_options(false));
    // The first row no longer has the eight bytes of its integer column.
    rows[0].truncate(4);
    let layout = RowLayout::from_fields(
        columns.iter().map(|column| column.data_type().clone()),
        Sort::from(sort_options(false)),
    )
    .expect("layout");
    let session = SubOpSession::try_new(&layout, &rows).expect("applicable");
    let data_types: Vec<DataType> = columns.iter().map(|column| column.data_type().clone()).collect();
    let error = session.convert_columns(&data_types).expect_err("truncated row");
    assert!(matches!(error, omni_subop_auron::SubOpError::Adapter(_)), "{error}");
}

#[test]
fn truncated_string_row_is_rejected() {
    let columns = vec![
        string_column(vec![Some("abcdef".to_string())]),
        string_column(vec![Some("tail".to_string())]),
    ];
    let mut rows = encode_rows(&columns, sort_options(false));
    // Cut the last token byte of the second string's block chain.
    let last = rows[0].len() - 1;
    rows[0].truncate(last);
    let layout = RowLayout::from_fields(
        columns.iter().map(|column| column.data_type().clone()),
        Sort::from(sort_options(false)),
    )
    .expect("layout");
    let session = SubOpSession::try_new(&layout, &rows).expect("applicable");
    let data_types: Vec<DataType> = columns.iter().map(|column| column.data_type().clone()).collect();
    let error = session
        .convert_columns(&data_types)
        .expect_err("truncated string row");
    assert!(
        matches!(error, omni_subop_auron::SubOpError::Adapter(_)),
        "{error}"
    );
}

#[test]
fn truncated_single_string_row_is_rejected() {
    let columns = vec![string_column(vec![Some("abcdef".to_string())])];
    let mut rows = encode_rows(&columns, sort_options(false));
    let last = rows[0].len() - 1;
    rows[0].truncate(last);
    let layout = RowLayout::from_fields(
        columns.iter().map(|column| column.data_type().clone()),
        Sort::from(sort_options(false)),
    )
    .expect("layout");
    let session = SubOpSession::try_new(&layout, &rows).expect("applicable");
    let data_types: Vec<DataType> = columns.iter().map(|column| column.data_type().clone()).collect();
    let error = session
        .convert_columns(&data_types)
        .expect_err("truncated string row");
    assert!(
        matches!(error, omni_subop_auron::SubOpError::Adapter(_)),
        "{error}"
    );
}
