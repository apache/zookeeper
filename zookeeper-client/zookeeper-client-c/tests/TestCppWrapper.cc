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

#include <cppunit/extensions/HelperMacros.h>
#include "CppAssertHelper.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifndef WIN32
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// Treat warnings as errors in the wrapper and in this test. Automake cannot set flags for one
// source file, so a pragma does it here for both builds. It comes after the third-party
// includes, so a warning in an external header cannot break the build.
#if defined(__GNUC__)
#pragma GCC diagnostic error "-Wall"
#pragma GCC diagnostic error "-Wextra"
#endif

#include "zookeeper.hpp"
#include "Util.h"

using namespace zookeeper;

namespace {

const char *kHostPorts = "127.0.0.1:22181";
#ifdef HAVE_OPENSSL_H
const char *kTlsHostPorts = "127.0.0.1:22281";
#endif

// The process ID keeps the paths of zktest-st and zktest-mt apart when they share a server, and
// a failed run leaves nodes behind.
std::string unique_path(const char *prefix) {
    static std::atomic<int> counter{0};
    const int id = ++counter;
    return std::string("/cppwrapper_") + prefix + "_" +
           std::to_string(static_cast<long>(::getpid())) + "_" + std::to_string(id);
}

struct TokenState {
    std::atomic<int> live{0};
    std::atomic<int> destroyed{0};
};

class Token {
public:
    Token(std::shared_ptr<TokenState> state, std::shared_ptr<std::atomic<int>> per_token_destroyed)
        : state_(std::move(state)), per_token_(std::move(per_token_destroyed)) {
        state_->live.fetch_add(1, std::memory_order_relaxed);
    }

    ~Token() {
        state_->live.fetch_sub(1, std::memory_order_relaxed);
        state_->destroyed.fetch_add(1, std::memory_order_relaxed);
        if (per_token_) {
            per_token_->fetch_add(1, std::memory_order_relaxed);
        }
    }

    Token(const Token &) = delete;
    Token &operator=(const Token &) = delete;

private:
    std::shared_ptr<TokenState> state_;
    std::shared_ptr<std::atomic<int>> per_token_;
};

struct TrackedHandle {
    std::shared_ptr<Token> token;
    std::shared_ptr<std::atomic<int>> destroyed_count;
};

TrackedHandle make_token(const std::shared_ptr<TokenState> &state) {
    auto per = std::make_shared<std::atomic<int>>(0);
    auto tok = std::make_shared<Token>(state, per);
    return TrackedHandle{std::move(tok), std::move(per)};
}

template <typename Pred>
bool pump_until(session &sess, Pred pred, int timeout_ms = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return pred();
        }
#ifndef THREADED
        if (!sess.is_open()) {
            return pred();
        }
        std::error_code ec;
        interest_info info = sess.interest(ec);
        if (ec) {
            // C reports a lost or timed-out connection here while it reconnects. Keep pumping.
            if (!is_retryable(ec)) {
                return pred();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        fd_set rfds;
        fd_set wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        int max_fd = 0;
        if (info.fd != -1) {
            if ((info.events & interest_flags::read) != interest_flags::none) {
                FD_SET(info.fd, &rfds);
            }
            if ((info.events & interest_flags::write) != interest_flags::none) {
                FD_SET(info.fd, &wfds);
            }
            max_fd = info.fd + 1;
        }
        const long wait_ms = static_cast<long>(
            std::min<std::chrono::milliseconds::rep>(info.timeout.count(), 50));
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = wait_ms * 1000;
        ::select(max_fd, &rfds, &wfds, nullptr, &tv);
        interest_flags ready = interest_flags::none;
        if (info.fd != -1) {
            if (FD_ISSET(info.fd, &rfds)) {
                ready |= interest_flags::read;
            }
            if (FD_ISSET(info.fd, &wfds)) {
                ready |= interest_flags::write;
            }
        }
        if (sess.is_open()) {
            sess.process(ready, ec);
        }
#else
        (void)sess;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
#endif
    }
    return true;
}

template <typename Pred>
bool wait_condition(Pred pred, int timeout_ms = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return pred();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// A captureless watcher can only reach state at namespace scope.
std::atomic<int> g_captureless_changed{0};

// A free function watcher, passed as a non-null function pointer.
std::atomic<int> g_function_watcher_changed{0};

void function_watcher(const watch_event &evt) {
    if (evt.type == event_type::changed) {
        g_function_watcher_changed.fetch_add(1);
    }
}

// A watcher whose copy constructor fails as if memory were low. A `std::error_code` overload
// must report `system_error` and not throw.
struct throwing_copy_watcher {
    explicit throwing_copy_watcher(std::shared_ptr<std::atomic<int>> c) : calls(std::move(c)) {}
    throwing_copy_watcher(const throwing_copy_watcher &) { throw std::bad_alloc(); }
    throwing_copy_watcher &operator=(const throwing_copy_watcher &) = delete;
    void operator()(const watch_event &) const { calls->fetch_add(1); }
    std::shared_ptr<std::atomic<int>> calls;
};

// A completion callable whose move fails as if memory were low, when `fail` is set. It cannot be
// copied, so a helper that takes it by value does not compile.
struct throwing_move_callback {
    throwing_move_callback(std::shared_ptr<Token> t, bool f) : token(std::move(t)), fail(f) {}
    throwing_move_callback(const throwing_move_callback &) = delete;
    throwing_move_callback(throwing_move_callback &&other) : token(other.token), fail(other.fail) {
        if (fail) {
            throw std::bad_alloc();
        }
        other.token.reset();
    }
    void operator()() const {}
    std::shared_ptr<Token> token;
    bool fail;
};

session connect_and_wait(const char *hosts = kHostPorts) {
    std::shared_ptr<std::atomic<bool>> connected(new std::atomic<bool>(false));
    connect_options opts;
    opts.recv_timeout = std::chrono::milliseconds(10000);
    opts.watcher = [connected](const watch_event &evt) {
        if (evt.type == event_type::session) {
            connected->store(
                evt.state == session_state::connected ||
                evt.state == session_state::readonly,
                std::memory_order_release);
        }
    };
    std::error_code ec;
    session sess = session::connect(hosts, opts, ec);
    CPPUNIT_ASSERT(!ec);
    CPPUNIT_ASSERT(sess.is_open());
    CPPUNIT_ASSERT(pump_until(sess, [&]() {
        return connected->load(std::memory_order_acquire);
    }));
    return sess;
}

} // namespace

// C defines this state constant but does not declare it in zookeeper.h.
extern "C" const int ZOO_SSL_CONNECTING_STATE;

class Zookeeper_CppWrapper : public CPPUNIT_NS::TestFixture {
    CPPUNIT_TEST_SUITE(Zookeeper_CppWrapper);
    CPPUNIT_TEST(testConstantsMatchC);
    CPPUNIT_TEST(testErrorModel);
    CPPUNIT_TEST(testInputValidation);
    CPPUNIT_TEST(testMoveSemanticsAndClose);
    CPPUNIT_TEST(testAsyncCrudAndNullVsEmptyData);
    CPPUNIT_TEST(testOneShotWatchesAndTokenCleanup);
    CPPUNIT_TEST(testAddAuth);
    CPPUNIT_TEST(testCloseFromCallback);
    CPPUNIT_TEST(testCloseWithPendingRequests);
    CPPUNIT_TEST(testBoolWatchAndSetWatcher);
    CPPUNIT_TEST(testRejectedAddAuth);
    CPPUNIT_TEST(testThrowingOverloads);
    CPPUNIT_TEST(testAsyncMulti);
    CPPUNIT_TEST(testWatchRemoval);
    CPPUNIT_TEST(testCreateTtl);
    CPPUNIT_TEST(testUnarmedWatcherDestructorClosesSession);
    CPPUNIT_TEST(testMultiResultCollection);
    CPPUNIT_TEST(testCompletionContextAllocationFailure);
    CPPUNIT_TEST(testRemoveBeforeArmingReply);
    CPPUNIT_TEST(testCloseWithPendingRemovals);
    CPPUNIT_TEST(testValueTypesAndHelpers);
    CPPUNIT_TEST(testCloseResults);
    CPPUNIT_TEST(testWatcherCopyFailure);
    CPPUNIT_TEST(testForeignHandleAndFunctionWatcher);
#ifndef WIN32
    CPPUNIT_TEST(testCloseInForkChild);
#endif
#ifndef THREADED
    CPPUNIT_TEST(testCallbackDestroysSessionDuringClose);
#endif
#ifdef THREADED
    CPPUNIT_TEST(testSyncAbsentVsEmpty);
    CPPUNIT_TEST(testRemovalWaitsForRunningWatcher);
    CPPUNIT_TEST(testRemovalWaitsForSessionEventCall);
    CPPUNIT_TEST(testRemovalFromOwnWatcher);
    CPPUNIT_TEST(testRemoveAllRacesSyncWatchedRead);
    CPPUNIT_TEST(testSyncCrudAndExceptions);
    CPPUNIT_TEST(testSyncWatchedGetRetry);
    CPPUNIT_TEST(testSyncWatchedReads);
    CPPUNIT_TEST(testSyncMulti);
    CPPUNIT_TEST(testSessionExpiry);
    CPPUNIT_TEST(testSyncWatchRemoval);
    CPPUNIT_TEST(testSyncCallInAuthCallback);
#endif
#ifdef HAVE_OPENSSL_H
    CPPUNIT_TEST(testTlsConfigFormatting);
    CPPUNIT_TEST(testTlsSession);
#endif
#ifdef HAVE_CYRUS_SASL_H
    CPPUNIT_TEST(testSaslPasswordHook);
#endif
#if defined(HAVE_CYRUS_SASL_H) && defined(THREADED)
    CPPUNIT_TEST(testSaslSessionAndTeardown);
#endif
    CPPUNIT_TEST_SUITE_END();

    FILE *logfile;

public:
    Zookeeper_CppWrapper() : logfile(nullptr) {
        logfile = openlogfile("Zookeeper_CppWrapper");
    }

    ~Zookeeper_CppWrapper() {
        if (logfile != nullptr) {
            fflush(logfile);
            fclose(logfile);
            logfile = nullptr;
        }
    }

    void setUp() override {
        set_log_stream(logfile);
        set_debug_level(log_level::info);
    }

    void tearDown() override {
        set_log_stream(nullptr);
    }

    void testConstantsMatchC() {
        CPPUNIT_ASSERT_EQUAL(ZOO_SSL_CONNECTING_STATE,
                             static_cast<int>(session_state::ssl_connecting));
        // `closed` (0) has no C constant. C reports 0 for a handle while it reconnects.
        CPPUNIT_ASSERT_EQUAL(0, static_cast<int>(session_state::closed));
        CPPUNIT_ASSERT_EQUAL(ZOO_CREATED_EVENT, static_cast<int>(event_type::created));
        CPPUNIT_ASSERT_EQUAL(ZOO_DELETED_EVENT, static_cast<int>(event_type::deleted));
        CPPUNIT_ASSERT_EQUAL(ZOO_CHANGED_EVENT, static_cast<int>(event_type::changed));
        CPPUNIT_ASSERT_EQUAL(ZOO_CHILD_EVENT, static_cast<int>(event_type::child));
        CPPUNIT_ASSERT_EQUAL(ZOO_SESSION_EVENT, static_cast<int>(event_type::session));
        CPPUNIT_ASSERT_EQUAL(ZOO_NOTWATCHING_EVENT, static_cast<int>(event_type::not_watching));

        CPPUNIT_ASSERT_EQUAL(ZOO_EXPIRED_SESSION_STATE,
                             static_cast<int>(session_state::expired_session));
        CPPUNIT_ASSERT_EQUAL(ZOO_AUTH_FAILED_STATE, static_cast<int>(session_state::auth_failed));
        CPPUNIT_ASSERT_EQUAL(ZOO_CONNECTING_STATE, static_cast<int>(session_state::connecting));
        CPPUNIT_ASSERT_EQUAL(ZOO_ASSOCIATING_STATE, static_cast<int>(session_state::associating));
        CPPUNIT_ASSERT_EQUAL(ZOO_CONNECTED_STATE, static_cast<int>(session_state::connected));
        CPPUNIT_ASSERT_EQUAL(ZOO_READONLY_STATE, static_cast<int>(session_state::readonly));
        CPPUNIT_ASSERT_EQUAL(ZOO_NOTCONNECTED_STATE,
                             static_cast<int>(session_state::not_connected));

        CPPUNIT_ASSERT_EQUAL(ZOO_PERM_READ, static_cast<int>(permission::read));
        CPPUNIT_ASSERT_EQUAL(ZOO_PERM_WRITE, static_cast<int>(permission::write));
        CPPUNIT_ASSERT_EQUAL(ZOO_PERM_CREATE, static_cast<int>(permission::create));
        CPPUNIT_ASSERT_EQUAL(ZOO_PERM_DELETE, static_cast<int>(permission::remove));
        CPPUNIT_ASSERT_EQUAL(ZOO_PERM_ADMIN, static_cast<int>(permission::admin));
        CPPUNIT_ASSERT_EQUAL(ZOO_PERM_ALL, static_cast<int>(permission::all));

        CPPUNIT_ASSERT_EQUAL(ZOO_PERSISTENT, static_cast<int>(create_mode::persistent));
        CPPUNIT_ASSERT_EQUAL(ZOO_EPHEMERAL, static_cast<int>(create_mode::ephemeral));
        CPPUNIT_ASSERT_EQUAL(ZOO_PERSISTENT_SEQUENTIAL,
                             static_cast<int>(create_mode::persistent_sequential));
        CPPUNIT_ASSERT_EQUAL(ZOO_EPHEMERAL_SEQUENTIAL,
                             static_cast<int>(create_mode::ephemeral_sequential));
        CPPUNIT_ASSERT_EQUAL(ZOO_CONTAINER, static_cast<int>(create_mode::container));
        CPPUNIT_ASSERT_EQUAL(ZOO_PERSISTENT_WITH_TTL,
                             static_cast<int>(ttl_create_mode::persistent));
        CPPUNIT_ASSERT_EQUAL(ZOO_PERSISTENT_SEQUENTIAL_WITH_TTL,
                             static_cast<int>(ttl_create_mode::persistent_sequential));

        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZWATCHTYPE_CHILD),
                             static_cast<int>(watch_type::child));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZWATCHTYPE_DATA), static_cast<int>(watch_type::data));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZWATCHTYPE_ANY), static_cast<int>(watch_type::any));

        CPPUNIT_ASSERT_EQUAL(ZOOKEEPER_WRITE, static_cast<int>(interest_flags::write));
        CPPUNIT_ASSERT_EQUAL(ZOOKEEPER_READ, static_cast<int>(interest_flags::read));

        CPPUNIT_ASSERT_EQUAL(ZOO_READONLY, static_cast<int>(init_flags::readonly));
        CPPUNIT_ASSERT_EQUAL(ZOO_NO_LOG_CLIENTENV, static_cast<int>(init_flags::no_log_client_env));

        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZOO_LOG_LEVEL_ERROR),
                             static_cast<int>(log_level::error));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZOO_LOG_LEVEL_WARN),
                             static_cast<int>(log_level::warn));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZOO_LOG_LEVEL_INFO),
                             static_cast<int>(log_level::info));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZOO_LOG_LEVEL_DEBUG),
                             static_cast<int>(log_level::debug));

        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZOK), static_cast<int>(error_code::ok));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZSYSTEMERROR),
                             static_cast<int>(error_code::system_error));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZRUNTIMEINCONSISTENCY),
                             static_cast<int>(error_code::runtime_inconsistency));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZDATAINCONSISTENCY),
                             static_cast<int>(error_code::data_inconsistency));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZCONNECTIONLOSS),
                             static_cast<int>(error_code::connection_loss));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZMARSHALLINGERROR),
                             static_cast<int>(error_code::marshalling_error));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZUNIMPLEMENTED),
                             static_cast<int>(error_code::unimplemented));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZOPERATIONTIMEOUT),
                             static_cast<int>(error_code::operation_timeout));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZBADARGUMENTS),
                             static_cast<int>(error_code::bad_arguments));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZINVALIDSTATE),
                             static_cast<int>(error_code::invalid_state));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNEWCONFIGNOQUORUM),
                             static_cast<int>(error_code::new_config_no_quorum));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZRECONFIGINPROGRESS),
                             static_cast<int>(error_code::reconfig_in_progress));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZSSLCONNECTIONERROR),
                             static_cast<int>(error_code::ssl_connection_error));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZAPIERROR), static_cast<int>(error_code::api_error));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNONODE), static_cast<int>(error_code::no_node));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNOAUTH), static_cast<int>(error_code::no_auth));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZBADVERSION),
                             static_cast<int>(error_code::bad_version));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNOCHILDRENFOREPHEMERALS),
                             static_cast<int>(error_code::no_children_for_ephemerals));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNODEEXISTS),
                             static_cast<int>(error_code::node_exists));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNOTEMPTY), static_cast<int>(error_code::not_empty));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZSESSIONEXPIRED),
                             static_cast<int>(error_code::session_expired));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZINVALIDCALLBACK),
                             static_cast<int>(error_code::invalid_callback));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZINVALIDACL),
                             static_cast<int>(error_code::invalid_acl));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZAUTHFAILED),
                             static_cast<int>(error_code::auth_failed));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZCLOSING), static_cast<int>(error_code::closing));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNOTHING), static_cast<int>(error_code::nothing));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZSESSIONMOVED),
                             static_cast<int>(error_code::session_moved));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNOTREADONLY),
                             static_cast<int>(error_code::not_readonly));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZEPHEMERALONLOCALSESSION),
                             static_cast<int>(error_code::ephemeral_on_local_session));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZNOWATCHER),
                             static_cast<int>(error_code::no_watcher));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZRECONFIGDISABLED),
                             static_cast<int>(error_code::reconfig_disabled));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZSESSIONCLOSEDREQUIRESASLAUTH),
                             static_cast<int>(error_code::session_closed_require_sasl_auth));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZTHROTTLEDOP),
                             static_cast<int>(error_code::throttled_op));
    }

    void testErrorModel() {
        CPPUNIT_ASSERT_EQUAL(std::string("zookeeper"), std::string(error_category().name()));

        std::error_code ok_ec = error_code::ok;
        CPPUNIT_ASSERT(!ok_ec);
        CPPUNIT_ASSERT(ok_ec == error_code::ok);

        std::error_code nonode_ec = error_code::no_node;
        CPPUNIT_ASSERT(static_cast<bool>(nonode_ec));
        CPPUNIT_ASSERT(nonode_ec == error_code::no_node);
        CPPUNIT_ASSERT_EQUAL(std::string(zerror(ZNONODE)), nonode_ec.message());

        CPPUNIT_ASSERT(is_api_error(error_code::no_node));
        CPPUNIT_ASSERT(is_api_error(nonode_ec));
        CPPUNIT_ASSERT(!is_api_error(error_code::connection_loss));
        CPPUNIT_ASSERT(!is_api_error(std::make_error_code(std::errc::invalid_argument)));

        CPPUNIT_ASSERT(is_retryable(error_code::connection_loss));
        CPPUNIT_ASSERT(is_retryable(error_code::operation_timeout));
        CPPUNIT_ASSERT(is_retryable(error_code::throttled_op));
        CPPUNIT_ASSERT(!is_retryable(error_code::no_node));

        // A shared library loaded with RTLD_LOCAL has its own category object. The predicates
        // still accept it, because they also compare the category name.
        struct other_copy_category final : std::error_category {
            const char *name() const noexcept override { return "zookeeper"; }
            std::string message(int) const override { return "copy"; }
        };
        static const other_copy_category other_copy;
        CPPUNIT_ASSERT(is_api_error(std::error_code(ZNONODE, other_copy)));
        CPPUNIT_ASSERT(is_retryable(std::error_code(ZCONNECTIONLOSS, other_copy)));
        // A category with another name is still rejected, even with a value in the ZooKeeper
        // range.
        CPPUNIT_ASSERT(!is_api_error(std::error_code(ZNONODE, std::generic_category())));
        CPPUNIT_ASSERT(!is_retryable(std::error_code(ZCONNECTIONLOSS, std::generic_category())));

        error ex(error_code::bad_version, "set", "/test/node");
        CPPUNIT_ASSERT(ex.status() == error_code::bad_version);
        CPPUNIT_ASSERT(ex.status() == error_code::bad_version);
        CPPUNIT_ASSERT_EQUAL(std::string("set"), ex.operation());
        CPPUNIT_ASSERT_EQUAL(std::string("/test/node"), ex.path());
        CPPUNIT_ASSERT(std::string(ex.what()).find("/test/node") != std::string::npos);
    }

    void testInputValidation() {
        // An empty session rejects all operations with invalid_state. Bad arguments are a
        // different error, so callers can tell the two apart.
        session empty;
        std::error_code ec;
        empty.get_client_id(ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.recv_timeout(ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.set_watcher(watcher_callback(), ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_remove("/x", -1, [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_exists("/x", false, [](std::error_code, const znode_stat &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_get(
            "/x", false, [](std::error_code, const node_data &, const znode_stat &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_set("/x", "a", -1, [](std::error_code, const znode_stat &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_get_children(
            "/x", false, [](std::error_code, const std::vector<std::string> &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_get_children2(
            "/x",
            false,
            [](std::error_code, const std::vector<std::string> &, const znode_stat &) {},
            ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_get_acl(
            "/x", [](std::error_code, const std::vector<acl> &, const znode_stat &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_sync("/x", [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_add_auth("digest", "u:p", [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_create_ttl("/x", "a", open_acl_unsafe(), ttl_create_mode::persistent,
                               std::chrono::milliseconds(1000),
                               [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_multi({multi_op::check("/x", 0)},
                          [](std::error_code, const multi_result &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_remove_watch(watch_handle(), false, [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.async_remove_all_watches("/x", watch_type::any, false, [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
#ifndef THREADED
        empty.interest(ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.process(interest_flags::read, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
#else
        empty.create("/x", null_data, open_acl_unsafe(), create_mode::persistent, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.remove("/x", -1, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.exists("/x", false, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.get("/x", false, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.set("/x", "a", -1, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.get_children("/x", false, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.get_children2("/x", false, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.get_acl("/x", ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.create_ttl("/x", "a", open_acl_unsafe(), ttl_create_mode::persistent,
                         std::chrono::milliseconds(1000), ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.remove_watch(watch_handle(), false, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.remove_all_watches("/x", watch_type::any, false, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        empty.multi({multi_op::check("/x", 0)}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
#endif

        // Connect validation.
        session::connect(nullptr, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        session::connect("", ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        std::string nul_hosts("127.0.0.1\0:22181", 16);
        session::connect(nul_hosts, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        connect_options bad_to;
        bad_to.recv_timeout = std::chrono::milliseconds(0);
        session::connect(kHostPorts, bad_to, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        bad_to.recv_timeout = std::chrono::milliseconds(-5);
        session::connect(kHostPorts, bad_to, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        bad_to.recv_timeout = std::chrono::milliseconds(static_cast<std::int64_t>(INT_MAX) + 1);
        session::connect(kHostPorts, bad_to, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        // A flag bit that is not an `init_flags` value is not valid.
        connect_options bad_flags;
        bad_flags.flags = static_cast<init_flags>(0x100);
        session::connect(kHostPorts, bad_flags, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);

        // data_view validation.
        data_view null_dv(null_data);
        CPPUNIT_ASSERT(null_dv.valid());
        CPPUNIT_ASSERT(null_dv.is_null());
        CPPUNIT_ASSERT_EQUAL(-1, null_dv.c_length());
        CPPUNIT_ASSERT(null_dv.data() == nullptr);

        data_view empty_dv("");
        CPPUNIT_ASSERT(empty_dv.valid());
        CPPUNIT_ASSERT(!empty_dv.is_null());
        CPPUNIT_ASSERT_EQUAL(0, empty_dv.c_length());
        CPPUNIT_ASSERT(empty_dv.data() != nullptr);

        data_view bad_null_ptr(nullptr);
        CPPUNIT_ASSERT(!bad_null_ptr.valid());
        data_view bad_null_len(static_cast<const char *>(nullptr), 5);
        CPPUNIT_ASSERT(!bad_null_len.valid());
        data_view bad_huge("x", static_cast<std::size_t>(INT_MAX) + 1);
        CPPUNIT_ASSERT(!bad_huge.valid());

        // A multi_op checks its arguments when a factory builds it.
        CPPUNIT_ASSERT(multi_op::create("/m", "d", open_acl_unsafe()).valid());
        CPPUNIT_ASSERT(!multi_op::create("/m", "d", std::vector<acl>()).valid());
        CPPUNIT_ASSERT(!multi_op::create(nullptr, "d", open_acl_unsafe()).valid());
        CPPUNIT_ASSERT(!multi_op::set("/m", bad_huge).valid());
        // A mode value outside the enum, made with a cast, is not valid.
        CPPUNIT_ASSERT(!multi_op::create("/m", "d", open_acl_unsafe(),
                                         static_cast<create_mode>(5)).valid());
        CPPUNIT_ASSERT(multi_op::check("/m", 3).version() == 3);

#ifdef HAVE_OPENSSL_H
        // A tls_config checks its fields at construction.
        CPPUNIT_ASSERT(tls_config("/tmp/ca.crt").valid());
        CPPUNIT_ASSERT(!tls_config("").valid());
        CPPUNIT_ASSERT(!tls_config("/tmp/a,b.crt").valid());
        CPPUNIT_ASSERT(!tls_config("/tmp/ca.crt", "/tmp/c.crt", "").valid());
        CPPUNIT_ASSERT(!tls_config("/tmp/ca.crt", "", "", "pass").valid());
        CPPUNIT_ASSERT(!tls_config("/tmp/ca.crt", "/tmp/c,1.crt", "/tmp/k.pem").valid());
        CPPUNIT_ASSERT(!tls_config("/tmp/ca.crt", "/tmp/c.crt", "/tmp/k,1.pem").valid());
        CPPUNIT_ASSERT(!tls_config(std::string("/tmp/ca\0x.crt", 13)).valid());
        CPPUNIT_ASSERT(!tls_config(nullptr).valid());
#endif

        // Embedded NUL validation on connected session.
        session sess = connect_and_wait();

        // A custom-watcher read needs a watcher. An empty one, or a null function pointer, is
        // a caller error and must not give a read without a watch.
        watch_handle no_handle = sess.async_get(
            "/", watcher_callback(),
            [](std::error_code, const node_data &, const znode_stat &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT(!no_handle.valid());
        void (*null_watcher)(const watch_event &) = nullptr;
        sess.async_exists("/", null_watcher, [](std::error_code, const znode_stat &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
#ifdef THREADED
        sess.get("/", watcher_callback(), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        sess.get_children("/", null_watcher, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
#endif
        std::string nul_path("/bad\0path", 9);
        sess.async_create(nul_path, "v", open_acl_unsafe(), create_mode::persistent,
                          [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);

        std::vector<acl> bad_acls = {acl(permission::all, std::string("dig\0est", 7), "id")};
        sess.async_create("/valid", "v", bad_acls, create_mode::persistent,
                          [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        bad_acls = {acl(permission::all, "digest", std::string("i\0d", 3))};
        sess.async_create("/valid", "v", bad_acls, create_mode::persistent,
                          [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        // A permission bit outside `permission::all` must not reach the server.
        bad_acls = {acl(0x40, "world", "anyone")};
        sess.async_create("/valid", "v", bad_acls, create_mode::persistent,
                          [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT(!multi_op::create("/m", "d", bad_acls).valid());

        sess.async_create("/valid", "v", std::vector<acl>(), create_mode::persistent,
                          [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);

        sess.async_set("/valid", bad_huge, -1, [](std::error_code, const znode_stat &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);

        sess.async_add_auth(nullptr, "u:p", [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        sess.async_add_auth(std::string("dig\0est", 7), "u:p", [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);

#ifdef HAVE_OPENSSL_H
        session::connect_tls(kTlsHostPorts, tls_config(""), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        session::connect_tls(kTlsHostPorts, tls_config("/tmp/a,b.crt"), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        session::connect_tls(kTlsHostPorts, tls_config("/tmp/ca.crt", "/tmp/c.crt", ""), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        session::connect_tls(kTlsHostPorts, tls_config("/tmp/ca.crt", "", "", "pass"), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        session::connect_tls(
            kTlsHostPorts, tls_config("/tmp/ca.crt", "/tmp/c.crt", "/tmp/k.pem", "pa,ss"), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        // C would read the files later on its I/O thread and report a failure only in its log.
        // The wrapper checks that each file opens, and errno tells why it does not.
        session::connect_tls(kTlsHostPorts, tls_config("/nonexistent/cppwrapper/ca.crt"), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(ENOENT, errno);
        // The client certificate and the key are checked too.
        session::connect_tls(kTlsHostPorts,
                             tls_config("/tmp/certs/root.crt", "/nonexistent/cppwrapper/c.crt",
                                        "/tmp/certs/clientkey.pem"),
                             ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(ENOENT, errno);
        session::connect_tls(kTlsHostPorts,
                             tls_config("/tmp/certs/root.crt", "/tmp/certs/client.crt",
                                        "/nonexistent/cppwrapper/k.pem"),
                             ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(ENOENT, errno);
        // `fopen()` opens a directory, so the check must reject it by type.
        session::connect_tls(kTlsHostPorts, tls_config("/tmp"), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(EISDIR, errno);
        // A file without read permission. Root can read it anyway, so skip the check as root.
        if (::geteuid() != 0) {
            const char *unreadable = "TestCppWrapper.unreadable.crt";
            FILE *f = std::fopen(unreadable, "w");
            CPPUNIT_ASSERT(f != nullptr);
            std::fclose(f);
            CPPUNIT_ASSERT_EQUAL(0, ::chmod(unreadable, 0));
            session::connect_tls(kTlsHostPorts, tls_config(unreadable), ec);
            const int saved_errno = errno;
            std::remove(unreadable);
            CPPUNIT_ASSERT(ec == error_code::bad_arguments);
            CPPUNIT_ASSERT_EQUAL(EACCES, saved_errno);
        }
        // The throwing form keeps the OS cause.
        bool tls_thrown = false;
        try {
            session::connect_tls(kTlsHostPorts, tls_config("/nonexistent/cppwrapper/ca.crt"));
        } catch (const error &ex) {
            tls_thrown = true;
            CPPUNIT_ASSERT(ex.status() == error_code::bad_arguments);
            CPPUNIT_ASSERT_EQUAL(ENOENT, ex.os_error().value());
        }
        CPPUNIT_ASSERT(tls_thrown);
#endif

#ifdef HAVE_CYRUS_SASL_H
        {
            sasl_config sc;
            sc.set_service("");
            session::connect_sasl(kHostPorts, sc, ec);
            CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        }
        {
            sasl_config sc;
            sc.set_password_callback([](const std::string &, std::string &) { return false; });
            session::connect_sasl(kHostPorts, sc, ec);
            CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        }
        {
            // An empty path cannot name a password file.
            sasl_config sc;
            sc.set_password_file("");
            CPPUNIT_ASSERT(!sc.valid());
        }
        {
            // Only the password hook reports failures, so a failure callback needs it.
            sasl_config sc;
            sc.set_failure_callback([](const char *) {});
            CPPUNIT_ASSERT(!sc.valid());
        }
        {
            // A setter that gets a bad value marks the config not valid. A later valid call of
            // the same setter does not clear the mark.
            sasl_config sc;
            sc.set_user(nullptr);
            CPPUNIT_ASSERT(!sc.valid());
            sc.set_user("myuser");
            CPPUNIT_ASSERT(!sc.valid());
            sasl_config nul_realm;
            nul_realm.set_realm(std::string("re\0alm", 6));
            CPPUNIT_ASSERT(!nul_realm.valid());
        }
        {
            // A mechanism list is required.
            sasl_config sc;
            sc.set_mechlist("");
            CPPUNIT_ASSERT(!sc.valid());
        }
        {
            // The session shares ownership of a raw table. This table is static, so it gets a
            // no-op deleter.
            static sasl_callback_t dummy_cb = {SASL_CB_LIST_END, nullptr, nullptr};
            sasl_config sc;
            sc.set_raw_callbacks(std::shared_ptr<const sasl_callback_t>(
                                     &dummy_cb, [](const sasl_callback_t *) {}))
                .set_user("myuser");
            CPPUNIT_ASSERT(!sc.valid());
            session::connect_sasl(kHostPorts, sc, ec);
            CPPUNIT_ASSERT(ec == error_code::bad_arguments);
            // A raw table also excludes the password file.
            sasl_config with_file;
            with_file.set_raw_callbacks(std::shared_ptr<const sasl_callback_t>(
                                            &dummy_cb, [](const sasl_callback_t *) {}))
                .set_password_file("/tmp/pw");
            CPPUNIT_ASSERT(!with_file.valid());
        }
#endif
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
    }

    void testMoveSemanticsAndClose() {
        CPPUNIT_ASSERT(version_string() != nullptr);

        session s1 = connect_and_wait();
        CPPUNIT_ASSERT(s1.is_open());
        CPPUNIT_ASSERT(static_cast<bool>(s1));
        CPPUNIT_ASSERT(!s1.is_unrecoverable());
        CPPUNIT_ASSERT(s1.native_handle() != nullptr);

        // A request in flight when the session moves completes one time, through the new owner.
        std::error_code ec;
        std::atomic<int> sync_calls{0};
        s1.async_sync("/", [&](std::error_code, const std::string &) { sync_calls.fetch_add(1); },
                      ec);
        CPPUNIT_ASSERT(!ec);

        session s2(std::move(s1));
        CPPUNIT_ASSERT(!s1.is_open());
        CPPUNIT_ASSERT(s1.native_handle() == nullptr);
        CPPUNIT_ASSERT(s1.state() == session_state::closed);
        CPPUNIT_ASSERT(s2.is_open());
        CPPUNIT_ASSERT(pump_until(s2, [&]() { return sync_calls.load() == 1; }));

        // A moved-from session rejects operations and does not call C.
        s1.async_exists("/", false, [](std::error_code, const znode_stat &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        s1.get_client_id(ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);

        // Self-move-assignment keeps the session open.
        session &s2_ref = s2;
        s2 = std::move(s2_ref);
        CPPUNIT_ASSERT(s2.is_open());

        session s3 = connect_and_wait();
        s3 = std::move(s2);
        CPPUNIT_ASSERT(!s2.is_open());
        CPPUNIT_ASSERT(s3.is_open());
        {
            // Destroying the moved-from source leaves the new owner usable.
            session gone(std::move(s2));
        }
        sync_calls.store(0);
        s3.async_sync("/", [&](std::error_code, const std::string &) { sync_calls.fetch_add(1); },
                      ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(s3, [&]() { return sync_calls.load() == 1; }));

        s3.close(ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(!s3.is_open());
        CPPUNIT_ASSERT(s3.state() == session_state::closed);

        // A closed session rejects operations and does not call C.
        s3.async_sync("/", [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        s3.set_watcher(watcher_callback(), ec);
        CPPUNIT_ASSERT(ec == error_code::invalid_state);

        // Idempotent close.
        s3.close(ec);
        CPPUNIT_ASSERT(!ec);
    }

    void testAsyncCrudAndNullVsEmptyData() {
        session sess = connect_and_wait();

        std::error_code ec;
        client_id cid = sess.get_client_id(ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(!cid.empty());
        CPPUNIT_ASSERT(sess.recv_timeout(ec).count() > 0);
        CPPUNIT_ASSERT(!ec);

        const std::string base = unique_path("async");
        const std::string child = base + "/child";

        // Create with null_data. `done` is atomic because on libzookeeper_mt the completion
        // thread writes it while this thread polls it.
        std::atomic<bool> done{false};
        std::error_code op_ec;
        std::string created_path;
        sess.async_create(base, null_data, open_acl_unsafe(), create_mode::persistent,
                          [&](std::error_code c, const std::string &p) {
                              op_ec = c;
                              created_path = p;
                              done = true;
                          },
                          ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(base, created_path);

        // Reads `path` with async_get into `got_data` and `op_ec`, and waits for the result.
        node_data got_data;
        auto get_and_wait = [&](const std::string &path) {
            done = false;
            sess.async_get(path, false,
                           [&](std::error_code c, const node_data &d, const znode_stat &) {
                               op_ec = c;
                               got_data = d;
                               done = true;
                           },
                           ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        };

        // async_get on null_data node -> has_value == false.
        get_and_wait(base);
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT(!got_data.has_value());

        // async_set with empty non-null data -> has_value == true && empty.
        done = false;
        znode_stat set_stat;
        sess.async_set(base, "", -1,
                       [&](std::error_code c, const znode_stat &st) {
                           op_ec = c;
                           set_stat = st;
                           done = true;
                       },
                       ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(1, static_cast<int>(set_stat.version));

        get_and_wait(base);
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT(got_data.has_value());
        CPPUNIT_ASSERT(got_data.value().empty());

        // Binary payload with embedded NULs.
        const std::string binary("a\0b\0c", 5);
        done = false;
        sess.async_set(base, binary, -1,
                       [&](std::error_code c, const znode_stat &) {
                           op_ec = c;
                           done = true;
                       },
                       ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);

        get_and_wait(base);
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT(got_data.has_value());
        CPPUNIT_ASSERT_EQUAL(binary, got_data.value());

        // Failed async_get reports absent data.
        got_data = node_data(std::string("stale"));
        get_and_wait(base + "/does_not_exist");
        CPPUNIT_ASSERT(op_ec == error_code::no_node);
        CPPUNIT_ASSERT(!got_data.has_value());

        // async_exists, child create, async_get_children, async_get_children2,
        // async_get_acl, async_sync.
        done = false;
        sess.async_exists(base, false,
                          [&](std::error_code c, const znode_stat &st) {
                              op_ec = c;
                              set_stat = st;
                              done = true;
                          },
                          ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(5, static_cast<int>(set_stat.data_length));

        done = false;
        sess.async_create(child, "c", open_acl_unsafe(), create_mode::persistent,
                          [&](std::error_code c, const std::string &) {
                              op_ec = c;
                              done = true;
                          },
                          ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);

        done = false;
        std::vector<std::string> children;
        sess.async_get_children(base, false,
                                [&](std::error_code c, const std::vector<std::string> &ch) {
                                    op_ec = c;
                                    children = ch;
                                    done = true;
                                },
                                ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(1), children.size());
        CPPUNIT_ASSERT_EQUAL(std::string("child"), children[0]);

        done = false;
        children.clear();
        sess.async_get_children2(base, false,
                                 [&](std::error_code c,
                                     const std::vector<std::string> &ch,
                                     const znode_stat &st) {
                                     op_ec = c;
                                     children = ch;
                                     set_stat = st;
                                     done = true;
                                 },
                                 ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(1), children.size());
        CPPUNIT_ASSERT_EQUAL(1, static_cast<int>(set_stat.num_children));

        done = false;
        std::vector<acl> acls;
        sess.async_get_acl(base,
                           [&](std::error_code c, const std::vector<acl> &a, const znode_stat &) {
                               op_ec = c;
                               acls = a;
                               done = true;
                           },
                           ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(1), acls.size());
        CPPUNIT_ASSERT_EQUAL(std::string("world"), acls[0].scheme);

        done = false;
        sess.async_sync(base,
                        [&](std::error_code c, const std::string &) {
                            op_ec = c;
                            done = true;
                        },
                        ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);

        // Clean up nodes.
        done = false;
        sess.async_remove(child, -1, [&](std::error_code c) { op_ec = c; done = true; }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);

        done = false;
        sess.async_remove(base, -1, [&](std::error_code c) { op_ec = c; done = true; }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);

        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
    }

    void testOneShotWatchesAndTokenCleanup() {
        auto state = std::make_shared<TokenState>();
        session sess = connect_and_wait();
        const std::string base = unique_path("watch");
        const std::string missing = base + "/missing";
        std::error_code ec;

        // 1. Submit failure (invalid path) immediately destroys completion and watch tokens.
        {
            TrackedHandle wt = make_token(state);
            TrackedHandle ct = make_token(state);
            {
                auto wtok = std::move(wt.token);
                auto ctok = std::move(ct.token);
                sess.async_get(
                    "invalid_no_slash",
                    [wtok](const watch_event &) {},
                    [ctok](std::error_code, const node_data &, const znode_stat &) {},
                    ec);
            }
            CPPUNIT_ASSERT(ec == error_code::bad_arguments);
            CPPUNIT_ASSERT_EQUAL(1, wt.destroyed_count->load());
            CPPUNIT_ASSERT_EQUAL(1, ct.destroyed_count->load());
        }
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());

        // 2. Failed completion (ZNONODE on async_get) immediately destroys watch token.
        {
            TrackedHandle wt = make_token(state);
            TrackedHandle ct = make_token(state);
            std::atomic<bool> done{false};
            std::atomic<int> watch_fired{0};
            std::error_code op_ec;
            {
                auto wtok = std::move(wt.token);
                auto ctok = std::move(ct.token);
                sess.async_get(
                    missing,
                    [wtok, &watch_fired](const watch_event &) {
                        watch_fired.fetch_add(1);
                    },
                    [ctok, &done, &op_ec](std::error_code c,
                                          const node_data &,
                                          const znode_stat &) {
                        op_ec = c;
                        done.store(true);
                    },
                    ec);
            }
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() {
                return done.load() &&
                       wt.destroyed_count->load() == 1 &&
                       ct.destroyed_count->load() == 1;
            }));
            CPPUNIT_ASSERT(op_ec == error_code::no_node);
            CPPUNIT_ASSERT_EQUAL(0, watch_fired.load());
        }

        // 3. One-shot exists watch on missing node -> created event fires once.
        {
            TrackedHandle wt = make_token(state);
            std::atomic<bool> exists_done{false};
            std::error_code exists_ec;
            std::atomic<int> fired{0};
            event_type fired_type = event_type::session;
            {
                auto wtok = std::move(wt.token);
                sess.async_exists(
                    base,
                    [wtok, &fired, &fired_type](const watch_event &evt) {
                        fired_type = evt.type;
                        fired.fetch_add(1);
                    },
                    [&](std::error_code c, const znode_stat &) {
                        exists_ec = c;
                        exists_done.store(true);
                    },
                    ec);
            }
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return exists_done.load(); }));
            CPPUNIT_ASSERT(exists_ec == error_code::no_node);
            CPPUNIT_ASSERT_EQUAL(0, wt.destroyed_count->load());

            // Callbacks record results for this thread to check. A CppUnit assertion that
            // throws inside a callback would end the whole test binary.
            std::atomic<bool> create_done{false};
            std::error_code create_ec;
            sess.async_create(base, "v1", open_acl_unsafe(), create_mode::persistent,
                              [&](std::error_code c, const std::string &) {
                                  create_ec = c;
                                  create_done.store(true);
                              },
                              ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() {
                return create_done.load() && fired.load() == 1 &&
                       wt.destroyed_count->load() == 1;
            }));
            CPPUNIT_ASSERT(create_ec == error_code::ok);
            CPPUNIT_ASSERT(fired_type == event_type::created);

            // Second mutation does not re-trigger the one-shot watch.
            std::atomic<bool> set_done{false};
            sess.async_set(base, "v2", -1,
                           [&](std::error_code, const znode_stat &) { set_done.store(true); },
                           ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return set_done.load(); }));
            CPPUNIT_ASSERT_EQUAL(1, fired.load());
            CPPUNIT_ASSERT_EQUAL(1, wt.destroyed_count->load());
        }

        // 4. One-shot get watch -> changed event fires once.
        {
            TrackedHandle wt = make_token(state);
            std::atomic<bool> get_done{false};
            std::error_code get_ec;
            std::atomic<int> fired{0};
            event_type fired_type = event_type::session;
            {
                auto wtok = std::move(wt.token);
                sess.async_get(
                    base,
                    [wtok, &fired, &fired_type](const watch_event &evt) {
                        fired_type = evt.type;
                        fired.fetch_add(1);
                    },
                    [&](std::error_code c, const node_data &, const znode_stat &) {
                        get_ec = c;
                        get_done.store(true);
                    },
                    ec);
            }
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return get_done.load(); }));
            CPPUNIT_ASSERT(get_ec == error_code::ok);

            std::atomic<bool> set_done{false};
            sess.async_set(base, "v3", -1,
                           [&](std::error_code, const znode_stat &) { set_done.store(true); },
                           ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() {
                return set_done.load() && fired.load() == 1 && wt.destroyed_count->load() == 1;
            }));
            CPPUNIT_ASSERT(fired_type == event_type::changed);
        }

        // 5. One-shot children watch -> child event fires once.
        {
            TrackedHandle wt = make_token(state);
            std::atomic<bool> ch_done{false};
            std::error_code ch_ec;
            std::atomic<int> fired{0};
            event_type fired_type = event_type::session;
            {
                auto wtok = std::move(wt.token);
                sess.async_get_children(
                    base,
                    [wtok, &fired, &fired_type](const watch_event &evt) {
                        fired_type = evt.type;
                        fired.fetch_add(1);
                    },
                    [&](std::error_code c, const std::vector<std::string> &) {
                        ch_ec = c;
                        ch_done.store(true);
                    },
                    ec);
            }
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return ch_done.load(); }));
            CPPUNIT_ASSERT(ch_ec == error_code::ok);

            std::atomic<bool> c_done{false};
            sess.async_create(base + "/c1", "x", open_acl_unsafe(), create_mode::persistent,
                              [&](std::error_code, const std::string &) { c_done.store(true); },
                              ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() {
                return c_done.load() && fired.load() == 1 && wt.destroyed_count->load() == 1;
            }));
            CPPUNIT_ASSERT(fired_type == event_type::child);
        }

        // 6. Active watches remaining when session closes are swept and destroyed exactly once.
        TrackedHandle pending1 = make_token(state);
        TrackedHandle pending2 = make_token(state);
        std::atomic<int> never_fired{0};
        {
            auto p1 = std::move(pending1.token);
            auto p2 = std::move(pending2.token);
            std::atomic<bool> d1{false};
            std::atomic<bool> d2{false};
            sess.async_exists(
                base,
                [p1, &never_fired](const watch_event &) { never_fired.fetch_add(1); },
                [&](std::error_code, const znode_stat &) { d1.store(true); },
                ec);
            CPPUNIT_ASSERT(!ec);
            sess.async_get_children2(
                base,
                [p2, &never_fired](const watch_event &) { never_fired.fetch_add(1); },
                [&](std::error_code, const std::vector<std::string> &, const znode_stat &) {
                    d2.store(true);
                },
                ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return d1.load() && d2.load(); }));
        }
        CPPUNIT_ASSERT_EQUAL(0, pending1.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, pending2.destroyed_count->load());

        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(0, never_fired.load());
        CPPUNIT_ASSERT_EQUAL(1, pending1.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(1, pending2.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());

        // Cleanup created znodes with a fresh session.
        session cleanup = connect_and_wait();
        std::atomic<bool> rm1{false}, rm2{false};
        cleanup.async_remove(base + "/c1", -1, [&](std::error_code) { rm1.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(cleanup, [&]() { return rm1.load(); }));
        cleanup.async_remove(base, -1, [&](std::error_code) { rm2.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(cleanup, [&]() { return rm2.load(); }));
        cleanup.close(ec);
    }

    void testAddAuth() {
        auto state = std::make_shared<TokenState>();
        session sess = connect_and_wait();
        std::error_code ec;

        TrackedHandle t1 = make_token(state);
        TrackedHandle t2 = make_token(state);
        std::atomic<bool> done1{false};
        std::atomic<bool> done2{false};
        std::error_code rc1;
        std::error_code rc2;

        {
            auto tok1 = std::move(t1.token);
            sess.async_add_auth("digest", "alice:secret",
                                [tok1, &done1, &rc1](std::error_code c) {
                                    rc1 = c;
                                    done1.store(true);
                                },
                                ec);
            CPPUNIT_ASSERT(!ec);

            auto tok2 = std::move(t2.token);
            sess.async_add_auth("digest", null_data,
                                [tok2, &done2, &rc2](std::error_code c) {
                                    rc2 = c;
                                    done2.store(true);
                                },
                                ec);
            CPPUNIT_ASSERT(!ec);
        }

        CPPUNIT_ASSERT(pump_until(sess, [&]() {
            return done1.load() && done2.load() &&
                   t1.destroyed_count->load() == 1 &&
                   t2.destroyed_count->load() == 1;
        }));
        CPPUNIT_ASSERT(rc1 == error_code::ok);
        CPPUNIT_ASSERT(rc2 == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());

        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
    }

    void testCloseFromCallback() {
        auto state = std::make_shared<TokenState>();
        const std::string path = unique_path("cbclose");

#ifndef THREADED
        // On libzookeeper_st, a close or destroy inside a callback defers the state release.
        // The release runs when the enclosing zookeeper_process() returns. No pending watch
        // can leak, and nothing can crash.
        std::unique_ptr<session> sess(new session(connect_and_wait()));
        std::error_code ec;

        std::atomic<bool> created{false};
        std::error_code create_ec;
        sess->async_create(path, "v", open_acl_unsafe(), create_mode::persistent,
                           [&](std::error_code c, const std::string &) {
                               create_ec = c;
                               created.store(true);
                           },
                           ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(*sess, [&]() { return created.load(); }));
        CPPUNIT_ASSERT(create_ec == error_code::ok);

        TrackedHandle extra_watch = make_token(state);
        {
            auto ew = std::move(extra_watch.token);
            std::atomic<bool> ew_armed{false};
            std::error_code ew_ec;
            sess->async_exists(
                path,
                [ew](const watch_event &) {},
                [&](std::error_code c, const znode_stat &) {
                    ew_ec = c;
                    ew_armed.store(true);
                },
                ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(*sess, [&]() { return ew_armed.load(); }));
            CPPUNIT_ASSERT(ew_ec == error_code::ok);
        }

        // The sync callback closes and destroys the session. A second request is queued after
        // it, so it is still pending when the close runs. Its completion must run exactly once,
        // with ok or closing, while `st_deferred_close` keeps the state alive.
        std::atomic<bool> closed_inside{false};
        std::error_code inner_close_ec;
        TrackedHandle cb_tok = make_token(state);
        TrackedHandle trailing_tok = make_token(state);
        std::atomic<int> trailing_calls{0};
        std::error_code trailing_ec;
        {
            auto tok = std::move(cb_tok.token);
            sess->async_sync(
                path,
                [tok, &sess, &closed_inside, &inner_close_ec](std::error_code,
                                                              const std::string &) {
                    sess->close(inner_close_ec);
                    sess.reset();
                    closed_inside.store(true);
                },
                ec);
            CPPUNIT_ASSERT(!ec);

            auto ttok = std::move(trailing_tok.token);
            sess->async_get(
                path,
                false,
                [ttok, &trailing_calls, &trailing_ec](std::error_code c,
                                                      const node_data &,
                                                      const znode_stat &) {
                    trailing_ec = c;
                    trailing_calls.fetch_add(1);
                },
                ec);
            CPPUNIT_ASSERT(!ec);
        }

        // Drive the loop by hand, because `sess` becomes null inside the callback. The deadline
        // turns a lost completion into a test failure instead of a hang.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!closed_inside.load()) {
            CPPUNIT_ASSERT(std::chrono::steady_clock::now() < deadline);
            CPPUNIT_ASSERT(sess && sess->is_open());
            interest_info info = sess->interest(ec);
            CPPUNIT_ASSERT(!ec);
            fd_set rfds;
            fd_set wfds;
            FD_ZERO(&rfds);
            FD_ZERO(&wfds);
            int max_fd = 0;
            if (info.fd != -1) {
                if ((info.events & interest_flags::read) != interest_flags::none) {
                    FD_SET(info.fd, &rfds);
                }
                if ((info.events & interest_flags::write) != interest_flags::none) {
                    FD_SET(info.fd, &wfds);
                }
                max_fd = info.fd + 1;
            }
            const long wait_ms = static_cast<long>(
                std::min<std::chrono::milliseconds::rep>(info.timeout.count(), 50));
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = wait_ms * 1000;
            ::select(max_fd, &rfds, &wfds, nullptr, &tv);
            interest_flags ready = interest_flags::none;
            if (info.fd != -1) {
                if (FD_ISSET(info.fd, &rfds)) {
                    ready |= interest_flags::read;
                }
                if (FD_ISSET(info.fd, &wfds)) {
                    ready |= interest_flags::write;
                }
            }
            sess->process(ready, ec);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(!sess);
        CPPUNIT_ASSERT(!inner_close_ec);
        CPPUNIT_ASSERT_EQUAL(1, cb_tok.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(1, extra_watch.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(1, trailing_calls.load());
        CPPUNIT_ASSERT(trailing_ec == error_code::ok || trailing_ec == error_code::closing);
        CPPUNIT_ASSERT_EQUAL(1, trailing_tok.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
#else
        // On libzookeeper_mt, calling close() from inside a completion or watcher callback
        // returns error_code::invalid_state without closing the session.
        session sess = connect_and_wait();
        std::error_code ec;

        std::atomic<bool> created{false};
        std::error_code create_ec;
        sess.async_create(path, "v1", open_acl_unsafe(), create_mode::persistent,
                          [&](std::error_code c, const std::string &) {
                              create_ec = c;
                              created.store(true);
                          },
                          ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(wait_condition([&]() { return created.load(); }));
        CPPUNIT_ASSERT(create_ec == error_code::ok);

        // 1. Inside completion callback.
        std::atomic<bool> comp_ran{false};
        std::error_code comp_close_ec;
        TrackedHandle comp_tok = make_token(state);
        {
            auto tok = std::move(comp_tok.token);
            sess.async_exists(
                path,
                false,
                [tok, &sess, &comp_ran, &comp_close_ec](std::error_code, const znode_stat &) {
                    sess.close(comp_close_ec);
                    comp_ran.store(true);
                },
                ec);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(wait_condition([&]() { return comp_ran.load(); }));
        CPPUNIT_ASSERT(comp_close_ec == error_code::invalid_state);
        CPPUNIT_ASSERT(sess.is_open());

        // 2. Inside watcher callback.
        std::atomic<bool> watch_ran{false};
        std::error_code watch_close_ec;
        TrackedHandle watch_tok = make_token(state);
        {
            auto tok = std::move(watch_tok.token);
            CPPUNIT_ASSERT(sess.exists(
                path,
                [tok, &sess, &watch_ran, &watch_close_ec](const watch_event &) {
                    sess.close(watch_close_ec);
                    watch_ran.store(true);
                },
                ec));
            CPPUNIT_ASSERT(!ec);
        }
        sess.set(path, "v2", -1, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(wait_condition([&]() {
            return watch_ran.load() &&
                   comp_tok.destroyed_count->load() == 1 &&
                   watch_tok.destroyed_count->load() == 1;
        }));
        CPPUNIT_ASSERT(watch_close_ec == error_code::invalid_state);
        CPPUNIT_ASSERT(sess.is_open());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());

        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
#endif

        // Remove test node.
        session cleanup = connect_and_wait();
        std::atomic<bool> removed{false};
        cleanup.async_remove(path, -1, [&](std::error_code) { removed.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(cleanup, [&]() { return removed.load(); }));
        cleanup.close(ec);
    }


    // Issues watched reads, a multi, and an auth request, leaves them in flight, and then ends
    // the session in one of three ways. On libzookeeper_st, C completes every pending request
    // during close, so each completion runs exactly one time. On libzookeeper_mt, C can drop a
    // late completion, so each runs at most one time. A completion reports closing, or the
    // server's answer when the request finished first. Each watcher and completion callable is
    // destroyed exactly one time. No callback runs after the session ends.
    enum class pending_end { close, destroy, move_assign };

    void runCloseWithPending(const std::string &path, pending_end how) {
        auto state = std::make_shared<TokenState>();
        const int kRequests = 5;
        std::vector<TrackedHandle> watch_toks;
        std::vector<TrackedHandle> comp_toks;
        std::vector<std::shared_ptr<std::atomic<int>>> calls;
        std::vector<std::shared_ptr<std::atomic<int>>> bad_codes;
        std::error_code ec;
        {
            // Connect the replacement first. A connect after the requests would give them time
            // to finish, and the session end would then have nothing pending.
            session replacement;
            if (how == pending_end::move_assign) {
                replacement = connect_and_wait();
            }
            std::unique_ptr<session> sess(new session(connect_and_wait()));
            for (int i = 0; i < kRequests; ++i) {
                watch_toks.push_back(make_token(state));
                comp_toks.push_back(make_token(state));
                auto n = std::make_shared<std::atomic<int>>(0);
                auto bad = std::make_shared<std::atomic<int>>(0);
                calls.push_back(n);
                bad_codes.push_back(bad);
                auto wtok = std::move(watch_toks.back().token);
                auto ctok = std::move(comp_toks.back().token);
                sess->async_get(
                    path,
                    [wtok](const watch_event &) {},
                    [ctok, n, bad](std::error_code c, const node_data &, const znode_stat &) {
                        if (c != error_code::ok && c != error_code::closing &&
                            c != error_code::no_node) {
                            bad->fetch_add(1);
                        }
                        n->fetch_add(1);
                    },
                    ec);
                CPPUNIT_ASSERT(!ec);
            }
            // A pending multi must also complete at most once, and its callable must be destroyed
            // exactly once. Its result code depends on timing, so it is not checked. A close is a
            // request-wide failure, so every entry must then have the close error.
            watch_toks.push_back(make_token(state));
            comp_toks.push_back(make_token(state));
            {
                // The multi has no watcher. Destroy its watcher token at once, so the per-index
                // checks below stay uniform.
                auto unused = std::move(watch_toks.back().token);
            }
            auto multi_calls = std::make_shared<std::atomic<int>>(0);
            auto multi_bad = std::make_shared<std::atomic<int>>(0);
            calls.push_back(multi_calls);
            bad_codes.push_back(multi_bad);
            {
                auto mtok = std::move(comp_toks.back().token);
                sess->async_multi(
                    {multi_op::check(path, any_version), multi_op::check(path, any_version),
                     multi_op::check(path, any_version)},
                    [mtok, multi_calls, multi_bad](std::error_code c, const multi_result &r) {
                        // The batch has one result entry for each op in every outcome.
                        bool bad = r.results.size() != 3;
                        if (!bad && c == error_code::closing) {
                            bad = r.failed_index != -1;
                            for (const multi_op_result &entry : r.results) {
                                bad = bad || entry.error != error_code::closing;
                            }
                        }
                        if (bad) {
                            multi_bad->fetch_add(1);
                        }
                        multi_calls->fetch_add(1);
                    },
                    ec);
                CPPUNIT_ASSERT(!ec);
            }
            // C keeps auth completions in a separate list, and close completes them on the
            // closing thread.
            watch_toks.push_back(make_token(state));
            comp_toks.push_back(make_token(state));
            {
                auto unused = std::move(watch_toks.back().token);
            }
            auto auth_calls = std::make_shared<std::atomic<int>>(0);
            auto auth_bad = std::make_shared<std::atomic<int>>(0);
            calls.push_back(auth_calls);
            bad_codes.push_back(auth_bad);
            {
                auto atok = std::move(comp_toks.back().token);
                sess->async_add_auth("digest", "pending:secret",
                                     [atok, auth_calls, auth_bad](std::error_code c) {
                                         if (c != error_code::ok &&
                                             c != error_code::closing) {
                                             auth_bad->fetch_add(1);
                                         }
                                         auth_calls->fetch_add(1);
                                     },
                                     ec);
                CPPUNIT_ASSERT(!ec);
            }
            switch (how) {
            case pending_end::close:
                sess->close(ec);
                CPPUNIT_ASSERT(!ec);
                break;
            case pending_end::destroy:
                sess.reset();
                break;
            case pending_end::move_assign:
                *sess = std::move(replacement);
                sess->close(ec);
                CPPUNIT_ASSERT(!ec);
                break;
            }
        }
        std::vector<int> calls_at_end;
        for (std::size_t i = 0; i < calls.size(); ++i) {
            calls_at_end.push_back(calls[i]->load());
#ifdef THREADED
            CPPUNIT_ASSERT(calls[i]->load() <= 1);
#else
            CPPUNIT_ASSERT_EQUAL(1, calls[i]->load());
#endif
            CPPUNIT_ASSERT_EQUAL(0, bad_codes[i]->load());
            CPPUNIT_ASSERT_EQUAL(1, watch_toks[i].destroyed_count->load());
            CPPUNIT_ASSERT_EQUAL(1, comp_toks[i].destroyed_count->load());
        }
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
        // A late delivery on a C thread would show up as a changed count.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        for (std::size_t i = 0; i < calls.size(); ++i) {
            CPPUNIT_ASSERT_EQUAL(calls_at_end[i], calls[i]->load());
        }
    }

    void testCloseWithPendingRequests() {
        const std::string path = unique_path("pending");
        std::error_code ec;
        session setup = connect_and_wait();
        std::atomic<bool> created{false};
        setup.async_create(path, "v", open_acl_unsafe(), create_mode::persistent,
                           [&](std::error_code, const std::string &) { created.store(true); },
                           ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(setup, [&]() { return created.load(); }));

        // Reads of an existing node arm their watches when they complete with ok. Reads of a
        // missing node never arm them. Both kinds must be released exactly once.
        runCloseWithPending(path, pending_end::close);
        runCloseWithPending(path, pending_end::destroy);
        runCloseWithPending(path, pending_end::move_assign);
        runCloseWithPending(path + "/missing", pending_end::close);

        std::atomic<bool> removed{false};
        setup.async_remove(path, -1, [&](std::error_code) { removed.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(setup, [&]() { return removed.load(); }));
        setup.close(ec);
    }

    void testBoolWatchAndSetWatcher() {
        auto state = std::make_shared<TokenState>();
        const std::string path = unique_path("boolwatch");
        std::error_code ec;

        std::atomic<bool> connected{false};
        std::atomic<int> first_node_events{0};
        TrackedHandle first_tok = make_token(state);
        connect_options opts;
        {
            auto tok = std::move(first_tok.token);
            opts.watcher = [tok, &connected, &first_node_events](const watch_event &evt) {
                if (evt.type == event_type::session) {
                    connected.store(evt.state == session_state::connected);
                } else {
                    first_node_events.fetch_add(1);
                }
            };
        }
        session sess = session::connect(kHostPorts, opts, ec);
        opts.watcher = watcher_callback();
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return connected.load(); }));

        std::atomic<bool> done{false};
        sess.async_create(path, "v", open_acl_unsafe(), create_mode::persistent,
                          [&](std::error_code, const std::string &) { done.store(true); },
                          ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));

        // Replace the session watcher. The wrapper must release the old watcher at once.
        std::atomic<int> second_node_events{0};
        event_type second_type = event_type::session;
        sess.set_watcher([&](const watch_event &evt) {
            if (evt.type != event_type::session) {
                second_type = evt.type;
                second_node_events.fetch_add(1);
            }
        }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(1, first_tok.destroyed_count->load());

        // A `bool watch = true` read sends its node event to the current session watcher.
        done = false;
        sess.async_exists(path, true,
                          [&](std::error_code, const znode_stat &) { done.store(true); }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        done = false;
        sess.async_set(path, "v2", -1,
                       [&](std::error_code, const znode_stat &) { done.store(true); }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() {
            return done.load() && second_node_events.load() == 1;
        }));
        CPPUNIT_ASSERT(second_type == event_type::changed);
        CPPUNIT_ASSERT_EQUAL(0, first_node_events.load());

        // A captureless lambda converts to `bool` through a function pointer. It must still
        // select the path-watcher overload, so the session watcher must not see this event.
        g_captureless_changed.store(0);
        done = false;
        sess.async_get(
            path,
            [](const watch_event &evt) {
                if (evt.type == event_type::changed) {
                    g_captureless_changed.fetch_add(1);
                }
            },
            [&](std::error_code, const node_data &, const znode_stat &) { done.store(true); },
            ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        done = false;
        sess.async_set(path, "v3", -1,
                       [&](std::error_code, const znode_stat &) { done.store(true); }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() {
            return done.load() && g_captureless_changed.load() == 1;
        }));
        CPPUNIT_ASSERT_EQUAL(1, second_node_events.load());

        done = false;
        sess.async_remove(path, -1, [&](std::error_code) { done.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }

    void testRejectedAddAuth() {
        auto state = std::make_shared<TokenState>();
        std::error_code ec;
        std::atomic<bool> connected{false};
        std::atomic<bool> saw_auth_failed{false};
        connect_options opts;
        opts.watcher = [&](const watch_event &evt) {
            if (evt.type != event_type::session) {
                return;
            }
            if (evt.state == session_state::connected) {
                connected.store(true);
            } else if (evt.state == session_state::auth_failed) {
                saw_auth_failed.store(true);
            }
        };
        session sess = session::connect(kHostPorts, opts, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return connected.load(); }));

        // The server rejects an unknown scheme. The completion must run exactly once with
        // auth_failed, and its callable must be destroyed exactly once.
        TrackedHandle tok_handle = make_token(state);
        std::atomic<int> calls{0};
        std::error_code auth_ec;
        {
            auto tok = std::move(tok_handle.token);
            sess.async_add_auth("nosuchscheme", "x",
                                [tok, &calls, &auth_ec](std::error_code c) {
                                    auth_ec = c;
                                    calls.fetch_add(1);
                                },
                                ec);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(pump_until(sess, [&]() {
            return calls.load() == 1 && saw_auth_failed.load() &&
                   tok_handle.destroyed_count->load() == 1;
        }));
        CPPUNIT_ASSERT(auth_ec == error_code::auth_failed);
        CPPUNIT_ASSERT(sess.is_unrecoverable());

        // C rejects new requests on a handle that cannot recover. The wrapper must release the
        // watcher and completion callables at once and never call them.
        TrackedHandle late_watch = make_token(state);
        TrackedHandle late_comp = make_token(state);
        std::atomic<int> late_calls{0};
        {
            auto wtok = std::move(late_watch.token);
            auto ctok = std::move(late_comp.token);
            sess.async_get("/", [wtok, &late_calls](const watch_event &) {
                               late_calls.fetch_add(1);
                           },
                           [ctok, &late_calls](std::error_code, const node_data &,
                                               const znode_stat &) {
                               late_calls.fetch_add(1);
                           },
                           ec);
        }
        CPPUNIT_ASSERT(ec == error_code::invalid_state);
        CPPUNIT_ASSERT_EQUAL(1, late_watch.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(1, late_comp.destroyed_count->load());

        // C sends no close request for a session that failed authentication.
        sess.close(ec);
        CPPUNIT_ASSERT(ec == error_code::connection_loss);
        CPPUNIT_ASSERT_EQUAL(1, calls.load());
        CPPUNIT_ASSERT_EQUAL(0, late_calls.load());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }

    void testThrowingOverloads() {
        bool caught = false;
        try {
            session bad("");
        } catch (const error &ex) {
            caught = true;
            CPPUNIT_ASSERT(ex.status() == error_code::bad_arguments);
            CPPUNIT_ASSERT_EQUAL(std::string("connect"), ex.operation());
            // The wrapper rejected the hosts before it called C, so there is no OS cause.
            CPPUNIT_ASSERT(!ex.os_error());
        }
        CPPUNIT_ASSERT(caught);

        // C rejects a host without a port and sets errno. The exception keeps that cause.
        caught = false;
        try {
            session bad("127.0.0.1");
        } catch (const error &ex) {
            caught = true;
            CPPUNIT_ASSERT(ex.status() == error_code::bad_arguments);
            CPPUNIT_ASSERT(ex.os_error() == std::errc::invalid_argument);
            CPPUNIT_ASSERT_EQUAL(std::string("127.0.0.1"), ex.path());
            // A copy shares the stored details.
            error copy(ex);
            CPPUNIT_ASSERT(copy.os_error() == ex.os_error());
            CPPUNIT_ASSERT_EQUAL(std::string(ex.what()), std::string(copy.what()));
        }
        CPPUNIT_ASSERT(caught);

        session sess = connect_and_wait();
        caught = false;
        try {
            sess.async_get("no_slash", false,
                           [](std::error_code, const node_data &, const znode_stat &) {});
        } catch (const error &ex) {
            caught = true;
            CPPUNIT_ASSERT(ex.status() == error_code::bad_arguments);
            CPPUNIT_ASSERT_EQUAL(std::string("async_get"), ex.operation());
            CPPUNIT_ASSERT_EQUAL(std::string("no_slash"), ex.path());
        }
        CPPUNIT_ASSERT(caught);

        auto state = std::make_shared<TokenState>();
        TrackedHandle wt = make_token(state);
        caught = false;
        try {
            auto tok = std::move(wt.token);
            sess.async_exists("no_slash", [tok](const watch_event &) {},
                              [](std::error_code, const znode_stat &) {});
        } catch (const error &ex) {
            caught = true;
            CPPUNIT_ASSERT_EQUAL(std::string("async_exists"), ex.operation());
        }
        CPPUNIT_ASSERT(caught);
        CPPUNIT_ASSERT_EQUAL(1, wt.destroyed_count->load());

        caught = false;
        try {
            sess.async_add_auth(std::string("dig\0est", 7), "u:p", [](std::error_code) {});
        } catch (const error &ex) {
            caught = true;
            CPPUNIT_ASSERT_EQUAL(std::string("async_add_auth"), ex.operation());
        }
        CPPUNIT_ASSERT(caught);

        sess.close();
        // A second close is a no-op and does not throw.
        sess.close();
    }


    void testAsyncMulti() {
        auto state = std::make_shared<TokenState>();
        session sess = connect_and_wait();
        const std::string base = unique_path("amulti");
        std::error_code ec;

        // 1. Success. The callback receives the same result that multi() returns.
        std::atomic<bool> done{false};
        std::error_code multi_ec;
        multi_result res;
        auto record = [&](std::error_code c, const multi_result &r) {
            res = r;
            multi_ec = c;
            done.store(true);
        };
        sess.async_multi({
            multi_op::create(base, "init", open_acl_unsafe()),
            multi_op::set(base, "v2", 0),
            multi_op::check(base, 1)
        }, record, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(multi_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(-1, res.failed_index);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(3), res.results.size());
        CPPUNIT_ASSERT_EQUAL(base, res.results[0].created_path);
        CPPUNIT_ASSERT(res.results[1].has_stat);
        CPPUNIT_ASSERT_EQUAL(1, static_cast<int>(res.results[1].node_stat.version));

        // 2. The server rejects one op. The result names it.
        done = false;
        sess.async_multi({
            multi_op::create(base + "/never", "x", open_acl_unsafe()),
            multi_op::check(base, 999)
        }, record, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(multi_ec == error_code::bad_version);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(2), res.results.size());
        CPPUNIT_ASSERT_EQUAL(1, res.failed_index);
        // The server rolls back the create before the failed op and reports it as ok.
        CPPUNIT_ASSERT(res.results[0].error == error_code::ok);
        CPPUNIT_ASSERT(res.results[0].created_path.empty());
        CPPUNIT_ASSERT(res.results[1].error == error_code::bad_version);

        // 2b. The server rejects the first op. The later ops report runtime_inconsistency.
        done = false;
        sess.async_multi({
            multi_op::check(base, 999),
            multi_op::set(base, "never", any_version)
        }, record, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(multi_ec == error_code::bad_version);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(2), res.results.size());
        CPPUNIT_ASSERT_EQUAL(0, res.failed_index);
        CPPUNIT_ASSERT(res.results[0].error == error_code::bad_version);
        CPPUNIT_ASSERT(res.results[1].error == error_code::runtime_inconsistency);
        CPPUNIT_ASSERT(!res.results[1].has_stat);

        // 3. C rejects a bad path before it sends the request. ec reports it, the callback is
        //    never called, and its callable is destroyed at once.
        TrackedHandle tok_handle = make_token(state);
        std::atomic<int> rejected_calls{0};
        {
            auto tok = std::move(tok_handle.token);
            sess.async_multi({multi_op::check("no_slash", 0)},
                             [tok, &rejected_calls](std::error_code, const multi_result &) {
                                 rejected_calls.fetch_add(1);
                             },
                             ec);
        }
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(1, tok_handle.destroyed_count->load());

        // 4. The wrapper rejects an invalid op before it calls C.
        sess.async_multi({multi_op::check(nullptr, 0)}, record, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);

        // A round trip makes sure that no late call of the rejected callback follows.
        done = false;
        sess.async_sync(base, [&](std::error_code, const std::string &) { done.store(true); },
                        ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT_EQUAL(0, rejected_calls.load());

        done = false;
        sess.async_remove(base, -1, [&](std::error_code) { done.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        sess.close(ec);
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }

    // Closes its session when destroyed. A watcher that captures one runs user code from its
    // destructor, as a real application can.
    struct session_closer {
        session *sess;
        std::shared_ptr<std::error_code> close_ec;
        std::shared_ptr<std::atomic<bool>> done;

        ~session_closer() {
            sess->close(*close_ec);
            done->store(true);
        }
    };

    // A watched read that fails does not arm its watch. The wrapper then releases the watcher
    // callable. Its destructor must run under the callback rules: on libzookeeper_mt, close()
    // from it is refused, because the completion thread still uses the session. On
    // libzookeeper_st, the close is deferred until process() returns.
    void testUnarmedWatcherDestructorClosesSession() {
        session sess = connect_and_wait();
        std::error_code ec;
        auto close_ec = std::make_shared<std::error_code>();
        auto closed = std::make_shared<std::atomic<bool>>(false);
        std::atomic<int> comp_calls{0};
        std::error_code read_ec;
        {
            std::shared_ptr<session_closer> closer(new session_closer{&sess, close_ec, closed});
            sess.async_get(unique_path("unarmed") + "/missing",
                           [closer](const watch_event &) {},
                           [&](std::error_code c, const node_data &, const znode_stat &) {
                               read_ec = c;
                               comp_calls.fetch_add(1);
                           },
                           ec);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return closed->load(); }));
        CPPUNIT_ASSERT_EQUAL(1, comp_calls.load());
        CPPUNIT_ASSERT(read_ec == error_code::no_node);
#ifdef THREADED
        CPPUNIT_ASSERT(*close_ec == error_code::invalid_state);
        CPPUNIT_ASSERT(sess.is_open());
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
#else
        CPPUNIT_ASSERT(!*close_ec);
        CPPUNIT_ASSERT(!sess.is_open());
#endif
    }

    void testWatchRemoval() {
        auto state = std::make_shared<TokenState>();
        session sess = connect_and_wait();
        const std::string base = unique_path("rmwatch");
        std::error_code ec;

        std::atomic<bool> done{false};
        sess.async_create(base, "v", open_acl_unsafe(), create_mode::persistent,
                          [&](std::error_code, const std::string &) { done.store(true); }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));

        auto read_done = std::make_shared<std::atomic<int>>(0);
        auto count_read = [read_done](std::error_code, const node_data &, const znode_stat &) {
            read_done->fetch_add(1);
        };
        auto set_data = [&](const char *value) {
            std::atomic<bool> set_done{false};
            sess.async_set(base, value, -1,
                           [&](std::error_code, const znode_stat &) { set_done.store(true); },
                           ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return set_done.load(); }));
        };

        // 1. A removal that the server confirms. The wrapper releases the watcher before it asks
        //    C, and the watcher never fires.
        TrackedHandle data_tok = make_token(state);
        std::atomic<int> data_fired{0};
        watch_handle handle;
        {
            auto tok = std::move(data_tok.token);
            handle = sess.async_get(base,
                                    [tok, &data_fired](const watch_event &evt) {
                                        if (evt.type != event_type::session) {
                                            data_fired.fetch_add(1);
                                        }
                                    },
                                    count_read,
                                    ec);
        }
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(handle.valid());
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return read_done->load() == 1; }));
        CPPUNIT_ASSERT_EQUAL(0, data_tok.destroyed_count->load());

        std::atomic<bool> removed{false};
        std::error_code remove_ec;
        sess.async_remove_watch(handle, false,
                                [&](std::error_code c) {
                                    remove_ec = c;
                                    removed.store(true);
                                },
                                ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(1, data_tok.destroyed_count->load());
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return removed.load(); }));
        CPPUNIT_ASSERT(remove_ec == error_code::ok);
        set_data("v2");
        CPPUNIT_ASSERT_EQUAL(0, data_fired.load());

        // 2. The same handle again, and an empty handle.
        sess.async_remove_watch(handle, false, [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::no_watcher);
        sess.async_remove_watch(watch_handle(), false, [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);

        // 3. A local removal finishes before the call returns and does not call cb.
        TrackedHandle exists_tok = make_token(state);
        watch_handle exists_handle;
        {
            auto tok = std::move(exists_tok.token);
            done = false;
            exists_handle = sess.async_exists(
                base,
                [tok](const watch_event &) {},
                [&](std::error_code, const znode_stat &) { done.store(true); },
                ec);
        }
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        std::atomic<int> local_cb_calls{0};
        sess.async_remove_watch(exists_handle, true,
                                [&](std::error_code) { local_cb_calls.fetch_add(1); }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(1, exists_tok.destroyed_count->load());
        // The server keeps its watch and sends the event. C removed the watch locally, so it
        // drops the event. The callable is gone, so a crash under ASan is the real failure.
        {
            std::atomic<bool> set_done{false};
            std::atomic<bool> synced{false};
            sess.async_set(base, "after-local-removal", any_version,
                           [&](std::error_code, const znode_stat &) { set_done.store(true); },
                           ec);
            CPPUNIT_ASSERT(!ec);
            sess.async_sync(base,
                            [&](std::error_code, const std::string &) { synced.store(true); },
                            ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(
                pump_until(sess, [&]() { return set_done.load() && synced.load(); }));
            CPPUNIT_ASSERT_EQUAL(0, local_cb_calls.load());
        }

        // 4. Remove all child watches. The data watch on the same path stays.
        TrackedHandle child_tok1 = make_token(state);
        TrackedHandle child_tok2 = make_token(state);
        TrackedHandle keep_tok = make_token(state);
        std::atomic<int> children_done{0};
        std::atomic<int> keep_fired{0};
        auto count_children = [&](std::error_code, const std::vector<std::string> &) {
            children_done.fetch_add(1);
        };
        {
            auto tok1 = std::move(child_tok1.token);
            auto tok2 = std::move(child_tok2.token);
            auto keep = std::move(keep_tok.token);
            sess.async_get_children(base, [tok1](const watch_event &) {}, count_children, ec);
            CPPUNIT_ASSERT(!ec);
            sess.async_get_children(base, [tok2](const watch_event &) {}, count_children, ec);
            CPPUNIT_ASSERT(!ec);
            sess.async_get(base,
                           [keep, &keep_fired](const watch_event &evt) {
                               if (evt.type == event_type::changed) {
                                   keep_fired.fetch_add(1);
                               }
                           },
                           count_read,
                           ec);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(pump_until(sess, [&]() {
            return children_done.load() == 2 && read_done->load() == 2;
        }));
        removed = false;
        sess.async_remove_all_watches(base, watch_type::child, false,
                                      [&](std::error_code c) {
                                          remove_ec = c;
                                          removed.store(true);
                                      },
                                      ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return removed.load(); }));
        CPPUNIT_ASSERT(remove_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(1, child_tok1.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(1, child_tok2.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, keep_tok.destroyed_count->load());
        set_data("v3");
        CPPUNIT_ASSERT(pump_until(sess, [&]() {
            return keep_fired.load() == 1 && keep_tok.destroyed_count->load() == 1;
        }));

        // 5. A watched read sent after a remove-all is still in flight when the removal
        //    completes. C arms it afterwards, so the wrapper must keep it in service. An armed
        //    watch makes C accept the removal, and the removal releases that one.
        TrackedHandle armed_tok = make_token(state);
        {
            auto tok = std::move(armed_tok.token);
            done = false;
            sess.async_exists(base, [tok](const watch_event &) {},
                              [&](std::error_code, const znode_stat &) { done.store(true); }, ec);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        TrackedHandle late_tok = make_token(state);
        std::atomic<int> late_fired{0};
        std::atomic<bool> late_read{false};
        {
            auto tok = std::move(late_tok.token);
            removed = false;
            sess.async_remove_all_watches(base, watch_type::any, false,
                                          [&](std::error_code) { removed.store(true); }, ec);
            CPPUNIT_ASSERT(!ec);
            sess.async_get(base,
                           [tok, &late_fired](const watch_event &evt) {
                               if (evt.type == event_type::changed) {
                                   late_fired.fetch_add(1);
                               }
                           },
                           [&](std::error_code, const node_data &, const znode_stat &) {
                               late_read.store(true);
                           },
                           ec);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return removed.load() && late_read.load(); }));
        CPPUNIT_ASSERT_EQUAL(1, armed_tok.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, late_tok.destroyed_count->load());
        set_data("v4");
        CPPUNIT_ASSERT(pump_until(sess, [&]() {
            return late_fired.load() == 1 && late_tok.destroyed_count->load() == 1;
        }));

        // 6. With no child watch left, C reports no_watcher at once.
        sess.async_remove_all_watches(base, watch_type::child, true, [](std::error_code) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::no_watcher);
        CPPUNIT_ASSERT_EQUAL(0, local_cb_calls.load());

        done = false;
        sess.async_remove(base, -1, [&](std::error_code) { done.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        sess.close(ec);
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }

    void testCreateTtl() {
        session sess = connect_and_wait();
        const std::string base = unique_path("ttl");
        std::error_code ec;

        std::atomic<bool> done{false};
        std::error_code create_ec;
        std::string created;
        sess.async_create_ttl(base, "t", open_acl_unsafe(), ttl_create_mode::persistent,
                              std::chrono::milliseconds(60000),
                              [&](std::error_code c, const std::string &p) {
                                  create_ec = c;
                                  created = p;
                                  done.store(true);
                              },
                              ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(create_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(base, created);

        // A TTL must be positive, and a mode value outside its enum is not valid.
        sess.async_create_ttl(base + "/a", "t", open_acl_unsafe(), ttl_create_mode::persistent,
                              std::chrono::milliseconds(0),
                              [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        sess.async_create(base + "/b", "t", open_acl_unsafe(), static_cast<create_mode>(5),
                          [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        sess.async_create_ttl(base + "/c", "t", open_acl_unsafe(),
                              static_cast<ttl_create_mode>(0), std::chrono::milliseconds(1000),
                              [](std::error_code, const std::string &) {}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);

#ifdef THREADED
        const std::string seq = sess.create_ttl(base + "/seq-", "s", open_acl_unsafe(),
                                                ttl_create_mode::persistent_sequential,
                                                std::chrono::milliseconds(60000));
        CPPUNIT_ASSERT(seq.find(base + "/seq-") == 0);
        CPPUNIT_ASSERT(sess.exists(seq));
        sess.remove(seq);
#endif

        done = false;
        sess.async_remove(base, -1, [&](std::error_code) { done.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
    }

#ifdef THREADED
    void testSyncCrudAndExceptions() {
        session sess = connect_and_wait();
        const std::string base = unique_path("sync");
        const std::string child = base + "/c";

        std::error_code ec;
        znode_stat st;
        CPPUNIT_ASSERT(!sess.exists(base, false, ec, &st));
        CPPUNIT_ASSERT(!ec);

        std::string created =
            sess.create(base, "hello", open_acl_unsafe(), create_mode::persistent);
        CPPUNIT_ASSERT_EQUAL(base, created);
        CPPUNIT_ASSERT(sess.exists(base, false, &st));
        CPPUNIT_ASSERT_EQUAL(5, static_cast<int>(st.data_length));

        get_result gr = sess.get(base);
        CPPUNIT_ASSERT(gr.data.has_value());
        CPPUNIT_ASSERT_EQUAL(std::string("hello"), gr.data.value());

        znode_stat set_st = sess.set(base, "world!", gr.node_stat.version);
        CPPUNIT_ASSERT_EQUAL(gr.node_stat.version + 1, set_st.version);

        sess.create(child, null_data, open_acl_unsafe(), create_mode::persistent);
        auto ch = sess.get_children(base);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(1), ch.size());
        CPPUNIT_ASSERT_EQUAL(std::string("c"), ch[0]);

        auto ch2 = sess.get_children2(base);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(1), ch2.children.size());
        CPPUNIT_ASSERT_EQUAL(1, static_cast<int>(ch2.node_stat.num_children));

        auto acls = sess.get_acl(base);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(1), acls.acls.size());
        CPPUNIT_ASSERT(acls.acls[0].permissions == permission::all);

        // Verify exceptions carry status, operation, and path.
        bool caught = false;
        try {
            sess.get(base + "/missing");
        } catch (const error &ex) {
            caught = true;
            CPPUNIT_ASSERT(ex.status() == error_code::no_node);
            CPPUNIT_ASSERT_EQUAL(std::string("get"), ex.operation());
            CPPUNIT_ASSERT_EQUAL(base + "/missing", ex.path());
        }
        CPPUNIT_ASSERT(caught);

        caught = false;
        try {
            sess.set(base, "x", 9999);
        } catch (const error &ex) {
            caught = true;
            CPPUNIT_ASSERT(ex.status() == error_code::bad_version);
        }
        CPPUNIT_ASSERT(caught);

        sess.remove(child);
        sess.remove(base);
        sess.close();
    }

    void testSyncWatchedGetRetry() {
        auto state = std::make_shared<TokenState>();
        session sess = connect_and_wait();
        const std::string path = unique_path("retry");
        const std::string payload(1024, 'Z');
        const std::string large_payload(16384, 'L');

        sess.create(path, payload, open_acl_unsafe(), create_mode::persistent);

        // Force small initial buffer (16 bytes) with a watcher; retry must return full
        // payload and keep the single watch registered (never double-registered).
        TrackedHandle wt = make_token(state);
        std::atomic<int> fired{0};
        std::error_code ec;
        {
            auto tok = std::move(wt.token);
            get_result gr = sess.get(
                path,
                [tok, &fired](const watch_event &evt) {
                    if (evt.type == event_type::changed) {
                        fired.fetch_add(1);
                    }
                },
                ec,
                16);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(gr.data.has_value());
            CPPUNIT_ASSERT_EQUAL(payload, gr.data.value());
        }

        sess.set(path, large_payload, -1);
        CPPUNIT_ASSERT(wait_condition([&]() {
            return fired.load() == 1 && wt.destroyed_count->load() == 1;
        }));

        // Trigger another mutation; watch must not fire twice. C delivers events and completions
        // in order, so the sync request after the set is a barrier.
        sess.set(path, large_payload, -1);
        std::atomic<bool> synced{false};
        sess.async_sync(path, [&](std::error_code, const std::string &) { synced.store(true); },
                        ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(wait_condition([&]() { return synced.load(); }));
        CPPUNIT_ASSERT_EQUAL(1, fired.load());

        // Default buffer size (4096) also retries cleanly on >4KB payloads.
        get_result big = sess.get(path);
        CPPUNIT_ASSERT(big.data.has_value());
        CPPUNIT_ASSERT_EQUAL(large_payload, big.data.value());

        // Failed watched sync get on missing node frees watch token immediately.
        TrackedHandle miss_wt = make_token(state);
        {
            auto tok = std::move(miss_wt.token);
            get_result miss = sess.get(path + "/none", [tok](const watch_event &) {}, ec, 16);
            CPPUNIT_ASSERT(ec == error_code::no_node);
            CPPUNIT_ASSERT(!miss.data.has_value());
        }
        CPPUNIT_ASSERT_EQUAL(1, miss_wt.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());

        sess.remove(path);
        sess.close();
    }

    void testSyncWatchedReads() {
        auto state = std::make_shared<TokenState>();
        session sess = connect_and_wait();
        const std::string base = unique_path("syncwatch");
        const std::string missing = base + "/later";
        std::error_code ec;
        sess.create(base, "abc", open_acl_unsafe(), create_mode::persistent);

        // exists() on a missing node arms the watch. Creating the node fires it once.
        TrackedHandle exists_tok = make_token(state);
        std::atomic<int> exists_fired{0};
        event_type exists_type = event_type::session;
        {
            auto tok = std::move(exists_tok.token);
            const bool present = sess.exists(
                missing,
                [tok, &exists_fired, &exists_type](const watch_event &evt) {
                    if (evt.type != event_type::session) {
                        exists_type = evt.type;
                        exists_fired.fetch_add(1);
                    }
                },
                ec);
            CPPUNIT_ASSERT(!present);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT_EQUAL(0, exists_tok.destroyed_count->load());
        sess.create(missing, null_data, open_acl_unsafe(), create_mode::persistent);
        CPPUNIT_ASSERT(wait_condition([&]() {
            return exists_fired.load() == 1 && exists_tok.destroyed_count->load() == 1;
        }));
        CPPUNIT_ASSERT(exists_type == event_type::created);

        // get_children() on a missing node does not arm the watch, so the wrapper frees it.
        TrackedHandle children_tok = make_token(state);
        {
            auto tok = std::move(children_tok.token);
            std::vector<std::string> ch =
                sess.get_children(base + "/none", [tok](const watch_event &) {}, ec);
            CPPUNIT_ASSERT(ec == error_code::no_node);
            CPPUNIT_ASSERT(ch.empty());
        }
        CPPUNIT_ASSERT_EQUAL(1, children_tok.destroyed_count->load());

        // get_children2() arms the watch. Adding a child fires it once.
        TrackedHandle children2_tok = make_token(state);
        std::atomic<int> child_fired{0};
        {
            auto tok = std::move(children2_tok.token);
            children_result cr = sess.get_children2(
                base,
                [tok, &child_fired](const watch_event &evt) {
                    if (evt.type == event_type::child) {
                        child_fired.fetch_add(1);
                    }
                },
                ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(1), cr.children.size());
        }
        sess.create(base + "/second", "x", open_acl_unsafe(), create_mode::persistent);
        CPPUNIT_ASSERT(wait_condition([&]() {
            return child_fired.load() == 1 && children2_tok.destroyed_count->load() == 1;
        }));

        // A sync get of a node with absent data must not loop on the size retry.
        get_result absent = sess.get(missing);
        CPPUNIT_ASSERT(!absent.data.has_value());

        // A zero-size initial buffer still returns the full payload.
        get_result zero_buf = sess.get(base, false, ec, 0);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(zero_buf.data.has_value());
        CPPUNIT_ASSERT_EQUAL(std::string("abc"), zero_buf.data.value());

        sess.remove(missing);
        sess.remove(base + "/second");
        sess.remove(base);
        sess.close();
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }

    void testSessionExpiry() {
        auto state = std::make_shared<TokenState>();
        const std::string path = unique_path("expiry");
        std::error_code ec;

        std::atomic<bool> connected{false};
        std::atomic<bool> expired{false};
        connect_options opts;
        opts.recv_timeout = std::chrono::milliseconds(10000);
        opts.watcher = [&](const watch_event &evt) {
            if (evt.type != event_type::session) {
                return;
            }
            if (evt.state == session_state::connected) {
                connected.store(true);
            } else if (evt.state == session_state::expired_session) {
                expired.store(true);
            }
        };
        session sess = session::connect(kHostPorts, opts, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(wait_condition([&]() { return connected.load(); }));
        sess.create(path, "v", open_acl_unsafe(), create_mode::persistent);

        // Arm a path watch. Session events reach it too, but they must not release it.
        TrackedHandle wt = make_token(state);
        std::atomic<int> node_events{0};
        std::atomic<int> path_expired{0};
        {
            auto tok = std::move(wt.token);
            CPPUNIT_ASSERT(sess.exists(
                path,
                [tok, &node_events, &path_expired](const watch_event &evt) {
                    if (evt.type != event_type::session) {
                        node_events.fetch_add(1);
                    } else if (evt.state == session_state::expired_session) {
                        path_expired.fetch_add(1);
                    }
                },
                ec));
            CPPUNIT_ASSERT(!ec);
        }

        // Close the same server session through a second handle. The first handle then sees
        // the session expire when it reconnects. But the first handle can reconnect first,
        // and take the session back before the second handle sends its close request. close()
        // then reports connection_loss, and the test tries again.
        client_id cid = sess.get_client_id();
        for (int attempt = 0; attempt < 5 && !expired.load(); ++attempt) {
            std::atomic<bool> other_connected{false};
            connect_options other_opts;
            other_opts.previous_session = cid;
            other_opts.watcher = [&](const watch_event &evt) {
                if (evt.type == event_type::session &&
                    evt.state == session_state::connected) {
                    other_connected.store(true);
                }
            };
            session other = session::connect(kHostPorts, other_opts, ec);
            CPPUNIT_ASSERT(!ec);
            if (!wait_condition([&]() { return other_connected.load(); })) {
                continue;
            }
            std::error_code close_ec;
            other.close(close_ec);
            if (!close_ec) {
                wait_condition([&]() { return expired.load(); }, 10000);
            }
        }
        CPPUNIT_ASSERT(expired.load());
        CPPUNIT_ASSERT(sess.is_unrecoverable());
        // C also sends the expiry to every armed path watcher.
        CPPUNIT_ASSERT(wait_condition([&]() { return path_expired.load() >= 1; }));
        CPPUNIT_ASSERT_EQUAL(0, node_events.load());
        CPPUNIT_ASSERT_EQUAL(0, wt.destroyed_count->load());

        // The server deleted the expired session already, so close() loses nothing.
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(1, wt.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());

        session cleanup = connect_and_wait();
        cleanup.remove(path);
        cleanup.close();
    }

    // A remove-all request releases only the watches that C armed before the request started.
    // Here a sync read arms a new watch after the server handled the removal, but before the
    // completion thread runs the removal completion. The new watch must stay armed and fire.
    //
    // The test depends on how the C MT client uses its threads. The I/O thread completes sync
    // replies, and the completion thread runs async completions. If C changes this, the blocked
    // completion below times out after 10 seconds and the test fails.
    void testRemoveAllRacesSyncWatchedRead() {
        auto state = std::make_shared<TokenState>();
        session sess = connect_and_wait();
        const std::string path = unique_path("rmall_race");
        std::error_code ec;
        sess.create(path, "v", open_acl_unsafe(), create_mode::persistent);

        // C accepts a remove-all request only when the path has a watch.
        TrackedHandle first = make_token(state);
        {
            auto tok = std::move(first.token);
            sess.get(path, [tok](const watch_event &) {}, ec);
            CPPUNIT_ASSERT(!ec);
        }

        // Hold the completion thread in an earlier callback. The removal completion then waits
        // in the queue while the sync read below returns and marks its watch armed.
        std::atomic<bool> release{false};
        sess.async_sync(path,
                        [&](std::error_code, const std::string &) {
                            wait_condition([&]() { return release.load(); });
                        },
                        ec);
        CPPUNIT_ASSERT(!ec);
        std::atomic<bool> removed{false};
        std::error_code remove_ec;
        sess.async_remove_all_watches(path, watch_type::data, false,
                                      [&](std::error_code c) {
                                          remove_ec = c;
                                          removed.store(true);
                                      },
                                      ec);
        CPPUNIT_ASSERT(!ec);
        TrackedHandle second = make_token(state);
        std::atomic<int> second_events{0};
        {
            auto tok = std::move(second.token);
            sess.get(path,
                     [tok, &second_events](const watch_event &evt) {
                         if (evt.type == event_type::changed) {
                             second_events.fetch_add(1);
                         }
                     },
                     ec);
            CPPUNIT_ASSERT(!ec);
        }
        release.store(true);
        CPPUNIT_ASSERT(wait_condition([&]() { return removed.load(); }));
        CPPUNIT_ASSERT(remove_ec == error_code::ok);
        CPPUNIT_ASSERT_EQUAL(1, first.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, second.destroyed_count->load());

        sess.set(path, "v2", any_version);
        CPPUNIT_ASSERT(wait_condition([&]() {
            return second_events.load() == 1 && second.destroyed_count->load() == 1;
        }));
        sess.remove(path);
        sess.close(ec);
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }

    void testSyncWatchRemoval() {
        auto state = std::make_shared<TokenState>();
        session sess = connect_and_wait();
        const std::string base = unique_path("syncrm");
        std::error_code ec;
        sess.create(base, "v", open_acl_unsafe(), create_mode::persistent);

        // A sync read reports the handle of the watch that it armed.
        TrackedHandle exists_tok = make_token(state);
        std::atomic<int> exists_fired{0};
        watch_handle handle;
        {
            auto tok = std::move(exists_tok.token);
            CPPUNIT_ASSERT(sess.exists(base,
                                       [tok, &exists_fired](const watch_event &evt) {
                                           if (evt.type != event_type::session) {
                                               exists_fired.fetch_add(1);
                                           }
                                       },
                                       ec,
                                       nullptr,
                                       &handle));
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(handle.valid());
        sess.remove_watch(handle, false, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(1, exists_tok.destroyed_count->load());
        sess.set(base, "v2", -1);

        // A sync read that does not arm its watch reports an empty handle.
        watch_handle none;
        TrackedHandle none_tok = make_token(state);
        {
            auto tok = std::move(none_tok.token);
            sess.get_children(base + "/missing", [tok](const watch_event &) {}, ec, &none);
            CPPUNIT_ASSERT(ec == error_code::no_node);
        }
        CPPUNIT_ASSERT(!none.valid());

        // A local remove-all releases the wrapper's watchers on the path.
        TrackedHandle child_tok = make_token(state);
        watch_handle child_handle;
        {
            auto tok = std::move(child_tok.token);
            sess.get_children(base, [tok](const watch_event &) {}, ec, &child_handle);
            CPPUNIT_ASSERT(!ec);
        }
        sess.remove_all_watches(base, watch_type::any, true, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(1, child_tok.destroyed_count->load());
        sess.remove_watch(child_handle, false, ec);
        CPPUNIT_ASSERT(ec == error_code::no_watcher);

        // The watch removed above must not fire. An async round trip is the barrier: its
        // completion runs on the completion thread after any event that C queued earlier.
        std::atomic<bool> barrier{false};
        sess.async_sync(base, [&](std::error_code, const std::string &) { barrier.store(true); },
                        ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(wait_condition([&]() { return barrier.load(); }));
        CPPUNIT_ASSERT_EQUAL(0, exists_fired.load());

        // A watcher's destructor can try to close its own session. Each closer records the
        // result, and then sets an atomic flag that this thread waits on.
        struct close_on_destroy {
            session *target = nullptr;
            std::error_code result = error_code::system_error;
            std::atomic<bool> destroyed{false};
        };
        struct closer_ref {
            std::shared_ptr<close_on_destroy> c;
            ~closer_ref() {
                if (c && c->target != nullptr) {
                    c->target->close(c->result);
                    c->destroyed.store(true);
                }
            }
        };
        auto fired_closer = std::make_shared<close_on_destroy>();
        fired_closer->target = &sess;
        {
            auto holder = std::make_shared<closer_ref>();
            holder->c = fired_closer;
            CPPUNIT_ASSERT(sess.exists(base, [holder](const watch_event &) {}, ec));
            CPPUNIT_ASSERT(!ec);
        }
        // The delete fires the watch. Its destructor then runs on the C completion thread,
        // inside the callback guard, so the close is refused and the session stays open.
        sess.remove(base);
        CPPUNIT_ASSERT(wait_condition([&]() { return fired_closer->destroyed.load(); }));
        CPPUNIT_ASSERT(fired_closer->result == error_code::invalid_state);
        CPPUNIT_ASSERT(sess.is_open());

        // remove_watch() destroys the callable as its last step, on this thread. A close from
        // the destructor is then a normal close.
        sess.create(base, "v", open_acl_unsafe(), create_mode::persistent);
        auto removed_closer = std::make_shared<close_on_destroy>();
        removed_closer->target = &sess;
        watch_handle closer_handle;
        {
            auto holder = std::make_shared<closer_ref>();
            holder->c = removed_closer;
            CPPUNIT_ASSERT(sess.exists(base, [holder](const watch_event &) {}, ec, nullptr,
                                       &closer_handle));
            CPPUNIT_ASSERT(!ec);
        }
        sess.remove_watch(closer_handle, true, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(removed_closer->destroyed.load());
        CPPUNIT_ASSERT(!removed_closer->result);
        CPPUNIT_ASSERT(!sess.is_open());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());

        session cleanup = connect_and_wait();
        cleanup.remove(base);
        cleanup.close();
    }

    void testSyncCallInAuthCallback() {
        // An add_auth completion runs on the C I/O thread. A sync call there must fail at once
        // instead of waiting forever for a reply that the blocked thread cannot read.
        session sess = connect_and_wait();
        std::error_code ec;
        std::atomic<bool> done{false};
        std::error_code inner_ec;
        std::error_code inner_async_ec;
        sess.async_add_auth("digest", "u:p",
                            [&](std::error_code) {
                                sess.exists("/", false, inner_ec);
                                sess.async_sync("/", [](std::error_code, const std::string &) {},
                                                inner_async_ec);
                                done.store(true);
                            },
                            ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(wait_condition([&]() { return done.load(); }));
        CPPUNIT_ASSERT(inner_ec == error_code::invalid_state);
        // An async request could deadlock the I/O thread as well, so it is refused too.
        CPPUNIT_ASSERT(inner_async_ec == error_code::invalid_state);

        // A normal completion callback is not on the I/O thread, so a sync call there works.
        done = false;
        sess.async_sync("/",
                        [&](std::error_code, const std::string &) {
                            sess.exists("/", false, inner_ec);
                            done.store(true);
                        },
                        ec);
        CPPUNIT_ASSERT(wait_condition([&]() { return done.load(); }));
        CPPUNIT_ASSERT(!inner_ec);
        sess.close();
    }

    void testSyncMulti() {
        session sess = connect_and_wait();
        const std::string base = unique_path("multi");
        const std::string seq_prefix = base + "/seq-";

        // 1. Successful multi transaction.
        multi_result ok_res = sess.multi({
            multi_op::create(base, "init", open_acl_unsafe(), create_mode::persistent),
            multi_op::create(
                seq_prefix, "s", open_acl_unsafe(), create_mode::persistent_sequential),
            multi_op::set(base, "updated", 0),
            multi_op::check(base, 1)
        });
        CPPUNIT_ASSERT_EQUAL(-1, ok_res.failed_index);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(4), ok_res.results.size());
        CPPUNIT_ASSERT(!ok_res.results[0].error);
        CPPUNIT_ASSERT_EQUAL(base, ok_res.results[0].created_path);
        CPPUNIT_ASSERT(!ok_res.results[1].error);
        CPPUNIT_ASSERT(ok_res.results[1].created_path.find(seq_prefix) == 0);
        CPPUNIT_ASSERT(ok_res.results[2].has_stat);
        CPPUNIT_ASSERT_EQUAL(1, static_cast<int>(ok_res.results[2].node_stat.version));

        const std::string seq_created = ok_res.results[1].created_path;

        // 2. Failing multi (non-throwing) reports failed_index and rolls back.
        const std::string rolled_back = base + "/rolledback";
        std::error_code ec;
        multi_result fail_res = sess.multi({
            multi_op::create(rolled_back, "x", open_acl_unsafe()),
            multi_op::check(base, 999),
            multi_op::set(base, "never", -1)
        }, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_version);
        CPPUNIT_ASSERT_EQUAL(1, fail_res.failed_index);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(3), fail_res.results.size());
        CPPUNIT_ASSERT(fail_res.results[1].error == error_code::bad_version);
        CPPUNIT_ASSERT(!sess.exists(rolled_back));

        // 3. Failing multi (throwing) throws multi_error.
        bool caught = false;
        try {
            sess.multi({
                multi_op::create(rolled_back, "x", open_acl_unsafe()),
                multi_op::remove(base + "/does_not_exist", -1)
            });
        } catch (const multi_error &ex) {
            caught = true;
            CPPUNIT_ASSERT(ex.status() == error_code::no_node);
            CPPUNIT_ASSERT_EQUAL(1, ex.failed_index());
            CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(2), ex.results().size());
            CPPUNIT_ASSERT(ex.results()[1].error == error_code::no_node);
        }
        CPPUNIT_ASSERT(caught);

        // 4. Invalid multi_op rejected upfront. `failed_index` names its position.
        multi_result rejected =
            sess.multi({multi_op::check(base, 0), multi_op::check(nullptr, 0)}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(1, rejected.failed_index);
        CPPUNIT_ASSERT(rejected.results.empty());
        rejected = sess.multi({multi_op::check(base + std::string("\0x", 2), 0)}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(0, rejected.failed_index);

        // 5. C rejects a bad path for the whole request and writes the error to every slot.
        //    With more than one op, no single op is named.
        multi_result local_fail = sess.multi({
            multi_op::check(base, 1),
            multi_op::check("no_slash", 0)
        }, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(-1, local_fail.failed_index);
        CPPUNIT_ASSERT_EQUAL(static_cast<std::size_t>(2), local_fail.results.size());
        CPPUNIT_ASSERT(local_fail.results[0].error == error_code::bad_arguments);
        CPPUNIT_ASSERT(local_fail.results[1].error == error_code::bad_arguments);

        // 6. With one op, the bad op is clear.
        multi_result single_fail = sess.multi({multi_op::check("no_slash", 0)}, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT_EQUAL(0, single_fail.failed_index);

        // 7. An empty batch goes to the server and succeeds.
        multi_result empty_res = sess.multi(std::vector<multi_op>(), ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(empty_res.results.empty());
        CPPUNIT_ASSERT_EQUAL(-1, empty_res.failed_index);

        sess.remove(seq_created);
        sess.remove(base);
        sess.close();
    }
#endif // THREADED

    // Server-free checks of small value types and internal helpers.
    void testValueTypesAndHelpers() {
        // A code from another category maps to `system_error`.
        error io(std::make_error_code(std::errc::io_error), "op");
        CPPUNIT_ASSERT(io.status() == error_code::system_error);

        // ACL helpers and permission sets.
        CPPUNIT_ASSERT(acl(0x3, "world", "anyone") ==
                       acl(permission::read | permission::write, "world", "anyone"));
        CPPUNIT_ASSERT(read_acl_unsafe() ==
                       std::vector<acl>{acl(permission::read, "world", "anyone")});
        CPPUNIT_ASSERT(creator_all_acl() == std::vector<acl>{acl(permission::all, "auth", "")});
        CPPUNIT_ASSERT((~permission::read) == (permission::all ^ permission::read));
        CPPUNIT_ASSERT((~permission::none) == permission::all);

        // Watch handles order and hash by ID.
        const watch_handle first = detail_shared::watch_handle_access::make(1);
        const watch_handle second = detail_shared::watch_handle_access::make(2);
        CPPUNIT_ASSERT(first < second);
        CPPUNIT_ASSERT(!(second < first));
        CPPUNIT_ASSERT(first != second);
        CPPUNIT_ASSERT(first == detail_shared::watch_handle_access::make(1));
        CPPUNIT_ASSERT(std::hash<watch_handle>()(first) ==
                       std::hash<watch_handle>()(detail_shared::watch_handle_access::make(1)));

        // C payload copies keep absent apart from empty. A null buffer with a positive length
        // means that C could not allocate the reply.
        node_data out(std::string("old"));
        CPPUNIT_ASSERT_EQUAL((int) ZSYSTEMERROR, detail::copy_c_payload(nullptr, 5, out));
        CPPUNIT_ASSERT(!out.has_value());
        CPPUNIT_ASSERT_EQUAL((int) ZOK, detail::copy_c_payload(nullptr, 0, out));
        CPPUNIT_ASSERT(out.has_value());
        CPPUNIT_ASSERT(out->empty());
        CPPUNIT_ASSERT_EQUAL((int) ZOK, detail::copy_c_payload("abc", -1, out));
        CPPUNIT_ASSERT(!out.has_value());
        CPPUNIT_ASSERT_EQUAL((int) ZOK, detail::copy_c_payload("abc", 2, out));
        CPPUNIT_ASSERT_EQUAL(std::string("ab"), out.value());

#ifdef HAVE_OPENSSL_H
        // A TLS file check fails as a caller mistake only for path, permission, and type errors.
        CPPUNIT_ASSERT(detail::tls_file_error(ENOENT) == error_code::bad_arguments);
        CPPUNIT_ASSERT(detail::tls_file_error(EACCES) == error_code::bad_arguments);
        CPPUNIT_ASSERT(detail::tls_file_error(EISDIR) == error_code::bad_arguments);
        CPPUNIT_ASSERT(detail::tls_file_error(EMFILE) == error_code::system_error);
        CPPUNIT_ASSERT(detail::tls_file_error(ENOMEM) == error_code::system_error);
#endif
    }

    // `close()` reports whether C could try to send the close request.
    void testCloseResults() {
        std::error_code ec;
        // Nothing listens on port 1, so the session never connects and C sends no request.
        connect_options opts;
        opts.recv_timeout = std::chrono::milliseconds(10000);
        session unreachable = session::connect("127.0.0.1:1", opts, ec);
        CPPUNIT_ASSERT(!ec);
        unreachable.close(ec);
        CPPUNIT_ASSERT(ec == error_code::connection_loss);
        CPPUNIT_ASSERT(!unreachable.is_open());
        // A second close does nothing and reports success.
        unreachable.close(ec);
        CPPUNIT_ASSERT(!ec);

        session sess = connect_and_wait();
        // An empty completion callable is valid. The wrapper skips the call.
        sess.async_sync("/", string_callback(), ec);
        CPPUNIT_ASSERT(!ec);
        std::atomic<bool> synced{false};
        sess.async_sync("/", [&](std::error_code, const std::string &) { synced.store(true); },
                        ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return synced.load(); }));
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
    }

    // A watcher copy that fails for lack of memory gives `system_error` from a non-throwing
    // overload. No watch is armed, no callback runs, and the session still works.
    void testWatcherCopyFailure() {
        session sess = connect_and_wait();
        std::error_code ec;
        auto calls = std::make_shared<std::atomic<int>>(0);
        throwing_copy_watcher watcher(calls);
        std::atomic<int> completions{0};

        watch_handle handle = sess.async_get(
            "/", watcher,
            [&](std::error_code, const node_data &, const znode_stat &) {
                completions.fetch_add(1);
            },
            ec);
        CPPUNIT_ASSERT(ec == error_code::system_error);
        CPPUNIT_ASSERT(!handle.valid());
        handle = sess.async_exists(
            "/", watcher,
            [&](std::error_code, const znode_stat &) { completions.fetch_add(1); }, ec);
        CPPUNIT_ASSERT(ec == error_code::system_error);
        CPPUNIT_ASSERT(!handle.valid());
#ifdef THREADED
        (void)sess.get("/", watcher, ec);
        CPPUNIT_ASSERT(ec == error_code::system_error);

        // The failed call also clears the output handle and stat. A caller that reuses one handle
        // variable must not get the handle of an earlier watch back with the error.
        const std::string path = unique_path("copy_failure");
        sess.create(path, "v", open_acl_unsafe(), create_mode::persistent);
        watch_handle prior;
        znode_stat prior_stat;
        CPPUNIT_ASSERT(sess.exists(path, [](const watch_event &) {}, ec, &prior_stat, &prior));
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(prior.valid());
        CPPUNIT_ASSERT(prior_stat != znode_stat());

        watch_handle out = prior;
        znode_stat out_stat = prior_stat;
        CPPUNIT_ASSERT(!sess.exists(path, watcher, ec, &out_stat, &out));
        CPPUNIT_ASSERT(ec == error_code::system_error);
        CPPUNIT_ASSERT(!out.valid());
        CPPUNIT_ASSERT(out_stat == znode_stat());

        out = prior;
        (void)sess.get(path, watcher, ec, 4096, &out);
        CPPUNIT_ASSERT(ec == error_code::system_error);
        CPPUNIT_ASSERT(!out.valid());

        out = prior;
        (void)sess.get_children(path, watcher, ec, &out);
        CPPUNIT_ASSERT(ec == error_code::system_error);
        CPPUNIT_ASSERT(!out.valid());

        out = prior;
        (void)sess.get_children2(path, watcher, ec, &out);
        CPPUNIT_ASSERT(ec == error_code::system_error);
        CPPUNIT_ASSERT(!out.valid());

        // The throwing overload lets `std::bad_alloc` through, and also clears the handle.
        out = prior;
        bool threw = false;
        try {
            (void)sess.get(path, watcher, 4096, &out);
        } catch (const std::bad_alloc &) {
            threw = true;
        }
        CPPUNIT_ASSERT(threw);
        CPPUNIT_ASSERT(!out.valid());
#endif

        std::atomic<bool> synced{false};
        sess.async_sync("/", [&](std::error_code c, const std::string &) {
                            if (!c) {
                                synced.store(true);
                            }
                        },
                        ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return synced.load(); }));
        CPPUNIT_ASSERT_EQUAL(0, completions.load());
        CPPUNIT_ASSERT_EQUAL(0, calls->load());
        sess.close(ec);
    }

    // A handle names a watch of one session only. Another session must not find it, because
    // watch IDs are unique in the process. The watch here uses a non-null function pointer.
    void testForeignHandleAndFunctionWatcher() {
        const std::string path = unique_path("foreign");
        std::error_code ec;
        session owner = connect_and_wait();
        std::atomic<bool> created{false};
        owner.async_create(path, "v", open_acl_unsafe(), create_mode::persistent,
                           [&](std::error_code, const std::string &) { created.store(true); },
                           ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(owner, [&]() { return created.load(); }));

        g_function_watcher_changed.store(0);
        std::atomic<bool> read_done{false};
        watch_handle handle = owner.async_get(
            path, &function_watcher,
            [&](std::error_code, const node_data &, const znode_stat &) { read_done.store(true); },
            ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(handle.valid());
        CPPUNIT_ASSERT(pump_until(owner, [&]() { return read_done.load(); }));

        session other = connect_and_wait();
        std::atomic<int> other_calls{0};
        other.async_remove_watch(handle, false,
                                 [&](std::error_code) { other_calls.fetch_add(1); }, ec);
        CPPUNIT_ASSERT(ec == error_code::no_watcher);
#ifdef THREADED
        other.remove_watch(handle, false, ec);
        CPPUNIT_ASSERT(ec == error_code::no_watcher);
#endif
        other.close(ec);
        CPPUNIT_ASSERT_EQUAL(0, other_calls.load());

        // The watch is still armed on its own session and fires.
        std::atomic<bool> set_done{false};
        owner.async_set(path, "changed", any_version,
                        [&](std::error_code, const znode_stat &) { set_done.store(true); }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(owner, [&]() {
            return set_done.load() && g_function_watcher_changed.load() == 1;
        }));

        std::atomic<bool> removed{false};
        owner.async_remove(path, any_version, [&](std::error_code) { removed.store(true); }, ec);
        CPPUNIT_ASSERT(pump_until(owner, [&]() { return removed.load(); }));
        owner.close(ec);
    }

#ifndef WIN32
    // In a child process after `fork()`, `close()` must not run C teardown. The C threads do
    // not exist there, and a lock copied from the parent can stay held forever.
    void testCloseInForkChild() {
        session sess = connect_and_wait();
        std::fflush(nullptr);
        const pid_t child = ::fork();
        if (child == 0) {
            // A deadlock ends the child with SIGALRM.
            ::alarm(10);
            std::error_code child_ec;
            sess.close(child_ec);
            ::_exit(child_ec ? 1 : 0);
        }
        CPPUNIT_ASSERT(child > 0);
        int status = 0;
        CPPUNIT_ASSERT_EQUAL(child, ::waitpid(child, &status, 0));
        CPPUNIT_ASSERT(WIFEXITED(status));
        CPPUNIT_ASSERT_EQUAL(0, WEXITSTATUS(status));

        // The parent session still works.
        std::error_code ec;
        std::atomic<bool> synced{false};
        sess.async_sync("/", [&](std::error_code c, const std::string &) {
                            if (!c) {
                                synced.store(true);
                            }
                        },
                        ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return synced.load(); }));
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
    }
#endif // WIN32

#ifndef THREADED
    // On libzookeeper_st, `close()` runs the pending completions on the caller's thread. One of
    // them destroys the session object whose `close()` is still on the stack. `close()` must not
    // use `this` after it starts C teardown. The real failure is a use-after-free under ASan.
    void testCallbackDestroysSessionDuringClose() {
        auto state = std::make_shared<TokenState>();
        TrackedHandle comp = make_token(state);
        std::unique_ptr<session> owner(new session(connect_and_wait()));
        session *raw = owner.get();
        std::atomic<int> calls{0};
        std::error_code ec;
        {
            auto tok = std::move(comp.token);
            raw->async_sync("/", [tok, &owner, &calls](std::error_code, const std::string &) {
                                calls.fetch_add(1);
                                owner.reset();
                            },
                            ec);
            CPPUNIT_ASSERT(!ec);
        }
        std::error_code close_ec;
        raw->close(close_ec);
        CPPUNIT_ASSERT(!close_ec);
        CPPUNIT_ASSERT(owner == nullptr);
        CPPUNIT_ASSERT_EQUAL(1, calls.load());
        CPPUNIT_ASSERT_EQUAL(1, comp.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }
#endif // THREADED

#ifdef THREADED
    // Sync reads keep absent data apart from empty data, also with a zero-size first buffer. A
    // value that was read can be written back unchanged.
    void testSyncAbsentVsEmpty() {
        session sess = connect_and_wait();
        std::error_code ec;
        const std::string absent = unique_path("sync_absent");
        const std::string empty = unique_path("sync_empty");
        sess.create(absent, null_data, open_acl_unsafe(), create_mode::persistent, ec);
        CPPUNIT_ASSERT(!ec);
        sess.create(empty, "", open_acl_unsafe(), create_mode::persistent, ec);
        CPPUNIT_ASSERT(!ec);

        get_result r = sess.get(empty, false, ec, 0);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(r.data.has_value());
        CPPUNIT_ASSERT(r.data->empty());
        r = sess.get(absent, false, ec, 0);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(!r.data.has_value());

        // Round trip: write back what was read.
        r = sess.get(absent, false, ec);
        sess.set(absent, r.data, any_version, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(!sess.get(absent, false, ec).data.has_value());
        r = sess.get(empty, false, ec);
        sess.set(empty, r.data, any_version, ec);
        CPPUNIT_ASSERT(!ec);
        r = sess.get(empty, false, ec);
        CPPUNIT_ASSERT(r.data.has_value());
        CPPUNIT_ASSERT(r.data->empty());

        // A multi set with the default payload writes absent data.
        sess.set(empty, "x", any_version, ec);
        CPPUNIT_ASSERT(!ec);
        (void)sess.multi({multi_op::set(empty)}, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(!sess.get(empty, false, ec).data.has_value());

        // Sync argument checks.
        (void)sess.get(empty, false, ec, static_cast<std::size_t>(INT_MAX) + 1);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        const std::string never = unique_path("sync_never");
        (void)sess.create(never, "v", std::vector<acl>(), create_mode::persistent, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        (void)sess.create(never, "v", open_acl_unsafe(), static_cast<create_mode>(5), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        (void)sess.create(never, data_view("x", static_cast<std::size_t>(INT_MAX) + 1),
                          open_acl_unsafe(), create_mode::persistent, ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        (void)sess.create_ttl(never, "v", open_acl_unsafe(), ttl_create_mode::persistent,
                              std::chrono::milliseconds(0), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        (void)sess.create_ttl(never, "v", std::vector<acl>(), ttl_create_mode::persistent,
                              std::chrono::milliseconds(1000), ec);
        CPPUNIT_ASSERT(ec == error_code::bad_arguments);
        CPPUNIT_ASSERT(!sess.exists(never, false, ec));

        sess.remove(absent, any_version, ec);
        sess.remove(empty, any_version, ec);
        sess.close(ec);
    }
#endif // THREADED

    // White-box check of `detail::allocate_completion_context()`. It needs no server. On OOM the
    // caller must still own the callable, so it can assign `ec` before the callable is destroyed.
    void testCompletionContextAllocationFailure() {
        auto state = std::make_shared<TokenState>();
        {
            throwing_move_callback cb(make_token(state).token, true);
            auto *ctx = detail::allocate_completion_context(nullptr, cb, nullptr, false);
            CPPUNIT_ASSERT(ctx == nullptr);
            CPPUNIT_ASSERT(cb.token != nullptr);
            CPPUNIT_ASSERT_EQUAL(1, state->live.load());
            CPPUNIT_ASSERT_EQUAL(0, state->destroyed.load());
        }
        CPPUNIT_ASSERT_EQUAL(1, state->destroyed.load());

        // On success the context owns the callable.
        throwing_move_callback cb(make_token(state).token, false);
        auto *ctx = detail::allocate_completion_context(nullptr, cb, nullptr, false);
        CPPUNIT_ASSERT(ctx != nullptr);
        CPPUNIT_ASSERT(cb.token == nullptr);
        CPPUNIT_ASSERT_EQUAL(1, state->live.load());
        delete ctx;
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
        CPPUNIT_ASSERT_EQUAL(2, state->destroyed.load());
    }

    // White-box checks of the result mapping in `detail::multi_request`. They need no server, so
    // they can cover C failures that a live server cannot cause on demand.
    void testMultiResultCollection() {
        const std::vector<multi_op> ops = {
            multi_op::check("/a", 0),
            multi_op::set("/a", "x"),
            multi_op::create("/a/b", "y", open_acl_unsafe()),
        };

        // 1. The sync C call fails before it fills the slots, for example when it cannot
        //    allocate. Every entry must get the request error, not the initial `ok`.
        {
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZOK, req.build(ops));
            req.collect(ZSYSTEMERROR);
            CPPUNIT_ASSERT_EQUAL(-1, req.result.failed_index);
            CPPUNIT_ASSERT_EQUAL(std::size_t(3), req.result.results.size());
            for (const multi_op_result &r : req.result.results) {
                CPPUNIT_ASSERT(r.error == error_code::system_error);
            }
        }

        // 2. A request-wide failure where C filled every slot names no op.
        {
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZOK, req.build(ops));
            for (zoo_op_result_t &r : req.c_results) {
                r.err = ZCONNECTIONLOSS;
            }
            req.collect(ZCONNECTIONLOSS);
            CPPUNIT_ASSERT_EQUAL(-1, req.result.failed_index);
            for (const multi_op_result &r : req.result.results) {
                CPPUNIT_ASSERT(r.error == error_code::connection_loss);
            }
        }

        // 3. The server stops the batch at op 1, and rolls back the ops after it.
        {
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZOK, req.build(ops));
            req.c_results[0].err = ZOK;
            req.c_results[1].err = ZBADVERSION;
            req.c_results[2].err = ZRUNTIMEINCONSISTENCY;
            req.collect(ZBADVERSION);
            CPPUNIT_ASSERT_EQUAL(1, req.result.failed_index);
            CPPUNIT_ASSERT(req.result.results[0].error == error_code::ok);
            CPPUNIT_ASSERT(req.result.results[1].error == error_code::bad_version);
            CPPUNIT_ASSERT(req.result.results[2].error == error_code::runtime_inconsistency);
        }

        // 4. An SSL failure is request-wide. A one-op batch must not name op 0 for it.
        {
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZOK, req.build({multi_op::check("/a", 0)}));
            req.c_results[0].err = ZSSLCONNECTIONERROR;
            req.collect(ZSSLCONNECTIONERROR);
            CPPUNIT_ASSERT_EQUAL(-1, req.result.failed_index);
            CPPUNIT_ASSERT(req.result.results[0].error == error_code::ssl_connection_error);
        }

        // 5. A create that succeeded gives its path. A create that C reports as successful
        //    without a path gives `system_error`, not an empty path.
        {
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZOK, req.build(ops));
            const char created[] = "/a/b";
            std::memcpy(req.create_bufs[2].data(), created, sizeof(created));
            req.c_results[2].value = req.create_bufs[2].data();
            req.collect(ZOK);
            CPPUNIT_ASSERT_EQUAL(-1, req.result.failed_index);
            CPPUNIT_ASSERT(req.result.results[2].error == error_code::ok);
            CPPUNIT_ASSERT_EQUAL(std::string(created), req.result.results[2].created_path);
        }
        {
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZOK, req.build(ops));
            req.c_results[2].value = nullptr;
            req.collect(ZOK);
            CPPUNIT_ASSERT_EQUAL(-1, req.result.failed_index);
            CPPUNIT_ASSERT(req.result.results[0].error == error_code::ok);
            CPPUNIT_ASSERT(req.result.results[2].error == error_code::system_error);
            CPPUNIT_ASSERT(req.result.results[2].created_path.empty());
        }
        {
            // C fills the whole buffer when it truncates a path. That is `system_error`, not a
            // shorter path.
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZOK, req.build(ops));
            std::vector<char> &buf = req.create_bufs[2];
            std::fill(buf.begin(), buf.end() - 1, 'x');
            buf.back() = '\0';
            req.c_results[2].value = buf.data();
            req.collect(ZOK);
            CPPUNIT_ASSERT(req.result.results[2].error == error_code::system_error);
            CPPUNIT_ASSERT(req.result.results[2].created_path.empty());
        }
        {
            // In an aborted batch, C reports a rolled-back create as `ZOK` with no path. That
            // is not an error.
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZOK, req.build({
                multi_op::create("/a/b", "y", open_acl_unsafe()),
                multi_op::check("/a", 0),
            }));
            req.c_results[0].err = ZOK;
            req.c_results[0].value = nullptr;
            req.c_results[1].err = ZBADVERSION;
            req.collect(ZBADVERSION);
            CPPUNIT_ASSERT_EQUAL(1, req.result.failed_index);
            CPPUNIT_ASSERT(req.result.results[0].error == error_code::ok);
            CPPUNIT_ASSERT(req.result.results[0].created_path.empty());
        }

        // 6. An op that was moved from is not valid, so a batch with it fails before C.
        {
            multi_op source = multi_op::remove("/a");
            multi_op target = std::move(source);
            CPPUNIT_ASSERT(target.valid());
            CPPUNIT_ASSERT(!source.valid());
            multi_op assigned = multi_op::check("/b", 1);
            assigned = std::move(target);
            CPPUNIT_ASSERT(assigned.valid());
            CPPUNIT_ASSERT(!target.valid());
            detail::multi_request req;
            CPPUNIT_ASSERT_EQUAL((int) ZBADARGUMENTS, req.build({source}));
        }
    }

    // Removal by handle before the read that arms the watch has its reply. The wrapper retires
    // the watch at once. C then arms it with the retired node when the reply comes, and the
    // later event must not reach the watcher. Close frees the node one time.
    void testRemoveBeforeArmingReply() {
        const std::string path = unique_path("early_remove");
        session sess = connect_and_wait();
        std::error_code ec;
        std::atomic<bool> created{false};
        sess.async_create(path, "v", open_acl_unsafe(), create_mode::persistent,
                          [&](std::error_code, const std::string &) { created.store(true); },
                          ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return created.load(); }));

        auto state = std::make_shared<TokenState>();
        for (int local = 0; local < 2; ++local) {
            TrackedHandle wt = make_token(state);
            auto fired = std::make_shared<std::atomic<int>>(0);
            std::atomic<bool> read_done{false};
            std::atomic<int> read_rc{1};
            watch_handle handle;
            {
                auto tok = std::move(wt.token);
                handle = sess.async_get(
                    path,
                    [tok, fired](const watch_event &evt) {
                        if (evt.type != event_type::session) {
                            fired->fetch_add(1);
                        }
                    },
                    [&](std::error_code c, const node_data &, const znode_stat &) {
                        read_rc.store(c.value());
                        read_done.store(true);
                    },
                    ec);
                CPPUNIT_ASSERT(!ec);
            }

            // Do not pump first, so the read has no reply yet.
            std::atomic<int> remove_calls{0};
            std::error_code remove_ec;
            sess.async_remove_watch(handle, local == 1,
                                    [&](std::error_code) { remove_calls.fetch_add(1); },
                                    remove_ec);
#ifdef THREADED
            // On libzookeeper_mt the read can finish first. The removal then finds the armed
            // watch.
            CPPUNIT_ASSERT(remove_ec == error_code::ok || remove_ec == error_code::no_watcher);
#else
            CPPUNIT_ASSERT(remove_ec == error_code::no_watcher);
#endif
            // The removal released the watcher callable before it returned.
            CPPUNIT_ASSERT_EQUAL(1, wt.destroyed_count->load());
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return read_done.load(); }));
            CPPUNIT_ASSERT_EQUAL(0, read_rc.load());

            // Change the node. C delivers events and completions in order, so the sync request
            // completes after any event of the change.
            std::atomic<bool> set_done{false};
            std::atomic<bool> synced{false};
            sess.async_set(path, "changed", any_version,
                           [&](std::error_code, const znode_stat &) { set_done.store(true); },
                           ec);
            CPPUNIT_ASSERT(!ec);
            sess.async_sync(path,
                            [&](std::error_code, const std::string &) { synced.store(true); },
                            ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(sess, [&]() { return set_done.load() && synced.load(); }));
            // The callable is already destroyed, so this check is most useful under ASan.
            CPPUNIT_ASSERT_EQUAL(0, fired->load());
            const bool confirmed = remove_ec == error_code::ok && local == 0;
            CPPUNIT_ASSERT_EQUAL(confirmed ? 1 : 0, remove_calls.load());
        }

        std::atomic<bool> removed{false};
        sess.async_remove(path, any_version, [&](std::error_code) { removed.store(true); }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return removed.load(); }));
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }

    // Non-local removals that are still pending when the session ends. Each removal completion
    // runs at most one time, and exactly one time on libzookeeper_st. The session end frees the
    // retired node of the removal by handle. Each callable is destroyed exactly one time.
    void testCloseWithPendingRemovals() {
        const std::string path = unique_path("pending_remove");
        std::error_code ec;
        session setup = connect_and_wait();
        std::atomic<bool> created{false};
        setup.async_create(path, "v", open_acl_unsafe(), create_mode::persistent,
                           [&](std::error_code, const std::string &) { created.store(true); },
                           ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(setup, [&]() { return created.load(); }));

        for (int how = 0; how < 2; ++how) {
            auto state = std::make_shared<TokenState>();
            TrackedHandle data_wt = make_token(state);
            TrackedHandle child_wt = make_token(state);
            TrackedHandle remove_tok = make_token(state);
            TrackedHandle remove_all_tok = make_token(state);
            auto remove_calls = std::make_shared<std::atomic<int>>(0);
            auto remove_all_calls = std::make_shared<std::atomic<int>>(0);
            auto bad = std::make_shared<std::atomic<int>>(0);
            {
                std::unique_ptr<session> sess(new session(connect_and_wait()));
                std::atomic<int> reads{0};
                watch_handle handle;
                {
                    auto tok = std::move(data_wt.token);
                    handle = sess->async_get(
                        path,
                        [tok](const watch_event &) {},
                        [&](std::error_code, const node_data &, const znode_stat &) {
                            reads.fetch_add(1);
                        },
                        ec);
                    CPPUNIT_ASSERT(!ec);
                }
                {
                    auto tok = std::move(child_wt.token);
                    sess->async_get_children(
                        path,
                        [tok](const watch_event &) {},
                        [&](std::error_code, const std::vector<std::string> &) {
                            reads.fetch_add(1);
                        },
                        ec);
                    CPPUNIT_ASSERT(!ec);
                }
                CPPUNIT_ASSERT(pump_until(*sess, [&]() { return reads.load() == 2; }));

                {
                    auto tok = std::move(remove_tok.token);
                    sess->async_remove_watch(
                        handle, false,
                        [tok, remove_calls, bad](std::error_code c) {
                            if (c != error_code::ok && c != error_code::closing) {
                                bad->fetch_add(1);
                            }
                            remove_calls->fetch_add(1);
                        },
                        ec);
                    CPPUNIT_ASSERT(!ec);
                }
                {
                    auto tok = std::move(remove_all_tok.token);
                    sess->async_remove_all_watches(
                        path, watch_type::child, false,
                        [tok, remove_all_calls, bad](std::error_code c) {
                            if (c != error_code::ok && c != error_code::closing) {
                                bad->fetch_add(1);
                            }
                            remove_all_calls->fetch_add(1);
                        },
                        ec);
                    CPPUNIT_ASSERT(!ec);
                }
                // Do not pump, so both removals are still pending.
                if (how == 0) {
                    sess->close(ec);
                    CPPUNIT_ASSERT(!ec);
                } else {
                    sess.reset();
                }
            }
#ifdef THREADED
            CPPUNIT_ASSERT(remove_calls->load() <= 1);
            CPPUNIT_ASSERT(remove_all_calls->load() <= 1);
#else
            CPPUNIT_ASSERT_EQUAL(1, remove_calls->load());
            CPPUNIT_ASSERT_EQUAL(1, remove_all_calls->load());
#endif
            CPPUNIT_ASSERT_EQUAL(0, bad->load());
            CPPUNIT_ASSERT_EQUAL(1, data_wt.destroyed_count->load());
            CPPUNIT_ASSERT_EQUAL(1, child_wt.destroyed_count->load());
            CPPUNIT_ASSERT_EQUAL(1, remove_tok.destroyed_count->load());
            CPPUNIT_ASSERT_EQUAL(1, remove_all_tok.destroyed_count->load());
            CPPUNIT_ASSERT_EQUAL(0, state->live.load());
        }

        std::atomic<bool> removed{false};
        setup.async_remove(path, any_version, [&](std::error_code) { removed.store(true); }, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(setup, [&]() { return removed.load(); }));
        setup.close(ec);
    }

#ifdef THREADED
    // On libzookeeper_mt, a watcher call that already runs on the completion thread must end
    // before a removal or `set_watcher()` returns. The watcher sleeps, so a call that did not
    // wait would return first.
    void testRemovalWaitsForRunningWatcher() {
        const std::string path = unique_path("running_watcher");
        auto state = std::make_shared<TokenState>();
        auto entered = std::make_shared<std::atomic<bool>>(false);
        auto finished = std::make_shared<std::atomic<bool>>(false);
        auto slow = [entered, finished](const watch_event &evt) {
            if (evt.type == event_type::session) {
                return;
            }
            entered->store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            finished->store(true);
        };
        std::error_code ec;

        // 1. A path watcher. The node event claims the watch, so the removal gives no_watcher,
        //    but it must still wait for the call that runs.
        session sess = connect_and_wait();
        sess.create(path, "v", open_acl_unsafe(), create_mode::persistent);
        watch_handle handle;
        (void)sess.get(path, slow, ec, 4096, &handle);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(handle.valid());
        sess.set(path, "changed");
        CPPUNIT_ASSERT(wait_condition([&]() { return entered->load(); }));
        sess.remove_watch(handle, false, ec);
        CPPUNIT_ASSERT(finished->load());
        CPPUNIT_ASSERT(ec == error_code::no_watcher);

        // 2. The session watcher gets the event of a `watch = true` read. `set_watcher()` must
        //    wait for that call, and then destroy the old watcher on this thread.
        entered->store(false);
        finished->store(false);
        TrackedHandle old_watcher = make_token(state);
        auto connected = std::make_shared<std::atomic<bool>>(false);
        session other;
        {
            connect_options opts;
            opts.recv_timeout = std::chrono::milliseconds(10000);
            auto tok = std::move(old_watcher.token);
            opts.watcher = [tok, connected, slow](const watch_event &evt) {
                if (evt.type == event_type::session) {
                    connected->store(evt.state == session_state::connected);
                    return;
                }
                slow(evt);
            };
            other = session::connect(kHostPorts, opts, ec);
            CPPUNIT_ASSERT(!ec);
        }
        CPPUNIT_ASSERT(wait_condition([&]() { return connected->load(); }));
        (void)other.get(path, true, ec);
        CPPUNIT_ASSERT(!ec);
        other.set(path, "again");
        CPPUNIT_ASSERT(wait_condition([&]() { return entered->load(); }));
        other.set_watcher(watcher_callback(), ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(finished->load());
        CPPUNIT_ASSERT_EQUAL(1, old_watcher.destroyed_count->load());

        // 3. The session watcher replaces itself from its own call. It must not wait for itself,
        //    and the old callable is destroyed when that call ends.
        TrackedHandle self_replacing = make_token(state);
        std::atomic<int> self_rc{1};
        {
            auto tok = std::move(self_replacing.token);
            session *target = &other;
            other.set_watcher(
                [tok, target, &self_rc](const watch_event &evt) {
                    if (evt.type == event_type::session) {
                        return;
                    }
                    std::error_code wec;
                    target->set_watcher(watcher_callback(), wec);
                    self_rc.store(wec.value());
                },
                ec);
            CPPUNIT_ASSERT(!ec);
        }
        (void)other.get(path, true, ec);
        CPPUNIT_ASSERT(!ec);
        other.set(path, "third");
        CPPUNIT_ASSERT(wait_condition([&]() {
            return self_rc.load() == 0 && self_replacing.destroyed_count->load() == 1;
        }));

        // 4. An `async_add_auth` completion runs on the I/O thread. A wait there could deadlock,
        //    so `set_watcher()` fails.
        std::atomic<bool> auth_done{false};
        std::atomic<int> auth_set_rc{0};
        other.async_add_auth("digest", "user:pass",
                             [&](std::error_code) {
                                 std::error_code wec;
                                 other.set_watcher(watcher_callback(), wec);
                                 auth_set_rc.store(wec.value());
                                 auth_done.store(true);
                             },
                             ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(wait_condition([&]() { return auth_done.load(); }));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(error_code::invalid_state), auth_set_rc.load());

        other.close(ec);
        sess.remove(path);
        sess.close();
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }

    // A session event reaches a path watcher but does not claim its watch. A removal by handle
    // that starts during such a call finds the watch live and calls C. It must then wait for the
    // call to end. The sync and the async removal each have their own wait, so the test uses
    // both. A second handle takes over the session, so the server drops the first connection.
    // C then sends a session event to every path watcher, one call after the other.
    void testRemovalWaitsForSessionEventCall() {
        struct call_state {
            std::atomic<bool> entered{false};
            std::atomic<bool> finished{false};
        };
        auto make_slow = [](std::shared_ptr<call_state> c) {
            return [c](const watch_event &evt) {
                if (evt.type != event_type::session || c->entered.exchange(true)) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                c->finished.store(true);
            };
        };
        const std::string path = unique_path("session_event_watcher");
        std::error_code ec;
        session sess = connect_and_wait();
        sess.create(path, "v", open_acl_unsafe(), create_mode::persistent);
        auto a = std::make_shared<call_state>();
        auto b = std::make_shared<call_state>();
        watch_handle handle_a;
        watch_handle handle_b;
        CPPUNIT_ASSERT(sess.exists(path, make_slow(a), ec, nullptr, &handle_a));
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(sess.exists(path, make_slow(b), ec, nullptr, &handle_b));
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(handle_a.valid() && handle_b.valid());

        connect_options other_opts;
        other_opts.previous_session = sess.get_client_id();
        session other = session::connect(kHostPorts, other_opts, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(wait_condition([&]() { return a->entered.load() || b->entered.load(); }));

        // C delivers the event to the two watchers in no fixed order. The first call is removed
        // with the sync form, and the second with the async form. Local removal does not need
        // the connection that the server dropped.
        const bool a_first = a->entered.load();
        std::shared_ptr<call_state> first = a_first ? a : b;
        std::shared_ptr<call_state> second = a_first ? b : a;
        const watch_handle first_handle = a_first ? handle_a : handle_b;
        const watch_handle second_handle = a_first ? handle_b : handle_a;

        sess.remove_watch(first_handle, true, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(first->finished.load());

        CPPUNIT_ASSERT(wait_condition([&]() { return second->entered.load(); }));
        sess.async_remove_watch(second_handle, true, void_callback(), ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(second->finished.load());

        // Closing `other` ends the server session, so the first handle expires.
        other.close(ec);
        sess.close(ec);
        session cleanup = connect_and_wait();
        cleanup.remove(path);
        cleanup.close();
    }

    // A watcher that removes its own watch must not wait for itself. The node event claims the
    // watch, so both forms report no_watcher. A wait for itself would block the completion
    // thread, and close() would then hang. So the test bounds its wait, and it leaks the session
    // when the watcher does not return.
    void testRemovalFromOwnWatcher() {
        const std::string path = unique_path("self_removal");
        std::error_code ec;
        session sess = connect_and_wait();
        sess.create(path, "v", open_acl_unsafe(), create_mode::persistent);
        auto own = std::make_shared<watch_handle>();
        auto sync_rc = std::make_shared<std::atomic<int>>(1);
        auto async_rc = std::make_shared<std::atomic<int>>(1);
        auto done = std::make_shared<std::atomic<bool>>(false);
        session *target = &sess;
        (void)sess.get(
            path,
            [own, target, sync_rc, async_rc, done](const watch_event &evt) {
                if (evt.type == event_type::session) {
                    return;
                }
                std::error_code wec;
                target->remove_watch(*own, false, wec);
                sync_rc->store(wec.value());
                target->async_remove_watch(*own, false, void_callback(), wec);
                async_rc->store(wec.value());
                done->store(true);
            },
            ec, 4096, own.get());
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(own->valid());
        sess.set(path, "changed");
        const bool returned = wait_condition([&]() { return done->load(); });
        if (!returned) {
            static_cast<void>(new session(std::move(sess)));
        }
        CPPUNIT_ASSERT(returned);
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(error_code::no_watcher), sync_rc->load());
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(error_code::no_watcher), async_rc->load());
        sess.remove(path);
        sess.close();
    }
#endif // THREADED

#ifdef HAVE_OPENSSL_H
    // White-box checks of the certificate string for `zookeeper_init_ssl()`. They need no server.
    void testTlsConfigFormatting() {
        const int ok = ZOK;
        std::string out;
        CPPUNIT_ASSERT_EQUAL(ok, detail::format_tls_config(tls_config("ca.crt"), out));
        CPPUNIT_ASSERT_EQUAL(std::string("ca.crt"), out);

        // C loads the client certificate and key only when the string has a password field. A
        // key that is not encrypted must get the placeholder, or C silently skips the client
        // certificate.
        CPPUNIT_ASSERT_EQUAL(
            ok, detail::format_tls_config(tls_config("ca.crt", "c.crt", "k.pem"), out));
        CPPUNIT_ASSERT_EQUAL(std::string("ca.crt,c.crt,k.pem,-"), out);
        CPPUNIT_ASSERT_EQUAL(
            ok, detail::format_tls_config(tls_config("ca.crt", "c.crt", "k.pem", ""), out));
        CPPUNIT_ASSERT_EQUAL(std::string("ca.crt,c.crt,k.pem,-"), out);
        CPPUNIT_ASSERT_EQUAL(
            ok, detail::format_tls_config(tls_config("ca.crt", "c.crt", "k.pem", "pw"), out));
        CPPUNIT_ASSERT_EQUAL(std::string("ca.crt,c.crt,k.pem,pw"), out);

        // A config that was moved from is not valid and has no password.
        tls_config source("ca.crt", "c.crt", "k.pem", "pw");
        tls_config target(std::move(source));
        CPPUNIT_ASSERT(target.valid());
        CPPUNIT_ASSERT(!source.valid());
        CPPUNIT_ASSERT(source.password().empty());
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(ZBADARGUMENTS),
                             detail::format_tls_config(source, out));
        tls_config assigned("other.crt");
        assigned = std::move(target);
        CPPUNIT_ASSERT(assigned.valid());
        CPPUNIT_ASSERT(!target.valid());
        CPPUNIT_ASSERT_EQUAL(std::string("pw"), assigned.password());
        tls_config copied("other.crt");
        copied = assigned;
        CPPUNIT_ASSERT(copied.valid());
        CPPUNIT_ASSERT_EQUAL(std::string("pw"), copied.password());
    }
#endif // HAVE_OPENSSL_H

#ifdef HAVE_CYRUS_SASL_H
#ifdef __APPLE__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    // White-box checks of the SASL password hook. They need no server, so they run in both
    // build modes and can cover every failure path.
    void testSaslPasswordHook() {
        detail::session_core core;
        detail::sasl_password_state hook;
        hook.session = &core;
        std::string reason;
        hook.on_failure = [&reason](const char *r) { reason = r; };
        bool in_callback = false;
        bool in_io_callback = false;
        std::string next_password;
        bool next_result = true;
        int throw_kind = 0;
        std::string last_content;
        // Record and do not assert here. The hook catches every exception, so it would hide a
        // failed CppUnit assertion.
        hook.callback = [&](const std::string &content, std::string &password) {
            in_callback = detail::in_callback_for(&core);
            in_io_callback = detail::in_io_thread_callback_for(&core);
            last_content = content;
            if (throw_kind == 1) {
                throw std::runtime_error("decrypt failed");
            }
            if (throw_kind == 2) {
                throw 7;
            }
            password = next_password;
            return next_result;
        };
        char buf[8];
        std::size_t len = 0;
        auto call = [&](const char *content, std::size_t content_len, char *out,
                        std::size_t out_len) {
            reason.clear();
            len = 0;
            return detail::sasl_password_trampoline_impl(
                content, content_len, &hook, out, out_len, &len);
        };

        // 1. Success. The hook runs as an I/O thread callback of the session. So a close or a
        //    blocking call from it fails, and does not free state that Cyrus SASL still uses.
        next_password = "secret";
        CPPUNIT_ASSERT_EQUAL((int) SASL_OK, call("enc", 3, buf, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::size_t(6), len);
        CPPUNIT_ASSERT_EQUAL(0, std::memcmp(buf, "secret", 6));
        CPPUNIT_ASSERT_EQUAL(std::string("enc"), last_content);
        CPPUNIT_ASSERT(in_callback);
        CPPUNIT_ASSERT(in_io_callback);
        CPPUNIT_ASSERT(!detail::in_callback_for(&core));
        CPPUNIT_ASSERT(reason.empty());

        // 2. An empty password is valid.
        next_password.clear();
        CPPUNIT_ASSERT_EQUAL((int) SASL_OK, call("enc", 3, buf, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::size_t(0), len);

        // 3. The callback refuses.
        next_result = false;
        CPPUNIT_ASSERT_EQUAL((int) SASL_FAIL, call("enc", 3, buf, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::string("password callback returned false"), reason);
        next_result = true;

        // 4. The callback throws. The hook reports the cause and does not unwind into C.
        throw_kind = 1;
        CPPUNIT_ASSERT_EQUAL((int) SASL_FAIL, call("enc", 3, buf, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::string("decrypt failed"), reason);
        throw_kind = 2;
        CPPUNIT_ASSERT_EQUAL((int) SASL_FAIL, call("enc", 3, buf, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::string("password callback threw an exception"), reason);
        throw_kind = 0;

        // 5. The password does not fit, or has a NUL byte.
        next_password = "longer-than-buf";
        CPPUNIT_ASSERT_EQUAL((int) SASL_BUFOVER, call("enc", 3, buf, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::string("password is longer than the C limit"), reason);
        next_password = std::string("a\0b", 3);
        CPPUNIT_ASSERT_EQUAL((int) SASL_BADPARAM, call("enc", 3, buf, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::string("password contains a NUL byte"), reason);

        // 6. C gives arguments that are not valid.
        CPPUNIT_ASSERT_EQUAL((int) SASL_BADPARAM, call("enc", 3, nullptr, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::string("password hook got a null argument"), reason);
        CPPUNIT_ASSERT_EQUAL((int) SASL_BADPARAM, call(nullptr, 3, buf, sizeof(buf)));
        CPPUNIT_ASSERT_EQUAL(std::string("password hook got a null argument"), reason);
        CPPUNIT_ASSERT_EQUAL((int) SASL_BADPARAM,
                             detail::sasl_password_trampoline_impl(
                                 "enc", 3, nullptr, buf, sizeof(buf), &len));
    }
#ifdef __APPLE__
#pragma GCC diagnostic pop
#endif
#endif // HAVE_CYRUS_SASL_H

#ifdef HAVE_OPENSSL_H
    void testTlsSession() {
        const std::string path = unique_path("tls");
        tls_config tls("/tmp/certs/root.crt",
                       "/tmp/certs/client.crt",
                       "/tmp/certs/clientkey.pem",
                       "password");

        std::atomic<bool> connected{false};
        connect_options opts;
        opts.recv_timeout = std::chrono::milliseconds(30000);
        opts.watcher = [&](const watch_event &evt) {
            if (evt.type == event_type::session) {
                connected.store(evt.state == session_state::connected);
            }
        };

        std::error_code ec;
        session sess = session::connect_tls(kTlsHostPorts, tls, opts, ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return connected.load(); }, 15000));

        // Mutual TLS without a key password. The test key is not encrypted. The session must
        // present the client certificate, which the test server requires by default.
        {
            tls_config no_password("/tmp/certs/root.crt",
                                   "/tmp/certs/client.crt",
                                   "/tmp/certs/clientkey.pem");
            std::atomic<bool> np_connected{false};
            connect_options np_opts;
            np_opts.recv_timeout = std::chrono::milliseconds(30000);
            np_opts.watcher = [&](const watch_event &evt) {
                if (evt.type == event_type::session) {
                    np_connected.store(evt.state == session_state::connected);
                }
            };
            session np_sess = session::connect_tls(kTlsHostPorts, no_password, np_opts, ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(np_sess, [&]() { return np_connected.load(); }, 15000));
            std::atomic<bool> exists_done{false};
            std::atomic<int> exists_rc{1};
            np_sess.async_exists("/", false,
                                 [&](std::error_code c, const znode_stat &) {
                                     exists_rc.store(c.value());
                                     exists_done.store(true);
                                 },
                                 ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(pump_until(np_sess, [&]() { return exists_done.load(); }));
            CPPUNIT_ASSERT_EQUAL(0, exists_rc.load());
            np_sess.close(ec);
            CPPUNIT_ASSERT(!ec);
        }

#ifdef THREADED
        std::string created =
            sess.create(path, "tls-data", open_acl_unsafe(), create_mode::persistent);
        CPPUNIT_ASSERT_EQUAL(path, created);
        get_result gr = sess.get(path);
        CPPUNIT_ASSERT(gr.data.has_value());
        CPPUNIT_ASSERT_EQUAL(std::string("tls-data"), gr.data.value());
        sess.remove(path);

        // Run two connect_tls() calls at the same time to exercise the strtok() lock. This is
        // a smoke test. It cannot prove that the calls were serialized. The workers record
        // results for this thread to check, because a CppUnit assertion that throws on a worker
        // thread would end the whole test binary.
        std::atomic<int> worker_ok{0};
        auto connect_worker = [&]() {
            std::error_code wec;
            session s = session::connect_tls(kTlsHostPorts, tls, connect_options(), wec);
            if (!wec && s.is_open()) {
                worker_ok.fetch_add(1);
            }
        };
        std::thread t1(connect_worker);
        std::thread t2(connect_worker);
        t1.join();
        t2.join();
        CPPUNIT_ASSERT_EQUAL(2, worker_ok.load());
#else
        std::atomic<bool> done{false};
        std::error_code op_ec;
        sess.async_create(path, "tls-st", open_acl_unsafe(), create_mode::persistent,
                          [&](std::error_code c, const std::string &) {
                              op_ec = c;
                              done.store(true);
                          },
                          ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);

        done = false;
        sess.async_remove(path, -1,
                          [&](std::error_code c) {
                              op_ec = c;
                              done.store(true);
                          },
                          ec);
        CPPUNIT_ASSERT(!ec);
        CPPUNIT_ASSERT(pump_until(sess, [&]() { return done.load(); }));
        CPPUNIT_ASSERT(op_ec == error_code::ok);
#endif
        sess.close(ec);
        CPPUNIT_ASSERT(!ec);
    }
#endif // HAVE_OPENSSL_H

#if defined(HAVE_CYRUS_SASL_H) && defined(THREADED)
#ifdef __APPLE__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    void testSaslSessionAndTeardown() {
        struct ServerRestoreGuard {
            const char *jaas_path = "TestCppWrapper.jaas.conf";
            const char *pw_path = "TestCppWrapper.password";
            const char *plain_pw_path = "TestCppWrapper.plain.password";
            // A destructor cannot assert. Report a failed restart on stderr, so a later suite
            // that fails for lack of a server has a visible cause.
            ~ServerRestoreGuard() {
                char cmd[1024];
                std::snprintf(cmd, sizeof(cmd), "%s stop %s", ZKSERVER_CMD, kHostPorts);
                if (std::system(cmd) != 0) {
                    std::fprintf(stderr, "TestCppWrapper: server stop failed\n");
                }
                std::remove(jaas_path);
                std::remove(pw_path);
                std::remove(plain_pw_path);
                std::snprintf(cmd, sizeof(cmd), "%s startClean %s", ZKSERVER_CMD, kHostPorts);
                if (std::system(cmd) != 0) {
                    std::fprintf(stderr, "TestCppWrapper: server restart failed\n");
                }
            }
        } guard;

        static const char jaas_conf[] =
            "Server {\n"
            "  org.apache.zookeeper.server.auth.DigestLoginModule required\n"
            "    user_myuser=\"mypassword\";\n"
            "};\n";

        FILE *conff = std::fopen(guard.jaas_path, "wt");
        CPPUNIT_ASSERT(conff != nullptr);
        CPPUNIT_ASSERT_EQUAL(sizeof(jaas_conf) - 1,
                             std::fwrite(jaas_conf, 1, sizeof(jaas_conf) - 1, conff));
        CPPUNIT_ASSERT_EQUAL(0, std::fclose(conff));

        FILE *plainf = std::fopen(guard.plain_pw_path, "wt");
        CPPUNIT_ASSERT(plainf != nullptr);
        CPPUNIT_ASSERT(std::fputs("mypassword", plainf) >= 0);
        CPPUNIT_ASSERT_EQUAL(0, std::fclose(plainf));

        FILE *passf = std::fopen(guard.pw_path, "wt");
        CPPUNIT_ASSERT(passf != nullptr);
        CPPUNIT_ASSERT(std::fputs("encrypted-mypassword", passf) >= 0);
        CPPUNIT_ASSERT_EQUAL(0, std::fclose(passf));

        char cmd[1024];
        std::snprintf(cmd, sizeof(cmd), "%s startRequireSASLAuth %s",
                      ZKSERVER_CMD, guard.jaas_path);
        CPPUNIT_ASSERT_EQUAL(0, std::system(cmd));

        CPPUNIT_ASSERT_EQUAL(SASL_OK, sasl_client_init(nullptr));

        // 1. Basic password-file SASL session.
        {
            std::atomic<bool> connected{false};
            connect_options opts;
            opts.recv_timeout = std::chrono::milliseconds(10000);
            opts.watcher = [&](const watch_event &evt) {
                if (evt.type == event_type::session) {
                    connected.store(evt.state == session_state::connected);
                }
            };
            sasl_config basic_cfg;
            basic_cfg.set_service("zookeeper")
                     .set_host("zk-sasl-md5")
                     .set_mechlist("DIGEST-MD5")
                     .set_user("myuser")
                     .set_password_file(guard.plain_pw_path);
            std::error_code ec;
            session basic_sess = session::connect_sasl(kHostPorts, basic_cfg, opts, ec);
            CPPUNIT_ASSERT(!ec);
            // zkServer.sh cannot probe a server that requires SASL, so it only sleeps a fixed
            // time. The client keeps trying, so allow a slow server more time here.
            CPPUNIT_ASSERT(wait_condition([&]() { return connected.load(); }, 30000));
            const std::string p = unique_path("sasl_basic");
            basic_sess.create(p, "ok", open_acl_unsafe(), create_mode::persistent);
            CPPUNIT_ASSERT(basic_sess.exists(p));
            basic_sess.remove(p);
            basic_sess.close();
        }

        // 1b. The password hook tells the failure callback why authentication failed. Cyrus
        //     SASL and the C client log only a status code.
        {
            auto reason_mutex = std::make_shared<std::mutex>();
            auto reason = std::make_shared<std::string>();
            auto reported = std::make_shared<std::atomic<bool>>(false);
            sasl_config fail_cfg;
            fail_cfg.set_service("zookeeper")
                    .set_host("zk-sasl-md5")
                    .set_mechlist("DIGEST-MD5")
                    .set_user("myuser")
                    .set_password_file(guard.pw_path)
                    .set_password_callback(
                        [](const std::string &, std::string &) { return false; })
                    .set_failure_callback([reason_mutex, reason, reported](const char *r) {
                        std::lock_guard<std::mutex> lock(*reason_mutex);
                        *reason = r;
                        reported->store(true);
                    });
            CPPUNIT_ASSERT(fail_cfg.valid());
            std::error_code ec;
            session fail_sess = session::connect_sasl(kHostPorts, fail_cfg, ec);
            CPPUNIT_ASSERT(!ec);
            CPPUNIT_ASSERT(wait_condition([&]() { return reported->load(); }, 30000));
            {
                std::lock_guard<std::mutex> lock(*reason_mutex);
                CPPUNIT_ASSERT_EQUAL(std::string("password callback returned false"), *reason);
            }
            // The session never connected, so close() reports that the server did not get
            // the close request.
            fail_sess.close(ec);
            CPPUNIT_ASSERT(ec == error_code::connection_loss);
        }

        // 2. Callback-based SASL session: verify password callback state stays alive
        //    until after close() completes and is freed exactly once.
        auto state = std::make_shared<TokenState>();
        TrackedHandle pw_tok = make_token(state);
        std::atomic<bool> connected{false};
        session sess;
        {
            sasl_config cfg;
            cfg.set_service("zookeeper")
               .set_host("zk-sasl-md5")
               .set_mechlist("DIGEST-MD5")
               .set_user("myuser")
               .set_password_file(guard.pw_path);
            {
                auto tok = std::move(pw_tok.token);
                cfg.set_password_callback(
                    [tok](const std::string &content, std::string &out) {
                        const std::string prefix = "encrypted-";
                        if (content.compare(0, prefix.size(), prefix) != 0) {
                            return false;
                        }
                        out = content.substr(prefix.size());
                        return true;
                    });
            }
            connect_options opts;
            opts.recv_timeout = std::chrono::milliseconds(10000);
            opts.watcher = [&](const watch_event &evt) {
                if (evt.type == event_type::session) {
                    connected.store(evt.state == session_state::connected);
                }
            };
            std::error_code ec;
            sess = session::connect_sasl(kHostPorts, cfg, opts, ec);
            CPPUNIT_ASSERT(!ec);
        }
        // cfg is out of scope, so detail::session_core is the sole owner of pw_tok.
        CPPUNIT_ASSERT(wait_condition([&]() { return connected.load(); }));
        CPPUNIT_ASSERT_EQUAL(0, pw_tok.destroyed_count->load());

        const std::string p = unique_path("sasl_cb");
        sess.create(p, "secret", open_acl_unsafe(), create_mode::persistent);
        get_result gr = sess.get(p);
        CPPUNIT_ASSERT(gr.data.has_value());
        CPPUNIT_ASSERT_EQUAL(std::string("secret"), gr.data.value());
        sess.remove(p);

        CPPUNIT_ASSERT_EQUAL(0, pw_tok.destroyed_count->load());
        sess.close();
        CPPUNIT_ASSERT_EQUAL(1, pw_tok.destroyed_count->load());
        CPPUNIT_ASSERT_EQUAL(0, state->live.load());
    }
#ifdef __APPLE__
#pragma GCC diagnostic pop
#endif
#endif // HAVE_CYRUS_SASL_H && THREADED
};

CPPUNIT_TEST_SUITE_REGISTRATION(Zookeeper_CppWrapper);
