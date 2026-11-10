// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Shared helpers of the clientside_protocol host tests: a counting CHECK macro,
 * the test key/identity used by all files, and small cJSON conveniences.
 * Header-only (static functions) so every test stays a single translation unit
 * next to the sources under test. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static int t_checks;   /* CHECKs executed */
static int t_fails;    /* CHECKs failed   */

/* CHECK — count one assertion; on failure print location + message, keep going. */
#define CHECK(cond, ...)                                              \
    do {                                                              \
        t_checks++;                                                   \
        if (!(cond)) {                                                \
            t_fails++;                                                \
            printf("  FAIL %s:%d: (%s) ", __FILE__, __LINE__, #cond); \
            printf(__VA_ARGS__);                                      \
            printf("\n");                                             \
        }                                                             \
    } while (0)

/* t_section — headline for a group of checks. */
static inline void t_section(const char *title) { printf("-- %s\n", title); }

/* t_done — print the summary line ("<NAME> OK" / "<NAME> FAILED") and return the
 * process exit code. */
static inline int t_done(const char *name) {
    printf("%s: %d checks, %d failed\n", name, t_checks, t_fails);
    printf("%s %s\n", name, t_fails == 0 ? "OK" : "FAILED");
    return t_fails == 0 ? 0 : 1;
}

/* Key + identity of AUTH-CONTRACT.md (same values as test_auth_golden.c). */
static const uint8_t T_KEY[32] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
    0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
    0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
#define T_DID    "esp32-a1b2c3d4e5f6"
#define T_SERIAL "000001C0C01FA82A"
#define T_SNONCE "9f3aK2pL0xQ7sV4nB1dC8g=="
#define T_CNONCE "Yt8m1Q5fT3oQh2bJ0a9w7w=="

/* t_str — string value of key k in object o, or "" (never NULL). */
static inline const char *t_str(const cJSON *o, const char *k) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(it) ? it->valuestring : "";
}

/* t_num — numeric value of key k in object o, or dflt. */
static inline double t_num(const cJSON *o, const char *k, double dflt) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(it) ? it->valuedouble : dflt;
}

/* t_has — true when object o carries key k (exact case). */
static inline bool t_has(const cJSON *o, const char *k) {
    return cJSON_GetObjectItemCaseSensitive(o, k) != NULL;
}

/* t_count_key — how many members of object o are named exactly k (duplicates). */
static inline int t_count_key(const cJSON *o, const char *k) {
    int n = 0;
    for (const cJSON *c = o ? o->child : NULL; c; c = c->next)
        if (c->string && strcmp(c->string, k) == 0) n++;
    return n;
}
