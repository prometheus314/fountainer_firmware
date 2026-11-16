// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/local_server/local_rate_limit.c — the per-session
 * token bucket of the local maintenance server (20 burst, 5 tokens/s) and its
 * strike window (3 dropped frames within 10 s close the session). The clock
 * is the controllable esp_timer mock.
 */
#include "tcheck.h"
#include "esp_timer.h"
#include "local_rate_limit.h"

int64_t g_mock_time_us = 1000000;

#define MS(x) ((int64_t)(x) * 1000)
#define S(x)  ((int64_t)(x) * 1000000)

/* Pay 1-token requests until the bucket refuses; returns how many passed. */
static int drain(local_rate_limit_t *rl)
{
    int n = 0;
    while (n < 1000 && local_rate_allow(rl, 1.0f)) n++;
    return n;
}

static void test_burst_and_refill(void)
{
    local_rate_limit_t rl;
    local_rate_limit_reset(&rl);
    TCHECK(rl.tokens == LOCAL_RATE_CAPACITY && rl.violations == 0 && rl.window_start_us == 0,
           "reset: full bucket, no strikes, no window");
    TCHECK(rl.last_refill_us == g_mock_time_us, "reset: refill base = now");

    TCHECK(drain(&rl) == 20, "burst: exactly 20 frames pass without time advancing");
    TCHECK(!local_rate_allow(&rl, 1.0f), "burst: frame 21 refused");
    TCHECK(rl.tokens >= 0.0f, "a refusal never drives the bucket negative");

    g_mock_time_us += MS(100);                       /* +0.5 token */
    TCHECK(!local_rate_allow(&rl, 1.0f), "refill: 100 ms (0.5 token) is not enough");
    g_mock_time_us += MS(100);                       /* 1.0 token in total */
    TCHECK(local_rate_allow(&rl, 1.0f), "refill: partial refills add up (200 ms -> 1 token)");
    TCHECK(!local_rate_allow(&rl, 1.0f), "refill: and only one");

    g_mock_time_us += S(1);
    TCHECK(drain(&rl) == 5, "refill: 1 s yields 5 tokens");

    g_mock_time_us += S(2);
    TCHECK(drain(&rl) == 10, "refill: 2 s yield 10 tokens");
}

static void test_refill_cap(void)
{
    local_rate_limit_t rl;
    local_rate_limit_reset(&rl);
    drain(&rl);
    g_mock_time_us += S(3600);                       /* one idle hour */
    TCHECK(drain(&rl) == 20, "cap: an idle hour refills to the capacity only");

    g_mock_time_us += S(4);                          /* exactly 20 tokens */
    TCHECK(drain(&rl) == 20, "cap: 4 s refill the whole bucket");

    /* Idle with a FULL bucket must not bank extra tokens. */
    local_rate_limit_reset(&rl);
    g_mock_time_us += S(100);
    TCHECK(local_rate_allow(&rl, 1.0f) && rl.tokens == LOCAL_RATE_CAPACITY - 1.0f,
           "cap: full bucket stays at capacity while idle");

    /* 30 days of uptime: the delta (not the absolute time) is converted to float. */
    g_mock_time_us = S(30LL * 24 * 3600);
    local_rate_limit_reset(&rl);
    drain(&rl);
    g_mock_time_us += MS(200);
    TCHECK(local_rate_allow(&rl, 1.0f) && !local_rate_allow(&rl, 1.0f),
           "long uptime: 200 ms still yield exactly one token");
}

static void test_cost(void)
{
    local_rate_limit_t rl;
    local_rate_limit_reset(&rl);
    TCHECK(!local_rate_allow(&rl, LOCAL_RATE_CAPACITY + 1.0f), "cost above capacity is never allowed");
    TCHECK(rl.tokens == LOCAL_RATE_CAPACITY, "a refused request costs nothing");
    TCHECK(local_rate_allow(&rl, LOCAL_RATE_CAPACITY), "cost == capacity passes on a full bucket");
    TCHECK(rl.tokens == 0.0f && !local_rate_allow(&rl, 0.5f), "bucket empty afterwards");
    TCHECK(local_rate_allow(&rl, 0.0f), "zero cost always passes");
}

static void test_strikes(void)
{
    local_rate_limit_t rl;
    g_mock_time_us = S(50);
    local_rate_limit_reset(&rl);

    TCHECK(!local_rate_violation_note(&rl), "strike 1: keep the session");
    TCHECK(rl.window_start_us == S(50) && rl.violations == 1, "strike 1 opens the window");
    g_mock_time_us += S(3);
    TCHECK(!local_rate_violation_note(&rl), "strike 2 (3 s later): keep the session");
    g_mock_time_us += S(3);
    TCHECK(local_rate_violation_note(&rl), "strike 3 within 10 s: close");
    TCHECK(local_rate_violation_note(&rl), "further strikes in the window keep saying close");

    /* The window does not slide: it is anchored at the first strike. */
    local_rate_limit_reset(&rl);
    g_mock_time_us = S(100);
    local_rate_violation_note(&rl);                  /* t = 100 */
    g_mock_time_us = S(109);
    TCHECK(!local_rate_violation_note(&rl), "strike 2 at +9 s");
    g_mock_time_us = S(110);
    TCHECK(local_rate_violation_note(&rl), "strike 3 at exactly +10 s still counts (window inclusive)");

    local_rate_limit_reset(&rl);
    g_mock_time_us = S(200);
    local_rate_violation_note(&rl);
    local_rate_violation_note(&rl);
    g_mock_time_us = S(210) + 1;                     /* window expired */
    TCHECK(!local_rate_violation_note(&rl), "expired window: counting restarts");
    TCHECK(rl.violations == 1 && rl.window_start_us == S(210) + 1, "expired window: new anchor");
    TCHECK(!local_rate_violation_note(&rl), "new window: strike 2");
    TCHECK(local_rate_violation_note(&rl), "new window: strike 3 closes");

    /* A reconnect (reset) forgives earlier strikes. */
    local_rate_limit_reset(&rl);
    TCHECK(!local_rate_violation_note(&rl) && !local_rate_violation_note(&rl),
           "reset clears the strike count");
}

/* The combination used by ws_handler: a flood of frames. */
static void test_flood(void)
{
    local_rate_limit_t rl;
    g_mock_time_us = S(300);
    local_rate_limit_reset(&rl);
    int passed = 0, dropped = 0;
    bool closed = false;
    for (int i = 0; i < 100 && !closed; i++) {
        if (local_rate_allow(&rl, 1.0f)) passed++;
        else { dropped++; closed = local_rate_violation_note(&rl); }
    }
    TCHECK(passed == 20 && dropped == 3 && closed, "flood: 20 frames pass, the 3rd drop closes");

    /* A well-behaved client at 5 frames/s is never throttled. */
    local_rate_limit_reset(&rl);
    int refused = 0;
    for (int i = 0; i < 1000; i++) {
        g_mock_time_us += MS(200);
        if (!local_rate_allow(&rl, 1.0f)) refused++;
    }
    TCHECK(refused == 0, "steady 5 frames/s for 200 s: nothing dropped");

    /* 10 frames/s: the burst reserve lasts 4 s, then every second frame drops. */
    local_rate_limit_reset(&rl);
    refused = 0;
    for (int i = 0; i < 100; i++) {
        g_mock_time_us += MS(100);
        if (!local_rate_allow(&rl, 1.0f)) refused++;
    }
    TCHECK(refused > 25 && refused < 35, "10 frames/s for 10 s: about 30 dropped (%d)", refused);
}

int main(void)
{
    test_burst_and_refill();
    test_refill_cap();
    test_cost();
    test_strikes();
    test_flood();
    return tcheck_summary("local_rate_limit");
}
