// GTest-discoverable entry points for the MD5 scenarios in
// Md5BatchTestCases.inc. Each TEST maps to one former self-contained test
// function, so `ctest -N` and `--gtest_list_tests` show the coverage
// individually instead of one opaque Md5BatchTest case.

#include <gtest/gtest.h>

#define CHECK(condition) \
    ASSERT_TRUE((condition)) << "CHECK failed: " #condition

#include "Md5BatchTestCases.inc"

TEST(Md5Batch, Context) {
    testContext();
}

TEST(Md5Batch, OrdinaryBoundaries) {
    testOrdinaryBoundaries();
}

TEST(Md5Batch, CompactOutputLayout) {
    testCompactOutputLayout();
}

TEST(Md5Batch, SparseRowsAndRuns) {
    testSparseRowsAndRuns();
}

TEST(Md5Batch, DuplicateSourceRows) {
    testDuplicateSourceRows();
}

TEST(Md5Batch, ZeroAndAllNullContracts) {
    testZeroAndAllNullContracts();
}

TEST(Md5Batch, MappingAndCallbackFailures) {
    testMappingAndCallbackFailures();
}

TEST(Md5Batch, SinkHalfWriteFailures) {
    testSinkHalfWriteFailures();
}

TEST(Md5Batch, BranchThresholdsAndSingleManager) {
    testBranchThresholdsAndSingleManager();
}

TEST(Md5Batch, BucketSizeMatrix) {
    testBucketSizeMatrix();
}

TEST(Md5Batch, SparseN50S100Dispatch) {
    testSparseN50S100Dispatch();
}

TEST(Md5Batch, IsalFaultRecovery) {
    testIsalFaultRecovery();
}

TEST(Md5Batch, FusedSemantics) {
    testFusedSemantics();
}

TEST(Md5Batch, FusedConstantAndSparseRows) {
    testFusedConstantAndSparseRows();
}

TEST(Md5Batch, FusedNullSeparatorAndZeroRows) {
    testFusedNullSeparatorAndZeroRows();
}

TEST(Md5Batch, FusedSeparatorOnlyAndAllNullData) {
    testFusedSeparatorOnlyAndAllNullData();
}

TEST(Md5Batch, FusedStreamingBoundedCurrentValue) {
    testFusedStreamingBoundedCurrentValue();
}

TEST(Md5Batch, FusedValidationAndFailures) {
    testFusedValidationAndFailures();
}

TEST(Md5Batch, FusedRejectsUnfilledInput) {
    testFusedRejectsUnfilledInput();
}

TEST(Md5Batch, CAbiContainsExceptions) {
    testCAbiContainsExceptions();
}
