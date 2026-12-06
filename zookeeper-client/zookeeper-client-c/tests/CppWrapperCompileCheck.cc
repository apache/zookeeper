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

// Compile-only check of zookeeper.hpp, with strict warnings as errors. Autotools checks C++11 to
// C++20 in both build modes. CMake checks C++11 and C++17 in the configured mode. Both check
// with and without exceptions. Nothing here runs. The calls make the compiler instantiate the
// templates, so their bodies get the same checks as the other inline code.

#include "zookeeper.hpp"

#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

namespace {

void check_values_watcher(const zookeeper::watch_event &) {}

void check_values() {
    zookeeper::node_data absent;
    zookeeper::node_data present(std::string("x"));
    (void)(absent == present);
    (void)present.value_or("y");
    (void)(*present).size();
    (void)present->size();
    zookeeper::data_view view(present);
    (void)view.c_length();
    (void)(~zookeeper::permission::read);
    (void)(~zookeeper::interest_flags::read);
    (void)(~zookeeper::init_flags::readonly);
    zookeeper::acl entry(zookeeper::permission::all, "world", "anyone");
    (void)(entry == zookeeper::open_acl_unsafe()[0]);
    (void)(zookeeper::znode_stat() == zookeeper::znode_stat());
    (void)(zookeeper::client_id() == zookeeper::client_id());
    (void)(zookeeper::watch_event() == zookeeper::watch_event());
    std::unordered_set<zookeeper::watch_handle> handles;
    handles.insert(zookeeper::watch_handle());
    zookeeper::multi_op op = zookeeper::multi_op::set("/a", "b", zookeeper::any_version);
    (void)op.data().has_value();
    zookeeper::set_debug_level(zookeeper::log_level::warn);
    zookeeper::set_log_stream(nullptr);
    (void)zookeeper::version_string();
    std::error_code ec = zookeeper::make_error_code(zookeeper::error_code::no_node);
    (void)zookeeper::is_retryable(ec);
    (void)zookeeper::is_api_error(ec);
}

void check_session(zookeeper::session &s) {
    using namespace zookeeper;
    std::error_code ec;
    const auto watcher = [](const watch_event &) {};
    connect_options opts;
    opts.recv_timeout = std::chrono::milliseconds(5000);
    session other = session::connect("127.0.0.1:2181", opts, ec);
    other.close(ec);
    (void)s.state();
    (void)s.is_unrecoverable();
    (void)s.get_client_id(ec);
    (void)s.recv_timeout(ec);
    s.set_watcher(watcher, ec);

    s.async_create("/a", null_data, open_acl_unsafe(), create_mode::persistent,
                   [](std::error_code, const std::string &) {}, ec);
    s.async_create_ttl("/a", "x", open_acl_unsafe(), ttl_create_mode::persistent,
                       std::chrono::milliseconds(1000),
                       [](std::error_code, const std::string &) {}, ec);
    s.async_remove("/a", any_version, [](std::error_code) {}, ec);
    s.async_exists("/a", true, [](std::error_code, const znode_stat &) {}, ec);
    (void)s.async_exists("/a", watcher, [](std::error_code, const znode_stat &) {}, ec);
    s.async_get("/a", false, [](std::error_code, const node_data &, const znode_stat &) {}, ec);
    (void)s.async_get("/a", watcher,
                      [](std::error_code, const node_data &, const znode_stat &) {}, ec);
    s.async_set("/a", "x", any_version, [](std::error_code, const znode_stat &) {}, ec);
    s.async_get_children("/a", false,
                         [](std::error_code, const std::vector<std::string> &) {}, ec);
    (void)s.async_get_children("/a", watcher,
                               [](std::error_code, const std::vector<std::string> &) {}, ec);
    s.async_get_children2(
        "/a", false,
        [](std::error_code, const std::vector<std::string> &, const znode_stat &) {}, ec);
    (void)s.async_get_children2(
        "/a", watcher,
        [](std::error_code, const std::vector<std::string> &, const znode_stat &) {}, ec);
    s.async_get_acl("/a", [](std::error_code, const std::vector<acl> &, const znode_stat &) {},
                    ec);
    s.async_sync("/a", [](std::error_code, const std::string &) {}, ec);
    s.async_add_auth("digest", "u:p", [](std::error_code) {}, ec);
    s.async_multi({multi_op::check("/a", 0)}, [](std::error_code, const multi_result &) {}, ec);
    s.async_remove_watch(watch_handle(), false, [](std::error_code) {}, ec);
    s.async_remove_all_watches("/a", watch_type::any, false, [](std::error_code) {}, ec);

    // Each kind of watcher argument takes its own path through deduction and the overload
    // choice against the `bool watch` forms.
    const auto data_cb = [](std::error_code, const node_data &, const znode_stat &) {};
    void (*fn_watcher)(const watch_event &) = [](const watch_event &) {};
    watcher_callback fn_object = watcher;
    (void)s.async_get("/a", [](const watch_event &) {}, data_cb, ec);
    (void)s.async_get("/a", [&ec](const watch_event &) { (void)ec; }, data_cb, ec);
    (void)s.async_get("/a", fn_watcher, data_cb, ec);
    (void)s.async_get("/a", &check_values_watcher, data_cb, ec);
    (void)s.async_get("/a", fn_object, data_cb, ec);
    (void)s.async_get("/a", watcher_callback(watcher), data_cb, ec);

#ifdef THREADED
    (void)s.create("/a", "x", open_acl_unsafe(), create_mode::persistent, ec);
    (void)s.create_ttl("/a", "x", open_acl_unsafe(), ttl_create_mode::persistent_sequential,
                       std::chrono::milliseconds(1000), ec);
    s.remove("/a", any_version, ec);
    znode_stat st;
    watch_handle handle;
    (void)s.exists("/a", true, ec, &st);
    (void)s.exists("/a", watcher, ec, &st, &handle);
    (void)s.get("/a", false, ec);
    (void)s.get("/a", watcher, ec, 16, &handle);
    (void)s.set("/a", "x", any_version, ec);
    (void)s.get_children("/a", false, ec);
    (void)s.get_children("/a", watcher, ec, &handle);
    (void)s.get_children2("/a", false, ec);
    (void)s.get_children2("/a", watcher, ec, &handle);
    (void)s.get_acl("/a", ec);
    (void)s.multi({multi_op::remove("/a")}, ec);
    s.remove_watch(handle, true, ec);
    s.remove_all_watches("/a", watch_type::data, false, ec);
#else
    interest_info info = s.interest(ec);
    s.process(info.events, ec);
#endif

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    session thrown("127.0.0.1:2181", std::chrono::milliseconds(5000));
    thrown.close();
    s.async_get("/a", watcher, [](std::error_code, const node_data &, const znode_stat &) {});
    (void)s.async_exists("/a", watcher, [](std::error_code, const znode_stat &) {});
    (void)s.async_get_children("/a", watcher,
                               [](std::error_code, const std::vector<std::string> &) {});
    (void)s.async_get_children2(
        "/a", watcher,
        [](std::error_code, const std::vector<std::string> &, const znode_stat &) {});
#ifdef THREADED
    (void)s.get("/a");
    (void)s.multi({multi_op::check("/a", 0)});
    (void)s.exists("/a", watcher, &st, &handle);
    (void)s.get("/a", watcher, 16, &handle);
    (void)s.get_children("/a", watcher, &handle);
    (void)s.get_children2("/a", watcher, &handle);
#endif
#endif
}

} // namespace

int main() {
    check_values();
    zookeeper::session s;
    check_session(s);
    return 0;
}
