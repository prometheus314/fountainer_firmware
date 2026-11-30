#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Dry-run smoke test: every scenario for 180 simulated seconds in time lapse
# against the built-in hysteresis controller; checks exit code, CSV lines and
# that the pressure stays in the plausible band. Usage: bash smoke_dry_run.sh <pressure_sim>
set -euo pipefail
SIM="${1:?path to pressure_sim}"
TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT

fail=0
for scenario in $("${SIM}" --list | awk '/^  [a-z]/{print $1}'); do
    csv="${TMP}/${scenario}.csv"
    if ! "${SIM}" --dry-run --scenario "${scenario}" --duration 180 --speed 200 --tick-ms 250 \
            --csv "${csv}" > "${TMP}/${scenario}.out" 2>&1; then
        echo "FAIL ${scenario}: exit code"; cat "${TMP}/${scenario}.out"; fail=1; continue
    fi
    lines=$(($(wc -l < "${csv}") - 1))
    if [ "${lines}" -lt 700 ]; then
        echo "FAIL ${scenario}: only ${lines} CSV lines"; fail=1; continue
    fi
    # Column 5 = p_sim_mbar: never negative, never above 6000, never NaN
    if awk -F, 'NR>1 && ($5+0 < 0 || $5+0 > 6000 || $5 != $5+0) {bad=1} END {exit bad}' "${csv}"; then
        echo "ok   ${scenario} (${lines} lines)"
    else
        echo "FAIL ${scenario}: pressure outside 0..6000 mbar"; fail=1
    fi
done
# Normal operation must really cycle in the dry run (at least 2 pump starts).
starts=$(awk -F, 'NR>1 {if ($2==1 && prev==0) n++; prev=$2} END {print n+0}' "${TMP}/normal.csv")
if [ "${starts}" -lt 2 ]; then echo "FAIL normal: only ${starts} pump starts"; fail=1; fi
# Dead system: the controller does start, but the pressure stays below 100 mbar.
if awk -F, 'NR>1 && $5+0 > 100 {bad=1} END {exit bad}' "${TMP}/fault3-dead.csv"; then :; else
    echo "FAIL fault3-dead: pressure > 100 mbar"; fail=1; fi
[ "${fail}" = 0 ] && echo "sim_dry_run_all: ALL SCENARIOS OK"
exit "${fail}"
