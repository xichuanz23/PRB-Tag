#!/usr/bin/env bash
# Fetch ns-3.46.1, install the PRB-Tag module (contrib/prb-mrc) and the two
# driver programs (scratch/), build the optimized profile used in the paper,
# and run the C++ white-box unit tests.
#
# Usage (from anywhere):
#   scripts/setup_ns3.sh                # download + build + unit tests
#   NS3_TARBALL=/path/ns-3.46.1.tar.bz2 scripts/setup_ns3.sh   # use a local tarball
#   SKIP_TESTS=1 scripts/setup_ns3.sh   # skip the unit tests
#
# Re-run the script after editing files in prb-mrc/ or scratch/; it re-copies
# them into ns-3.46.1/ and rebuilds incrementally.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NS3_VERSION="3.46.1"
NS3_DIR="${REPO_ROOT}/ns-${NS3_VERSION}"
NS3_URL="https://www.nsnam.org/releases/ns-${NS3_VERSION}.tar.bz2"
NS3_SHA256="fd3255df035a52008638fb5d81f77685260fd607be107eaf8e5116bcf1fd2c03"

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

# 1. Obtain the pristine ns-3.46.1 release.
if [ ! -x "${NS3_DIR}/ns3" ]; then
    tarball="${NS3_TARBALL:-${REPO_ROOT}/.cache/ns-${NS3_VERSION}.tar.bz2}"
    if [ ! -f "${tarball}" ]; then
        mkdir -p "$(dirname "${tarball}")"
        echo "[setup] Downloading ${NS3_URL}"
        curl -fL --retry 3 -o "${tarball}" "${NS3_URL}"
    fi
    got="$(sha256_of "${tarball}")"
    if [ "${got}" != "${NS3_SHA256}" ]; then
        echo "[setup] SHA-256 mismatch for ${tarball}" >&2
        echo "        expected ${NS3_SHA256}" >&2
        echo "        got      ${got}" >&2
        exit 1
    fi
    echo "[setup] Extracting ns-${NS3_VERSION}"
    tar -xjf "${tarball}" -C "${REPO_ROOT}"
fi

# 2. Install the PRB-Tag module and the driver programs.
echo "[setup] Installing contrib/prb-mrc and scratch drivers"
rm -rf "${NS3_DIR}/contrib/prb-mrc"
cp -R "${REPO_ROOT}/prb-mrc" "${NS3_DIR}/contrib/prb-mrc"
cp "${REPO_ROOT}/scratch/prb-mrc-sim.cc" "${REPO_ROOT}/scratch/prb-mrc-unit-tests.cc" "${NS3_DIR}/scratch/"

# 3. Configure and build (same profile as the paper: optimized, core+network+prb-mrc).
cd "${NS3_DIR}"
./ns3 configure -d optimized \
    --enable-modules="core;network;prb-mrc" \
    --disable-examples --disable-tests
./ns3 build

SIM="${NS3_DIR}/build/scratch/ns${NS3_VERSION}-prb-mrc-sim-optimized"
UNIT="${NS3_DIR}/build/scratch/ns${NS3_VERSION}-prb-mrc-unit-tests-optimized"
echo "[setup] Simulator binary: ${SIM}"

# 4. Unit tests (25 C++ white-box tests + 6 Python audit-gate tests).
if [ "${SKIP_TESTS:-0}" != "1" ]; then
    "${UNIT}"
    python3 "${REPO_ROOT}/scripts/test_audit_gate.py"
fi
echo "[setup] Done."
