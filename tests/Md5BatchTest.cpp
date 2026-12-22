#include <iostream>

namespace {
int failures = 0;
}

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            std::cerr << __FILE__ << ":" << __LINE__                         \
                      << ": CHECK failed: " #condition << "\n";             \
            ++failures;                                                      \
        }                                                                    \
    } while (false)

#include "Md5BatchTestCases.inc"

int main() {
    testContext();
    testOrdinaryBoundaries();
    testCompactOutputLayout();
    testSparseRowsAndRuns();
    testDuplicateSourceRows();
    testZeroAndAllNullContracts();
    testMappingAndCallbackFailures();
    testSinkHalfWriteFailures();
    testBranchThresholdsAndSingleManager();
    testBucketSizeMatrix();
    testSparseN50S100Dispatch();
    testIsalFaultRecovery();
    testIsalFallbackSignal();
    testFusedSemantics();
    testFusedConstantAndSparseRows();
    testFusedNullSeparatorAndZeroRows();
    testFusedSeparatorOnlyAndAllNullData();
    testFusedStreamingBoundedCurrentValue();
    testFusedValidationAndFailures();
    testFusedRejectsUnfilledInput();
    testCAbiContainsExceptions();

    if (failures != 0) {
        std::cerr << failures << " checks failed\n";
        return 1;
    }
    std::cout << "Md5BatchTest: all checks passed\n";
    return 0;
}
