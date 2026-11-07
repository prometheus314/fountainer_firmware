#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Dry-Run-Smoke: jedes Szenario 180 Simulationssekunden im Zeitraffer gegen
# den eingebauten Hysterese-Regler; prueft Exit-Code, CSV-Zeilen und dass der
# Druck im plausiblen Band bleibt. Aufruf: bash smoke_dry_run.sh <pressure_sim>
set -euo pipefail
SIM="${1:?pfad zu pressure_sim}"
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
        echo "FAIL ${scenario}: nur ${lines} CSV-Zeilen"; fail=1; continue
    fi
    # Spalte 5 = p_sim_mbar: nie negativ, nie ueber 6000, nie NaN
    if awk -F, 'NR>1 && ($5+0 < 0 || $5+0 > 6000 || $5 != $5+0) {bad=1} END {exit bad}' "${csv}"; then
        echo "ok   ${scenario} (${lines} Zeilen)"
    else
        echo "FAIL ${scenario}: Druck ausserhalb 0..6000 mbar"; fail=1
    fi
done
# Normalbetrieb muss im Dry-Run tatsaechlich pendeln (mindestens 2 Einschaltungen).
starts=$(awk -F, 'NR>1 {if ($2==1 && prev==0) n++; prev=$2} END {print n+0}' "${TMP}/normal.csv")
if [ "${starts}" -lt 2 ]; then echo "FAIL normal: nur ${starts} Pumpenstarts"; fail=1; fi
# Totes System: der Regler startet zwar, der Druck bleibt aber unter 100 mbar.
if awk -F, 'NR>1 && $5+0 > 100 {bad=1} END {exit bad}' "${TMP}/fault3-dead.csv"; then :; else
    echo "FAIL fault3-dead: Druck > 100 mbar"; fail=1; fi
[ "${fail}" = 0 ] && echo "sim_dry_run_all: ALLE SZENARIEN OK"
exit "${fail}"
