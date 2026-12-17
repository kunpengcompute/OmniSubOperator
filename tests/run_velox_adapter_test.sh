#!/bin/bash
# Build + run the velox ADAPTER regression test (tests/hash_velox_adapter_test.cpp)
# on the engine build host. Mirrors subop-plugin/build_plugin.sh's compile
# environment (needs the seam-branch gluten build's libvelox.so).
# Usage: bash tests/run_velox_adapter_test.sh
set -e
# Non-interactive ssh shells source .bashrc -> conda init sets CONDA_PREFIX,
# which pollutes g++ include resolution (velox's known conda issue). Strip it.
for v in $(env | grep -o "^CONDA[A-Z_]*" || true); do unset "$v"; done
PATH=$(echo "$PATH" | tr ":" "\n" | grep -v miniconda | paste -sd:)
export PATH
VEP=/data/data2/l00981992/velox/incubator-gluten/ep/build-velox/build/velox_ep
VELOX_SO=/data/data2/l00981992/velox/incubator-gluten/cpp/build/releases/libvelox.so
OSUB="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

[ -f "$VELOX_SO" ] || { echo "ERROR: libvelox.so not found at $VELOX_SO"; exit 1; }

g++ -O3 -DNDEBUG -DOMNI_SUBOP_BUILD -DOMNI_SUBOP_INLINE_CORE \
  -I"${OSUB}/src" \
  -I"${VEP}" -I"${VEP}/_build/release" \
  -isystem "${VEP}/velox" -isystem "${VEP}/velox/external" \
  "${OSUB}/tests/hash_velox_adapter_test.cpp" \
  "${OSUB}/src/kernel/common/keyhasher/hash_keys_batch.cpp" \
  "${OSUB}/src/kernel/common/keyhasher/hash_keys_rows_batch.cpp" \
  -L"$(dirname "${VELOX_SO}")" -Wl,-rpath,"$(dirname "${VELOX_SO}")" \
  -Wl,--allow-shlib-undefined \
  -L/usr/local/lib64 -lfmt \
  -lvelox -lpthread -ldl \
  -o /tmp/hash_velox_adapter_test

echo "=== running velox adapter regression test ==="
/tmp/hash_velox_adapter_test
