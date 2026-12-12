// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//!
//! Round-trip acceptance tests for the arrow sink: real arrow arrays are encoded
//! into arrow-row bytes by arrow's own `RowConverter`, the micro-operator
//! decodes them back through `SubOpSession`, and the result is compared with the
//! array we started from.
//!
//! These are the tests that prove "the micro-operator is equivalent to arrow's
//! own decoder" - the unit tests below it only pin down block/chunk boundaries
//! and error paths.

#![cfg(feature = "arrow")]

use std::sync::Arc;

use arrow_array::{Array, ArrayRef, Int32Array, LargeStringArray, StringArray};
use arrow_row::{RowConverter, SortField};
use arrow_schema::{DataType, SortOptions};

use omni_subop_auron::row_format::{RowLayout, Sort};
use omni_subop_auron::SubOpSession;

fn options(descending: bool) -> SortOptions {
    SortOptions {
        descending,
        nulls_first: true,
    }
}

/// Encodes the columns into arrow-row bytes with arrow's own encoder.
fn encode_rows(columns: &[ArrayRef], sort: SortOptions) -> Vec<Vec<u8>> {
    let fields: Vec<SortField> = columns
        .iter()
        .map(|column| SortField::new_with_options(column.data_type().clone(), sort))
        .collect();
    let converter = RowConverter::new(fields).expect("row converter");
    let rows = converter.convert_columns(columns).expect("convert columns");
    rows.iter().map(|row| row.as_ref().to_vec()).collect()
}

fn layout_for(columns: &[ArrayRef], sort: SortOptions) -> RowLayout {
    RowLayout::from_fields(
        columns.iter().map(|column| column.data_type().clone()),
        Sort::from(sort),
    )
    .expect("layout")
}

fn assert_same_strings(actual: &ArrayRef, expected: &ArrayRef) {
    let actual = actual
        .as_any()
        .downcast_ref::<StringArray>()
        .expect("utf8 output");
    let expected = expected
        .as_any()
        .downcast_ref::<StringArray>()
        .expect("utf8 input");
    assert_eq!(actual.len(), expected.len(), "length");
    for index in 0..actual.len() {
        assert_eq!(
            actual.is_null(index),
            expected.is_null(index),
            "null mismatch at row {index}"
        );
        if !actual.is_null(index) {
            assert_eq!(
                actual.value(index),
                expected.value(index),
                "value mismatch at row {index}"
            );
        }
    }
}

fn string_column(values: Vec<Option<String>>) -> ArrayRef {
    let borrowed: Vec<Option<&str>> = values.iter().map(|value| value.as_deref()).collect();
    Arc::new(StringArray::from(borrowed))
}

#[test]
fn string_column_round_trips() {
    // Every interesting length class of the arrow-row encoding, plus nulls and
    // non-ASCII bytes.
    let lenses = [0usize, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 65, 200, 1000];
    let mut values: Vec<Option<String>> = Vec::new();
    for len in lenses {
        values.push(Some((0..len).map(|i| char::from(b'a' + (i % 26) as u8)).collect()));
    }
    values.push(Some("中文字符串测试".to_string()));
    values.push(Some(String::new()));
    values.push(None);
    values.push(Some("tail".to_string()));

    for descending in [false, true] {
        let sort = options(descending);
        let column = string_column(values.clone());
        let rows = encode_rows(std::slice::from_ref(&column), sort);
        let layout = layout_for(std::slice::from_ref(&column), sort);
        let session = SubOpSession::try_new(&layout, &rows).expect("applicable");
        assert_eq!(session.num_rows(), values.len());

        let actual = session
            .convert_column(0, &DataType::Utf8)
            .expect("convert column");
        assert_same_strings(&actual, &column);
    }
}

#[test]
fn mixed_schema_skips_preceding_columns() {
    let keys = Arc::new(StringArray::from(vec![
        Some("first"),
        Some("second-with-more-than-32-bytes-of-content"),
        None,
        Some(""),
        Some("fourth"),
    ])) as ArrayRef;
    let numbers = Arc::new(Int32Array::from(vec![Some(1), None, Some(3), Some(4), None])) as ArrayRef;
    let tail = Arc::new(StringArray::from(vec![
        Some("t0"),
        Some("t1"),
        None,
        Some("t3"),
        Some("t4"),
    ])) as ArrayRef;

    for descending in [false, true] {
        let sort = options(descending);
        let columns = vec![
            numbers.clone(),
            keys.clone(),
            numbers.clone(),
            tail.clone(),
        ];
        let rows = encode_rows(&columns, sort);
        let layout = layout_for(&columns, sort);
        let session = SubOpSession::try_new(&layout, &rows).expect("applicable");

        let second = session
            .convert_column(1, &DataType::Utf8)
            .expect("convert column 1");
        assert_same_strings(&second, &keys);
        let fourth = session
            .convert_column(3, &DataType::Utf8)
            .expect("convert column 3");
        assert_same_strings(&fourth, &tail);
        // A non-string column must be refused, not misparsed.
        assert!(session.convert_column(0, &DataType::Utf8).is_err());
    }
}

#[test]
fn binary_and_large_string_offsets() {
    // LargeUtf8 exercises the i64 offsets path.
    let values: Vec<Option<&str>> = vec![
        Some("a"),
        None,
        Some(""),
        Some("a-string-that-is-longer-than-thirty-two-bytes-for-sure"),
    ];
    let large = Arc::new(LargeStringArray::from(values.clone())) as ArrayRef;
    let sort = options(false);
    let rows = encode_rows(std::slice::from_ref(&large), sort);
    let layout = layout_for(std::slice::from_ref(&large), sort);
    let session = SubOpSession::try_new(&layout, &rows).expect("applicable");
    let actual = session
        .convert_column(0, &DataType::LargeUtf8)
        .expect("convert column");
    let actual = actual
        .as_any()
        .downcast_ref::<LargeStringArray>()
        .expect("large utf8 output");
    assert_eq!(actual.len(), values.len());
    for (index, expected) in values.iter().enumerate() {
        assert_eq!(actual.is_null(index), expected.is_none(), "null at {index}");
        if let Some(expected) = expected {
            assert_eq!(actual.value(index), *expected, "value at {index}");
        }
    }
}

#[test]
fn key_of_fixed_width_columns_only_is_served() {
    // Fixed-width columns are decoded by the C++ half of the adapter, so a
    // key without any string column does not need the fallback.
    let numbers = Arc::new(Int32Array::from(vec![Some(1), None, Some(-7)])) as ArrayRef;
    let sort = options(false);
    let rows = encode_rows(std::slice::from_ref(&numbers), sort);
    let layout = layout_for(std::slice::from_ref(&numbers), sort);
    let session = SubOpSession::try_new(&layout, &rows).expect("applicable");
    let decoded = session
        .convert_columns(&[DataType::Int32])
        .expect("convert columns");
    let decoded = decoded[0].as_any().downcast_ref::<Int32Array>().expect("int32");
    assert_eq!(decoded.len(), 3);
    assert_eq!(decoded.is_null(1), true);
    assert_eq!(decoded.value(0), 1);
    assert_eq!(decoded.value(2), -7);
}

#[test]
fn empty_batch_is_not_applicable() {
    let column = string_column(Vec::new());
    let layout = layout_for(std::slice::from_ref(&column), options(false));
    let rows: Vec<Vec<u8>> = Vec::new();
    assert!(SubOpSession::try_new(&layout, &rows).is_none());
}