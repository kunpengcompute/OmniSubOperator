// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//!
//! Acceptance tests of the C++ half of the Auron adapter: arrow arrays are
//! encoded into arrow-row bytes by arrow's own `RowConverter`, decoded again
//! through `SubOpSession::convert_columns` (one call into the C++ adapter per
//! batch), and compared with the arrays we started from.

#![cfg(feature = "arrow")]

use std::sync::Arc;

use arrow_array::{
    Array, ArrayRef, BinaryArray, Int32Array, Int64Array, LargeStringArray, StringArray,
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

fn session_for(columns: &[ArrayRef], sort: SortOptions) -> SubOpSession<'static> {
    // The rows and the layout are leaked so that the session, which only
    // borrows them, can be returned from this helper; a test never needs them
    // back.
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

/// Same rows and layout as [`session_for`], but through the trusted fast path.
fn trusted_session_for(columns: &[ArrayRef], sort: SortOptions) -> SubOpSession<'static> {
    let rows: &'static [Vec<u8>] = Box::leak(encode_rows(columns, sort).into_boxed_slice());
    let layout: &'static RowLayout = Box::leak(
        RowLayout::from_fields(
            columns.iter().map(|column| column.data_type().clone()),
            Sort::from(sort),
        )
        .expect("layout")
        .into(),
    );
    // SAFETY: `encode_rows` produced these rows with the matching RowConverter
    // and no row was mutated afterwards.
    unsafe { SubOpSession::try_new_trusted(layout, rows).expect("applicable") }
}

fn string_column(values: Vec<Option<String>>) -> ArrayRef {
    let borrowed: Vec<Option<&str>> = values.iter().map(|value| value.as_deref()).collect();
    Arc::new(StringArray::from(borrowed))
}

fn int64_column(values: Vec<Option<i64>>) -> ArrayRef {
    Arc::new(Int64Array::from(values))
}

fn int32_column(values: Vec<Option<i32>>) -> ArrayRef {
    Arc::new(Int32Array::from(values))
}

/// Every length class of the arrow-row encoding, with nulls and non-ASCII
/// bytes mixed in.
fn varied_strings(offset: usize) -> Vec<Option<String>> {
    let lens = [0usize, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 65, 200, 1000];
    let mut values: Vec<Option<String>> = lens
        .iter()
        .map(|&len| {
            Some(
                (0..len)
                    .map(|i| char::from(b'a' + ((i + offset) % 26) as u8))
                    .collect(),
            )
        })
        .collect();
    values.push(Some("中文字符串测试".to_string()));
    values.push(None);
    values.insert(offset % values.len(), None);
    values.push(Some("tail".to_string()));
    values
}

fn assert_same(actual: &ArrayRef, expected: &ArrayRef) {
    assert_eq!(actual.data_type(), expected.data_type());
    assert_eq!(actual.len(), expected.len(), "length");
    macro_rules! compare {
        ($array:ty) => {{
            let actual = actual.as_any().downcast_ref::<$array>().expect("array type");
            let expected = expected.as_any().downcast_ref::<$array>().expect("array type");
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
        }};
    }
    match actual.data_type() {
        DataType::Utf8 => compare!(StringArray),
        DataType::LargeUtf8 => compare!(LargeStringArray),
        DataType::Binary => compare!(BinaryArray),
        DataType::Int64 => compare!(Int64Array),
        DataType::Int32 => compare!(Int32Array),
        other => panic!("unexpected output type {other:?}"),
    }
}

fn assert_round_trip(session: &SubOpSession<'_>, columns: &[ArrayRef], data_types: &[DataType]) {
    let actual = session
        .convert_columns(data_types)
        .expect("convert columns");
    assert_eq!(actual.len(), columns.len());
    for (actual, expected) in actual.iter().zip(columns) {
        assert_same(actual, expected);
    }
}

/// Every column of the key is decoded through both the checked and the trusted
/// path and compared with the input.
fn round_trip(columns: Vec<ArrayRef>, descending: bool) {
    let data_types: Vec<DataType> = columns.iter().map(|column| column.data_type().clone()).collect();
    let checked = session_for(&columns, sort_options(descending));
    assert_round_trip(&checked, &columns, &data_types);
    let trusted = trusted_session_for(&columns, sort_options(descending));
    assert_round_trip(&trusted, &columns, &data_types);
}

#[test]
fn single_string_column_round_trips() {
    for descending in [false, true] {
        let column = string_column(varied_strings(0));
        round_trip(vec![column], descending);
    }
}

#[test]
fn single_string_column_all_null_and_all_empty_round_trip() {
    for descending in [false, true] {
        round_trip(vec![string_column(vec![None; 37])], descending);
        round_trip(
            vec![string_column(vec![Some(String::new()); 37])],
            descending,
        );
    }
}
#[test]
fn single_large_string_column_round_trips() {
    let values = varied_strings(4);
    let borrowed: Vec<Option<&str>> = values.iter().map(|value| value.as_deref()).collect();
    let column = Arc::new(LargeStringArray::from(borrowed)) as ArrayRef;
    for descending in [false, true] {
        round_trip(vec![column.clone()], descending);
    }
}
#[test]
fn several_string_columns_round_trip() {
    for descending in [false, true] {
        let columns = vec![
            string_column(varied_strings(0)),
            string_column(varied_strings(5)),
            string_column(varied_strings(11)),
        ];
        round_trip(columns, descending);
    }
}

#[test]
fn string_columns_behind_fixed_width_columns() {
    // The second string column starts at a constant position (int64 in
    // front); the third and fourth follow another string column and are
    // located through the adapter's table.
    let count = 40;
    let strings = varied_strings(3);
    let strings = (0..count)
        .map(|i| strings[i % strings.len()].clone())
        .collect::<Vec<Option<String>>>();
    let columns = vec![
        int64_column((0..count).map(|i| Some(i as i64)).collect()),
        string_column(strings.clone()),
        int32_column((0..count).map(|i| Some(i as i32)).collect()),
        string_column(strings.clone()),
        string_column(strings),
    ];
    round_trip(columns, false);
}

#[test]
fn wide_offsets_and_binary_columns_round_trip() {
    let mut binary = Vec::new();
    for value in varied_strings(7) {
        binary.push(value.map(|value| value.into_bytes()));
    }
    let borrowed: Vec<Option<&[u8]>> = binary.iter().map(|value| value.as_deref()).collect();
    let columns = vec![
        Arc::new(BinaryArray::from(borrowed)) as ArrayRef,
        string_column(varied_strings(2)),
        {
            let values = varied_strings(9);
            let borrowed: Vec<Option<&str>> =
                values.iter().map(|value| value.as_deref()).collect();
            Arc::new(LargeStringArray::from(borrowed)) as ArrayRef
        },
    ];
    round_trip(columns, false);
}

#[test]
fn all_null_column_round_trips() {
    let other = varied_strings(1);
    let columns = vec![
        string_column(vec![None; other.len()]),
        string_column(other),
    ];
    round_trip(columns, false);
}

#[test]
fn cpp_and_rust_paths_agree() {
    let columns = vec![
        int64_column((0..300).map(|i| Some(i % 7)).collect()),
        string_column((0..300)
            .map(|i| {
                if i % 13 == 0 {
                    None
                } else {
                    Some(format!("{}-{}", i % 5, "x".repeat(i % 70)))
                }
            })
            .collect()),
        string_column((0..300)
            .map(|i| Some("y".repeat(i % 40)))
            .collect()),
        string_column((0..300).map(|_| Some(String::new())).collect()),
    ];
    let session = session_for(&columns, sort_options(false));
    // The reference path decodes string columns only.
    let expected: Vec<ArrayRef> = (1..4)
        .map(|col| session.convert_column(col, &DataType::Utf8).expect("rust path"))
        .collect();
    let data_types: Vec<DataType> = columns.iter().map(|column| column.data_type().clone()).collect();
    let actual = session
        .convert_columns(&data_types)
        .expect("c++ path");
    // Column 0 is the int64 key; the string columns follow.
    assert_same(&actual[0], &columns[0]);
    for (actual, expected) in actual[1..].iter().zip(&expected) {
        assert_same(actual, expected);
    }
    let trusted = trusted_session_for(&columns, sort_options(false));
    let trusted_actual = trusted
        .convert_columns(&data_types)
        .expect("trusted c++ path");
    for (actual, expected) in trusted_actual.iter().zip(&columns) {
        assert_same(actual, expected);
    }
}