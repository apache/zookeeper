/**
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Multi-operation response handling and synchronous waiter cancellation.
 * Mode: DEV.
 *
 * Invariants:
 * - ZOO_CONTAINER creation inside a multi batch. The server answers a
 *   container sub-operation with a ZOO_CREATE2_OP result that has a trailing
 *   Stat. Both libraries decode it and set results[i].value as for a standard
 *   create sub-operation.
 * - Synchronous zoo_multi that fails due to connection teardown or handle
 *   close while in flight. Both libraries set every results[i].err to the
 *   return code and set value and stat to NULL, as legacy C
 *   cleanup_failed_multi does.
 *
 * Deviations verified:
 * - Thread cancellation while blocked in synchronous zoo_multi: the Rust
 *   drop-in releases the waiter reference via its pthread cancellation cleanup
 *   handler without writing to the caller's results array after cancellation,
 *   leaving the handle operational for subsequent requests, whereas the C
 *   client lacks a cancellation cleanup handler.
 *
 * zkconf-skip-st: the case tests the sync zoo_multi of the mt library
 */

#include "zkconf.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define UNTOUCHED 12345

static void quiet_watcher(zhandle_t *zh, int type, int state,
                          const char *path, void *ctx)
{
    (void)zh;
    (void)type;
    (void)state;
    (void)path;
    (void)ctx;
}

static void quiet_log(const char *msg)
{
    (void)msg;
}

/* Connects a child handle to host without emitting trace events. */
static zhandle_t *child_connect(const char *host)
{
    zhandle_t *zh = zookeeper_init2(host, quiet_watcher, 10000, NULL,
                                    NULL, 0, quiet_log);
    int i;
    for (i = 0; zh != NULL && i < 200; i++) {
        if (zoo_state(zh) == ZOO_CONNECTED_STATE) {
            return zh;
        }
        zkc_sleep_ms(50);
    }
    return NULL;
}

/*
 * Child body: returns 0 if every create result contains its created path and
 * ZOK, or 2 on mismatch.
 */
static int g_with_child;

static int child_container(void)
{
    zhandle_t *zh = child_connect(zkc_host(0));
    zoo_op_t ops[2];
    zoo_op_result_t res[2];
    char buf[2][64];
    int n = g_with_child ? 2 : 1;
    int rc;
    int ok;
    const char *path = g_with_child ? "/ldgb_c2" : "/ldgb_c1";
    char kid[64];
    if (zh == NULL) {
        return 3;
    }
    snprintf(kid, sizeof(kid), "%s/k", path);
    memset(buf, 0, sizeof(buf));
    memset(res, 0, sizeof(res));
    zoo_create_op_init(&ops[0], path, "", 0, &ZOO_OPEN_ACL_UNSAFE,
                       ZOO_CONTAINER, buf[0], sizeof(buf[0]));
    zoo_create_op_init(&ops[1], kid, "k", 1, &ZOO_OPEN_ACL_UNSAFE, 0,
                       buf[1], sizeof(buf[1]));
    rc = zoo_multi(zh, n, ops, res);
    ok = rc == ZOK && res[0].err == ZOK && res[0].value == buf[0] &&
         strcmp(buf[0], path) == 0;
    if (g_with_child) {
        ok = ok && res[1].err == ZOK && strcmp(buf[1], kid) == 0;
    }
    zookeeper_close(zh);
    return ok ? 0 : 2;
}

/* Synchronous zoo_multi execution context on a helper thread. */
struct multi_job {
    zhandle_t *zh;
    zoo_op_t ops[2];
    zoo_op_result_t res[2];
    char buf[64];
    struct Stat st;
    int rc;
};

static void *multi_thread(void *arg)
{
    struct multi_job *j = arg;
    j->rc = zoo_multi(j->zh, 2, j->ops, j->res);
    return NULL;
}

static void job_init(struct multi_job *j, zhandle_t *zh, const char *path)
{
    int i;
    memset(j, 0, sizeof(*j));
    j->zh = zh;
    zoo_create_op_init(&j->ops[0], path, "a", 1, &ZOO_OPEN_ACL_UNSAFE, 0,
                       j->buf, sizeof(j->buf));
    zoo_set_op_init(&j->ops[1], path, "b", 1, -1, &j->st);
    for (i = 0; i < 2; i++) {
        j->res[i].err = UNTOUCHED;
    }
}

/*
 * Launches zoo_multi on a helper thread while server replies are held at the
 * proxy, then invokes end(zh) to terminate the in-flight request.
 */
static void held_multi(struct multi_job *j, void (*end)(zhandle_t *zh))
{
    pthread_t th;
    zkc_proxy_hold(1);
    if (pthread_create(&th, NULL, multi_thread, j) != 0) {
        zkc_fail("pthread_create failed");
        zkc_proxy_hold(0);
        return;
    }
    zkc_sleep_ms(500);
    end(j->zh);
    pthread_join(th, NULL);
    zkc_proxy_hold(0);
}

static void end_reset(zhandle_t *zh)
{
    (void)zh;
    zkc_proxy_reset();
}

static void end_close(zhandle_t *zh)
{
    zkc_close(zh);
}

/*
 * Subprocess scenario: cancels a worker thread blocked in zoo_multi while the
 * proxy holds the server response, then releases the held response and verifies
 * that a subsequent zoo_exists succeeds on the same handle without late writes
 * to the heap-allocated results array or path buffer, returning 0 on clean
 * cancellation, 2 on late buffer mutation, 4 on subsequent request failure, or
 * 3 on harness setup failure.
 */
static int child_cancel(void)
{
    static char path[64];
    struct multi_job *j;
    struct Stat st;
    const char *px;
    zhandle_t *zh;
    pthread_t th;
    void *ret = NULL;
    int rc;
    px = zkc_proxy_start(zkc_host(0));
    zh = px == NULL ? NULL : child_connect(px);
    j = malloc(sizeof(*j));
    if (zh == NULL || j == NULL) {
        return 3;
    }
    snprintf(path, sizeof(path), "/ldgb_m3_%ld", (long)getpid());
    job_init(j, zh, path);
    zkc_proxy_hold(1);
    if (pthread_create(&th, NULL, multi_thread, j) != 0) {
        return 3;
    }
    zkc_sleep_ms(500);
    if (pthread_cancel(th) != 0 || pthread_join(th, &ret) != 0 ||
        ret != PTHREAD_CANCELED) {
        return 3;
    }
    zkc_proxy_hold(0);
    rc = zoo_exists(zh, "/", 0, &st);
    if (j->res[0].err != UNTOUCHED || j->res[1].err != UNTOUCHED ||
        j->buf[0] != '\0') {
        return 2;
    }
    return rc == ZOK ? 0 : 4;
}

/* Both libraries fail every result slot of a multi that a teardown ends. */
static void check_mul05(const char *what, const struct multi_job *j)
{
    int filled = j->res[0].err == j->rc && j->res[1].err == j->rc &&
                 j->res[0].value == NULL && j->res[1].stat == NULL;
    zkc_dev("MUL-05", j->rc != ZOK && filled,
            "%s: rc=%s results[].err=%d,%d value=%s stat=%s (want: rc, NULL)",
            what, zkc_rc(j->rc), j->res[0].err, j->res[1].err,
            j->res[0].value == NULL ? "NULL" : "set",
            j->res[1].stat == NULL ? "NULL" : "set");
}

int main(int argc, char **argv)
{
    const char *res;
    const char *px;
    zhandle_t *zh;
    struct multi_job job;
    int rust;

    zkc_init(argc, argv, "ldg_b_multi", 1, "DEV", "ignore");
    rust = zkc_is_rust();

    /* Execute container create child scenarios first before opening parent handles. */
    g_with_child = 0;
    res = zkc_child("MUL-07 container create alone", child_container, 20000);
    zkc_dev("MUL-07", strcmp(res, "exit:0") == 0,
            "container create alone: %s (want: exit:0)", res);
    g_with_child = 1;
    res = zkc_child("MUL-07 container create then create", child_container,
                    20000);
    zkc_dev("MUL-07", strcmp(res, "exit:0") == 0,
            "container create then create: %s (want: exit:0)", res);

    /* Run the cancellation subprocess before starting the parent proxy instance. */
    res = zkc_child("CAN-03 cancel a zoo_multi waiter", child_cancel, 15000);
    zkc_dev("CAN-03", rust ? strcmp(res, "exit:0") == 0 : 1,
            "cancelled zoo_multi waiter: %s (rust: exit:0)", res);

    px = zkc_proxy_start(zkc_host(0));
    if (px == NULL) {
        return zkc_finish();
    }

    /* Transport error population under connection loss induced by a proxy reset. */
    zh = zkc_connect(px, 10000, 0);
    if (zh == NULL) {
        return zkc_finish();
    }
    job_init(&job, zh, "/ldgb_m1");
    held_multi(&job, end_reset);
    check_mul05("teardown", &job);
    zkc_close(zh);

    /* Transport error population under concurrent handle close. */
    zh = zkc_connect(px, 10000, 0);
    if (zh == NULL) {
        return zkc_finish();
    }
    job_init(&job, zh, "/ldgb_m2");
    held_multi(&job, end_close);
    check_mul05("close", &job);

    zkc_proxy_stop();
    return zkc_finish();
}
