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
 * Chroot path mapping and namespace isolation. Mode: PER-ROLE.
 *
 * Invariants:
 * - A handle with a chroot and a handle with no chroot reject the same
 *   invalid client paths: NULL, "", "x", "2", "2/x" and "x/y". Each call
 *   returns ZBADARGUMENTS and calls no completion. This applies to every
 *   request type, to zoo_awget, to watch removals and to multi sub-ops.
 * - Invalid paths do not change the chroot node or its sibling nodes
 *   "/ch2" and "/chx".
 * - A sequential create of "/" on a chrooted handle makes a child of the
 *   chroot node. The client gets the path "/0000000000". The same rule
 *   applies to a create sub-op of a multi.
 * - Other operations on "/" use the chroot node.
 * - Cluster configuration is not in the chroot namespace. Synchronous and
 *   asynchronous configuration reads on a chrooted handle read
 *   "/zookeeper/config" and get the same data as a handle with no chroot.
 * - A chrooted handle logs no "does not include chroot path" error for
 *   these steps.
 *
 * zkconf-flavors: mt st
 */

#include "zkconf.h"
#include "zkconf_sync.h"

#include <string.h>

static zhandle_t *g_plain;

static void call(const char *what, int rc)
{
    zkc_ev("call", "%s -> %s", what, zkc_rc(rc));
}

/* Runs every request type with one invalid path and records the codes. */
static void bad_path(zhandle_t *zh, const char *label, const char *path)
{
    const char *shown = path == NULL ? "NULL" : path;
    char pb[64];
    zoo_op_t op;
    zoo_op_result_t res;
    int rc[11];
    int ncb;
    memset(pb, 0, sizeof(pb));
    memset(&res, 0, sizeof(res));
    rc[0] = zoo_acreate(zh, path, "", 0, &ZOO_OPEN_ACL_UNSAFE, 0,
                        zkc_string_cb, "bad");
    rc[1] = zoo_acreate(zh, path, "", 0, &ZOO_OPEN_ACL_UNSAFE, ZOO_SEQUENCE,
                        zkc_string_cb, "bad");
    rc[2] = zoo_aexists(zh, path, 0, zkc_stat_cb, "bad");
    rc[3] = zoo_aget(zh, path, 0, zkc_data_cb, "bad");
    rc[4] = zoo_awget(zh, path, zkc_watcher, "bad-w", zkc_data_cb, "bad");
    rc[5] = zoo_aset(zh, path, "x", 1, -1, zkc_stat_cb, "bad");
    rc[6] = zoo_adelete(zh, path, -1, zkc_void_cb, "bad");
    rc[7] = zoo_aget_children(zh, path, 0, zkc_strings_cb, "bad");
    rc[8] = zoo_aremove_all_watches(zh, path, ZWATCHTYPE_ANY, 1, zkc_void_cb,
                                    "bad");
    rc[9] = zoo_aremove_all_watches(zh, path, ZWATCHTYPE_ANY, 0, zkc_void_cb,
                                    "bad");
    zoo_create_op_init(&op, path, "", 0, &ZOO_OPEN_ACL_UNSAFE, 0, pb,
                       sizeof(pb));
    rc[10] = zoo_amulti(zh, 1, &op, &res, zkc_void_cb, "bad");
    ncb = zkc_await_none("cb", 500);
    zkc_ev("check",
           "%s path \"%s\": create=%s seq=%s exists=%s get=%s wget=%s "
           "set=%s delete=%s children=%s rm_local=%s rm=%s multi=%s "
           "callbacks=%d pb=\"%s\"",
           label, shown, zkc_rc(rc[0]), zkc_rc(rc[1]), zkc_rc(rc[2]),
           zkc_rc(rc[3]), zkc_rc(rc[4]), zkc_rc(rc[5]), zkc_rc(rc[6]),
           zkc_rc(rc[7]), zkc_rc(rc[8]), zkc_rc(rc[9]), zkc_rc(rc[10]), ncb,
           pb);
}

static void show_node(const char *path)
{
    struct Stat st;
    int rc;
    memset(&st, 0, sizeof(st));
    rc = zkcs_exists(g_plain, path, 0, &st);
    zkc_ev("check", "%s -> %s version=%d children=%d", path, zkc_rc(rc),
           st.version, st.numChildren);
}

/* Counts the sequence nodes next to the chroot node. A create of "/" must not make them. */
static void count_escaped(void)
{
    struct String_vector sv;
    int outside = 0;
    int i;
    int rc = zkcs_get_children(g_plain, "/", 0, &sv);
    if (rc == ZOK) {
        for (i = 0; i < sv.count; i++) {
            if (strncmp(sv.data[i], "ch0", 3) == 0) {
                outside++;
            }
        }
        deallocate_String_vector(&sv);
    }
    zkc_ev("check", "children of / -> %s outside=%d", zkc_rc(rc), outside);
}

static void seq_on_root(zhandle_t *ch)
{
    char p0[64];
    zoo_op_t op;
    zoo_op_result_t res;
    struct String_vector sv;
    struct Stat st;
    int rc;
    call("chroot zoo_acreate / ZOO_SEQUENCE",
         zoo_acreate(ch, "/", "", 0, &ZOO_OPEN_ACL_UNSAFE, ZOO_SEQUENCE,
                     zkc_string_cb, "seq-root"));
    zkc_await("cb", 1, 10000);
    memset(p0, 0, sizeof(p0));
    memset(&res, 0, sizeof(res));
    zoo_create_op_init(&op, "/", "", 0, &ZOO_OPEN_ACL_UNSAFE, ZOO_SEQUENCE,
                       p0, sizeof(p0));
    call("chroot zoo_amulti create / ZOO_SEQUENCE",
         zoo_amulti(ch, 1, &op, &res, zkc_void_cb, "multi-seq"));
    zkc_await("cb", 1, 10000);
    zkc_ev("check", "multi seq on / -> err=%s value=\"%s\"", zkc_rc(res.err),
           p0);
    show_node("/ch");
    show_node("/ch/0000000000");
    show_node("/ch/0000000001");
    count_escaped();
    /* Other operations on "/" use the chroot node. */
    memset(&st, 0, sizeof(st));
    rc = zkcs_exists(ch, "/", 0, &st);
    zkc_ev("check", "chroot exists / -> %s children=%d", zkc_rc(rc),
           st.numChildren);
    rc = zkcs_get_children(ch, "/", 0, &sv);
    if (rc == ZOK) {
        zkc_ev("check", "chroot get_children / -> %s count=%d first=%s",
               zkc_rc(rc), sv.count, sv.count > 0 ? sv.data[0] : "-");
        deallocate_String_vector(&sv);
    } else {
        zkc_ev("check", "chroot get_children / -> %s", zkc_rc(rc));
    }
}

static void getconfig(zhandle_t *ch)
{
#ifdef THREADED
    char buf[1024];
    char buf_ch[1024];
    int len = sizeof(buf);
    int len_ch = sizeof(buf_ch);
    struct Stat st;
    struct Stat st_ch;
    int rc;
    int rc_ch;
    rc = zoo_getconfig(g_plain, 0, buf, &len, &st);
    rc_ch = zoo_getconfig(ch, 0, buf_ch, &len_ch, &st_ch);
    zkc_ev("check", "zoo_getconfig plain=%s chroot=%s same=%d", zkc_rc(rc),
           zkc_rc(rc_ch),
           rc == ZOK && rc_ch == ZOK && len == len_ch &&
               (len <= 0 || memcmp(buf, buf_ch, (size_t)len) == 0) &&
               st.mzxid == st_ch.mzxid);
    len_ch = sizeof(buf_ch);
    rc_ch = zoo_wgetconfig(ch, zkc_watcher, "cfg-w", buf_ch, &len_ch, &st_ch);
    zkc_ev("check", "zoo_wgetconfig chroot=%s same=%d", zkc_rc(rc_ch),
           rc == ZOK && rc_ch == ZOK && len == len_ch &&
               st.mzxid == st_ch.mzxid);
#endif
    call("chroot zoo_awgetconfig",
         zoo_awgetconfig(ch, zkc_watcher, "cfg-aw", zkc_data_cb, "cfg"));
    zkc_await("cb", 1, 10000);
}

int main(int argc, char **argv)
{
    static const char *const bad[] = {NULL, "", "x", "2", "2/x", "x/y"};
    char host[160];
    zhandle_t *ch;
    size_t i;

    zkc_init(argc, argv, "chroot", 1, "PER-ROLE", "ordered");
    g_plain = zkc_connect(zkc_host(0), 10000, 0);
    if (g_plain == NULL) {
        return zkc_finish();
    }
    call("zoo_create /ch", zkcs_create(g_plain, "/ch", "", 0,
                                       &ZOO_OPEN_ACL_UNSAFE, 0, NULL, 0));
    call("zoo_create /ch2", zkcs_create(g_plain, "/ch2", "", 0,
                                        &ZOO_OPEN_ACL_UNSAFE, 0, NULL, 0));
    call("zoo_create /chx", zkcs_create(g_plain, "/chx", "", 0,
                                        &ZOO_OPEN_ACL_UNSAFE, 0, NULL, 0));
    snprintf(host, sizeof(host), "%s/ch", zkc_host(0));
    ch = zkc_connect(host, 10000, 0);
    if (ch != NULL) {
        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            bad_path(g_plain, "plain", bad[i]);
            bad_path(ch, "chroot", bad[i]);
        }
        /* Invalid paths leave the chroot node and its siblings unchanged. */
        show_node("/ch");
        show_node("/ch2");
        show_node("/chx");
        seq_on_root(ch);
        getconfig(ch);
        zkc_close(ch);
    }
    zkc_close(g_plain);
    return zkc_finish();
}
