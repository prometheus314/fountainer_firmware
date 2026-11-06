// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * On-Target-Selbsttest. Nur mit
 * -DFW_SELFTEST=1 (platformio.ini env esp32s3_test) eingebaut; in allen
 * anderen Umgebungen ist selftest_run() ein leeres Inline-Makro, der Code
 * ist nicht im Image. Laeuft einmal in main_init nach command_init, VOR
 * CANopen/WLAN, und druckt greppbare Zeilen auf die serielle Konsole:
 *   SELFTEST FAIL <datei:zeile> <text>      je fehlgeschlagener Pruefung
 *   SELFTEST <suite>: <n> checks, <f> failed
 *   SELFTEST PASS | SELFTEST FAIL            Gesamtergebnis (letzte Zeile)
 * build.sh flasht die Test-Umgebung auf das USB-Devkit und wertet die
 * letzte Zeile mit tools/selftest_monitor.py aus.
 */
#pragma once
#include <stdbool.h>

#if FW_SELFTEST
bool selftest_run(void);          /* true = alle Pruefungen gruen */
#else
#define selftest_run() (true)
#endif
