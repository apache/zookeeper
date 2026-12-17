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

#ifndef ZOOKEEPER_HPP_
#define ZOOKEEPER_HPP_

/**
 * \file zookeeper.hpp
 * \brief Header-only C++11 RAII wrapper for the Apache ZooKeeper C client.
 *
 * A ZooKeeper `zhandle_t *` represents an active network session. The move-only `session` class
 * holds exclusive ownership of the handle and coordinates teardown so that no callback or heap
 * context outlives the session and no resource is freed twice. Every operation that can fail
 * offers both a throwing overload that raises `error` and a non-throwing overload that populates
 * a `std::error_code`. The wrapper tracks all pending completions and watches and releases each
 * callable exactly once. Both C client threading models are supported.
 *
 * Public value types reside in `zookeeper::v1` and have the same layout in all build modes.
 * `session` and internal helpers live in an inline namespace keyed to the ABI revision and build
 * mode, so translation units compiled under different modes cannot share a `session`, though they
 * can exchange value types and compare `std::error_code` instances.
 *
 * Shared singletons carry default visibility so builds with `-fvisibility=hidden` converge on a
 * single instance.
 */

#if !defined(__cplusplus) || (__cplusplus < 201103L && (!defined(_MSC_VER) || _MSC_VER < 1900))
#error "zookeeper.hpp requires C++11 or later"
#endif

// Major API version corresponding to the outer inline namespace.
#define ZOOKEEPER_CPP_API_VERSION 1

// Under `-fno-exceptions`, throwing overloads are omitted while the `std::error_code` API
// remains available. Allocation failure terminates the process rather than reporting
// `system_error`. Across both modes, any exception escaping a user callback triggers
// `std::terminate()` because C++ exceptions cannot unwind through C stack frames.
//
// `ZOOKEEPER_CPP_CATCH` intercepts only `std::bad_alloc` so `noexcept` methods can translate
// allocation failure into `error_code::system_error`. Any other exception (e.g., from copying a
// user callable) represents a programming error that reaches the `noexcept` boundary and invokes
// `std::terminate()`, preserving exception diagnostics. The SASL password hook is the sole
// exception, catching all exceptions to translate callback failures into a SASL status code.

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
#define ZOOKEEPER_CPP_HAS_EXCEPTIONS 1
#define ZOOKEEPER_CPP_TRY try {
#define ZOOKEEPER_CPP_CATCH(handler) } catch (const std::bad_alloc &) { handler }
#else
#define ZOOKEEPER_CPP_HAS_EXCEPTIONS 0
#define ZOOKEEPER_CPP_TRY {
#define ZOOKEEPER_CPP_CATCH(handler) }
#endif

// ABI revision of the internal session state and C callback contracts. Increment this value
// whenever any `detail` layout or trampoline signature changes so shared libraries built against
// different header releases receive distinct symbols.
#define ZOOKEEPER_CPP_ABI_REVISION 1

// Build-mode ABI tag. Because inline method bodies depend on exception availability and
// `session` members depend on `THREADED`, `session` and its internals live in an inline namespace
// parameterized by both the ABI revision and build mode. C linkage trampolines carry the same tag
// prefix, isolating symbols across translation units compiled in incompatible modes.
#define ZOOKEEPER_CPP_CAT2(a, b) a##b
#define ZOOKEEPER_CPP_CAT(a, b) ZOOKEEPER_CPP_CAT2(a, b)
#if ZOOKEEPER_CPP_HAS_EXCEPTIONS && defined(THREADED)
#define ZOOKEEPER_CPP_ABI_MODE _mt_eh
#elif ZOOKEEPER_CPP_HAS_EXCEPTIONS
#define ZOOKEEPER_CPP_ABI_MODE _st_eh
#elif defined(THREADED)
#define ZOOKEEPER_CPP_ABI_MODE _mt_noeh
#else
#define ZOOKEEPER_CPP_ABI_MODE _st_noeh
#endif
#define ZOOKEEPER_CPP_ABI_NS \
    ZOOKEEPER_CPP_CAT(ZOOKEEPER_CPP_CAT(abi_r, ZOOKEEPER_CPP_ABI_REVISION), ZOOKEEPER_CPP_ABI_MODE)
#define ZOOKEEPER_CPP_C_PREFIX                                                                    \
    ZOOKEEPER_CPP_CAT(ZOOKEEPER_CPP_CAT(ZOOKEEPER_CPP_CAT(zookeeper_cpp_v1_r,                     \
                                                          ZOOKEEPER_CPP_ABI_REVISION),            \
                                        ZOOKEEPER_CPP_ABI_MODE),                                  \
                      _)
#define ZOOKEEPER_CPP_C_NAME(name) ZOOKEEPER_CPP_CAT(ZOOKEEPER_CPP_C_PREFIX, name)

// Export singleton accessors under `-fvisibility=hidden` so all shared objects resolve to a
// single error category, callback stack, watch ID counter, and TLS initialization lock.
#if defined(_WIN32)
#define ZOOKEEPER_CPP_SHARED_STATE
#elif defined(__GNUC__) || defined(__clang__)
#define ZOOKEEPER_CPP_SHARED_STATE __attribute__((visibility("default")))
#else
#define ZOOKEEPER_CPP_SHARED_STATE
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef WIN32
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

// `zookeeper.h` defines struct types inside an anonymous union. Suppress diagnostics for this
// locally.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnested-anon-types"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include "zookeeper.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace zookeeper {
inline namespace v1 {

/** \brief Scoped status codes mirroring `ZOO_ERRORS`. */
enum class error_code : int {
    ok = ZOK,
    system_error = ZSYSTEMERROR,
    runtime_inconsistency = ZRUNTIMEINCONSISTENCY,
    data_inconsistency = ZDATAINCONSISTENCY,
    connection_loss = ZCONNECTIONLOSS,
    marshalling_error = ZMARSHALLINGERROR,
    unimplemented = ZUNIMPLEMENTED,
    operation_timeout = ZOPERATIONTIMEOUT,
    bad_arguments = ZBADARGUMENTS,
    invalid_state = ZINVALIDSTATE,
    new_config_no_quorum = ZNEWCONFIGNOQUORUM,
    reconfig_in_progress = ZRECONFIGINPROGRESS,
    ssl_connection_error = ZSSLCONNECTIONERROR,
    api_error = ZAPIERROR,
    no_node = ZNONODE,
    no_auth = ZNOAUTH,
    bad_version = ZBADVERSION,
    no_children_for_ephemerals = ZNOCHILDRENFOREPHEMERALS,
    node_exists = ZNODEEXISTS,
    not_empty = ZNOTEMPTY,
    session_expired = ZSESSIONEXPIRED,
    invalid_callback = ZINVALIDCALLBACK,
    invalid_acl = ZINVALIDACL,
    auth_failed = ZAUTHFAILED,
    closing = ZCLOSING,
    nothing = ZNOTHING,
    session_moved = ZSESSIONMOVED,
    not_readonly = ZNOTREADONLY,
    ephemeral_on_local_session = ZEPHEMERALONLOCALSESSION,
    no_watcher = ZNOWATCHER,
    reconfig_disabled = ZRECONFIGDISABLED,
    session_closed_require_sasl_auth = ZSESSIONCLOSEDREQUIRESASLAUTH,
    throttled_op = ZTHROTTLEDOP
};

} // inline namespace v1
} // namespace zookeeper

// Register `error_code` with `<system_error>` prior to any `std::error_code` conversion.
namespace std {
template <>
struct is_error_code_enum< ::zookeeper::v1::error_code > : true_type {};
} // namespace std

namespace zookeeper {
inline namespace v1 {

// Mode independent internal helpers.
namespace detail_shared {

// Adapts ZooKeeper status integers and `zerror()` descriptions to `std::error_category`.
class zk_error_category final : public std::error_category {
public:
    // Used for cross module equality when distinct category objects exist.
    const char *name() const noexcept override {
        return "zookeeper";
    }

    std::string message(int ev) const override {
        const char *msg = zerror(ev);
        return msg != nullptr ? std::string(msg) : std::string("unknown error");
    }
};

} // namespace detail_shared

/**
 * \brief Returns the `"zookeeper"` error category for ZooKeeper status codes.
 *
 * This singleton is shared across modules with default visibility. See the file level visibility
 * notes for `RTLD_LOCAL` and Windows DLL caveats.
 */
ZOOKEEPER_CPP_SHARED_STATE inline const std::error_category &error_category() noexcept {
    static const detail_shared::zk_error_category category{};
    return category;
}

/**
 * \brief Converts a typed `error_code` into a `std::error_code` in the `"zookeeper"` category.
 *
 * Discovered by `<system_error>` via argument dependent lookup to support implicit conversion.
 */
// Place `error_code::ok` (0) in the "zookeeper" category rather than `std::system_category` so
// both `!ec` and `ec == error_code::ok` hold.
inline std::error_code make_error_code(error_code e) noexcept {
    return std::error_code(static_cast<int>(e), error_category());
}

namespace detail_shared {
// Wraps a raw C status integer in the ZooKeeper category.
inline std::error_code make_rc_error_code(int rc) noexcept {
    return std::error_code(rc, error_category());
}

// Reports invariant violations to stderr before terminating, preserving diagnostics even under
// `-fno-exceptions`.
[[noreturn]] inline void fatal(const char *reason) noexcept {
    std::fputs("zookeeper.hpp: fatal: ", stderr);
    std::fputs(reason, stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
    std::terminate();
}
} // namespace detail_shared

/** \brief Returns true if `code` falls in the ZooKeeper API range. */
inline bool is_api_error(error_code code) noexcept {
    return static_cast<int>(code) <= static_cast<int>(error_code::api_error);
}

namespace detail_shared {
// Serializes `zookeeper_init_ssl()` across all build modes due to its internal `strtok()` usage.
ZOOKEEPER_CPP_SHARED_STATE inline std::mutex &ssl_init_mutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

// Fall back to name comparison for `RTLD_LOCAL` modules and Windows DLLs with distinct instances.
inline bool is_zookeeper_category(const std::error_category &cat) noexcept {
    return cat == error_category() || std::strcmp(cat.name(), "zookeeper") == 0;
}
} // namespace detail_shared

/**
 * \brief Overload of `is_api_error(error_code)` for `std::error_code`. Returns false for foreign
 * categories.
 */
inline bool is_api_error(const std::error_code &ec) noexcept {
    return detail_shared::is_zookeeper_category(ec.category()) &&
           ec.value() <= static_cast<int>(error_code::api_error);
}

/**
 * \brief Returns true if the failed operation may succeed on retry.
 *
 * This does not apply to `session::close()`. A close error is final.
 */
inline bool is_retryable(error_code code) noexcept {
    return code == error_code::connection_loss ||
           code == error_code::operation_timeout ||
           code == error_code::throttled_op;
}

/**
 * \brief Overload of `is_retryable(error_code)` for `std::error_code`. Returns false for foreign
 * categories.
 */
inline bool is_retryable(const std::error_code &ec) noexcept {
    return detail_shared::is_zookeeper_category(ec.category()) &&
           is_retryable(static_cast<error_code>(ec.value()));
}

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
/**
 * \brief Exception raised by throwing `session` methods on ZooKeeper failures.
 *
 * `code()` carries the full `std::error_code`, while `status()` exposes it as `error_code`.
 * `operation()` identifies the failing method and `path()` records the associated znode (or the
 * host list for a failed connect, with optional `os_error()`). Detail strings are reference counted
 * so copying the exception is non-throwing.
 */
class error : public std::system_error {
public:
    /** \brief Constructs an `error` from an arbitrary `std::error_code`. */
    error(std::error_code ec, std::string operation, std::string path = std::string())
        : error(ec, std::move(operation), std::move(path), std::error_code()) {}

    /** \brief Constructs an `error` carrying an underlying OS error code. */
    error(std::error_code ec,
          std::string operation,
          std::string path,
          std::error_code os_cause)
        : std::system_error(ec, format_what(operation, path, os_cause)),
          status_(status_from(ec)),
          details_(std::make_shared<const details>(
              std::move(operation), std::move(path), os_cause)) {}

    /** \brief Constructs an `error` from a typed ZooKeeper status code. */
    error(error_code code, std::string operation, std::string path = std::string())
        : error(make_error_code(code), std::move(operation), std::move(path)) {}

    /** \brief Returns the ZooKeeper status code for the failed operation. */
    error_code status() const noexcept { return status_; }

    /** \brief Returns the name of the failing session method (e.g., `"create"`). */
    const std::string &operation() const noexcept { return details_->operation; }

    /**
     * \brief Returns the associated znode path (or host list), or an empty string if none applies.
     */
    const std::string &path() const noexcept { return details_->path; }

    /** \brief Returns the underlying OS error code, or a default code if absent. */
    const std::error_code &os_error() const noexcept { return details_->os_cause; }

private:
    // Shared immutable payload so exception copies never allocate.
    struct details {
        details(std::string op, std::string p, std::error_code os)
            : operation(std::move(op)), path(std::move(p)), os_cause(os) {}
        std::string operation;
        std::string path;
        std::error_code os_cause;
    };

    static std::string format_what(const std::string &operation,
                                   const std::string &path,
                                   const std::error_code &os_cause) {
        std::string out = operation;
        if (!path.empty()) {
            out += " (" + path + ")";
        }
        if (os_cause) {
            out += " [" + os_cause.message() + "]";
        }
        return out;
    }

    // Foreign categories lack a ZooKeeper code, so map them to `system_error`.
    static error_code status_from(const std::error_code &ec) noexcept {
        if (!detail_shared::is_zookeeper_category(ec.category())) {
            return error_code::system_error;
        }
        return static_cast<error_code>(ec.value());
    }

    error_code status_;
    std::shared_ptr<const details> details_;
};
#endif // ZOOKEEPER_CPP_HAS_EXCEPTIONS

// `zookeeper.h` defines ZOO_* constants as `extern const int` globals rather than constant
// expressions. Mirror their wire values as literals here.

/** \brief Watcher event types mirroring `ZOO_*_EVENT` constants. */
enum class event_type : int {
    created = 1,
    deleted = 2,
    changed = 3,
    child = 4,
    session = -1,
    not_watching = -2
};

/**
 * \brief Connection states mirroring `ZOO_*_STATE` constants.
 *
 * An active session transitions through `connecting`, `associating`, and `connected` (or
 * `readonly`) on each server handshake, with `ssl_connecting` during TLS negotiation.
 * `expired_session` and `auth_failed` are terminal; close the session and establish a new one.
 * The C client also reports `closed` on a live handle while reconnecting, and `not_connected`
 * prior to the initial connection attempt or during a reconfiguration reconnect.
 */
enum class session_state : int {
    closed = 0,
    expired_session = -112,
    auth_failed = -113,
    connecting = 1,
    associating = 2,
    connected = 3,
    readonly = 5,
    ssl_connecting = 7,
    not_connected = 999
};

/**
 * \brief ACL permission bitmask mirroring `ZOO_PERM_*` constants.
 *
 * Supplying an ACL entry with undefined bits fails validation with `error_code::bad_arguments`.
 */
enum class permission : int {
    none = 0,
    read = 1 << 0,
    write = 1 << 1,
    create = 1 << 2,
    remove = 1 << 3,
    admin = 1 << 4,
    all = 0x1f
};

inline constexpr permission operator|(permission lhs, permission rhs) noexcept {
    return static_cast<permission>(static_cast<int>(lhs) | static_cast<int>(rhs));
}

inline constexpr permission operator&(permission lhs, permission rhs) noexcept {
    return static_cast<permission>(static_cast<int>(lhs) & static_cast<int>(rhs));
}

inline constexpr permission operator^(permission lhs, permission rhs) noexcept {
    return static_cast<permission>(static_cast<int>(lhs) ^ static_cast<int>(rhs));
}

// Mask out undefined bits so invalid flags cannot reach the server.
inline constexpr permission operator~(permission val) noexcept {
    return static_cast<permission>(~static_cast<int>(val) & static_cast<int>(permission::all));
}

inline permission &operator|=(permission &lhs, permission rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

inline permission &operator&=(permission &lhs, permission rhs) noexcept {
    lhs = lhs & rhs;
    return lhs;
}

/**
 * \brief Node creation modes mirroring `ZOO_PERSISTENT` through `ZOO_CONTAINER`.
 *
 * Persistent znodes survive until explicitly deleted. Ephemeral znodes are removed when their
 * owning session closes or expires and cannot have children. Sequential modes append a 10-digit
 * monotonic counter, and container znodes are eligible for server cleanup once their last child is
 * removed. Use `ttl_create_mode` with `create_ttl()` for TTL znodes.
 */
enum class create_mode : int {
    persistent = 0,
    ephemeral = 1,
    persistent_sequential = 2,
    ephemeral_sequential = 3,
    container = 4
};

/**
 * \brief TTL node creation modes mirroring `ZOO_PERSISTENT_WITH_TTL` and
 * `ZOO_PERSISTENT_SEQUENTIAL_WITH_TTL`.
 *
 * The server reaps a TTL znode once it has no children and goes unmodified for the TTL duration.
 * Defined as a distinct enum so only `create_ttl()` and `async_create_ttl()` accept TTL modes.
 */
enum class ttl_create_mode : int {
    persistent = 5,
    persistent_sequential = 6
};

/**
 * \brief Event loop socket interest flags mirroring `ZOOKEEPER_WRITE` and `ZOOKEEPER_READ`.
 *
 * Used exclusively with `libzookeeper_st`. Poll `session::interest()` to obtain readiness flags,
 * then pass observed events to `session::process()`.
 */
enum class interest_flags : int {
    none = 0,
    write = 1 << 0,
    read = 1 << 1
};

inline constexpr interest_flags operator|(interest_flags lhs, interest_flags rhs) noexcept {
    return static_cast<interest_flags>(static_cast<int>(lhs) | static_cast<int>(rhs));
}

inline constexpr interest_flags operator&(interest_flags lhs, interest_flags rhs) noexcept {
    return static_cast<interest_flags>(static_cast<int>(lhs) & static_cast<int>(rhs));
}

inline constexpr interest_flags operator^(interest_flags lhs, interest_flags rhs) noexcept {
    return static_cast<interest_flags>(static_cast<int>(lhs) ^ static_cast<int>(rhs));
}

// Mask to the defined `read` and `write` bits.
inline constexpr interest_flags operator~(interest_flags val) noexcept {
    return static_cast<interest_flags>(
        ~static_cast<int>(val) &
        (static_cast<int>(interest_flags::read) | static_cast<int>(interest_flags::write)));
}

inline interest_flags &operator|=(interest_flags &lhs, interest_flags rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

inline interest_flags &operator&=(interest_flags &lhs, interest_flags rhs) noexcept {
    lhs = lhs & rhs;
    return lhs;
}

/**
 * \brief Session initialization flags mirroring `ZOO_READONLY` and `ZOO_NO_LOG_CLIENTENV`.
 *
 * `readonly` permits connecting to a read-only server during quorum loss. `no_log_client_env`
 * suppresses client environment logging upon initialization.
 */
enum class init_flags : int {
    none = 0,
    readonly = ZOO_READONLY,
    no_log_client_env = ZOO_NO_LOG_CLIENTENV
};

inline constexpr init_flags operator|(init_flags lhs, init_flags rhs) noexcept {
    return static_cast<init_flags>(static_cast<int>(lhs) | static_cast<int>(rhs));
}

inline constexpr init_flags operator&(init_flags lhs, init_flags rhs) noexcept {
    return static_cast<init_flags>(static_cast<int>(lhs) & static_cast<int>(rhs));
}

inline constexpr init_flags operator^(init_flags lhs, init_flags rhs) noexcept {
    return static_cast<init_flags>(static_cast<int>(lhs) ^ static_cast<int>(rhs));
}

// Mask to the defined initialization flag bits.
inline constexpr init_flags operator~(init_flags val) noexcept {
    return static_cast<init_flags>(
        ~static_cast<int>(val) &
        (static_cast<int>(init_flags::readonly) | static_cast<int>(init_flags::no_log_client_env)));
}

inline init_flags &operator|=(init_flags &lhs, init_flags rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

inline init_flags &operator&=(init_flags &lhs, init_flags rhs) noexcept {
    lhs = lhs & rhs;
    return lhs;
}

/** \brief C client log levels matching ZooLogLevel. See `set_debug_level()`. */
enum class log_level : int {
    error = ZOO_LOG_LEVEL_ERROR,
    warn = ZOO_LOG_LEVEL_WARN,
    info = ZOO_LOG_LEVEL_INFO,
    debug = ZOO_LOG_LEVEL_DEBUG
};

/**
 * \brief Sentinel version matching any znode version in `remove()`, `set()`, and `multi_op`.
 */
constexpr int any_version = -1;

/**
 * \brief Non-owning parameter wrapper validating strings for null pointers and embedded NULs.
 *
 * The C API expects NULL-terminated `const char *` arguments. Null pointers trigger undefined
 * behavior and embedded NULL bytes silently truncate strings. `string_arg` catches both issues
 * up front so operations fail cleanly with `error_code::bad_arguments`.
 */
class string_arg {
public:
    /** \brief Constructs an invalid argument from `nullptr`. */
    string_arg(std::nullptr_t) noexcept : ptr_(nullptr), size_(0), valid_(false) {}

    /** \brief Wraps a C string. Null pointers are invalid. */
    string_arg(const char *s) noexcept
        : ptr_(s), size_(s != nullptr ? std::strlen(s) : 0), valid_(s != nullptr) {}

    /** \brief Wraps a `std::string`. NULL bytes are invalid */
    string_arg(const std::string &s) noexcept
        : ptr_(s.c_str()),
          size_(s.size()),
          valid_(std::memchr(s.data(), '\0', s.size()) == nullptr) {}

    /** \brief Returns false for null pointers or strings containing embedded NULL bytes. */
    bool valid() const noexcept { return valid_; }
    /** \brief Returns true if the wrapped string is empty. */
    bool empty() const noexcept { return size_ == 0; }
    /** \brief Returns the NUL-terminated pointer, or nullptr when `!valid()`. */
    const char *c_str() const noexcept { return ptr_; }
    /** \brief Returns the byte length excluding the terminating NULL. */
    std::size_t size() const noexcept { return size_; }

    /** \brief Copies the string, returning an empty string if `!valid()`. */
    std::string to_string() const {
        return valid_ ? std::string(ptr_, size_) : std::string();
    }

private:
    const char *ptr_;
    std::size_t size_;
    bool valid_;
};

/**
 * \brief Sentinel tag representing an absent znode payload (C length -1).
 *
 * ZooKeeper distinguishes an absent payload (wire length -1) from an empty byte array (length 0).
 * Pass `null_data` when writing an absent payload.
 */
struct null_data_t {
    // Explicit constructor prevents accidental `{}` conversion to `null_data_t`.
    explicit constexpr null_data_t(int) noexcept {}
};

/** \brief Tag instance denoting an absent znode payload. */
static constexpr null_data_t null_data{0};

/**
 * \brief Owning znode payload preserving the distinction between absent and empty data.
 */
class node_data {
public:
    /**
     * \brief Constructs an absent payload.
     */
    node_data() noexcept {}

    /**
     * \brief Constructs an absent payload.
     */
    node_data(null_data_t) noexcept {}

    /** \brief Constructs a present payload holding `bytes` (which may be empty). */
    node_data(std::string bytes) : value_(std::move(bytes)), has_value_(true) {}

    /** \brief Returns true if a payload is present (empty or non-empty). */
    bool has_value() const noexcept { return has_value_; }

    /** \brief Returns true if a payload is present (empty or non-empty). */
    explicit operator bool() const noexcept { return has_value_; }

    /**
     * \brief Returns the payload bytes. Aborts with a diagnostic if absent.
     *
     * Logs to stderr and invokes `std::terminate()` in all build modes when `!has_value()`.
     * Prefer `value_or()` or check `has_value()` when absence is possible.
     */
    const std::string &value() const noexcept {
        if (!has_value_) {
            detail_shared::fatal("node_data::value() called on an absent payload");
        }
        return value_;
    }

    /** \brief Unchecked access to the underlying string. Empty when absent. */
    const std::string &operator*() const noexcept { return value_; }

    /** \brief Unchecked pointer access to the underlying string. */
    const std::string *operator->() const noexcept { return &value_; }

    /** \brief Returns a copy of the payload, or `fallback` if absent. */
    std::string value_or(std::string fallback) const {
        return has_value_ ? value_ : std::move(fallback);
    }

    /** \brief Clears the stored bytes and marks the payload absent. */
    void reset() noexcept {
        value_.clear();
        has_value_ = false;
    }

    friend bool operator==(const node_data &a, const node_data &b) noexcept {
        return a.has_value_ == b.has_value_ && a.value_ == b.value_;
    }

    friend bool operator!=(const node_data &a, const node_data &b) noexcept {
        return !(a == b);
    }

private:
    std::string value_;
    bool has_value_ = false;
};

/**
 * \brief Non-owning view of a binary payload validated against C client constraints.
 *
 * Enforces the invariants required by the C wire protocol:
 *  - Length must fit within a signed C `int` (`<= INT_MAX`).
 *  - A bare `nullptr` is rejected as ambiguous. Pass `null_data` for an absent payload.
 *  - Non-null empty payloads always present a non-null pointer (`""`) to C, avoiding undefined
 *    behavior inside the C library.
 *
 * Invalid views fail with `error_code::bad_arguments`. Since the C client copies the buffer
 * synchronously before returning, callers need only keep the underlying storage alive for the
 * duration of the call. Do not store `data_view` instances.
 */
class data_view {
public:
    // Omit a default constructor so `{}` cannot silently denote an absent payload when an empty
    // payload was intended; callers must pass `null_data` or `""` explicitly.

    /** \brief Constructs an absent payload view. */
    data_view(null_data_t) noexcept : data_(nullptr), size_(0), is_null_(true), valid_(true) {}

    /** \brief Constructs an invalid view; pass `null_data` for an absent payload. */
    data_view(std::nullptr_t) noexcept : data_(nullptr), size_(0), is_null_(true), valid_(false) {}

    /** \brief Views a C string excluding its NUL terminator; null pointers are invalid. */
    data_view(const char *s) noexcept
        : data_(s),
          size_(s != nullptr ? std::strlen(s) : 0),
          is_null_(false),
          valid_(s != nullptr && size_ <= static_cast<std::size_t>(INT_MAX)) {}

    /** \brief Views `len` bytes; a null pointer with nonzero length is invalid. */
    data_view(const char *data, std::size_t len) noexcept
        : data_(data),
          size_(len),
          is_null_(false),
          valid_((data != nullptr || len == 0) && len <= static_cast<std::size_t>(INT_MAX)) {}

    // The byte range constructors below delegate to `(const char *, std::size_t)` so that one
    // rule sets validity. A string or vector gives a null pointer only when it is empty, so the
    // null check never rejects one of them.

    /** \brief Views `len` bytes; a null pointer with nonzero length is invalid. */
    data_view(const void *data, std::size_t len) noexcept
        : data_view(static_cast<const char *>(data), len) {}

    /** \brief Views a `std::string`; embedded NUL bytes are permitted. */
    data_view(const std::string &s) noexcept : data_view(s.data(), s.size()) {}

    /** \brief Views a byte vector. */
    data_view(const std::vector<char> &v) noexcept : data_view(v.data(), v.size()) {}

    /** \brief Views an unsigned byte vector. */
    data_view(const std::vector<unsigned char> &v) noexcept
        : data_view(reinterpret_cast<const char *>(v.data()), v.size()) {}

    /** \brief Views a `node_data`, preserving absent vs. empty state across `get()`/`set()`. */
    data_view(const node_data &d) noexcept
        : data_(d->data()),
          size_(d->size()),
          is_null_(!d.has_value()),
          valid_(d->size() <= static_cast<std::size_t>(INT_MAX)) {}

    /** \brief Returns false if construction violated any argument precondition. */
    bool valid() const noexcept { return valid_; }
    /** \brief Returns true if this view represents an absent payload. */
    bool is_null() const noexcept { return is_null_; }
    /** \brief Returns the payload length in bytes (0 when absent). */
    std::size_t size() const noexcept { return size_; }

    /** \brief Returns the C pointer: nullptr when absent, non-null (`""` if empty) otherwise. */
    const char *data() const noexcept {
        if (is_null_) {
            return nullptr;
        }
        return data_ != nullptr ? data_ : "";
    }

    /** \brief Returns the C wire length (-1 when absent). Requires `valid()`. */
    int c_length() const noexcept {
        if (is_null_) {
            return -1;
        }
        return static_cast<int>(size_);
    }

private:
    const char *data_;
    std::size_t size_;
    bool is_null_;
    bool valid_;
};

/**
 * \brief Owned znode metadata copied from C `struct Stat`.
 *
 * Copying the transient C callback buffers provides uniform result lifetimes across synchronous
 * and asynchronous APIs. Named `znode_stat` rather than `stat` to avoid colliding with POSIX
 * `stat` under `using namespace zookeeper`.
 */
struct znode_stat {
    std::int64_t czxid = 0;
    std::int64_t mzxid = 0;
    std::int64_t ctime = 0;
    std::int64_t mtime = 0;
    std::int32_t version = 0;
    std::int32_t cversion = 0;
    std::int32_t aversion = 0;
    std::int64_t ephemeral_owner = 0;
    std::int32_t data_length = 0;
    std::int32_t num_children = 0;
    std::int64_t pzxid = 0;

    /** \brief Zero-initializes all stat fields. */
    znode_stat() noexcept = default;

    /** \brief Constructs a `znode_stat` from a C `struct Stat`. */
    explicit znode_stat(const struct Stat &s) noexcept
        : czxid(s.czxid),
          mzxid(s.mzxid),
          ctime(s.ctime),
          mtime(s.mtime),
          version(s.version),
          cversion(s.cversion),
          aversion(s.aversion),
          ephemeral_owner(s.ephemeralOwner),
          data_length(s.dataLength),
          num_children(s.numChildren),
          pzxid(s.pzxid) {}

    friend bool operator==(const znode_stat &a, const znode_stat &b) noexcept {
        return a.czxid == b.czxid && a.mzxid == b.mzxid && a.ctime == b.ctime &&
               a.mtime == b.mtime && a.version == b.version && a.cversion == b.cversion &&
               a.aversion == b.aversion && a.ephemeral_owner == b.ephemeral_owner &&
               a.data_length == b.data_length && a.num_children == b.num_children &&
               a.pzxid == b.pzxid;
    }

    friend bool operator!=(const znode_stat &a, const znode_stat &b) noexcept {
        return !(a == b);
    }
};

/** \brief Result of reading znode data and metadata. */
struct get_result {
    node_data data;
    znode_stat node_stat;
};

/** \brief Result of listing children along with the parent stat. */
struct children_result {
    std::vector<std::string> children;
    znode_stat node_stat;
};

/**
 * \brief Owning ACL entry binding a permission mask to an authentication identity.
 *
 * `scheme` identifies the authentication scheme (e.g., `"world"`, `"auth"`, `"digest"`, `"ip"`)
 * and `id` identifies the principal within that scheme. Neither string may contain embedded NULL
 * bytes, and `permissions` must contain only bits defined in `permission::all`.
 */
struct acl {
    permission permissions = permission::none;
    std::string scheme;
    std::string id;

    /** \brief Constructs an empty ACL entry with no permissions. */
    acl() = default;

    /** \brief Constructs an ACL entry from a typed permission mask. */
    acl(permission perms, std::string auth_scheme, std::string auth_id)
        : permissions(perms), scheme(std::move(auth_scheme)), id(std::move(auth_id)) {}

    /** \brief Constructs an ACL entry from a raw `ZOO_PERM_*` bitmask for C interop. */
    acl(int perms, std::string auth_scheme, std::string auth_id)
        : permissions(static_cast<permission>(perms)),
          scheme(std::move(auth_scheme)),
          id(std::move(auth_id)) {}

    friend bool operator==(const acl &a, const acl &b) noexcept {
        return a.permissions == b.permissions && a.scheme == b.scheme && a.id == b.id;
    }

    friend bool operator!=(const acl &a, const acl &b) noexcept {
        return !(a == b);
    }
};

/**
 * \brief Returns the standard `world:anyone` full-access ACL list.
 *
 * Grants all permissions to any client. Node creation calls require an explicit ACL list and do
 * not default to this setting.
 */
inline std::vector<acl> open_acl_unsafe() {
    return {acl(permission::all, "world", "anyone")};
}

/** \brief Returns the standard `world:anyone` read only ACL list. */
inline std::vector<acl> read_acl_unsafe() {
    return {acl(permission::read, "world", "anyone")};
}

/**
 * \brief Returns the standard `auth:` creator-all ACL list.
 */
inline std::vector<acl> creator_all_acl() {
    return {acl(permission::all, "auth", "")};
}

/** \brief Result of querying a znode's ACL list and stat. */
struct acl_result {
    std::vector<acl> acls;
    znode_stat node_stat;
};

/**
 * \brief Server-assigned session identity and secret for session resumption.
 *
 * Populated upon connection; pass a saved `client_id` via `connect_options::previous_session`
 * to reattach to an unexpired session and preserve its ephemeral znodes. Treat `passwd` as a
 * secret and do not log it.
 */
struct client_id {
    std::int64_t id = 0;
    std::array<char, 16> passwd{};

    /** \brief Constructs an empty identity denoting a fresh session. */
    client_id() noexcept = default;

    /** \brief Copies an identity from a C `clientid_t`. */
    explicit client_id(const clientid_t &cid) noexcept : id(cid.client_id) {
        std::memcpy(passwd.data(), cid.passwd, passwd.size());
    }

    /** \brief Converts this identity to a C `clientid_t`. */
    clientid_t to_c() const noexcept {
        clientid_t cid{};
        cid.client_id = id;
        std::memcpy(cid.passwd, passwd.data(), passwd.size());
        return cid;
    }

    /** \brief Returns true if the id and all password bytes are zero. */
    bool empty() const noexcept {
        if (id != 0) {
            return false;
        }
        for (char b : passwd) {
            if (b != 0) {
                return false;
            }
        }
        return true;
    }

    friend bool operator==(const client_id &a, const client_id &b) noexcept {
        return a.id == b.id && a.passwd == b.passwd;
    }

    friend bool operator!=(const client_id &a, const client_id &b) noexcept {
        return !(a == b);
    }
};

/**
 * \brief Watch notification delivered to session and path watchers.
 *
 * `path` is empty for session events and, in the event of an allocation failure while copying a
 * node path, for node events as well. The watch itself still fires once.
 */
struct watch_event {
    event_type type = event_type::session;
    session_state state = session_state::closed;
    std::string path;

    friend bool operator==(const watch_event &a, const watch_event &b) noexcept {
        return a.type == b.type && a.state == b.state && a.path == b.path;
    }

    friend bool operator!=(const watch_event &a, const watch_event &b) noexcept {
        return !(a == b);
    }
};

/**
 * \brief Path watch categories mirroring `ZooWatcherType` in `zookeeper.h`.
 *
 * `data` selects watches armed by `exists()` and `get()`; `child` selects watches armed by
 * `get_children()` and `get_children2()`.
 */
enum class watch_type : int {
    child = 1,
    data = 2,
    any = 3
};

class watch_handle;

namespace detail_shared {
// Bridge between `watch_handle` (in `v1`) and `session` (in the build-mode inline namespace).
// Declaring `session` directly as a friend would refer to a different class per build mode.
struct watch_handle_access {
    static watch_handle make(std::uint64_t id) noexcept;
    static std::uint64_t id(const watch_handle &handle) noexcept;
};

// Global watch ID generator shared across all sessions and build modes to avoid collisions.
ZOOKEEPER_CPP_SHARED_STATE inline std::atomic<std::uint64_t> &next_watch_id() noexcept {
    static std::atomic<std::uint64_t> id{0};
    return id;
}
} // namespace detail_shared

/**
 * \brief Opaque token identifying a single custom watcher path watch for subsequent removal.
 *
 * Returned by watched read operations for use with `remove_watch()` and `async_remove_watch()`.
 * Default constructed handles are invalid. Removing an already fired or already removed watch
 * fails with `error_code::no_watcher`; removing on a closed session fails with
 * `error_code::invalid_state`.
 *
 * Asynchronous watched reads return a valid handle immediately upon submission. If the read later
 * fails without arming the watch, removal fails with `error_code::no_watcher`. If the server
 * reply arrives and arms the watch but copying the reply fails, the completion receives
 * `error_code::system_error` while the watch remains armed and removable via the handle.
 * Synchronous watched reads withdraw any watch armed prior to a copy/retry failure and never
 * leave an unreachable watch behind. Handle IDs are unique process-wide and cannot match watches
 * belonging to other sessions.
 */
class watch_handle {
public:
    /** \brief Constructs an invalid watch handle. */
    watch_handle() noexcept = default;

    /** \brief Returns true if this handle was issued by a watched read. */
    bool valid() const noexcept { return id_ != 0; }

    /** \brief Equivalent to `valid()`. */
    explicit operator bool() const noexcept { return valid(); }

    friend bool operator==(const watch_handle &a, const watch_handle &b) noexcept {
        return a.id_ == b.id_;
    }
    friend bool operator!=(const watch_handle &a, const watch_handle &b) noexcept {
        return a.id_ != b.id_;
    }
    // Strict weak ordering for associative containers.
    friend bool operator<(const watch_handle &a, const watch_handle &b) noexcept {
        return a.id_ < b.id_;
    }

private:
    friend struct detail_shared::watch_handle_access;
    explicit watch_handle(std::uint64_t id) noexcept : id_(id) {}

    std::uint64_t id_ = 0;
};

namespace detail_shared {
inline watch_handle watch_handle_access::make(std::uint64_t id) noexcept {
    return watch_handle(id);
}

inline std::uint64_t watch_handle_access::id(const watch_handle &handle) noexcept {
    return handle.id_;
}
} // namespace detail_shared

#ifndef THREADED
// Platform socket descriptor type reported by `zookeeper_interest()`.
#ifdef WIN32
using socket_fd = SOCKET;
#else
using socket_fd = int;
#endif

/**
 * \brief Socket descriptor, event mask, and timeout returned by `session::interest()`.
 *
 * Used only with `libzookeeper_st`. Wait until `fd` is ready for `events` or `timeout` elapses,
 * then call `session::process()` to drive I/O and dispatch ready callbacks. When no socket is
 * open, `fd` is `-1` (`INVALID_SOCKET` on Windows); still invoke `process()` upon timeout expiry.
 */
struct interest_info {
#ifdef WIN32
    socket_fd fd = INVALID_SOCKET;
#else
    socket_fd fd = -1;
#endif
    interest_flags events = interest_flags::none;
    std::chrono::milliseconds timeout{0};
};
#endif // !THREADED

namespace detail_shared {
// Detects embedded NULL bytes that would prematurely terminate C strings.
inline bool has_embedded_nul(const std::string &s) noexcept {
    return std::memchr(s.data(), '\0', s.size()) != nullptr;
}

// ZooKeeper requires a non-empty ACL list with NULL-free scheme/id strings and valid permissions.
inline bool validate_acls(const std::vector<acl> &acls) noexcept {
    if (acls.empty() || acls.size() > static_cast<std::size_t>(INT32_MAX)) {
        return false;
    }
    // Reject undefined permission bits introduced via `acl(int, ...)` or explicit casts.
    const int undefined_bits = ~static_cast<int>(permission::all);
    for (const acl &entry : acls) {
        if (has_embedded_nul(entry.scheme) || has_embedded_nul(entry.id) ||
            (static_cast<int>(entry.permissions) & undefined_bits) != 0) {
            return false;
        }
    }
    return true;
}

// Guard against out-of-range enum values constructed via casts, which the C API does not check.
inline bool valid_create_mode(create_mode mode) noexcept {
    const int m = static_cast<int>(mode);
    return m >= static_cast<int>(create_mode::persistent) &&
           m <= static_cast<int>(create_mode::container);
}

inline bool valid_ttl_create_mode(ttl_create_mode mode) noexcept {
    return mode == ttl_create_mode::persistent || mode == ttl_create_mode::persistent_sequential;
}
} // namespace detail_shared

/**
 * \brief Immutable specification of one sub-operation within a `multi` transaction.
 *
 * A ZooKeeper `multi` transaction executes a sequence of znode mutations and version checks
 * atomically on the server. Construct instances via the static factory functions, each of which
 * copies its inputs immediately so caller buffers need not persist. Invalid factory arguments
 * mark `valid()` false, causing `multi()` / `async_multi()` to reject the batch with
 * `error_code::bad_arguments` prior to invoking C.
 *
 * A later `v1` release can add members at the end. Modules built against different releases
 * of this header must not exchange values of this type.
 */
class multi_op {
public:
    /** \brief Sub-operation kind set by the constructing factory. */
    enum class op_kind : int {
        create_op,
        delete_op,
        set_op,
        check_op
    };

    /**
     * \brief Constructs a create sub-operation.
     *
     * `acl_list` must be non-empty, matching `session::create()`. Paths exceeding `INT_MAX - 64`
     * bytes are rejected because the wrapper reserves 64 bytes for sequential suffixes and the
     * total buffer size must fit in a C `int`.
     */
    static multi_op create(string_arg node_path,
                           data_view payload,
                           std::vector<acl> acl_list,
                           create_mode mode_val = create_mode::persistent) {
        multi_op op;
        op.kind_ = op_kind::create_op;
        if (!node_path.valid() || !payload.valid() ||
            node_path.size() > static_cast<std::size_t>(INT_MAX) - 64 ||
            !detail_shared::validate_acls(acl_list) ||
            !detail_shared::valid_create_mode(mode_val)) {
            op.valid_ = false;
            return op;
        }
        op.path_ = node_path.to_string();
        op.set_payload(payload);
        op.acls_ = std::move(acl_list);
        op.mode_ = mode_val;
        return op;
    }

    /** \brief Constructs a delete sub-operation (`any_version` skips the version check). */
    static multi_op remove(string_arg node_path, int expected_version = any_version) {
        return versioned_op(op_kind::delete_op, node_path, expected_version);
    }

    /**
     * \brief Constructs a set-data sub-operation (`any_version` skips the version check).
     *
     * Pass `null_data` to write an absent payload, or `""` to write an empty payload.
     */
    static multi_op set(string_arg node_path,
                        data_view payload = null_data,
                        int expected_version = any_version) {
        multi_op op;
        op.kind_ = op_kind::set_op;
        if (!node_path.valid() || !payload.valid()) {
            op.valid_ = false;
            return op;
        }
        op.path_ = node_path.to_string();
        op.set_payload(payload);
        op.version_ = expected_version;
        return op;
    }

    /** \brief Constructs a version-check sub-operation. Mismatches abort the transaction. */
    static multi_op check(string_arg node_path, int expected_version) {
        return versioned_op(op_kind::check_op, node_path, expected_version);
    }

    /** \brief Returns the sub-operation kind. */
    op_kind kind() const noexcept { return kind_; }
    /** \brief Returns the target znode path. */
    const std::string &path() const noexcept { return path_; }
    /** \brief Returns the payload for create/set ops, or an absent `node_data` otherwise. */
    const node_data &data() const noexcept { return data_; }
    /** \brief Returns the ACL list for create ops, or an empty vector otherwise. */
    const std::vector<acl> &acls() const noexcept { return acls_; }
    /** \brief Returns the expected version for delete, set, or check ops. */
    int version() const noexcept { return version_; }
    /** \brief Returns the creation mode for create ops. */
    create_mode mode() const noexcept { return mode_; }
    /** \brief Returns false if constructed with invalid arguments or moved from. */
    bool valid() const noexcept { return valid_; }

    multi_op(const multi_op &) = default;
    multi_op &operator=(const multi_op &) = default;

    // Clear validity on move so a moved-from op (with empty path/ACLs) cannot be submitted.
    multi_op(multi_op &&other) noexcept
        : kind_(other.kind_),
          path_(std::move(other.path_)),
          data_(std::move(other.data_)),
          acls_(std::move(other.acls_)),
          version_(other.version_),
          mode_(other.mode_),
          valid_(other.valid_) {
        other.valid_ = false;
    }

    multi_op &operator=(multi_op &&other) noexcept {
        if (this != &other) {
            kind_ = other.kind_;
            path_ = std::move(other.path_);
            data_ = std::move(other.data_);
            acls_ = std::move(other.acls_);
            version_ = other.version_;
            mode_ = other.mode_;
            valid_ = other.valid_;
            other.valid_ = false;
        }
        return *this;
    }

private:
    multi_op() = default;

    // Delete and check ops take the same inputs and differ only in kind, so they share this
    // factory.
    static multi_op versioned_op(op_kind kind, string_arg node_path, int expected_version) {
        multi_op op;
        op.kind_ = kind;
        if (!node_path.valid()) {
            op.valid_ = false;
            return op;
        }
        op.path_ = node_path.to_string();
        op.version_ = expected_version;
        return op;
    }

    // Preserves absent vs. empty payload distinction when copying from `data_view`.
    void set_payload(const data_view &payload) {
        if (payload.is_null()) {
            data_.reset();
        } else {
            data_ = node_data(std::string(payload.data(), payload.size()));
        }
    }

    op_kind kind_ = op_kind::check_op;
    std::string path_;
    node_data data_;
    std::vector<acl> acls_;
    int version_ = any_version;
    create_mode mode_ = create_mode::persistent;
    bool valid_ = true;
};

/**
 * \brief Per-operation outcome within a `multi` transaction.
 *
 * `created_path` is populated only for committed create operations. `node_stat` and
 * `has_stat == true` are populated only for committed set operations. If the C client reports a
 * committed create without a usable output path, the entry records `error_code::system_error`
 * while the overall transaction status remains `ok`.
 *
 * A later `v1` release can add members at the end. Modules built against different releases
 * of this header must not exchange values of this type.
 */
struct multi_op_result {
    std::error_code error;
    std::string created_path;
    znode_stat node_stat;
    bool has_stat = false;
};

/**
 * \brief Aggregate result of a `multi` transaction, containing one entry per sub-operation.
 *
 * When a transaction commits, every entry in `results` has `error_code::ok` and `failed_index` is
 * -1. When the server aborts a transaction at a specific sub-operation, entries before it are
 * `ok`, `failed_index` identifies the failing sub-operation (which carries its specific error),
 * and all subsequent entries are marked with `error_code::runtime_inconsistency`.
 *
 * On request level failures such as connection loss, session expiry, or close, every entry
 * receives the request error and `failed_index` remains -1. Local C validation failures follow
 * the same pattern for synchronous `session::multi()`, except that for a single-operation batch C
 * cannot distinguish a per-operation error from a request error, yielding `failed_index == 0`.
 * When the wrapper rejects an invalid `multi_op` before calling C, synchronous `session::multi()`
 * leaves `results` empty and sets `failed_index` to that operation's index. In both pre-send
 * failure cases, `session::async_multi()` reports the error through `ec` without invoking the
 * callback.
 *
 * A later `v1` release can add members at the end. Modules built against different releases
 * of this header must not exchange values of this type.
 */
struct multi_result {
    std::vector<multi_op_result> results;
    int failed_index = -1;
};

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
/**
 * \brief Exception thrown by `session::multi()` carrying the full `multi_result`.
 *
 * Shares the underlying `multi_result` via `std::shared_ptr` so copies never throw.
 */
class multi_error : public error {
public:
    /** \brief Constructs a `multi_error` from the request status and batch results. */
    multi_error(std::error_code ec, multi_result result)
        : error(ec,
                "multi",
                result.failed_index >= 0 ? ("op " + std::to_string(result.failed_index))
                                         : std::string()),
          result_(std::make_shared<const multi_result>(std::move(result))) {}

    /** \brief Returns the full batch result. */
    const multi_result &result() const noexcept { return *result_; }
    /** \brief Returns the index of the failing sub-operation, or -1 if none. */
    int failed_index() const noexcept { return result_->failed_index; }
    /** \brief Returns the per-operation results. */
    const std::vector<multi_op_result> &results() const noexcept { return result_->results; }

private:
    std::shared_ptr<const multi_result> result_;
};
#endif // ZOOKEEPER_CPP_HAS_EXCEPTIONS

namespace detail_shared {
// Scrubs the entire allocated capacity of a secret string via volatile writes before clearing.
// Expanding to `capacity()` reuses the existing buffer without allocating and wipes any
// residual bytes left behind by shrinking or moves.
inline void secure_zero(std::string &s) noexcept {
    if (s.capacity() == 0) {
        return;
    }
    s.resize(s.capacity());
    volatile char *p = &s[0];
    for (std::size_t i = 0; i < s.size(); ++i) {
        p[i] = '\0';
    }
    s.clear();
}
} // namespace detail_shared

#ifdef HAVE_OPENSSL_H
/**
 * \brief Validated TLS configuration passed to `session::connect_tls()`.
 *
 * `zookeeper_init_ssl()` parses a single comma-delimited `"ca"` or `"ca,cert,key,pass"` string
 * via `strtok()`, which discards empty fields and offers no escaping for commas. Accordingly,
 * constructors reject null pointers, embedded NULs, commas, and partial field sets, causing
 * `connect_tls()` to fail with `error_code::bad_arguments`.
 *
 * Because the C client only loads a client certificate when a password field is supplied, a
 * placeholder password is emitted for unencrypted private keys (ignored by OpenSSL). Configured
 * paths are checked for readability during `connect_tls()`, though C opens them again later on
 * the I/O thread. The destructor and move operations scrub the stored key password in memory.
 */
class tls_config {
public:
    // A valid TLS configuration always requires at least a CA certificate.
    tls_config() = delete;

    /** \brief Constructs a server authentication only configuration from a CA certificate path. */
    explicit tls_config(string_arg ca)
        : ca_cert_(ca.to_string()), args_valid_(ca.valid()) {}

    /** \brief Constructs a mutual TLS configuration for an unencrypted private key. */
    tls_config(string_arg ca, string_arg cert, string_arg key)
        : ca_cert_(ca.to_string()),
          client_cert_(cert.to_string()),
          private_key_(key.to_string()),
          args_valid_(ca.valid() && cert.valid() && key.valid()) {}

    /** \brief Constructs a mutual TLS configuration with a password protected private key. */
    tls_config(string_arg ca, string_arg cert, string_arg key, string_arg key_password)
        : ca_cert_(ca.to_string()),
          client_cert_(cert.to_string()),
          private_key_(key.to_string()),
          password_(key_password.to_string()),
          args_valid_(ca.valid() && cert.valid() && key.valid() && key_password.valid()) {}

    tls_config(const tls_config &) = default;

    // Scrub the source buffer after moving so secret bytes do not linger in its capacity.
    tls_config(tls_config &&other) noexcept
        : ca_cert_(std::move(other.ca_cert_)),
          client_cert_(std::move(other.client_cert_)),
          private_key_(std::move(other.private_key_)),
          password_(std::move(other.password_)),
          args_valid_(other.args_valid_) {
        other.clear_moved_from();
    }

    // Scrub the existing password buffer before overwriting or releasing it.
    tls_config &operator=(const tls_config &other) {
        if (this != &other) {
            detail_shared::secure_zero(password_);
            ca_cert_ = other.ca_cert_;
            client_cert_ = other.client_cert_;
            private_key_ = other.private_key_;
            password_ = other.password_;
            args_valid_ = other.args_valid_;
        }
        return *this;
    }

    tls_config &operator=(tls_config &&other) noexcept {
        if (this != &other) {
            detail_shared::secure_zero(password_);
            ca_cert_ = std::move(other.ca_cert_);
            client_cert_ = std::move(other.client_cert_);
            private_key_ = std::move(other.private_key_);
            password_ = std::move(other.password_);
            args_valid_ = other.args_valid_;
            other.clear_moved_from();
        }
        return *this;
    }

    ~tls_config() noexcept { detail_shared::secure_zero(password_); }

    /** \brief Returns false if construction failed validation or this object was moved. */
    bool valid() const noexcept { return args_valid_ && fields_valid(); }
    /** \brief Returns the CA certificate file path. */
    const std::string &ca_cert() const noexcept { return ca_cert_; }
    /** \brief Returns the client certificate file path, or empty if unset. */
    const std::string &client_cert() const noexcept { return client_cert_; }
    /** \brief Returns the private key file path, or empty if unset. */
    const std::string &private_key() const noexcept { return private_key_; }
    /** \brief Returns the private key password, or empty if unset. */
    const std::string &password() const noexcept { return password_; }

private:
    void clear_moved_from() noexcept {
        detail_shared::secure_zero(password_);
        ca_cert_.clear();
        args_valid_ = false;
    }

    // Evaluate field invariants dynamically so moved-from configurations always report invalid.
    // Require a non-empty CA path, forbid commas, pair cert and key, and require a key for any
    // password.
    bool fields_valid() const noexcept {
        auto has_comma = [](const std::string &s) noexcept {
            return s.find(',') != std::string::npos;
        };
        const bool has_cert = !client_cert_.empty();
        const bool has_key = !private_key_.empty();
        const bool has_pass = !password_.empty();
        return !ca_cert_.empty() &&
               !has_comma(ca_cert_) &&
               !has_comma(client_cert_) &&
               !has_comma(private_key_) &&
               !has_comma(password_) &&
               has_cert == has_key &&
               (!has_pass || has_cert);
    }

    std::string ca_cert_;
    std::string client_cert_;
    std::string private_key_;
    std::string password_;
    bool args_valid_ = false;
};
#endif // HAVE_OPENSSL_H

#ifdef HAVE_CYRUS_SASL_H
/**
 * \brief Callback decrypting a SASL password file for `sasl_config`.
 *
 * Receives the raw file contents in `content` and writes the plaintext password (at most 1023
 * bytes, with no embedded NULLs for Cyrus SASL) into `password`, returning true on success.
 * Under `libzookeeper_mt`, this hook executes on the C I/O thread. Exceptions are caught and
 * translated into `SASL_FAIL`.
 *
 * The same reentrancy constraints as `async_add_auth` completions apply on `libzookeeper_mt`.
 * Calling `close()` on the session fails with `error_code::invalid_state`, destroying or
 * overwriting the session terminates, and all session operations except `async_add_auth()` fail
 * with `error_code::invalid_state` to prevent deadlocking the I/O thread.
 */
using sasl_password_callback =
    std::function<bool(const std::string &content, std::string &password)>;

/** \brief Diagnostic callback invoked when the SASL password hook fails. */
using sasl_failure_callback = std::function<void(const char *reason)>;

/**
 * \brief Validated Cyrus SASL configuration passed to `session::connect_sasl()`.
 *
 * Any setter passed a null pointer or string with embedded NUL bytes latches the configuration
 * invalid, even across subsequent valid calls to that setter. `valid()` enforces field
 * consistency regardless of setter order; invalid configs fail `connect_sasl()` with
 * `error_code::bad_arguments`.
 *
 * Defaults to service `"zookeeper"` and mechanism `"DIGEST-MD5"`. Beware that mechanisms
 * requiring a password without a password file, callback, or raw table cause the C client to
 * prompt interactively on the controlling terminal, blocking the SASL thread.
 *
 * Because `zookeeper_init_sasl()` retains a borrowed pointer to the callback table without
 * copying, the session retains ownership of any generated table (or a `std::shared_ptr` to a
 * raw table) until `close()`. Callers must invoke `sasl_client_init()` once per process before
 * connecting.
 */
class sasl_config {
public:
    /** \brief Constructs a configuration with default service and mechanism. */
    sasl_config() = default;

    /** \brief Sets the SASL service name (defaults to `"zookeeper"`). */
    sasl_config &set_service(string_arg value) {
        store(value, service_);
        return *this;
    }

    /** \brief Sets the server hostname for SASL, overriding the C client default. */
    sasl_config &set_host(string_arg value) {
        store(value, host_, &has_host_);
        return *this;
    }

    /** \brief Sets the SASL mechanism list (defaults to `"DIGEST-MD5"`). */
    sasl_config &set_mechlist(string_arg value) {
        store(value, mechlist_);
        return *this;
    }

    /** \brief Sets the username for the generated SASL callback table. */
    sasl_config &set_user(string_arg value) {
        store(value, user_, &has_user_);
        return *this;
    }

    /** \brief Sets the authentication realm for the generated SASL callback table. */
    sasl_config &set_realm(string_arg value) {
        store(value, realm_, &has_realm_);
        return *this;
    }

    /**
     * \brief Sets the password file path. An empty path invalidates the configuration.
     *
     * Without a password callback, the C client reads the first line as the password. With a
     * callback, C passes up to 1023 bytes of file contents to the callback.
     */
    sasl_config &set_password_file(string_arg value) {
        store(value, password_file_, &has_password_file_);
        return *this;
    }

    /** \brief Sets a decryption callback for the password file (requires `set_password_file()`). */
    sasl_config &set_password_callback(sasl_password_callback cb) {
        password_callback_ = std::move(cb);
        return *this;
    }

    /** \brief Sets a diagnostic callback for failures inside the password hook. */
    sasl_config &set_failure_callback(sasl_failure_callback cb) {
        failure_callback_ = std::move(cb);
        return *this;
    }

    /**
     * \brief Supplies a caller-managed `sasl_callback_t` table terminated by `SASL_CB_LIST_END`.
     *
     * Pair the `std::shared_ptr` with a matching deleter (or a no-op deleter for static arrays).
     * Mutually exclusive with `set_user()`, `set_realm()`, `set_password_file()`, and
     * `set_password_callback()`.
     */
    sasl_config &set_raw_callbacks(std::shared_ptr<const sasl_callback_t> cbs) noexcept {
        raw_callbacks_ = std::move(cbs);
        return *this;
    }

    /** \brief Returns true if all setter inputs and field combinations are valid. */
    bool valid() const noexcept {
        if (!valid_ || service_.empty() || mechlist_.empty()) {
            return false;
        }
        // Reject empty password file paths and decryption callbacks lacking an input file.
        if (has_password_file_ && password_file_.empty()) {
            return false;
        }
        if (password_callback_ && !has_password_file_) {
            return false;
        }
        // Failure diagnostics are emitted exclusively by the password callback wrapper.
        if (failure_callback_ && !password_callback_) {
            return false;
        }
        // Raw callback tables bypass the generated table.
        if (raw_callbacks_ &&
            (has_user_ || has_realm_ || has_password_file_ || password_callback_)) {
            return false;
        }
        return true;
    }

    // Field accessors; `has_*()` indicates whether the corresponding setter was invoked.
    const std::string &service() const noexcept { return service_; }
    const std::string &mechlist() const noexcept { return mechlist_; }
    bool has_host() const noexcept { return has_host_; }
    const std::string &host() const noexcept { return host_; }
    bool has_user() const noexcept { return has_user_; }
    const std::string &user() const noexcept { return user_; }
    bool has_realm() const noexcept { return has_realm_; }
    const std::string &realm() const noexcept { return realm_; }
    bool has_password_file() const noexcept { return has_password_file_; }
    const std::string &password_file() const noexcept { return password_file_; }
    const sasl_password_callback &password_callback() const noexcept {
        return password_callback_;
    }
    const sasl_failure_callback &failure_callback() const noexcept { return failure_callback_; }
    const std::shared_ptr<const sasl_callback_t> &raw_callbacks() const noexcept {
        return raw_callbacks_;
    }

private:
    // Shared validation helper for string setters.
    void store(string_arg value, std::string &field, bool *has_field = nullptr) {
        if (!value.valid()) {
            valid_ = false;
            return;
        }
        field = value.to_string();
        if (has_field != nullptr) {
            *has_field = true;
        }
    }

    std::string service_ = "zookeeper";
    std::string host_;
    bool has_host_ = false;
    std::string mechlist_ = "DIGEST-MD5";
    std::string user_;
    bool has_user_ = false;
    std::string realm_;
    bool has_realm_ = false;
    std::string password_file_;
    bool has_password_file_ = false;
    sasl_password_callback password_callback_;
    sasl_failure_callback failure_callback_;
    std::shared_ptr<const sasl_callback_t> raw_callbacks_;
    bool valid_ = true;
};
#endif // HAVE_CYRUS_SASL_H

/**
 * \brief Callback for session and path watch notifications.
 *
 * Path watchers fire once on a node or child event and are then released. Session events
 * are broadcast to all armed path watchers without disarming them.
 */
using watcher_callback = std::function<void(const watch_event &)>;

/** \brief Completion callback for status only operations. */
using void_callback = std::function<void(std::error_code)>;

/** \brief Completion callback for `async_create()` and `async_sync()`. */
using string_callback = std::function<void(std::error_code, const std::string &)>;

/**
 * \brief Completion callback for `async_exists()` and `async_set()`.
 *
 * Unlike synchronous `exists()`, `async_exists()` delivers `error_code::no_node` for a missing
 * znode.
 */
using stat_callback = std::function<void(std::error_code, const znode_stat &)>;

/** \brief Completion callback for `async_get()`. Failed reads deliver an absent `node_data`. */
using data_callback = std::function<void(std::error_code, const node_data &, const znode_stat &)>;

/** \brief Completion callback for `async_get_children()`. */
using children_callback = std::function<void(std::error_code, const std::vector<std::string> &)>;

/** \brief Completion callback for `async_get_children2()`, including the parent stat. */
using children2_callback =
    std::function<void(std::error_code, const std::vector<std::string> &, const znode_stat &)>;

/** \brief Completion callback for `async_get_acl()`. */
using acl_callback =
    std::function<void(std::error_code, const std::vector<acl> &, const znode_stat &)>;

/** \brief Completion callback for `async_multi()`. See `multi_result` for error semantics. */
using multi_callback = std::function<void(std::error_code, const multi_result &)>;

/**
 * \brief Configuration options for establishing a ZooKeeper `session`.
 *
 * `recv_timeout` specifies the requested session timeout (subject to server-side clamping).
 * `watcher` registers an optional session watcher, and `previous_session` supplies an existing
 * `client_id` to resume rather than starting a fresh session (read during connect, not stored).
 * `log_callback` is a stateless C function pointer invoked from arbitrary C client threads.
 * Passing unrecognized bits in `flags` fails connection establishment with
 * `error_code::bad_arguments`.
 *
 * Note: Construct and assign fields individually in C++11.
 *
 * A later `v1` release can add members at the end. Modules built against different releases
 * of this header must not exchange values of this type.
 */
struct connect_options {
    std::chrono::milliseconds recv_timeout{10000};
    watcher_callback watcher;
    client_id previous_session;
    init_flags flags = init_flags::none;
    log_callback_fn log_callback = nullptr;
};

/** \brief Sets the process-wide C client log level across all sessions. */
inline void set_debug_level(log_level level) noexcept {
    zoo_set_debug_level(static_cast<ZooLogLevel>(level));
}

/**
 * \brief Sets the default C client log stream across all sessions.
 *
 * Sessions configured with a `log_callback` bypass this stream. Passing `nullptr` restores
 * `stderr`. Any custom stream must remain valid while sessions may log.
 */
inline void set_log_stream(std::FILE *stream) noexcept {
    zoo_set_log_stream(stream);
}

/**
 * \brief Returns the version string of the linked C client library (e.g., `"3.10.0"`).
 */
inline const char *version_string() noexcept {
    return zoo_version_str();
}

// Declarations below here depend on `THREADED`, exception support, or the internal ABI version.
inline namespace ZOOKEEPER_CPP_ABI_NS {

namespace detail {

// Capture the creating process ID so `session_core` can skip C teardown after `fork()`.
#ifdef WIN32
using pid_type = int;
inline pid_type current_pid() noexcept { return _getpid(); }
#else
using pid_type = pid_t;
inline pid_type current_pid() noexcept { return ::getpid(); }
#endif

using detail_shared::validate_acls;

// Marshals C++ ACLs into a temporary `struct ACL_vector` for a single C call. `struct Id` uses
// non-const `char *` fields, though the C client only reads and copies them into its request
// buffer synchronously before returning.
struct acl_vector_storage {
    std::vector<struct ACL> entries;
    struct ACL_vector vector{0, nullptr};

    bool build(const std::vector<acl> &acls) {
        if (!validate_acls(acls)) {
            return false;
        }
        entries.clear();
        entries.reserve(acls.size());
        for (const acl &entry : acls) {
            struct ACL c_acl{};
            c_acl.perms = static_cast<std::int32_t>(entry.permissions);
            c_acl.id.scheme = const_cast<char *>(entry.scheme.c_str());
            c_acl.id.id = const_cast<char *>(entry.id.c_str());
            entries.push_back(c_acl);
        }
        vector.count = static_cast<std::int32_t>(entries.size());
        vector.data = entries.empty() ? nullptr : entries.data();
        return true;
    }
};

// RAII guards freeing C allocated vectors returned by `zoo_get_children*()` and `zoo_get_acl()`.
struct string_vector_guard {
    struct String_vector vec{0, nullptr};

    ~string_vector_guard() noexcept {
        deallocate_String_vector(&vec);
    }

    string_vector_guard() = default;
    string_vector_guard(const string_vector_guard &) = delete;
    string_vector_guard &operator=(const string_vector_guard &) = delete;
};

struct acl_vector_guard {
    struct ACL_vector vec{0, nullptr};

    ~acl_vector_guard() noexcept {
        deallocate_ACL_vector(&vec);
    }

    acl_vector_guard() = default;
    acl_vector_guard(const acl_vector_guard &) = delete;
    acl_vector_guard &operator=(const acl_vector_guard &) = delete;
};

struct session_core;

// Stack frame tracking active callbacks per thread without heap allocation. Used by `close()` and
// `~session()` to detect reentrant calls, and by `io_thread` to flag callbacks running on the
// `libzookeeper_mt` I/O thread, where blocking requests would deadlock.
struct active_callback_node {
    session_core *state;
    active_callback_node *prev;
    bool io_thread;
};

// Head of the thread local active callback stack.
ZOOKEEPER_CPP_SHARED_STATE inline active_callback_node *&active_callback_head() noexcept {
    static thread_local active_callback_node *head = nullptr;
    return head;
}

// Pushes `st` onto the thread local callback stack for the scope of a user callback or callable
// destruction.
class active_callback_guard {
public:
    explicit active_callback_guard(session_core *st, bool io_thread = false) noexcept
        : node_{st, active_callback_head(), io_thread} {
        active_callback_head() = &node_;
    }

    ~active_callback_guard() noexcept {
        active_callback_head() = node_.prev;
    }

    active_callback_guard(const active_callback_guard &) = delete;
    active_callback_guard &operator=(const active_callback_guard &) = delete;

private:
    active_callback_node node_;
};

// Searches the active callback stack for a frame of `st`. When `io_thread_only` is true, only
// frames marked as I/O thread callbacks match. Both lookups below use this one search.
inline bool find_callback_frame(const session_core *st, bool io_thread_only) noexcept {
    if (st == nullptr) {
        return false;
    }
    for (const active_callback_node *cur = active_callback_head();
         cur != nullptr;
         cur = cur->prev) {
        if (cur->state == st && (!io_thread_only || cur->io_thread)) {
            return true;
        }
    }
    return false;
}

// Returns true if the current thread is executing inside any callback for `st`.
inline bool in_callback_for(const session_core *st) noexcept {
    return find_callback_frame(st, false);
}

// Returns true if executing inside an `async_add_auth` completion or SASL hook for `st`.
inline bool in_io_thread_callback_for(const session_core *st) noexcept {
    return find_callback_frame(st, true);
}

// Rejects async requests from I/O-thread callbacks under `libzookeeper_mt` to avoid deadlocks.
// `libzookeeper_st` dispatches on the caller's thread and is unaffected.
inline bool refuse_in_io_callback(const session_core *st) noexcept {
#ifdef THREADED
    return in_io_thread_callback_for(st);
#else
    (void)st;
    return false;
#endif
}

// Per watch tracking node passed as the C watcher context. Linked into `session_core::watches`
// until fired, removed, or closed. Removed watches may move to `retired_head` while C could
// still hold queued events referencing their address. Guarded by `session_core::mutex`.
struct watch_context {
    session_core *state = nullptr;
    watch_context *prev = nullptr;
    watch_context *next = nullptr;
    // Claimed exclusively by the first party to retire or fire the node.
    bool claimed = false;
    bool linked = false;
    // Marked true once the registering read succeeds. Used to filter watches during remove-all.
    bool armed = false;
    // Dedicated link for `release_removed_watches()`, preserving `prev`/`next` for `retired_head`.
    watch_context *release_next = nullptr;
    std::shared_ptr<watcher_callback> callback;
    std::uint64_t id = 0;
    std::string path;
    int wtype = ZWATCHTYPE_DATA;
};

// Base node for pending C completions, passed as the C completion `data` pointer and tracked in
// `session_core` from submission until claimed by a trampoline or `close()`. For watched reads,
// `watch` links the associated watch node.
struct completion_context_base {
    virtual ~completion_context_base() noexcept = default;

    session_core *state = nullptr;
    completion_context_base *prev = nullptr;
    completion_context_base *next = nullptr;
    bool claimed = false;
    bool linked = false;
    watch_context *watch = nullptr;
    bool watch_activates_on_nonode = false;
};

// Completion context wrapping an immutable callback behind `std::shared_ptr` so it can be
// copied without throwing under `session_core::mutex` and invoked after releasing the lock.
template <typename Callback>
struct typed_completion_context final : completion_context_base {
    std::shared_ptr<Callback> callback;
};

// The completion, watch, and retired lists of `session_core` are doubly linked through `prev`
// and `next`. These helpers hold the link logic that the three lists share. Callers that touch a
// `session_core` list must hold `session_core::mutex`.
template <typename Node>
inline void list_push_front(Node *&head, Node *node) noexcept {
    node->prev = nullptr;
    node->next = head;
    if (head != nullptr) {
        head->prev = node;
    }
    head = node;
}

template <typename Node>
inline void list_erase(Node *&head, Node *node) noexcept {
    if (node->prev != nullptr) {
        node->prev->next = node->next;
    } else {
        head = node->next;
    }
    if (node->next != nullptr) {
        node->next->prev = node->prev;
    }
    node->prev = nullptr;
    node->next = nullptr;
}

// Deletes each node of a chain linked through `next`, from `head` to the end.
template <typename Node>
inline void delete_chain(Node *head) noexcept {
    while (head != nullptr) {
        Node *next = head->next;
        delete head;
        head = next;
    }
}

#ifdef HAVE_CYRUS_SASL_H
using detail_shared::secure_zero;

// Context passed to C's `zoo_sasl_password_t` hook, owned by `session_core` until close.
struct sasl_password_state {
    session_core *session = nullptr;
    sasl_password_callback callback;
    sasl_failure_callback on_failure;

    void report(const char *reason) const noexcept {
        if (on_failure) {
            on_failure(reason);
        }
    }
};

// Adapts `sasl_password_callback` to the C `zoo_sasl_password_t` hook, validating buffer limits
// and NULL-free output, translating exceptions into `SASL_FAIL`, and scrubbing secrets before
// returning. Under `libzookeeper_mt`, Cyrus SASL invokes this on the I/O thread, so
// `active_callback_guard(..., true)` prevents reentrant `close()` or blocking calls.
inline int sasl_password_trampoline_impl(const char *content,
                                         std::size_t content_len,
                                         void *context,
                                         char *buf,
                                         std::size_t buf_len,
                                         std::size_t *passwd_len) noexcept {
    if (context == nullptr) {
        return SASL_BADPARAM;
    }
    const auto *state = static_cast<const sasl_password_state *>(context);
    active_callback_guard guard(state->session, true);
    if (buf == nullptr || passwd_len == nullptr || (content == nullptr && content_len != 0)) {
        state->report("password hook got a null argument");
        return SASL_BADPARAM;
    }
    if (!state->callback) {
        return SASL_BADPARAM;
    }
    std::string raw;
    std::string decrypted;
    bool ok = false;
#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    // Translate all user callback failures into SASL error codes per `sasl_password_callback`.
    try {
        raw.assign(content != nullptr ? content : "", content_len);
        ok = state->callback(raw, decrypted);
    } catch (const std::exception &ex) {
        secure_zero(raw);
        secure_zero(decrypted);
        state->report(ex.what());
        return SASL_FAIL;
    } catch (...) {
        secure_zero(raw);
        secure_zero(decrypted);
        state->report("password callback threw an exception");
        return SASL_FAIL;
    }
#else
    raw.assign(content != nullptr ? content : "", content_len);
    ok = state->callback(raw, decrypted);
#endif
    secure_zero(raw);
    if (!ok) {
        secure_zero(decrypted);
        state->report("password callback returned false");
        return SASL_FAIL;
    }
    if (decrypted.size() > buf_len) {
        secure_zero(decrypted);
        state->report("password is longer than the C limit");
        return SASL_BUFOVER;
    }
    if (std::memchr(decrypted.data(), '\0', decrypted.size()) != nullptr) {
        secure_zero(decrypted);
        state->report("password contains a NUL byte");
        return SASL_BADPARAM;
    }
    if (!decrypted.empty()) {
        std::memcpy(buf, decrypted.data(), decrypted.size());
    }
    *passwd_len = decrypted.size();
    secure_zero(decrypted);
    return SASL_OK;
}

// C linkage entry point forwarding to `sasl_password_trampoline_impl()`.
extern "C" inline int ZOOKEEPER_CPP_C_NAME(sasl_password_trampoline)(
    const char *content,
    std::size_t content_len,
    void *context,
    char *buf,
    std::size_t buf_len,
    std::size_t *passwd_len) noexcept {
    return sasl_password_trampoline_impl(
        content, content_len, context, buf, buf_len, passwd_len);
}
#endif // HAVE_CYRUS_SASL_H

// Shared session state coordinating handle teardown, watch and completion lifetimes, and watcher
// synchronization.
//
// While `zookeeper_close()` completes most pending requests with `ZCLOSING`, `libzookeeper_mt`
// may drop late completions and silently discards armed path watches. Maintaining lists under
// `mutex` ensures every context is claimed and freed exactly once, and storing callables behind
// `std::shared_ptr` allows non-throwing copies under lock with unlocked invocation.
//
// Layout is independent of `HAVE_CYRUS_SASL_H` so translation units with differing SASL
// configurations remain binary compatible.
struct session_core {
    std::mutex mutex;
    // Set during `sweep_and_destroy()`. Suppresses user callback invocation in late trampolines.
    bool closed = false;
    // Active `interest()`/`process()` nesting depth on ST. Defers `sweep_and_destroy()` on
    // reentrant close until the outermost dispatch frame unwinds.
    int st_dispatch_depth = 0;
    bool st_deferred_close = false;
    // Creating PID, used to detect post-`fork()` child processes at close.
    pid_type owner_pid = current_pid();
    std::shared_ptr<watcher_callback> session_watcher;
    completion_context_base *completions_head = nullptr;
    watch_context *watches_head = nullptr;
    // Removed watch nodes retained until C can no longer hold queued events referencing them.
    watch_context *retired_head = nullptr;
    // Ownership of SASL callback tables borrowed by `zookeeper_init_sasl()`.
    void *sasl_callbacks = nullptr;
    std::shared_ptr<void> sasl_password_cb;
    std::shared_ptr<const void> sasl_raw_callbacks;
    // Tracks the currently executing watcher.
    // Trampolines copy the callable under `mutex` and invoke it unlocked, so watch removal and
    // `set_watcher()` wait on `watcher_done` to guarantee no callbacks run after return. On
    // `libzookeeper_mt`, a single completion thread dispatches all watchers, so one slot per
    // category suffices.
    std::condition_variable watcher_done;
    std::uint64_t running_watch_id = 0;
    std::thread::id running_watch_thread;
    const watcher_callback *running_session_watcher = nullptr;
    std::thread::id running_session_watcher_thread;

    ~session_core() noexcept {
        std::free(sasl_callbacks);
        sasl_callbacks = nullptr;
        sasl_password_cb.reset();
        sasl_raw_callbacks.reset();
    }

    // List helpers.
    // Caller must hold `mutex`.
    void link_completion_locked(completion_context_base *ctx) noexcept {
        list_push_front(completions_head, ctx);
        ctx->linked = true;
    }

    void unlink_completion_locked(completion_context_base *ctx) noexcept {
        // Unlinking an unlinked node is a no-op.
        if (!ctx->linked) {
            return;
        }
        list_erase(completions_head, ctx);
        ctx->linked = false;
    }

    void link_watch_locked(watch_context *wctx) noexcept {
        list_push_front(watches_head, wctx);
        wctx->linked = true;
    }

    void unlink_watch_locked(watch_context *wctx) noexcept {
        if (!wctx->linked) {
            return;
        }
        list_erase(watches_head, wctx);
        wctx->linked = false;
    }

    // Mark the current thread as executing path watcher `id`.
    // Caller holds `mutex`.
    void begin_path_watcher_call_locked(std::uint64_t id) noexcept {
        running_watch_id = id;
        running_watch_thread = std::this_thread::get_id();
    }

    // Mark the current thread as executing session watcher `cb`.
    // Caller holds `mutex`.
    void begin_session_watcher_call_locked(const watcher_callback *cb) noexcept {
        running_session_watcher = cb;
        running_session_watcher_thread = std::this_thread::get_id();
    }

    // Clear active watcher state and wake waiters. Safe on MT because `sweep_and_destroy()` runs
    // after C joins the completion thread, and on ST because `st_dispatch_guard` defers teardown.
    void end_path_watcher_call() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex);
            running_watch_id = 0;
            running_watch_thread = std::thread::id();
        }
        watcher_done.notify_all();
    }

    void end_session_watcher_call() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex);
            running_session_watcher = nullptr;
            running_session_watcher_thread = std::thread::id();
        }
        watcher_done.notify_all();
    }

    // Block until any concurrent watcher invocation on another thread finishes. Same thread calls
    // skip waiting to avoid deadlock. Callers must never run on the I/O thread.
    void wait_for_path_watcher_call(std::uint64_t id) noexcept {
        const std::thread::id self = std::this_thread::get_id();
        std::unique_lock<std::mutex> lock(mutex);
        while (running_watch_id == id && running_watch_thread != self) {
            watcher_done.wait(lock);
        }
    }

    void wait_for_session_watcher_call(const watcher_callback *cb) noexcept {
        if (cb == nullptr) {
            return;
        }
        const std::thread::id self = std::this_thread::get_id();
        std::unique_lock<std::mutex> lock(mutex);
        while (running_session_watcher == cb && running_session_watcher_thread != self) {
            watcher_done.wait(lock);
        }
    }

    // Finds the live watch node for `id` under `mutex`, or nullptr if absent.
    watch_context *find_watch_locked(std::uint64_t id) noexcept {
        for (watch_context *cur = watches_head; cur != nullptr; cur = cur->next) {
            if (cur->id == id) {
                return cur;
            }
        }
        return nullptr;
    }

    // Retires a removed watch under `mutex` and returns its callable for unlocked destruction.
    // Retaining the node on `retired_head` ensures queued C events see `claimed == true` and
    // prevents address reuse until close or non-local async removal confirmation.
    std::shared_ptr<watcher_callback> retire_watch_locked(watch_context *wctx) noexcept {
        wctx->claimed = true;
        unlink_watch_locked(wctx);
        list_push_front(retired_head, wctx);
        return std::move(wctx->callback);
    }

    // Unlinks a retired watch node under `mutex` once C can no longer reference its address.
    void unretire_locked(watch_context *wctx) noexcept {
        list_erase(retired_head, wctx);
    }

    // Marks the session closed, claims all remaining contexts under `mutex`, and destroys them
    // alongside `this` outside the lock. Must only run after `zookeeper_close()` returns (MT) or
    // when the outermost ST dispatch guard unwinds. User callable destructors execute here.
    void sweep_and_destroy() noexcept {
        completion_context_base *comp_to_delete = nullptr;
        watch_context *watch_to_delete = nullptr;
        watch_context *retired = nullptr;
        std::shared_ptr<watcher_callback> old_session_watcher;

        {
            std::lock_guard<std::mutex> lock(mutex);
            closed = true;
            old_session_watcher = std::move(session_watcher);
            retired = retired_head;
            retired_head = nullptr;

            while (completions_head != nullptr) {
                completion_context_base *cur = completions_head;
                unlink_completion_locked(cur);
                if (!cur->claimed) {
                    cur->claimed = true;
                    cur->next = comp_to_delete;
                    comp_to_delete = cur;
                }
            }
            while (watches_head != nullptr) {
                watch_context *cur = watches_head;
                unlink_watch_locked(cur);
                if (!cur->claimed) {
                    cur->claimed = true;
                    cur->next = watch_to_delete;
                    watch_to_delete = cur;
                }
            }
        }

        old_session_watcher.reset();
        delete_chain(comp_to_delete);
        delete_chain(watch_to_delete);
        delete_chain(retired);
        delete this;
    }
};

// Returns true if a read returning `rc` armed its watch. Unarmed watches are freed immediately.
inline bool watch_activated(int rc, bool activates_on_nonode) noexcept {
    return rc == ZOK || (activates_on_nonode && rc == ZNONODE);
}

// Reclaims contexts that C never accepted without invoking user callbacks.
inline void discard_unsubmitted(session_core *st,
                                completion_context_base *cctx,
                                watch_context *wctx) noexcept {
    bool delete_comp = false;
    bool delete_watch = false;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (cctx != nullptr && !cctx->claimed) {
            cctx->claimed = true;
            st->unlink_completion_locked(cctx);
            delete_comp = true;
        }
        if (wctx != nullptr && !wctx->claimed) {
            wctx->claimed = true;
            st->unlink_watch_locked(wctx);
            delete_watch = true;
        }
    }
    if (delete_watch) {
        delete wctx;
    }
    if (delete_comp) {
        delete cctx;
    }
}

// Copies a C reply buffer into `out`. Length -1 denotes absent data. A null buffer with positive
// length indicates a C reply allocation failure (`ZSYSTEMERROR`). May throw `std::bad_alloc`.
inline int copy_c_payload(const char *buf, int len, node_data &out) {
    if (len < 0) {
        out.reset();
        return ZOK;
    }
    if (len > 0 && buf == nullptr) {
        out.reset();
        return ZSYSTEMERROR;
    }
    out = node_data(std::string(buf != nullptr ? buf : "", static_cast<std::size_t>(len)));
    return ZOK;
}

// Claims a completion context for trampoline delivery and returns its callback, or null if the
// session is closed. For failed reads whose watch was not armed by C, unlinks and frees the
// watch node while transferring its callable to `unarmed_watcher`.
template <typename Ctx>
auto claim_completion_and_get_callback(
    completion_context_base *base,
    Ctx *typed,
    int rc,
    std::shared_ptr<watcher_callback> &unarmed_watcher) noexcept -> decltype(typed->callback) {
    session_core *st = base->state;
    decltype(typed->callback) cb;
    watch_context *node_to_free = nullptr;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (base->claimed) {
            return cb;
        }
        base->claimed = true;
        st->unlink_completion_locked(base);

        if (base->watch != nullptr && !base->watch->claimed) {
            if (watch_activated(rc, base->watch_activates_on_nonode)) {
                base->watch->armed = true;
            } else {
                base->watch->claimed = true;
                st->unlink_watch_locked(base->watch);
                unarmed_watcher = std::move(base->watch->callback);
                node_to_free = base->watch;
            }
        }

        if (!st->closed) {
            cb = typed->callback;
        }
    }
    delete node_to_free;
    return cb;
}

// Invokes `cb` and releases all user callables inside `active_callback_guard`.
template <typename Callback, typename... Args>
void deliver_completion(session_core *st,
                        std::shared_ptr<Callback> &cb,
                        std::shared_ptr<watcher_callback> &unarmed_watcher,
                        bool io_thread,
                        Args &&...args) noexcept {
    if (!cb && !unarmed_watcher) {
        return;
    }
    active_callback_guard guard(st, io_thread);
    if (cb && *cb) {
        (*cb)(std::forward<Args>(args)...);
    }
    cb.reset();
    unarmed_watcher.reset();
}

// Copies a C `String_vector` into `out`. Null data arrays or entries with positive count indicate
// a C allocation failure (`ZSYSTEMERROR`). May throw `std::bad_alloc`.
inline int copy_string_vector(const struct String_vector *strings,
                              std::vector<std::string> &out) {
    out.clear();
    if (strings == nullptr || strings->count <= 0) {
        return ZOK;
    }
    if (strings->data == nullptr) {
        return ZSYSTEMERROR;
    }
    out.reserve(static_cast<std::size_t>(strings->count));
    for (std::int32_t i = 0; i < strings->count; ++i) {
        if (strings->data[i] == nullptr) {
            out.clear();
            return ZSYSTEMERROR;
        }
        out.emplace_back(strings->data[i]);
    }
    return ZOK;
}

// Copies a C `ACL_vector` into `out` like `copy_string_vector()`. May throw `std::bad_alloc`.
inline int copy_acl_vector(const struct ACL_vector *acls, std::vector<acl> &out) {
    out.clear();
    if (acls == nullptr || acls->count <= 0) {
        return ZOK;
    }
    if (acls->data == nullptr) {
        return ZSYSTEMERROR;
    }
    out.reserve(static_cast<std::size_t>(acls->count));
    for (std::int32_t i = 0; i < acls->count; ++i) {
        const struct ACL &entry = acls->data[i];
        if (entry.id.scheme == nullptr || entry.id.id == nullptr) {
            out.clear();
            return ZSYSTEMERROR;
        }
        out.emplace_back(entry.perms, std::string(entry.id.scheme), std::string(entry.id.id));
    }
    return ZOK;
}

// Dispatches a watcher event from C without throwing. OOM while copying `path` falls back to an
// empty path rather than terminating on a C thread, and `cb` is reset inside the callback guard.
inline void invoke_watcher_noexcept(session_core *st,
                                    std::shared_ptr<watcher_callback> &cb,
                                    int type,
                                    int state,
                                    const char *path) noexcept {
    if (!cb) {
        return;
    }
    watch_event evt;
    evt.type = static_cast<event_type>(type);
    evt.state = static_cast< ::zookeeper::v1::session_state >(state);
    ZOOKEEPER_CPP_TRY
        if (path != nullptr) {
            evt.path.assign(path);
        }
    ZOOKEEPER_CPP_CATCH(
        evt.path.clear();
    )
    active_callback_guard guard(st);
    if (*cb) {
        (*cb)(evt);
    }
    cb.reset();
}

} // namespace detail

namespace detail {

// All C trampolines are `extern "C"` and `noexcept` so C++ exceptions never unwind through C
// frames. (Escaping callback exceptions call `std::terminate()`.) `ZOOKEEPER_CPP_C_NAME` embeds
// the API version, ABI revision, and build mode to prevent cross-mode symbol collisions.

// Session watcher installed at `zookeeper_init*()`. `set_watcher()` swaps `st->session_watcher`
// under `st->mutex` rather than calling `zoo_set_watcher()`, avoiding races with C threads.
extern "C" inline void ZOOKEEPER_CPP_C_NAME(session_watcher_trampoline)(
    zhandle_t *zh, int type, int state, const char *path, void *watcherCtx) noexcept {
    (void)zh;
    auto *st = static_cast<session_core *>(watcherCtx);
    if (st == nullptr) {
        return;
    }
    std::shared_ptr<watcher_callback> cb;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (!st->closed) {
            cb = st->session_watcher;
        }
        if (!cb) {
            return;
        }
        st->begin_session_watcher_call_locked(cb.get());
    }
    invoke_watcher_noexcept(st, cb, type, state, path);
    st->end_session_watcher_call();
}

// One-shot path watcher trampoline. Node and child events fire once, unlinking and freeing
// `wctx`. `ZOO_SESSION_EVENT` is broadcast to all armed path watchers without disarming them.
extern "C" inline void ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline)(
    zhandle_t *zh, int type, int state, const char *path, void *watcherCtx) noexcept {
    (void)zh;
    auto *wctx = static_cast<watch_context *>(watcherCtx);
    if (wctx == nullptr) {
        return;
    }
    session_core *st = wctx->state;
    if (st == nullptr) {
        return;
    }
    std::shared_ptr<watcher_callback> cb;
    bool should_delete = false;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (wctx->claimed) {
            return;
        }
        id = wctx->id;
        if (type != ZOO_SESSION_EVENT) {
            wctx->claimed = true;
            st->unlink_watch_locked(wctx);
            should_delete = true;
        }
        if (!st->closed) {
            cb = wctx->callback;
        }
        if (cb) {
            st->begin_path_watcher_call_locked(id);
        }
    }
    if (should_delete) {
        delete wctx;
    }
    if (cb) {
        invoke_watcher_noexcept(st, cb, type, state, path);
        st->end_path_watcher_call();
    }
}

// Completion trampolines follow a four step lifecycle:
//  1. Claim and unlink `cctx` under `mutex`, releasing any unarmed watch callable.
//  2. Copy transient C buffers into owned C++ values, degrading OOM or malformed replies to
//     `ZSYSTEMERROR` with empty outputs rather than terminating on a C thread. Armed watches
//     remain armed.
//  3. Delete `cctx` prior to invoking user code.
//  4. Invoke the callback and destroy callables inside `active_callback_guard`.
inline void void_completion_impl(int rc, const void *data, bool io_thread) noexcept {
    auto *cctx = static_cast<typed_completion_context<void_callback> *>(
        const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<void_callback> cb = claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    delete cctx;
    deliver_completion(st, cb, unarmed, io_thread, detail_shared::make_rc_error_code(rc));
}

extern "C" inline void ZOOKEEPER_CPP_C_NAME(void_completion_trampoline)(
    int rc, const void *data) noexcept {
    void_completion_impl(rc, data, false);
}

// `async_add_auth` completions run on the `libzookeeper_mt` I/O thread (or the closing thread
// during `close()`). Mark `io_thread` true so reentrant blocking calls fail with `invalid_state`.
extern "C" inline void ZOOKEEPER_CPP_C_NAME(auth_completion_trampoline)(
    int rc, const void *data) noexcept {
    void_completion_impl(rc, data, true);
}

extern "C" inline void ZOOKEEPER_CPP_C_NAME(string_completion_trampoline)(
    int rc, const char *value, const void *data) noexcept {
    auto *cctx = static_cast<typed_completion_context<string_callback> *>(
        const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<string_callback> cb =
        claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    std::string out_value;
    int status = rc;
    if (rc == ZOK) {
        // C can return a null path on success (e.g., on chroot path copy allocation failure).
        ZOOKEEPER_CPP_TRY
            if (value != nullptr) {
                out_value.assign(value);
            } else {
                status = ZSYSTEMERROR;
            }
        ZOOKEEPER_CPP_CATCH(
            out_value.clear();
            status = ZSYSTEMERROR;
        )
    }
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(status),
                       static_cast<const std::string &>(out_value));
}

extern "C" inline void ZOOKEEPER_CPP_C_NAME(stat_completion_trampoline)(
    int rc, const struct Stat *node_stat, const void *data) noexcept {
    auto *cctx = static_cast<typed_completion_context<stat_callback> *>(
        const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<stat_callback> cb = claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    znode_stat out_stat;
    if (rc == ZOK && node_stat != nullptr) {
        out_stat = znode_stat(*node_stat);
    }
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(rc),
                       static_cast<const znode_stat &>(out_stat));
}

extern "C" inline void ZOOKEEPER_CPP_C_NAME(data_completion_trampoline)(
    int rc,
    const char *value,
    int value_len,
    const struct Stat *node_stat,
    const void *data) noexcept {
    auto *cctx = static_cast<typed_completion_context<data_callback> *>(
        const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<data_callback> cb = claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    node_data out_data;
    znode_stat out_stat;
    int status = rc;
    // Ensure `out_data` remains absent on failure regardless of C buffer pointers.
    if (rc == ZOK) {
        ZOOKEEPER_CPP_TRY
            status = copy_c_payload(value, value_len, out_data);
        ZOOKEEPER_CPP_CATCH(
            out_data.reset();
            status = ZSYSTEMERROR;
        )
        if (status == ZOK && node_stat != nullptr) {
            out_stat = znode_stat(*node_stat);
        }
    }
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(status),
                       static_cast<const node_data &>(out_data),
                       static_cast<const znode_stat &>(out_stat));
}

extern "C" inline void ZOOKEEPER_CPP_C_NAME(strings_completion_trampoline)(
    int rc, const struct String_vector *strings, const void *data) noexcept {
    auto *cctx = static_cast<typed_completion_context<children_callback> *>(
        const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<children_callback> cb =
        claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    std::vector<std::string> out_children;
    int status = rc;
    if (rc == ZOK) {
        ZOOKEEPER_CPP_TRY
            status = copy_string_vector(strings, out_children);
        ZOOKEEPER_CPP_CATCH(
            out_children.clear();
            status = ZSYSTEMERROR;
        )
    }
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(status),
                       static_cast<const std::vector<std::string> &>(out_children));
}

extern "C" inline void ZOOKEEPER_CPP_C_NAME(strings_stat_completion_trampoline)(
    int rc,
    const struct String_vector *strings,
    const struct Stat *node_stat,
    const void *data) noexcept {
    auto *cctx = static_cast<typed_completion_context<children2_callback> *>(
        const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<children2_callback> cb =
        claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    std::vector<std::string> out_children;
    znode_stat out_stat;
    int status = rc;
    if (rc == ZOK) {
        ZOOKEEPER_CPP_TRY
            status = copy_string_vector(strings, out_children);
        ZOOKEEPER_CPP_CATCH(
            out_children.clear();
            status = ZSYSTEMERROR;
        )
        if (status == ZOK && node_stat != nullptr) {
            out_stat = znode_stat(*node_stat);
        }
    }
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(status),
                       static_cast<const std::vector<std::string> &>(out_children),
                       static_cast<const znode_stat &>(out_stat));
}

extern "C" inline void ZOOKEEPER_CPP_C_NAME(acl_completion_trampoline)(
    int rc, struct ACL_vector *acls, struct Stat *node_stat, const void *data) noexcept {
    auto *cctx = static_cast<typed_completion_context<acl_callback> *>(
        const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<acl_callback> cb = claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    std::vector<acl> out_acls;
    znode_stat out_stat;
    int status = rc;
    if (rc == ZOK) {
        ZOOKEEPER_CPP_TRY
            status = copy_acl_vector(acls, out_acls);
        ZOOKEEPER_CPP_CATCH(
            out_acls.clear();
            status = ZSYSTEMERROR;
        )
        if (status == ZOK && node_stat != nullptr) {
            out_stat = znode_stat(*node_stat);
        }
    }
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(status),
                       static_cast<const std::vector<acl> &>(out_acls),
                       static_cast<const znode_stat &>(out_stat));
}

// Allocates a completion context, returning nullptr on OOM. Callers link it prior to calling C
// so fast MT completions never race ahead of registration. Moves from `cb` only on success. On
// OOM the caller still owns `cb`, so it can assign `ec` before the callable is destroyed.
template <typename Callback>
inline typed_completion_context<Callback> *allocate_completion_context(
    session_core *st,
    Callback &cb,
    watch_context *wctx,
    bool watch_activates_on_nonode) noexcept {
    ZOOKEEPER_CPP_TRY
        std::unique_ptr<typed_completion_context<Callback>> ctx(
            new typed_completion_context<Callback>());
        ctx->state = st;
        ctx->watch = wctx;
        ctx->watch_activates_on_nonode = watch_activates_on_nonode;
        // Last step that can fail. `make_shared()` allocates before it moves from `cb`.
        ctx->callback = std::make_shared<Callback>(std::move(cb));
        return ctx.release();
    ZOOKEEPER_CPP_CATCH(
        return nullptr;
    )
}

// Allocates a watch node with a unique process-wide ID, returning nullptr on empty `cb` or OOM.
// Moves from `cb` only on success. On OOM the caller still owns `cb`, so it can assign `ec`
// before the callable is destroyed.
inline watch_context *allocate_watch_context(session_core *st,
                                             watcher_callback &cb,
                                             const char *path,
                                             int wtype) noexcept {
    if (!cb) {
        return nullptr;
    }
    ZOOKEEPER_CPP_TRY
        std::unique_ptr<watch_context> wctx(new watch_context());
        wctx->state = st;
        wctx->path.assign(path);
        wctx->wtype = wtype;
        // Last step that can fail. `make_shared()` allocates before it moves from `cb`.
        wctx->callback = std::make_shared<watcher_callback>(std::move(cb));
        wctx->id = detail_shared::next_watch_id().fetch_add(1, std::memory_order_relaxed) + 1;
        return wctx.release();
    ZOOKEEPER_CPP_CATCH(
        return nullptr;
    )
}

// Translates `zookeeper_init*()` failure `errno`.
// Connect factories zero `errno` beforehand and preserve C's `errno` on failure.
inline std::error_code init_error_from_errno(int err) noexcept {
    if (err == EINVAL) {
        return make_error_code(error_code::bad_arguments);
    }
    return make_error_code(error_code::system_error);
}

// Determines `session::close()` status from pre-close `zoo_state()` and `zookeeper_close()` rc.
// Already expired sessions need no close packet.
inline std::error_code close_result(int state_at_close, int rc) noexcept {
    if (rc != ZOK) {
        return detail_shared::make_rc_error_code(rc);
    }
    const auto state = static_cast<session_state>(state_at_close);
    if (state == session_state::connected || state == session_state::readonly ||
        state == session_state::expired_session) {
        return make_error_code(error_code::ok);
    }
    return make_error_code(error_code::connection_loss);
}

#ifdef HAVE_OPENSSL_H
// Formats `"ca"` or `"ca,cert,key,pass"` for `zookeeper_init_ssl()`. Reserves the full output
// upfront to avoid reallocating buffers holding password bytes; caller must `secure_zero(out)`.
// Returns `ZBADARGUMENTS` for an invalid config and `ZSYSTEMERROR` when memory runs out. The two
// causes need different actions, so they get different codes.
inline int format_tls_config(const tls_config &cfg, std::string &out) noexcept {
    if (!cfg.valid()) {
        return ZBADARGUMENTS;
    }
    ZOOKEEPER_CPP_TRY
        // The C parser only loads client credentials when a password token is present. Supply a
        // placeholder for unencrypted keys (ignored by OpenSSL).
        const char *password = cfg.password().empty() ? "-" : cfg.password().c_str();
        out.reserve(cfg.ca_cert().size() + cfg.client_cert().size() +
                    cfg.private_key().size() + std::strlen(password) + 3);
        out = cfg.ca_cert();
        if (!cfg.client_cert().empty()) {
            out += ',';
            out += cfg.client_cert();
            out += ',';
            out += cfg.private_key();
            out += ',';
            out += password;
        }
        return ZOK;
    ZOOKEEPER_CPP_CATCH(
        return ZSYSTEMERROR;
    )
}

// Checks whether `path` is a readable regular file.
inline bool file_readable(const std::string &path) noexcept {
#ifndef WIN32
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0) {
        return false;
    }
    if (S_ISDIR(info.st_mode)) {
        errno = EISDIR;
        return false;
    }
    if (!S_ISREG(info.st_mode)) {
        errno = EINVAL;
        return false;
    }
#endif
    std::FILE *f = std::fopen(path.c_str(), "r");
    if (f == nullptr) {
        return false;
    }
    std::fclose(f);
    return true;
}

// Classifies `errno` from `file_readable()` into caller mistakes (`bad_arguments`) vs. transient
// OS resource failures (`system_error`).
inline std::error_code tls_file_error(int err) noexcept {
    switch (err) {
    case ENOENT:
    case ENOTDIR:
    case EACCES:
    case EPERM:
    case ELOOP:
    case ENAMETOOLONG:
    case EISDIR:
    case EINVAL:
        return make_error_code(error_code::bad_arguments);
    default:
        return make_error_code(error_code::system_error);
    }
}

// Validates TLS credential files on the caller thread because `libzookeeper_mt` opens them
// asynchronously on the I/O thread and only logs failures there.
inline bool tls_files_readable(const tls_config &cfg) noexcept {
    if (!file_readable(cfg.ca_cert())) {
        return false;
    }
    if (!cfg.client_cert().empty() &&
        (!file_readable(cfg.client_cert()) || !file_readable(cfg.private_key()))) {
        return false;
    }
    return true;
}
#endif // HAVE_OPENSSL_H

#ifndef THREADED
// Tracks `interest()`/`process()` nesting on ST and defers `sweep_and_destroy()` until the
// outermost frame returns when a callback closes the session, matching C handle deferral.
class st_dispatch_guard {
public:
    explicit st_dispatch_guard(session_core *st) noexcept : st_(st) {
        if (st_ != nullptr) {
            ++st_->st_dispatch_depth;
        }
    }

    ~st_dispatch_guard() noexcept {
        if (st_ != nullptr) {
            --st_->st_dispatch_depth;
            if (st_->st_dispatch_depth == 0 && st_->st_deferred_close) {
                st_->sweep_and_destroy();
            }
        }
    }

    st_dispatch_guard(const st_dispatch_guard &) = delete;
    st_dispatch_guard &operator=(const st_dispatch_guard &) = delete;

private:
    session_core *st_;
};
#endif // !THREADED

// Constrains custom watcher templates so they do not conflict with `bool watch` overloads. In
// C++11, captureless lambdas convert to function pointers and then `bool`, creating ambiguity.
template <typename T>
struct is_watcher_callable {
    using decayed = typename std::decay<T>::type;
    static constexpr bool value =
        !std::is_arithmetic<decayed>::value &&
        std::is_convertible<T, watcher_callback>::value;
};

// Determines whether a failed `multi` status identifies a specific failing sub-operation.
// Request level failures populate every slot identically, whereas a single-op batch cannot
// distinguish batch from per-op failure and attributes the error to index 0.
inline bool multi_failure_names_op(int rc, const std::vector<zoo_op_result_t> &results) noexcept {
    switch (rc) {
    case ZOK:
    case ZSYSTEMERROR:
    case ZCONNECTIONLOSS:
    case ZMARSHALLINGERROR:
    case ZOPERATIONTIMEOUT:
    case ZINVALIDSTATE:
    case ZSESSIONEXPIRED:
    case ZINVALIDCALLBACK:
    case ZAUTHFAILED:
    case ZCLOSING:
    case ZNOTHING:
    case ZSESSIONMOVED:
    case ZNOTREADONLY:
    case ZTHROTTLEDOP:
    case ZSESSIONCLOSEDREQUIRESASLAUTH:
    case ZSSLCONNECTIONERROR:
        return false;
    default:
        break;
    }
    if (results.size() < 2) {
        return true;
    }
    for (const zoo_op_result_t &r : results) {
        if (r.err != rc) {
            return true;
        }
    }
    return false;
}

// Owns all C request and result buffers for a `multi` transaction (stack-allocated for `multi()`,
// on heap in `multi_completion_context` for `async_multi()`). While C copies request inputs
// synchronously on submission, `create_bufs` and `set_stats` must outlive reply collection.
struct multi_request {
    std::vector<multi_op::op_kind> kinds;
    std::vector<zoo_op_t> c_ops;
    std::vector<zoo_op_result_t> c_results;
    std::vector<std::vector<char>> create_bufs;
    std::vector<acl_vector_storage> acl_storages;
    std::vector<struct Stat> set_stats;
    // Sized prior to submission so post-commit result collection is allocation free.
    multi_result result;

    // Index of the first op rejected by `build()`, or -1.
    int invalid_op = -1;

    // Populates C op descriptors and sizes result buffers. Returns `ZOK` or `ZBADARGUMENTS`.
    // May throw `std::bad_alloc`.
    int build(const std::vector<multi_op> &ops) {
        for (std::size_t i = 0; i < ops.size(); ++i) {
            if (!ops[i].valid()) {
                invalid_op = static_cast<int>(i);
                return ZBADARGUMENTS;
            }
        }
        const std::size_t count = ops.size();
        kinds.resize(count);
        c_ops.resize(count);
        c_results.resize(count);
        create_bufs.resize(count);
        acl_storages.resize(count);
        set_stats.resize(count);
        result.results.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            const multi_op &op = ops[i];
            kinds[i] = op.kind();
            const char *dptr = op.data().has_value() ? op.data()->data() : nullptr;
            const int dlen = op.data().has_value() ? static_cast<int>(op.data()->size()) : -1;
            switch (op.kind()) {
            case multi_op::op_kind::create_op:
                if (!acl_storages[i].build(op.acls())) {
                    invalid_op = static_cast<int>(i);
                    return ZBADARGUMENTS;
                }
                // Reserve 64 extra bytes for a 10-digit sequential suffix so C never truncates it.
                create_bufs[i].assign(op.path().size() + 64, '\0');
                result.results[i].created_path.reserve(create_bufs[i].size());
                zoo_create_op_init(
                    &c_ops[i],
                    op.path().c_str(),
                    dptr,
                    dlen,
                    &acl_storages[i].vector,
                    static_cast<int>(op.mode()),
                    create_bufs[i].data(),
                    static_cast<int>(create_bufs[i].size()));
                break;
            case multi_op::op_kind::delete_op:
                zoo_delete_op_init(&c_ops[i], op.path().c_str(), op.version());
                break;
            case multi_op::op_kind::set_op:
                zoo_set_op_init(
                    &c_ops[i], op.path().c_str(), dptr, dlen, op.version(), &set_stats[i]);
                break;
            case multi_op::op_kind::check_op:
                zoo_check_op_init(&c_ops[i], op.path().c_str(), op.version());
                break;
            }
        }
        return ZOK;
    }

    // Populates `result` from C's `c_results` without allocating. On `zoo_multi()` failures, C
    // leaves `c_results` untouched, so request level errors assign `rc` uniformly across all
    // entries.
    void collect(int rc) noexcept {
        const std::size_t count = c_results.size();
        result.failed_index = -1;
        const bool find_failed_op = multi_failure_names_op(rc, c_results);
        if (rc != ZOK && !find_failed_op) {
            for (std::size_t i = 0; i < count; ++i) {
                result.results[i].error = detail_shared::make_rc_error_code(rc);
            }
            return;
        }
        for (std::size_t i = 0; i < count; ++i) {
            const zoo_op_result_t &r = c_results[i];
            multi_op_result &out = result.results[i];
            out.error = detail_shared::make_rc_error_code(r.err);
            // Populate created paths only for committed batches. Aborted batches roll back earlier
            // creates while C still reports their per-op status as `ZOK` with null paths.
            if (rc == ZOK && kinds[i] == multi_op::op_kind::create_op && r.err == ZOK) {
                // Report null or truncated output paths as errors. C copies at most `size - 1`
                // bytes, so an output of that length can be truncated. A real path never gets
                // that long, because of the 64 byte margin. The limit also keeps `assign()` in
                // the reserved capacity, so it does not allocate.
                const std::size_t len = r.value != nullptr ? std::strlen(r.value) : 0;
                if (r.value != nullptr && len < create_bufs[i].size() - 1) {
                    out.created_path.assign(r.value, len);
                } else {
                    out.error = make_error_code(error_code::system_error);
                }
            }
            if (kinds[i] == multi_op::op_kind::set_op && r.err == ZOK && r.stat != nullptr) {
                out.node_stat = znode_stat(*r.stat);
                out.has_stat = true;
            }
            // Server aborts mark trailing ops `ZRUNTIMEINCONSISTENCY`. Report the first op that
            // failed.
            if (find_failed_op && result.failed_index < 0 && r.err != ZOK &&
                r.err != ZRUNTIMEINCONSISTENCY) {
                result.failed_index = static_cast<int>(i);
            }
        }
    }
};

// Completion context owning `multi_request` buffers until `zoo_amulti()` completes.
struct multi_completion_context final : completion_context_base {
    std::shared_ptr<multi_callback> callback;
    multi_request req;
};

// Completion trampoline for `zoo_amulti()`. Collects into pre-sized storage without allocating.
extern "C" inline void ZOOKEEPER_CPP_C_NAME(multi_completion_trampoline)(
    int rc, const void *data) noexcept {
    auto *cctx = static_cast<multi_completion_context *>(const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<multi_callback> cb = claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    cctx->req.collect(rc);
    multi_result out = std::move(cctx->req.result);
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(rc),
                       static_cast<const multi_result &>(out));
}

// Snapshots armed watch IDs matching `(path, wtype)` before submitting a remove-all call.
// Because C arms watches prior to the wrapper setting `armed`, every snapshotted watch is
// guaranteed to reside in C's tables at submission. May throw `std::bad_alloc`.
inline std::vector<std::uint64_t> armed_watch_ids(session_core *st, const char *path, int wtype) {
    std::vector<std::uint64_t> ids;
    std::lock_guard<std::mutex> lock(st->mutex);
    for (watch_context *cur = st->watches_head; cur != nullptr; cur = cur->next) {
        if (cur->armed && cur->path == path &&
            (wtype == ZWATCHTYPE_ANY || cur->wtype == wtype)) {
            ids.push_back(cur->id);
        }
    }
    return ids;
}

// Releases live watches in `ids` after C removes them, skipping any already fired. When
// `server_confirmed` is true (non-local async completion), C's ordered delivery guarantees no
// queued events still reference these nodes so they are freed immediately. Otherwise they move
// to `retired_head` until close. Callables are destroyed unlocked under `active_callback_guard`.
inline void release_removed_watches(session_core *st,
                                    const std::vector<std::uint64_t> &ids,
                                    bool server_confirmed) noexcept {
    if (ids.empty()) {
        return;
    }
    watch_context *chain = nullptr;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        watch_context *cur = st->watches_head;
        while (cur != nullptr) {
            watch_context *next = cur->next;
            if (std::find(ids.begin(), ids.end(), cur->id) != ids.end()) {
                if (server_confirmed) {
                    cur->claimed = true;
                    st->unlink_watch_locked(cur);
                } else {
                    // Defer callback destruction until after releasing `mutex`.
                    cur->callback = st->retire_watch_locked(cur);
                }
                cur->release_next = chain;
                chain = cur;
            }
            cur = next;
        }
    }
#ifndef THREADED
    st_dispatch_guard dispatch_guard(st);
#endif
    active_callback_guard guard(st);
    while (chain != nullptr) {
        watch_context *next = chain->release_next;
        chain->callback.reset();
        if (server_confirmed) {
            delete chain;
        }
        chain = next;
    }
}

// Completion context for non-local `async_remove_all_watches()`.
struct remove_all_completion_context final : completion_context_base {
    std::shared_ptr<void_callback> callback;
    std::vector<std::uint64_t> watch_ids;
};

extern "C" inline void ZOOKEEPER_CPP_C_NAME(remove_all_completion_trampoline)(
    int rc, const void *data) noexcept {
    auto *cctx = static_cast<remove_all_completion_context *>(const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<void_callback> cb = claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    if (rc == ZOK && cb) {
        release_removed_watches(st, cctx->watch_ids, true);
    }
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(rc));
}

// Completion context for non-local `async_remove_watch()`. On `ZOK`, ordered C delivery ensures
// no queued events still reference `retired`, allowing immediate deletion.
struct remove_watch_completion_context final : completion_context_base {
    std::shared_ptr<void_callback> callback;
    watch_context *retired = nullptr;
};

extern "C" inline void ZOOKEEPER_CPP_C_NAME(remove_watch_completion_trampoline)(
    int rc, const void *data) noexcept {
    auto *cctx = static_cast<remove_watch_completion_context *>(const_cast<void *>(data));
    if (cctx == nullptr) {
        return;
    }
    session_core *st = cctx->state;
    std::shared_ptr<watcher_callback> unarmed;
    std::shared_ptr<void_callback> cb = claim_completion_and_get_callback(cctx, cctx, rc, unarmed);
    watch_context *retired_to_free = nullptr;
    if (rc == ZOK && cb) {
        std::lock_guard<std::mutex> lock(st->mutex);
        st->unretire_locked(cctx->retired);
        retired_to_free = cctx->retired;
    }
    delete retired_to_free;
    delete cctx;
    deliver_completion(st, cb, unarmed, false, detail_shared::make_rc_error_code(rc));
}

// Enforce `noexcept` across every C trampoline so exceptions can never unwind into C frames.
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(session_watcher_trampoline)(
                  nullptr, 0, 0, nullptr, nullptr)),
              "session_watcher_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline)(
                  nullptr, 0, 0, nullptr, nullptr)),
              "path_watcher_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(void_completion_trampoline)(0, nullptr)),
              "void_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(auth_completion_trampoline)(0, nullptr)),
              "auth_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(string_completion_trampoline)(0, nullptr, nullptr)),
              "string_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(stat_completion_trampoline)(0, nullptr, nullptr)),
              "stat_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(data_completion_trampoline)(
                  0, nullptr, 0, nullptr, nullptr)),
              "data_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(strings_completion_trampoline)(0, nullptr, nullptr)),
              "strings_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(strings_stat_completion_trampoline)(
                  0, nullptr, nullptr, nullptr)),
              "strings_stat_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(acl_completion_trampoline)(
                  0, nullptr, nullptr, nullptr)),
              "acl_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(multi_completion_trampoline)(0, nullptr)),
              "multi_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(remove_all_completion_trampoline)(0, nullptr)),
              "remove_all_completion_trampoline must be noexcept");
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(remove_watch_completion_trampoline)(0, nullptr)),
              "remove_watch_completion_trampoline must be noexcept");
#ifdef HAVE_CYRUS_SASL_H
static_assert(noexcept(ZOOKEEPER_CPP_C_NAME(sasl_password_trampoline)(
                  nullptr, 0, nullptr, nullptr, 0, nullptr)),
              "sasl_password_trampoline must be noexcept");
#endif

// Wraps `watcher` in a `watcher_callback`, translating allocation failure into `false` for
// `noexcept` methods.
template <typename Watcher>
bool make_watcher_callback(Watcher &&watcher, watcher_callback &out) noexcept {
    ZOOKEEPER_CPP_TRY
        out = watcher_callback(std::forward<Watcher>(watcher));
        return true;
    ZOOKEEPER_CPP_CATCH(
        return false;
    )
}

} // namespace detail

/**
 * \brief Move-only RAII owner of a ZooKeeper C client handle (`zhandle_t *`).
 *
 * Under `libzookeeper_mt`, multiple threads may invoke operations concurrently on a shared
 * `session`, provided `close()`, move operations, and destruction are externally synchronized
 * against all other calls. Under `libzookeeper_st`, all calls on a `session` must be serialized by
 * the caller. Callers using `native_handle()` must never invoke `zookeeper_close()`,
 * `zoo_set_context()`, or `zoo_set_watcher()` directly.
 *
 * Every operation that can fail offers a non-throwing `std::error_code &` overload and, when
 * exceptions are enabled, an overload throwing `zookeeper::error`. Operations on an empty, moved-
 * from, or closed session fail with `error_code::invalid_state` without entering C, while invalid
 * arguments fail with `error_code::bad_arguments`. Asynchronous submission failures are reported
 * via `ec` without invoking the callback. Once accepted, each completion runs exactly once unless
 * dropped by C during `close()`. Callbacks must use only the `std::error_code` overloads because
 * any escaping exception invokes `std::terminate()`, with the sole exception of
 * `sasl_password_callback` (which translates failures to `SASL_FAIL`). Non-throwing overloads
 * convert `std::bad_alloc` into `error_code::system_error`, whereas any other exception (such as
 * from copying or moving a user callable) hits the `noexcept` boundary and terminates. Because
 * completion callbacks and session watchers are passed by value as `std::function`, constructing
 * them inline at the call site can throw `std::bad_alloc` before entering a `noexcept` method.
 * Construct and move them if strict OOM safety is required. Templated custom watcher reads
 * construct `watcher_callback` internally and avoid this pitfall.
 *
 * Under `libzookeeper_mt`, watchers and normal completions run on the C completion thread, while
 * `async_add_auth()` completions and SASL hooks run on the C I/O thread; during `close()`, pending
 * requests receive `error_code::closing` on the completion thread while `close()` waits, except
 * `async_add_auth()` completions which run on the closing thread. Under `libzookeeper_st`, all
 * callbacks run synchronously on the caller's thread inside `interest()`, `process()`, or
 * `close()`. User callable destructors may execute on callback threads (under callback
 * restrictions) or synchronously at the end of a session method. Handle-based watch removal,
 * `set_watcher()`, and failed async submissions destroy callables last so their destructors may
 * safely close or destroy the session; path-wide watch removal destroys callables under callback
 * rules, and failed synchronous watched reads destroy unarmed watchers before assigning `ec`, so
 * those destructors must not destroy the owner of `ec`.
 *
 * Reads passing `watch = true` route node events to the current session watcher, so calling
 * `set_watcher()` redirects previously armed watches as well. Custom-watcher reads deliver events
 * for that watch, along with broadcast session events, exclusively to the supplied callable;
 * passing an empty watcher or null function pointer fails with `error_code::bad_arguments` (pass
 * `watch = false` to read without arming a watch). Because `zookeeper_close()` discards armed
 * watches without invoking them, the wrapper releases their callables during `close()`.
 *
 * Calling `close()` drains pending completions with `error_code::closing` before returning,
 * releasing any late completions dropped by C during teardown under `libzookeeper_mt`, and ensures
 * no user callbacks execute afterward except in the deferred single threaded case below. Under
 * `libzookeeper_mt`, calling `close()` from a callback of the same session fails with
 * `error_code::invalid_state` and leaves the session open because C detaches rather than joins the
 * calling thread, making state teardown unsafe. Destroying or move-assigning over an open session
 * from its own callback invokes `std::terminate()`. Under `libzookeeper_st`, `close()` and
 * `~session()` are permitted from callbacks, deferring internal state teardown until the outermost
 * `interest()` or `process()` call returns. Under `libzookeeper_mt`, synchronous operations inside
 * a completion block subsequent completions on that session, and inside `async_add_auth()`
 * completions all operations except `async_add_auth()` fail with `error_code::invalid_state` to
 * prevent deadlocking the I/O thread. Finally, in a child process after `fork()`, `close()` and
 * `~session()` report success without calling `zookeeper_close()` or freeing callback state to
 * avoid deadlocks on inherited C locks.
 */
class session {
public:
    /** \brief Constructs an empty session. */
    session() noexcept = default;

    session(const session &) = delete;
    session &operator=(const session &) = delete;

    /** \brief Transfers handle ownership from `other`, leaving `other` empty. */
    session(session &&other) noexcept : zh_(other.zh_), state_(other.state_) {
        other.zh_ = nullptr;
        other.state_ = nullptr;
    }

    /**
     * \brief Closes this session (discarding errors) and takes ownership from `other`.
     *
     * Under `libzookeeper_mt`, move-assigning over an open session from its own callback logs to
     * stderr and invokes `std::terminate()` (see class documentation).
     */
    session &operator=(session &&other) noexcept {
        if (this == &other) {
            return *this;
        }
#ifdef THREADED
        // On `libzookeeper_mt`, C detaches a thread calling `zookeeper_close()` from inside its own
        // callback rather than joining it, so freeing `state_` would race. A noexcept move
        // assignment cannot refuse to replace the live handle without leaking or dangling.
        if (zh_ != nullptr && detail::in_callback_for(state_)) {
            detail_shared::fatal(
                "session move assignment over an open session from its own callback "
                "(libzookeeper_mt)");
        }
#endif
        std::error_code ignored;
        close(ignored);
        zh_ = other.zh_;
        state_ = other.state_;
        other.zh_ = nullptr;
        other.state_ = nullptr;
        return *this;
    }

    /**
     * \brief Closes the session, discarding any close error.
     *
     * Under `libzookeeper_mt`, destroying an open session from its own callback logs to stderr and
     * invokes `std::terminate()` (see class documentation).
     */
    ~session() noexcept {
#ifdef THREADED
        // Same constraint as move assignment: `~session()` cannot fail or leave freed state
        // accessible to a running callback thread.
        if (zh_ != nullptr && detail::in_callback_for(state_)) {
            detail_shared::fatal(
                "session destroyed from its own callback while open (libzookeeper_mt)");
        }
#endif
        std::error_code ignored;
        close(ignored);
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Constructs a `session` and initiates connection establishment.
     *
     * \throws zookeeper::error on failure (`error::os_error()` captures `errno` when set by C).
     */
    explicit session(string_arg hosts, const connect_options &options = connect_options()) {
        std::error_code ec;
        errno = 0;
        session s = connect(hosts, options, ec);
        if (ec) {
            throw_connect_error(ec, "connect", hosts, errno);
        }
        *this = std::move(s);
    }

    /**
     * \brief Constructs a `session` with explicit connection parameters.
     *
     * \throws zookeeper::error on failure.
     */
    explicit session(string_arg hosts,
                     std::chrono::milliseconds recv_timeout,
                     watcher_callback watcher = watcher_callback(),
                     const client_id &previous_session = client_id(),
                     init_flags flags = init_flags::none,
                     log_callback_fn log_callback = nullptr)
        : session(hosts,
                  make_options(recv_timeout,
                               std::move(watcher),
                               previous_session,
                               flags,
                               log_callback)) {}
#endif // ZOOKEEPER_CPP_HAS_EXCEPTIONS

    /**
     * \brief Creates a `session` and initiates connection asynchronously. Does not throw.
     *
     * `hosts` is a comma separated list of `host:port` endpoints with an optional chroot suffix
     * (e.g., `"zk1:2181,zk2:2181/app"`). Requests queued prior to connection establishment execute
     * once connected or fail with `error_code::connection_loss` if connecting fails. The session
     * watcher receives `session_state::connected` (or `readonly` under `init_flags::readonly`).
     *
     * `options.recv_timeout` must be in `(0, INT_MAX]` ms. On failure, returns an empty session
     * and preserves `errno` from C (e.g., `EINVAL` for malformed hosts, `ENOENT` on DNS failure).
     */
    static session connect(string_arg hosts,
                           const connect_options &options,
                           std::error_code &ec) noexcept {
        if (!hosts.valid() || hosts.empty() || !options_valid(options)) {
            ec = make_error_code(error_code::bad_arguments);
            return session();
        }
        detail::session_core *st = make_core(options, ec);
        if (st == nullptr) {
            return session();
        }
        clientid_t cid_storage{};
        errno = 0;
        zhandle_t *zh = zookeeper_init2(
            hosts.c_str(),
            &detail::ZOOKEEPER_CPP_C_NAME(session_watcher_trampoline),
            static_cast<int>(options.recv_timeout.count()),
            previous_session_ptr(options, cid_storage),
            st,
            static_cast<int>(options.flags),
            options.log_callback);
        return finish_connect(zh, st, errno, ec);
    }

    /** \brief Overload of `connect()` using default `connect_options`. */
    static session connect(string_arg hosts, std::error_code &ec) noexcept {
        return connect(hosts, connect_options(), ec);
    }

    /** \brief Overload of `connect()` accepting connection parameters directly. */
    static session connect(string_arg hosts,
                           std::chrono::milliseconds recv_timeout,
                           watcher_callback watcher,
                           std::error_code &ec,
                           const client_id &previous_session = client_id(),
                           init_flags flags = init_flags::none,
                           log_callback_fn log_callback = nullptr) noexcept {
        return connect(
            hosts,
            make_options(recv_timeout, std::move(watcher), previous_session, flags, log_callback),
            ec);
    }

#ifdef HAVE_OPENSSL_H
    /**
     * \brief Creates a TLS enabled `session` via `zookeeper_init_ssl()`. Does not throw.
     *
     * Follows the connection rules of `connect()`, additionally checking that each file in `tls`
     * is a readable regular file. This check does not validate file contents, and C reopens the
     * files asynchronously on the I/O thread when handshaking. Under `libzookeeper_mt`, handshake
     * failures are only logged by C. The session fails to connect and pending requests either fail
     * with `ssl_connection_error` or `connection_loss` or remain queued until `close()`.
     *
     * Because `zookeeper_init_ssl()` lacks a log callback parameter, `options.log_callback` is
     * attached afterward. Initial startup diagnostics go to the default log stream.
     */
    static session connect_tls(string_arg hosts,
                               const tls_config &tls,
                               const connect_options &options,
                               std::error_code &ec) noexcept {
        if (!hosts.valid() || hosts.empty() || !options_valid(options)) {
            ec = make_error_code(error_code::bad_arguments);
            return session();
        }
        std::string cert_str;
        const int format_rc = detail::format_tls_config(tls, cert_str);
        if (format_rc != ZOK) {
            detail_shared::secure_zero(cert_str);
            ec = detail_shared::make_rc_error_code(format_rc);
            return session();
        }
        if (!detail::tls_files_readable(tls)) {
            const int saved_errno = errno;
            detail_shared::secure_zero(cert_str);
            ec = detail::tls_file_error(saved_errno);
            errno = saved_errno;
            return session();
        }
        detail::session_core *st = make_core(options, ec);
        if (st == nullptr) {
            detail_shared::secure_zero(cert_str);
            return session();
        }
        clientid_t cid_storage{};
        zhandle_t *zh = nullptr;
        int saved_errno = 0;
        {
            // Serialize `zookeeper_init_ssl()` because its parser uses non-thread-safe `strtok()`.
            // External `strtok()` calls elsewhere in the process remain unsynchronized.
            std::lock_guard<std::mutex> lock(detail_shared::ssl_init_mutex());
            errno = 0;
            zh = zookeeper_init_ssl(
                hosts.c_str(),
                cert_str.c_str(),
                &detail::ZOOKEEPER_CPP_C_NAME(session_watcher_trampoline),
                static_cast<int>(options.recv_timeout.count()),
                previous_session_ptr(options, cid_storage),
                st,
                static_cast<int>(options.flags));
            saved_errno = errno;
        }
        // C copies the cert string synchronously. Scrub key password bytes immediately.
        detail_shared::secure_zero(cert_str);
        if (zh != nullptr && options.log_callback != nullptr) {
            zoo_set_log_callback(zh, options.log_callback);
        }
        return finish_connect(zh, st, saved_errno, ec);
    }

    /** \brief Overload of `connect_tls()` using default `connect_options`. */
    static session connect_tls(string_arg hosts,
                               const tls_config &tls,
                               std::error_code &ec) noexcept {
        return connect_tls(hosts, tls, connect_options(), ec);
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Throwing overload of `connect_tls()`.
     *
     * \throws zookeeper::error on failure.
     */
    static session connect_tls(string_arg hosts,
                               const tls_config &tls,
                               const connect_options &options = connect_options()) {
        std::error_code ec;
        errno = 0;
        session s = connect_tls(hosts, tls, options, ec);
        if (ec) {
            throw_connect_error(ec, "connect_tls", hosts, errno);
        }
        return s;
    }
#endif // ZOOKEEPER_CPP_HAS_EXCEPTIONS
#endif // HAVE_OPENSSL_H

#ifdef HAVE_CYRUS_SASL_H
    /**
     * \brief Creates a SASL authenticated `session` via `zookeeper_init_sasl()`. Does not throw.
     *
     * Follows the rules of `connect()`. Callers must initialize Cyrus SASL once per process via
     * `sasl_client_init()`. Because C borrows the callback table without copying, the session
     * retains ownership until `close()`.
     */
    static session connect_sasl(string_arg hosts,
                                const sasl_config &sasl,
                                const connect_options &options,
                                std::error_code &ec) noexcept {
        if (!hosts.valid() || hosts.empty() || !options_valid(options) || !sasl.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return session();
        }
        detail::session_core *st = make_core(options, ec);
        if (st == nullptr) {
            return session();
        }
        ZOOKEEPER_CPP_TRY
            // Retain ownership of borrowed `params.callbacks` until `zookeeper_close()` finishes.
            if (sasl.raw_callbacks()) {
                st->sasl_raw_callbacks = sasl.raw_callbacks();
            } else {
                const char *user_c = sasl.has_user() ? sasl.user().c_str() : nullptr;
                const char *realm_c = sasl.has_realm() ? sasl.realm().c_str() : nullptr;
                const char *pw_file_c =
                    sasl.has_password_file() ? sasl.password_file().c_str() : nullptr;
                if (sasl.password_callback()) {
                    auto pw_state = std::make_shared<detail::sasl_password_state>();
                    pw_state->session = st;
                    pw_state->callback = sasl.password_callback();
                    pw_state->on_failure = sasl.failure_callback();
                    st->sasl_password_cb = pw_state;
                    zoo_sasl_password_t pw_cfg{};
                    pw_cfg.password_file = pw_file_c;
                    pw_cfg.context = pw_state.get();
                    pw_cfg.callback = &detail::ZOOKEEPER_CPP_C_NAME(sasl_password_trampoline);
                    st->sasl_callbacks = zoo_sasl_make_password_callbacks(
                        user_c, realm_c, &pw_cfg);
                } else {
                    st->sasl_callbacks = zoo_sasl_make_basic_callbacks(
                        user_c, realm_c, pw_file_c);
                }
                if (st->sasl_callbacks == nullptr) {
                    delete st;
                    ec = make_error_code(error_code::system_error);
                    return session();
                }
            }
        ZOOKEEPER_CPP_CATCH(
            delete st;
            ec = make_error_code(error_code::system_error);
            return session();
        )

        zoo_sasl_params_t params{};
        params.service = sasl.service().c_str();
        params.host = sasl.has_host() ? sasl.host().c_str() : nullptr;
        params.mechlist = sasl.mechlist().c_str();
        params.callbacks = sasl.raw_callbacks()
            ? sasl.raw_callbacks().get()
            : static_cast<const sasl_callback_t *>(st->sasl_callbacks);

        clientid_t cid_storage{};
        errno = 0;
        zhandle_t *zh = zookeeper_init_sasl(
            hosts.c_str(),
            &detail::ZOOKEEPER_CPP_C_NAME(session_watcher_trampoline),
            static_cast<int>(options.recv_timeout.count()),
            previous_session_ptr(options, cid_storage),
            st,
            static_cast<int>(options.flags),
            options.log_callback,
            &params);
        return finish_connect(zh, st, errno, ec);
    }

    /** \brief Overload of `connect_sasl()` using default `connect_options`. */
    static session connect_sasl(string_arg hosts,
                                const sasl_config &sasl,
                                std::error_code &ec) noexcept {
        return connect_sasl(hosts, sasl, connect_options(), ec);
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Throwing overload of `connect_sasl()`.
     *
     * \throws zookeeper::error on failure.
     */
    static session connect_sasl(string_arg hosts,
                                const sasl_config &sasl,
                                const connect_options &options = connect_options()) {
        std::error_code ec;
        errno = 0;
        session s = connect_sasl(hosts, sasl, options, ec);
        if (ec) {
            throw_connect_error(ec, "connect_sasl", hosts, errno);
        }
        return s;
    }
#endif // ZOOKEEPER_CPP_HAS_EXCEPTIONS
#endif // HAVE_CYRUS_SASL_H

    /**
     * \brief Closes the session and releases callback state. Subsequent calls are no-ops.
     *
     * Drains pending requests with `error_code::closing` before returning, subject to the
     * reentrancy rules in the class documentation, and releases all handle and callback state
     * except when invoked reentrantly under `libzookeeper_mt` or in a post-`fork()` child.
     *
     * `ec` indicates whether C was able to attempt sending the close request rather than
     * confirming server receipt. It is set to `ok` when the session was connected so C could
     * attempt the close request, when the session had already expired, or when `close()` was
     * called in a post-`fork()` child. When the session was disconnected, `ec` is set to
     * `error_code::connection_loss` because no close request could be sent and any ephemeral
     * znodes will persist until session expiration. Calling `close()` reentrantly from a callback
     * under `libzookeeper_mt` leaves the session open and sets `ec` to
     * `error_code::invalid_state`. Under `libzookeeper_st`, `ec` may also report other local send
     * failures.
     *
     * C releases the handle even when the close fails. Thus no later call can send the close
     * request. A close error is final. Do not retry it, even when `is_retryable()` is true. A
     * later `close()` sets `ec` to `ok`, because no session remains to close.
     *
     * `~session()` and move assignment discard this status.
     */
    void close(std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr) {
            ec = make_error_code(error_code::ok);
            return;
        }
#ifdef THREADED
        // Reject reentrant close on `libzookeeper_mt`. C detaches rather than joins the calling
        // thread, which can still use session state after `zookeeper_close()` returns.
        if (detail::in_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
#endif
        // Clear handle pointers beforehand so `ZCLOSING` callbacks observe a closed session.
        zh_ = nullptr;
        state_ = nullptr;

        if (st->owner_pid != detail::current_pid()) {
            // Post-`fork()` child: parent C threads are absent and inherited locks may be held, so
            // calling `zookeeper_close()` could deadlock. Intentionally leak handle and state.
            ec = make_error_code(error_code::ok);
            return;
        }

        // Snapshot connection state before teardown because `zookeeper_close()` on MT sends the
        // close packet internally and discards its result.
        const int state_at_close = zoo_state(zh);

#ifndef THREADED
        // Under ST, a reentrant close from `interest()`/`process()` defers `sweep_and_destroy()`
        // until the outermost `st_dispatch_guard` unwinds, matching C handle deferral.
        const bool defer_destroy =
            detail::in_callback_for(st) || st->st_dispatch_depth > 0;
        if (defer_destroy) {
            st->st_deferred_close = true;
            const int rc = zookeeper_close(zh);
            ec = detail::close_result(state_at_close, rc);
            return;
        }
#endif
        const int rc = zookeeper_close(zh);
        st->sweep_and_destroy();
        ec = detail::close_result(state_at_close, rc);
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Throwing overload of `close()`.
     *
     * The session is closed even if this throws, except on a reentrant call under
     * `libzookeeper_mt`. Never call from a callback. Throwing there invokes `std::terminate()`.
     *
     * \throws zookeeper::error with the status reported by `close(ec)`.
     */
    void close() {
        std::error_code ec;
        close(ec);
        if (ec) {
            throw error(ec, "close");
        }
    }
#endif

    /**
     * \brief Returns true while this `session` owns a handle (until `close()` or move).
     *
     * Remains true even after session expiration. Check `is_unrecoverable()` for terminal states.
     */
    bool is_open() const noexcept { return zh_ != nullptr; }

    /** \brief Equivalent to `is_open()`. */
    explicit operator bool() const noexcept { return zh_ != nullptr; }

    /** \brief Returns the underlying C handle, or `nullptr` if empty. */
    zhandle_t *native_handle() const noexcept { return zh_; }

    /**
     * \brief Queries the current connection state from C.
     *
     * Returns `session_state::closed` when empty. Note that C also reports `closed` (0) for an
     * open handle between reconnect attempts. Distinguish between these cases with `is_open()`.
     */
    session_state state() const noexcept {
        if (zh_ == nullptr) {
            return session_state::closed;
        }
        return static_cast<session_state>(zoo_state(zh_));
    }

    /**
     * \brief Returns true if the session is empty, expired, or failed authentication.
     *
     * Unrecoverable sessions cannot reconnect and must be closed and replaced.
     */
    bool is_unrecoverable() const noexcept {
        if (zh_ == nullptr) {
            return true;
        }
        return ::is_unrecoverable(zh_) == ZINVALIDSTATE;
    }

    /** \brief Returns the server-assigned session identity. */
    client_id get_client_id(std::error_code &ec) const noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr) {
            ec = make_error_code(error_code::invalid_state);
            return client_id();
        }
        const clientid_t *cid = zoo_client_id(zh);
        if (cid == nullptr) {
            ec = make_error_code(error_code::invalid_state);
            return client_id();
        }
        ec = make_error_code(error_code::ok);
        return client_id(*cid);
    }

    /** \brief Returns the negotiated session timeout once connected. */
    std::chrono::milliseconds recv_timeout(std::error_code &ec) const noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr) {
            ec = make_error_code(error_code::invalid_state);
            return std::chrono::milliseconds(0);
        }
        ec = make_error_code(error_code::ok);
        return std::chrono::milliseconds(zoo_recv_timeout(zh));
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Throwing overload of `get_client_id()`.
     *
     * \throws zookeeper::error on failure.
     */
    client_id get_client_id() const {
        std::error_code ec;
        client_id cid = get_client_id(ec);
        if (ec) {
            throw error(ec, "get_client_id");
        }
        return cid;
    }

    /**
     * \brief Throwing overload of `recv_timeout()`.
     *
     * \throws zookeeper::error on failure.
     */
    std::chrono::milliseconds recv_timeout() const {
        std::error_code ec;
        std::chrono::milliseconds timeout = recv_timeout(ec);
        if (ec) {
            throw error(ec, "recv_timeout");
        }
        return timeout;
    }
#endif

    /**
     * \brief Replaces or clears the session watcher.
     *
     * The new watcher also receives events for watches previously armed with `watch = true`.
     * Under `libzookeeper_mt`, if the old watcher is currently executing on the completion
     * thread, this call blocks until it returns, avoid holding locks acquired by the watcher,
     * then destroys the old watcher on the calling thread before returning. Reentrant calls
     * do not block and defer destruction until the watcher returns.
     *
     * Under `libzookeeper_mt`, calling from an `async_add_auth` completion or SASL hook fails
     * with `error_code::invalid_state` to prevent deadlocking the I/O thread.
     */
    // Keep the C handle bound to our trampoline and swap `st->session_watcher` under `st->mutex`,
    // avoiding races with C threads.
    void set_watcher(watcher_callback watcher, std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        std::shared_ptr<watcher_callback> next_cb;
        if (watcher) {
            ZOOKEEPER_CPP_TRY
                next_cb = std::make_shared<watcher_callback>(std::move(watcher));
            ZOOKEEPER_CPP_CATCH(
                ec = make_error_code(error_code::system_error);
                return;
            )
        }
        std::shared_ptr<watcher_callback> old_cb;
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            old_cb = std::move(st->session_watcher);
            st->session_watcher = std::move(next_cb);
        }
        // Wait for any in-flight invocation of `old_cb` on the completion thread before releasing.
        st->wait_for_session_watcher_call(old_cb.get());
        // Assign `ec` before destroying `old_cb`, whose destructor may destroy the owner of `ec`.
        ec = make_error_code(error_code::ok);
        old_cb.reset();
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Throwing overload of `set_watcher()`.
     *
     * \throws zookeeper::error on failure.
     */
    void set_watcher(watcher_callback watcher) {
        std::error_code ec;
        set_watcher(std::move(watcher), ec);
        if (ec) {
            throw error(ec, "set_watcher");
        }
    }
#endif

#ifndef THREADED
    /**
     * \brief Returns the socket descriptor, readiness mask, and maximum wait timeout.
     *
     * Available only with `libzookeeper_st`. Transient reconnect statuses are normal. Keep the
     * event loop running and invoke `process()` when `info.timeout` expires.
     * `error_code::invalid_state` indicates an empty or unrecoverable session that should be
     * closed. Prefer this overload over the throwing form inside event loops.
     */
    interest_info interest(std::error_code &ec) noexcept {
        interest_info info;
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr) {
            ec = make_error_code(error_code::invalid_state);
            return info;
        }
        detail::st_dispatch_guard dispatch_guard(st);
        int raw_interest = 0;
        struct timeval tv{0, 0};
        const int rc = zookeeper_interest(zh, &info.fd, &raw_interest, &tv);
        info.events = static_cast<interest_flags>(raw_interest);
        info.timeout = std::chrono::milliseconds(
            static_cast<std::int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000);
        ec = detail_shared::make_rc_error_code(rc);
        return info;
    }

    /**
     * \brief Performs socket I/O for observed `events` and dispatches ready callbacks.
     *
     * Available only with `libzookeeper_st`. Pass observed flags, or `interest_flags::none` on
     * timeout. `ZNOTHING` from C maps to `error_code::ok`; transient reconnect errors follow the
     * same semantics as `interest()`.
     */
    void process(interest_flags events, std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        detail::st_dispatch_guard dispatch_guard(st);
        const int rc = zookeeper_process(zh, static_cast<int>(events));
        ec = detail_shared::make_rc_error_code(rc == ZNOTHING ? ZOK : rc);
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Throwing overload of `interest()`.
     *
     * \throws zookeeper::error on failure.
     */
    interest_info interest() {
        std::error_code ec;
        interest_info info = interest(ec);
        if (ec) {
            throw error(ec, "interest");
        }
        return info;
    }

    /**
     * \brief Throwing overload of `process()`.
     *
     * \throws zookeeper::error on failure.
     */
    void process(interest_flags events) {
        std::error_code ec;
        process(events, ec);
        if (ec) {
            throw error(ec, "process");
        }
    }
#endif // ZOOKEEPER_CPP_HAS_EXCEPTIONS
#endif // !THREADED

    // Async operations snapshot `zh_` and `state_`, link contexts into `session_core` before
    // submitting to C, avoiding races with fast MT completions, and reclaim contexts via
    // `discard_unsubmitted()` if submission fails (`rc != ZOK`, in which case C never queues a
    // completion). Most operations delegate this flow to `link_and_submit()`.

    /**
     * \brief Asynchronously creates a znode. Does not throw.
     *
     * Follows the argument rules of `create()`. `cb` receives the created path. If creation
     * commits on the server but copying the path fails under low memory, `cb` receives
     * `error_code::system_error` even though the znode may exist.
     */
    void async_create(string_arg path,
                      data_view data,
                      const std::vector<acl> &acls,
                      create_mode mode,
                      string_callback cb,
                      std::error_code &ec) noexcept {
        if (!detail_shared::valid_create_mode(mode)) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        async_create_impl(path, data, acls, static_cast<int>(mode), -1, std::move(cb), ec);
    }

    /**
     * \brief Asynchronously creates a TTL znode. Does not throw.
     *
     * Follows the semantics of `create_ttl()` and `async_create()`.
     */
    void async_create_ttl(string_arg path,
                          data_view data,
                          const std::vector<acl> &acls,
                          ttl_create_mode mode,
                          std::chrono::milliseconds ttl,
                          string_callback cb,
                          std::error_code &ec) noexcept {
        if (!detail_shared::valid_ttl_create_mode(mode) || ttl.count() <= 0) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        async_create_impl(path, data, acls, static_cast<int>(mode),
                          static_cast<std::int64_t>(ttl.count()), std::move(cb), ec);
    }

    /**
     * \brief Asynchronously deletes a znode. Does not throw.
     *
     * Requires `version` to match (or `any_version`). `cb` receives `no_node`, `bad_version`, or
     * `not_empty` on failure.
     */
    void async_remove(string_arg path,
                      int version,
                      void_callback cb,
                      std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_adelete(zh,
                               path.c_str(),
                               version,
                               &detail::ZOOKEEPER_CPP_C_NAME(void_completion_trampoline),
                               cctx);
        }, ec);
    }

    /**
     * \brief Asynchronously checks znode existence and reads its stat. Does not throw.
     *
     * Missing znodes deliver `error_code::no_node` to `cb`. When `watch` is true, arms a data
     * watch on the session watcher even if the znode is absent (firing upon creation).
     */
    void async_exists(string_arg path,
                      bool watch,
                      stat_callback cb,
                      std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_aexists(zh,
                               path.c_str(),
                               watch ? 1 : 0,
                               &detail::ZOOKEEPER_CPP_C_NAME(stat_completion_trampoline),
                               cctx);
        }, ec);
    }

    /**
     * \brief Asynchronously checks znode existence and arms a custom data watch. Does not throw.
     *
     * The watch is armed even if the znode is missing (firing on creation). Returns a
     * `watch_handle` for removal (invalid on submission error).
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    watch_handle async_exists(string_arg path,
                              Watcher &&watcher,
                              stat_callback cb,
                              std::error_code &ec) noexcept {
        watcher_callback w;
        if (!detail::make_watcher_callback(std::forward<Watcher>(watcher), w)) {
            ec = make_error_code(error_code::system_error);
            return watch_handle();
        }
        return async_exists_watcher_impl(path, std::move(w), std::move(cb), ec);
    }

    /**
     * \brief Asynchronously reads znode data and stat. Does not throw.
     *
     * Delivers an absent `node_data` for absent payloads and on failure. When `watch` is true, a
     * successful read arms a data watch on the session watcher.
     */
    void async_get(string_arg path,
                   bool watch,
                   data_callback cb,
                   std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_aget(zh,
                            path.c_str(),
                            watch ? 1 : 0,
                            &detail::ZOOKEEPER_CPP_C_NAME(data_completion_trampoline),
                            cctx);
        }, ec);
    }

    /**
     * \brief Asynchronously reads znode data and arms a custom data watch. Does not throw.
     *
     * C arms the watch only if the read succeeds. Returns a `watch_handle` for removal. See
     * `watch_handle` for failure semantics.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    watch_handle async_get(string_arg path,
                           Watcher &&watcher,
                           data_callback cb,
                           std::error_code &ec) noexcept {
        watcher_callback w;
        if (!detail::make_watcher_callback(std::forward<Watcher>(watcher), w)) {
            ec = make_error_code(error_code::system_error);
            return watch_handle();
        }
        return async_get_watcher_impl(path, std::move(w), std::move(cb), ec);
    }

    /**
     * \brief Asynchronously updates a znode's payload. Does not throw.
     *
     * Requires `version` to match (or `any_version`). Pass `null_data` to write an absent
     * payload. `cb` receives the updated stat.
     */
    void async_set(string_arg path,
                   data_view data,
                   int version,
                   stat_callback cb,
                   std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid() || !data.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_aset(zh,
                            path.c_str(),
                            data.data(),
                            data.c_length(),
                            version,
                            &detail::ZOOKEEPER_CPP_C_NAME(stat_completion_trampoline),
                            cctx);
        }, ec);
    }

    /**
     * \brief Asynchronously lists the child names (relative to `path`) of a znode. Does not throw.
     *
     * When `watch` is true, a successful read arms a child watch on the session watcher.
     */
    void async_get_children(string_arg path,
                            bool watch,
                            children_callback cb,
                            std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_aget_children(zh,
                                     path.c_str(),
                                     watch ? 1 : 0,
                                     &detail::ZOOKEEPER_CPP_C_NAME(strings_completion_trampoline),
                                     cctx);
        }, ec);
    }

    /**
     * \brief Asynchronously lists children and arms a custom child watch. Does not throw.
     *
     * C arms the watch only if the read succeeds. Returns a `watch_handle` for removal.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    watch_handle async_get_children(string_arg path,
                                    Watcher &&watcher,
                                    children_callback cb,
                                    std::error_code &ec) noexcept {
        watcher_callback w;
        if (!detail::make_watcher_callback(std::forward<Watcher>(watcher), w)) {
            ec = make_error_code(error_code::system_error);
            return watch_handle();
        }
        return async_get_children_watcher_impl(path, std::move(w), std::move(cb), ec);
    }

    /**
     * \brief Overload of `async_get_children()` that also supplies the parent stat to `cb`.
     */
    void async_get_children2(string_arg path,
                             bool watch,
                             children2_callback cb,
                             std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_aget_children2(
                zh,
                path.c_str(),
                watch ? 1 : 0,
                &detail::ZOOKEEPER_CPP_C_NAME(strings_stat_completion_trampoline),
                cctx);
        }, ec);
    }

    /**
     * \brief Watched overload of `async_get_children()` that also supplies the parent stat.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    watch_handle async_get_children2(string_arg path,
                                     Watcher &&watcher,
                                     children2_callback cb,
                                     std::error_code &ec) noexcept {
        watcher_callback w;
        if (!detail::make_watcher_callback(std::forward<Watcher>(watcher), w)) {
            ec = make_error_code(error_code::system_error);
            return watch_handle();
        }
        return async_get_children2_watcher_impl(path, std::move(w), std::move(cb), ec);
    }

    /** \brief Asynchronously reads a znode's ACL list and stat. Does not throw. */
    void async_get_acl(string_arg path,
                       acl_callback cb,
                       std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_aget_acl(zh,
                                path.c_str(),
                                &detail::ZOOKEEPER_CPP_C_NAME(acl_completion_trampoline),
                                cctx);
        }, ec);
    }

    /**
     * \brief Asynchronously synchronizes with the ZooKeeper leader so subsequent reads observe all
     * prior committed writes.
     *
     * Does not throw. `cb` receives `path`. Because the server processes requests in order,
     * completion also confirms all preceding session requests have completed.
     */
    void async_sync(string_arg path,
                    string_callback cb,
                    std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_async(zh,
                             path.c_str(),
                             &detail::ZOOKEEPER_CPP_C_NAME(string_completion_trampoline),
                             cctx);
        }, ec);
    }

    /**
     * \brief Attaches authentication credentials for `scheme` (e.g., `"digest"` / `"user:pass"`).
     *
     * Does not throw. C automatically replays credentials after reconnects. Server rejection
     * delivers `error_code::auth_failed` to `cb` and renders the session unrecoverable.
     * `null_data` behaves identically to empty credentials. Fails with `error_code::invalid_state`
     * while C is reconnecting.
     *
     * Under `libzookeeper_mt`, `cb` executes on the I/O thread or the closing thread during
     * `close()`. Only `async_add_auth()` may be invoked from inside `cb`. All other operations
     * fail with `error_code::invalid_state` to prevent deadlocking the I/O thread.
     */
    void async_add_auth(string_arg scheme,
                        data_view cert,
                        void_callback cb,
                        std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!scheme.valid() || !cert.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        const char *cert_ptr = cert.is_null() ? nullptr : cert.data();
        const int cert_len = cert.is_null() ? 0 : cert.c_length();
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_add_auth(zh,
                                scheme.c_str(),
                                cert_ptr,
                                cert_len,
                                &detail::ZOOKEEPER_CPP_C_NAME(auth_completion_trampoline),
                                cctx);
        }, ec);
    }

    /**
     * \brief Asynchronously executes an atomic `multi` transaction. Does not throw.
     *
     * `cb` receives the same `multi_result` structure as `multi()`. Invalid ops or submission
     * failures are reported via `ec` without invoking `cb`. Result buffers are allocated prior
     * to submission so committed transactions cannot fail due to post-commit OOM.
     */
    void async_multi(const std::vector<multi_op> &ops,
                     multi_callback cb,
                     std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (ops.size() > static_cast<std::size_t>(INT_MAX)) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        detail::multi_completion_context *cctx = nullptr;
        ZOOKEEPER_CPP_TRY
            std::unique_ptr<detail::multi_completion_context> owned(
                new detail::multi_completion_context());
            owned->state = st;
            owned->callback = std::make_shared<multi_callback>(std::move(cb));
            if (owned->req.build(ops) != ZOK) {
                ec = make_error_code(error_code::bad_arguments);
                return;
            }
            cctx = owned.release();
        ZOOKEEPER_CPP_CATCH(
            ec = make_error_code(error_code::system_error);
            return;
        )
        link_and_submit(st, cctx, [&](void *data) noexcept {
            return zoo_amulti(zh,
                              static_cast<int>(ops.size()),
                              cctx->req.c_ops.data(),
                              cctx->req.c_results.data(),
                              &detail::ZOOKEEPER_CPP_C_NAME(multi_completion_trampoline),
                              data);
        }, ec);
    }

    /**
     * \brief Removes a custom watcher path watch identified by `handle`. Does not throw.
     *
     * Handle based removal succeeds at most once. Subsequent calls with the same handle fail with
     * `error_code::no_watcher`. The wrapper releases the watcher callable before invoking C so it
     * never fires afterward even if removal fails. Under `libzookeeper_mt`, if the watcher is
     * currently executing on the completion thread, this call waits until it finishes (avoid
     * holding locks taken by the watcher; self-calls from inside the watcher do not block).
     *
     * `ec` and `cb` reflect the C result. Non-local removal sends a server check, unless already
     * fired, removed, or not yet confirmed armed, in which case `ec` is `error_code::no_watcher`
     * and `cb` does not run. If a non-local removal fails with a retryable error, the server may
     * retain the watch, although local events are suppressed. Use `async_remove_all_watches()` to
     * clear server state. With `local = true`, C removes only local state synchronously and `cb`
     * does not run, suppressing any future server events upon arrival.
     */
    void async_remove_watch(const watch_handle &handle,
                            bool local,
                            void_callback cb,
                            std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!handle.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        const std::uint64_t id = detail_shared::watch_handle_access::id(handle);
        // C reads `path` again after it queues the request. On `libzookeeper_mt` the completion
        // can free `wctx` before that read, so C gets a copy that this call owns. Copy the path
        // and allocate the completion context before the watch leaves service, so that OOM
        // leaves the watch active.
        std::string path;
        ZOOKEEPER_CPP_TRY
            copy_watch_path(st, id, path);
        ZOOKEEPER_CPP_CATCH(
            ec = make_error_code(error_code::system_error);
            return;
        )
        detail::remove_watch_completion_context *cctx = nullptr;
        if (!local) {
            ZOOKEEPER_CPP_TRY
                std::unique_ptr<detail::remove_watch_completion_context> owned(
                    new detail::remove_watch_completion_context());
                owned->state = st;
                owned->callback = std::make_shared<void_callback>(std::move(cb));
                cctx = owned.release();
            ZOOKEEPER_CPP_CATCH(
                ec = make_error_code(error_code::system_error);
                return;
            )
        }
        std::shared_ptr<watcher_callback> released;
        detail::watch_context *wctx = take_watch_out_of_service(st, handle, released);
        if (wctx == nullptr) {
            // The watch may currently be firing on the completion thread.
            st->wait_for_path_watcher_call(id);
            ec = make_error_code(error_code::no_watcher);
            delete cctx;
            return;
        }
        if (cctx != nullptr) {
            cctx->retired = wctx;
            std::lock_guard<std::mutex> lock(st->mutex);
            st->link_completion_locked(cctx);
        }
        // `wctx` is now retired.
        // Non-local removal frees it in its completion, local at close.
        const int rc = zoo_aremove_watches(
            zh,
            path.c_str(),
            static_cast<ZooWatcherType>(wctx->wtype),
            &detail::ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline),
            wctx,
            local ? 1 : 0,
            cctx != nullptr ? &detail::ZOOKEEPER_CPP_C_NAME(remove_watch_completion_trampoline)
                            : nullptr,
            cctx);
        // Wait for any concurrently running session-event dispatch on `id` before returning.
        st->wait_for_path_watcher_call(id);
        // Assign `ec` before releasing `released`, whose destructor may destroy the owner of `ec`.
        ec = detail_shared::make_rc_error_code(rc);
        if (cctx != nullptr && rc != ZOK) {
            detail::discard_unsubmitted(st, cctx, nullptr);
        }
        released.reset();
    }

    /**
     * \brief Removes all watches of kind `type` on `path` via `zoo_aremove_all_watches()`.
     *
     * Does not throw. C removes every matching watch on the handle, including `watch = true`
     * watches, reporting `error_code::no_watcher` in `ec` if none match. On success, custom
     * watchers armed prior to submission are released. Watches armed concurrently after
     * submission are still removed in C without firing and are released at `close()`. Events
     * already queued by C before removal may still invoke a custom watcher. With `local = true`,
     * C removes watches synchronously in the client without running `cb`, retaining retired nodes
     * until `close()`.
     */
    void async_remove_all_watches(string_arg path,
                                  watch_type type,
                                  bool local,
                                  void_callback cb,
                                  std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        const int wtype = static_cast<int>(type);
        if (local) {
            std::vector<std::uint64_t> ids;
            ZOOKEEPER_CPP_TRY
                ids = detail::armed_watch_ids(st, path.c_str(), wtype);
            ZOOKEEPER_CPP_CATCH(
                ec = make_error_code(error_code::system_error);
                return;
            )
            const int rc = zoo_aremove_all_watches(
                zh, path.c_str(), static_cast<ZooWatcherType>(wtype), 1, nullptr, nullptr);
            // Assign `ec` before releasing callables that may destroy the owner of `ec`.
            ec = detail_shared::make_rc_error_code(rc);
            if (rc == ZOK) {
                detail::release_removed_watches(st, ids, false);
            }
            return;
        }
        detail::remove_all_completion_context *cctx = nullptr;
        ZOOKEEPER_CPP_TRY
            std::unique_ptr<detail::remove_all_completion_context> owned(
                new detail::remove_all_completion_context());
            owned->state = st;
            owned->callback = std::make_shared<void_callback>(std::move(cb));
            // Snapshot armed watches just before submission (see `detail::armed_watch_ids()`).
            owned->watch_ids = detail::armed_watch_ids(st, path.c_str(), wtype);
            cctx = owned.release();
        ZOOKEEPER_CPP_CATCH(
            ec = make_error_code(error_code::system_error);
            return;
        )
        link_and_submit(st, cctx, [&](void *data) noexcept {
            return zoo_aremove_all_watches(
                zh,
                path.c_str(),
                static_cast<ZooWatcherType>(wtype),
                0,
                &detail::ZOOKEEPER_CPP_C_NAME(remove_all_completion_trampoline),
                data);
        }, ec);
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Throwing overload of `async_create()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_create(string_arg path,
                      data_view data,
                      const std::vector<acl> &acls,
                      create_mode mode,
                      string_callback cb) {
        std::error_code ec;
        async_create(path, data, acls, mode, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_create", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_create_ttl()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_create_ttl(string_arg path,
                          data_view data,
                          const std::vector<acl> &acls,
                          ttl_create_mode mode,
                          std::chrono::milliseconds ttl,
                          string_callback cb) {
        std::error_code ec;
        async_create_ttl(path, data, acls, mode, ttl, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_create_ttl", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_remove()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_remove(string_arg path, int version, void_callback cb) {
        std::error_code ec;
        async_remove(path, version, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_remove", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_exists()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_exists(string_arg path, bool watch, stat_callback cb) {
        std::error_code ec;
        async_exists(path, watch, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_exists", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_exists()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    watch_handle async_exists(string_arg path, Watcher &&watcher, stat_callback cb) {
        std::error_code ec;
        watch_handle handle = async_exists_watcher_impl(
            path, watcher_callback(std::forward<Watcher>(watcher)), std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_exists", path.to_string());
        }
        return handle;
    }

    /**
     * \brief Throwing overload of `async_get()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_get(string_arg path, bool watch, data_callback cb) {
        std::error_code ec;
        async_get(path, watch, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_get", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_get()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    watch_handle async_get(string_arg path, Watcher &&watcher, data_callback cb) {
        std::error_code ec;
        watch_handle handle = async_get_watcher_impl(
            path, watcher_callback(std::forward<Watcher>(watcher)), std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_get", path.to_string());
        }
        return handle;
    }

    /**
     * \brief Throwing overload of `async_set()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_set(string_arg path, data_view data, int version, stat_callback cb) {
        std::error_code ec;
        async_set(path, data, version, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_set", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_get_children()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_get_children(string_arg path, bool watch, children_callback cb) {
        std::error_code ec;
        async_get_children(path, watch, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_get_children", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_get_children()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    watch_handle async_get_children(string_arg path, Watcher &&watcher, children_callback cb) {
        std::error_code ec;
        watch_handle handle = async_get_children_watcher_impl(
            path, watcher_callback(std::forward<Watcher>(watcher)), std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_get_children", path.to_string());
        }
        return handle;
    }

    /**
     * \brief Throwing overload of `async_get_children2()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_get_children2(string_arg path, bool watch, children2_callback cb) {
        std::error_code ec;
        async_get_children2(path, watch, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_get_children2", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_get_children2()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    watch_handle async_get_children2(string_arg path, Watcher &&watcher, children2_callback cb) {
        std::error_code ec;
        watch_handle handle = async_get_children2_watcher_impl(
            path, watcher_callback(std::forward<Watcher>(watcher)), std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_get_children2", path.to_string());
        }
        return handle;
    }

    /**
     * \brief Throwing overload of `async_get_acl()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_get_acl(string_arg path, acl_callback cb) {
        std::error_code ec;
        async_get_acl(path, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_get_acl", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_sync()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_sync(string_arg path, string_callback cb) {
        std::error_code ec;
        async_sync(path, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_sync", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_add_auth()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_add_auth(string_arg scheme, data_view cert, void_callback cb) {
        std::error_code ec;
        async_add_auth(scheme, cert, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_add_auth", scheme.to_string());
        }
    }

    /**
     * \brief Throwing overload of `async_multi()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`.
     */
    void async_multi(const std::vector<multi_op> &ops, multi_callback cb) {
        std::error_code ec;
        async_multi(ops, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_multi");
        }
    }

    /**
     * \brief Throwing overload of `async_remove_watch()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`,
     * except with `local = true`. Then `cb` never runs, as in the non-throwing overload.
     */
    void async_remove_watch(const watch_handle &handle, bool local, void_callback cb) {
        std::error_code ec;
        async_remove_watch(handle, local, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_remove_watch");
        }
    }

    /**
     * \brief Throwing overload of `async_remove_all_watches()`.
     *
     * \throws zookeeper::error on submission failure. Operation results still go to `cb`,
     * except with `local = true`. Then `cb` never runs, as in the non-throwing overload.
     */
    void async_remove_all_watches(string_arg path,
                                  watch_type type,
                                  bool local,
                                  void_callback cb) {
        std::error_code ec;
        async_remove_all_watches(path, type, local, std::move(cb), ec);
        if (ec) {
            throw error(ec, "async_remove_all_watches", path.to_string());
        }
    }
#endif // ZOOKEEPER_CPP_HAS_EXCEPTIONS

#ifdef THREADED
    // Synchronous calls block until the server replies. Invoking any synchronous operation from an
    // `async_add_auth` completion fails with `error_code::invalid_state` because that completion
    // executes on the I/O thread. Async methods enforce the same constraint via
    // `detail::refuse_in_io_callback()`.

    /**
     * \brief Synchronously creates a znode and returns its created path. Does not throw.
     *
     * `acls` must be non-empty. There is no default ACL, preventing unintended open permissions.
     * Sequential modes append the generated counter suffix. Chroot prefixes are stripped from the
     * returned path. Pass `null_data` for an absent payload.
     */
    std::string create(string_arg path,
                       data_view data,
                       const std::vector<acl> &acls,
                       create_mode mode,
                       std::error_code &ec) noexcept {
        if (!detail_shared::valid_create_mode(mode)) {
            ec = make_error_code(error_code::bad_arguments);
            return std::string();
        }
        return create_impl(path, data, acls, static_cast<int>(mode), -1, ec);
    }

    /**
     * \brief Synchronously creates a TTL znode and returns its path. Does not throw.
     *
     * `ttl` must be in `(0, 0xFFFFFFFFFF]` ms (`2^40 - 1`), otherwise `error_code::bad_arguments`
     * is reported. Requires server side extended types. Follows all other `create()` rules.
     */
    std::string create_ttl(string_arg path,
                           data_view data,
                           const std::vector<acl> &acls,
                           ttl_create_mode mode,
                           std::chrono::milliseconds ttl,
                           std::error_code &ec) noexcept {
        if (!detail_shared::valid_ttl_create_mode(mode) || ttl.count() <= 0) {
            ec = make_error_code(error_code::bad_arguments);
            return std::string();
        }
        return create_impl(path, data, acls, static_cast<int>(mode),
                           static_cast<std::int64_t>(ttl.count()), ec);
    }

    /**
     * \brief Synchronously deletes a znode. Does not throw.
     *
     * Requires `version` to match (or `any_version`). Fails with `no_node`, `bad_version`, or
     * `not_empty` when the znode has children.
     */
    void remove(string_arg path, int version, std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        const int rc = zoo_delete(zh, path.c_str(), version);
        ec = detail_shared::make_rc_error_code(rc);
    }

    /**
     * \brief Synchronously checks znode existence. Does not throw.
     *
     * Missing znodes return `false` with `error_code::ok`. When provided, `*out_stat` receives
     * the stat, or is zeroed otherwise. When `watch` is true, arms a data watch on the session
     * watcher even if the znode is absent, firing upon creation.
     */
    bool exists(string_arg path,
                bool watch,
                std::error_code &ec,
                znode_stat *out_stat = nullptr) noexcept {
        if (out_stat != nullptr) {
            *out_stat = znode_stat();
        }
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return false;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return false;
        }
        struct Stat c_stat{};
        const int rc = zoo_exists(zh, path.c_str(), watch ? 1 : 0, &c_stat);
        return exists_reply(rc, c_stat, out_stat, ec);
    }

    /**
     * \brief Synchronously checks znode existence and arms a custom data watch. Does not throw.
     *
     * The watch is armed even if the znode is missing. If provided, `*out_handle` receives the
     * removal handle, or an invalid handle if C did not arm the watch.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    bool exists(string_arg path,
                Watcher &&watcher,
                std::error_code &ec,
                znode_stat *out_stat = nullptr,
                watch_handle *out_handle = nullptr) noexcept {
        clear_watch_outputs(out_handle, out_stat);
        watcher_callback w;
        if (!detail::make_watcher_callback(std::forward<Watcher>(watcher), w)) {
            ec = make_error_code(error_code::system_error);
            return false;
        }
        return sync_exists_watcher_impl(path, std::move(w), ec, out_stat, out_handle);
    }

    /**
     * \brief Synchronously reads znode data and stat. Does not throw.
     *
     * Reads into an `initial_buffer_size` buffer up to `INT_MAX` bytes and grows and retries
     * automatically if the payload is larger. When `watch` is true, a successful read arms a data
     * watch on the session watcher. If a subsequent retry for a larger payload fails, the error is
     * returned, but the session watch remains armed.
     */
    get_result get(string_arg path,
                   bool watch,
                   std::error_code &ec,
                   std::size_t initial_buffer_size = 4096) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return get_result();
        }
        if (!path.valid() ||
            initial_buffer_size > static_cast<std::size_t>(INT_MAX)) {
            ec = make_error_code(error_code::bad_arguments);
            return get_result();
        }
        return sync_get_impl(
            zh, st, path.c_str(), watch ? 1 : 0, nullptr, 0, nullptr, initial_buffer_size, ec);
    }

    /**
     * \brief Synchronously reads znode data and arms a custom data watch. Does not throw.
     *
     * Follows the resizing rules of `get()`. If provided, `*out_handle` receives the removal
     * handle. If the initial read succeeds (arming the watch) but a subsequent resize retry
     * fails, the wrapper withdraws the watch so it cannot fire and leaves `*out_handle`
     * invalid.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    get_result get(string_arg path,
                   Watcher &&watcher,
                   std::error_code &ec,
                   std::size_t initial_buffer_size = 4096,
                   watch_handle *out_handle = nullptr) noexcept {
        clear_watch_outputs(out_handle);
        watcher_callback w;
        if (!detail::make_watcher_callback(std::forward<Watcher>(watcher), w)) {
            ec = make_error_code(error_code::system_error);
            return get_result();
        }
        return sync_get_watcher_impl(path, std::move(w), ec, initial_buffer_size, out_handle);
    }

    /**
     * \brief Synchronously updates a znode's payload and returns the updated stat. Does not throw.
     *
     * Requires `version` to match (or `any_version`). Pass `null_data` to write an absent payload.
     */
    znode_stat set(string_arg path,
                   data_view data,
                   int version,
                   std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return znode_stat();
        }
        if (!path.valid() || !data.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return znode_stat();
        }
        struct Stat c_stat{};
        const int rc = zoo_set2(
            zh, path.c_str(), data.data(), data.c_length(), version, &c_stat);
        ec = detail_shared::make_rc_error_code(rc);
        return rc == ZOK ? znode_stat(c_stat) : znode_stat();
    }

    /**
     * \brief Synchronously lists child names (relative to `path`) of a znode. Does not throw.
     *
     * When `watch` is true, a successful read arms a child watch on the session watcher.
     */
    std::vector<std::string> get_children(string_arg path,
                                          bool watch,
                                          std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return {};
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return {};
        }
        detail::string_vector_guard guard;
        const int rc = zoo_get_children(zh, path.c_str(), watch ? 1 : 0, &guard.vec);
        return children_reply(rc, &guard.vec, ec);
    }

    /**
     * \brief Synchronously lists children and arms a custom child watch. Does not throw.
     *
     * C arms the watch only if the read succeeds. `*out_handle`, if provided, receives the removed
     * handle.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    std::vector<std::string> get_children(string_arg path,
                                          Watcher &&watcher,
                                          std::error_code &ec,
                                          watch_handle *out_handle = nullptr) noexcept {
        clear_watch_outputs(out_handle);
        watcher_callback w;
        if (!detail::make_watcher_callback(std::forward<Watcher>(watcher), w)) {
            ec = make_error_code(error_code::system_error);
            return {};
        }
        return sync_get_children_watcher_impl(path, std::move(w), ec, out_handle);
    }

    /** \brief Overload of `get_children()` that also returns the parent stat. */
    children_result get_children2(string_arg path,
                                  bool watch,
                                  std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return children_result();
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return children_result();
        }
        detail::string_vector_guard guard;
        struct Stat c_stat{};
        const int rc = zoo_get_children2(
            zh, path.c_str(), watch ? 1 : 0, &guard.vec, &c_stat);
        return children2_reply(rc, &guard.vec, c_stat, ec);
    }

    /** \brief Watched overload of `get_children()` that also returns the parent stat. */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    children_result get_children2(string_arg path,
                                  Watcher &&watcher,
                                  std::error_code &ec,
                                  watch_handle *out_handle = nullptr) noexcept {
        clear_watch_outputs(out_handle);
        watcher_callback w;
        if (!detail::make_watcher_callback(std::forward<Watcher>(watcher), w)) {
            ec = make_error_code(error_code::system_error);
            return children_result();
        }
        return sync_get_children2_watcher_impl(path, std::move(w), ec, out_handle);
    }

    /** \brief Synchronously reads a znode's ACL list and stat. Does not throw. */
    acl_result get_acl(string_arg path, std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return acl_result();
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return acl_result();
        }
        detail::acl_vector_guard guard;
        struct Stat c_stat{};
        const int rc = zoo_get_acl(zh, path.c_str(), &guard.vec, &c_stat);
        ec = detail_shared::make_rc_error_code(rc);
        if (rc != ZOK) {
            return acl_result();
        }
        acl_result out;
        int status = ZOK;
        ZOOKEEPER_CPP_TRY
            status = detail::copy_acl_vector(&guard.vec, out.acls);
        ZOOKEEPER_CPP_CATCH(
            status = ZSYSTEMERROR;
        )
        ec = detail_shared::make_rc_error_code(status);
        if (status != ZOK) {
            return acl_result();
        }
        out.node_stat = znode_stat(c_stat);
        return out;
    }

    /**
     * \brief Synchronously executes an atomic `multi` transaction. Does not throw.
     *
     * `ec` reports the overall request status and the returned `multi_result` contains one entry
     * per operation (see `multi_result`). Empty batches are forwarded to C for standard handle
     * validation. Result storage is preallocated prior to submission so committed batches cannot
     * fail due to post-commit OOM.
     */
    multi_result multi(const std::vector<multi_op> &ops, std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return multi_result();
        }
        if (ops.size() > static_cast<std::size_t>(INT_MAX)) {
            ec = make_error_code(error_code::bad_arguments);
            return multi_result();
        }
        if (ops.empty()) {
            // Forward empty batches to `zoo_multi()` so handle validation and server round-trip
            // match C behavior.
            const int rc = zoo_multi(zh, 0, nullptr, nullptr);
            ec = detail_shared::make_rc_error_code(rc);
            return multi_result();
        }

        // Allocate all result storage in `build()` so committed batches cannot OOM afterward.
        detail::multi_request req;
        ZOOKEEPER_CPP_TRY
            if (req.build(ops) != ZOK) {
                ec = make_error_code(error_code::bad_arguments);
                multi_result rejected;
                rejected.failed_index = req.invalid_op;
                return rejected;
            }
        ZOOKEEPER_CPP_CATCH(
            ec = make_error_code(error_code::system_error);
            return multi_result();
        )
        const int rc = zoo_multi(
            zh, static_cast<int>(ops.size()), req.c_ops.data(), req.c_results.data());
        req.collect(rc);
        ec = detail_shared::make_rc_error_code(rc);
        return std::move(req.result);
    }

    /**
     * \brief Synchronously removes a custom watcher path watch identified by `handle`.
     *
     * Does not throw. Follows `async_remove_watch()` semantics, except the retired watch node is
     * retained until `close()` because synchronous removal returns before the completion thread
     * drains previously queued events.
     */
    void remove_watch(const watch_handle &handle, bool local, std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!handle.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        const std::uint64_t id = detail_shared::watch_handle_access::id(handle);
        std::shared_ptr<watcher_callback> released;
        detail::watch_context *wctx = take_watch_out_of_service(st, handle, released);
        if (wctx == nullptr) {
            // The watch may currently be firing on the completion thread.
            st->wait_for_path_watcher_call(id);
            ec = make_error_code(error_code::no_watcher);
            return;
        }
        // Synchronous removal returns before earlier queued events drain, so retire until close.
        const int rc = zoo_remove_watches(
            zh,
            wctx->path.c_str(),
            static_cast<ZooWatcherType>(wctx->wtype),
            &detail::ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline),
            wctx,
            local ? 1 : 0);
        // Wait for any concurrently running session event dispatch on `id` before returning.
        st->wait_for_path_watcher_call(id);
        ec = detail_shared::make_rc_error_code(rc);
        // Destroy the callable last so its destructor may safely close or destroy this session.
        released.reset();
    }

    /**
     * \brief Synchronously removes all watches of kind `type` on `path`.
     *
     * Does not throw. Follows the semantics of `async_remove_all_watches()`.
     */
    void remove_all_watches(string_arg path,
                            watch_type type,
                            bool local,
                            std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        const int wtype = static_cast<int>(type);
        std::vector<std::uint64_t> ids;
        ZOOKEEPER_CPP_TRY
            ids = detail::armed_watch_ids(st, path.c_str(), wtype);
        ZOOKEEPER_CPP_CATCH(
            ec = make_error_code(error_code::system_error);
            return;
        )
        const int rc = zoo_remove_all_watches(
            zh, path.c_str(), static_cast<ZooWatcherType>(wtype), local ? 1 : 0);
        // Assign `ec` before releasing callables whose destructors may destroy the owner of `ec`.
        ec = detail_shared::make_rc_error_code(rc);
        if (rc == ZOK) {
            // Retire rather than delete because earlier queued events may still be in flight.
            detail::release_removed_watches(st, ids, false);
        }
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    /**
     * \brief Throwing overload of `create()`.
     *
     * \throws zookeeper::error on failure.
     */
    std::string create(string_arg path,
                       data_view data,
                       const std::vector<acl> &acls,
                       create_mode mode = create_mode::persistent) {
        std::error_code ec;
        std::string res = create(path, data, acls, mode, ec);
        if (ec) {
            throw error(ec, "create", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `create_ttl()`.
     *
     * \throws zookeeper::error on failure.
     */
    std::string create_ttl(string_arg path,
                           data_view data,
                           const std::vector<acl> &acls,
                           ttl_create_mode mode,
                           std::chrono::milliseconds ttl) {
        std::error_code ec;
        std::string res = create_ttl(path, data, acls, mode, ttl, ec);
        if (ec) {
            throw error(ec, "create_ttl", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `remove()`.
     *
     * \throws zookeeper::error on failure.
     */
    void remove(string_arg path, int version = any_version) {
        std::error_code ec;
        remove(path, version, ec);
        if (ec) {
            throw error(ec, "remove", path.to_string());
        }
    }

    /**
     * \brief Throwing overload of `exists()`.
     *
     * \throws zookeeper::error on failure.
     */
    bool exists(string_arg path, bool watch = false, znode_stat *out_stat = nullptr) {
        std::error_code ec;
        bool present = exists(path, watch, ec, out_stat);
        if (ec) {
            throw error(ec, "exists", path.to_string());
        }
        return present;
    }

    /**
     * \brief Throwing overload of `exists()`.
     *
     * \throws zookeeper::error on failure.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    bool exists(string_arg path,
                Watcher &&watcher,
                znode_stat *out_stat = nullptr,
                watch_handle *out_handle = nullptr) {
        clear_watch_outputs(out_handle, out_stat);
        std::error_code ec;
        bool present = sync_exists_watcher_impl(
            path, watcher_callback(std::forward<Watcher>(watcher)), ec, out_stat, out_handle);
        if (ec) {
            throw error(ec, "exists", path.to_string());
        }
        return present;
    }

    /**
     * \brief Throwing overload of `get()`.
     *
     * \throws zookeeper::error on failure.
     */
    get_result get(string_arg path,
                   bool watch = false,
                   std::size_t initial_buffer_size = 4096) {
        std::error_code ec;
        get_result res = get(path, watch, ec, initial_buffer_size);
        if (ec) {
            throw error(ec, "get", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `get()`.
     *
     * \throws zookeeper::error on failure.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    get_result get(string_arg path,
                   Watcher &&watcher,
                   std::size_t initial_buffer_size = 4096,
                   watch_handle *out_handle = nullptr) {
        clear_watch_outputs(out_handle);
        std::error_code ec;
        get_result res = sync_get_watcher_impl(path,
                                               watcher_callback(std::forward<Watcher>(watcher)),
                                               ec,
                                               initial_buffer_size,
                                               out_handle);
        if (ec) {
            throw error(ec, "get", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `set()`.
     *
     * \throws zookeeper::error on failure.
     */
    znode_stat set(string_arg path, data_view data, int version = any_version) {
        std::error_code ec;
        znode_stat res = set(path, data, version, ec);
        if (ec) {
            throw error(ec, "set", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `get_children()`.
     *
     * \throws zookeeper::error on failure.
     */
    std::vector<std::string> get_children(string_arg path, bool watch = false) {
        std::error_code ec;
        std::vector<std::string> res = get_children(path, watch, ec);
        if (ec) {
            throw error(ec, "get_children", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `get_children()`.
     *
     * \throws zookeeper::error on failure.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    std::vector<std::string> get_children(string_arg path,
                                          Watcher &&watcher,
                                          watch_handle *out_handle = nullptr) {
        clear_watch_outputs(out_handle);
        std::error_code ec;
        std::vector<std::string> res = sync_get_children_watcher_impl(
            path, watcher_callback(std::forward<Watcher>(watcher)), ec, out_handle);
        if (ec) {
            throw error(ec, "get_children", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `get_children2()`.
     *
     * \throws zookeeper::error on failure.
     */
    children_result get_children2(string_arg path, bool watch = false) {
        std::error_code ec;
        children_result res = get_children2(path, watch, ec);
        if (ec) {
            throw error(ec, "get_children2", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `get_children2()`.
     *
     * \throws zookeeper::error on failure.
     */
    template <typename Watcher,
              typename std::enable_if<detail::is_watcher_callable<Watcher>::value, int>::type = 0>
    children_result get_children2(string_arg path,
                                  Watcher &&watcher,
                                  watch_handle *out_handle = nullptr) {
        clear_watch_outputs(out_handle);
        std::error_code ec;
        children_result res = sync_get_children2_watcher_impl(
            path, watcher_callback(std::forward<Watcher>(watcher)), ec, out_handle);
        if (ec) {
            throw error(ec, "get_children2", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `get_acl()`.
     *
     * \throws zookeeper::error on failure.
     */
    acl_result get_acl(string_arg path) {
        std::error_code ec;
        acl_result res = get_acl(path, ec);
        if (ec) {
            throw error(ec, "get_acl", path.to_string());
        }
        return res;
    }

    /**
     * \brief Throwing overload of `multi()`.
     *
     * \throws zookeeper::multi_error on failure.
     */
    multi_result multi(const std::vector<multi_op> &ops) {
        std::error_code ec;
        multi_result res = multi(ops, ec);
        if (ec) {
            throw multi_error(ec, std::move(res));
        }
        return res;
    }

    /**
     * \brief Throwing overload of `remove_watch()`.
     *
     * \throws zookeeper::error on failure.
     */
    void remove_watch(const watch_handle &handle, bool local = false) {
        std::error_code ec;
        remove_watch(handle, local, ec);
        if (ec) {
            throw error(ec, "remove_watch");
        }
    }

    /**
     * \brief Throwing overload of `remove_all_watches()`.
     *
     * \throws zookeeper::error on failure.
     */
    void remove_all_watches(string_arg path, watch_type type, bool local = false) {
        std::error_code ec;
        remove_all_watches(path, type, local, ec);
        if (ec) {
            throw error(ec, "remove_all_watches", path.to_string());
        }
    }
#endif // ZOOKEEPER_CPP_HAS_EXCEPTIONS
#endif // THREADED

private:
    session(zhandle_t *zh, detail::session_core *st) noexcept : zh_(zh), state_(st) {}

    static connect_options make_options(std::chrono::milliseconds recv_timeout,
                                        watcher_callback watcher,
                                        const client_id &previous_session,
                                        init_flags flags,
                                        log_callback_fn log_callback) noexcept {
        connect_options opts;
        opts.recv_timeout = recv_timeout;
        opts.watcher = std::move(watcher);
        opts.previous_session = previous_session;
        opts.flags = flags;
        opts.log_callback = log_callback;
        return opts;
    }

#ifdef THREADED
    // Shared implementation for `create()` and `create_ttl()` (`ttl_ms == -1` for non-TTL modes).
    std::string create_impl(string_arg path,
                            data_view data,
                            const std::vector<acl> &acls,
                            int c_mode,
                            std::int64_t ttl_ms,
                            std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return std::string();
        }
        if (!path.valid() || !data.valid() ||
            path.size() > static_cast<std::size_t>(INT_MAX) - 64) {
            ec = make_error_code(error_code::bad_arguments);
            return std::string();
        }
        detail::acl_vector_storage acl_storage;
        std::string created;
        ZOOKEEPER_CPP_TRY
            if (!acl_storage.build(acls)) {
                ec = make_error_code(error_code::bad_arguments);
                return std::string();
            }
            // Preallocate the output path buffer with 64 extra bytes for sequential suffixes so
            // a committed create cannot fail due to post-commit OOM or truncate the path.
            created.assign(path.size() + 64, '\0');
        ZOOKEEPER_CPP_CATCH(
            ec = make_error_code(error_code::system_error);
            return std::string();
        )
        const int rc = zoo_create_ttl(
            zh,
            path.c_str(),
            data.data(),
            data.c_length(),
            &acl_storage.vector,
            c_mode,
            ttl_ms,
            &created[0],
            static_cast<int>(created.size()));
        ec = detail_shared::make_rc_error_code(rc);
        if (rc != ZOK) {
            return std::string();
        }
        created.resize(std::strlen(created.c_str()));
        return created;
    }
#endif // THREADED

    // Shared implementation for `async_create()` and `async_create_ttl()` (`ttl_ms == -1` for
    // non-TTL modes).
    void async_create_impl(string_arg path,
                           data_view data,
                           const std::vector<acl> &acls,
                           int c_mode,
                           std::int64_t ttl_ms,
                           string_callback cb,
                           std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return;
        }
        if (!path.valid() || !data.valid()) {
            ec = make_error_code(error_code::bad_arguments);
            return;
        }
        detail::acl_vector_storage acl_storage;
        ZOOKEEPER_CPP_TRY
            if (!acl_storage.build(acls)) {
                ec = make_error_code(error_code::bad_arguments);
                return;
            }
        ZOOKEEPER_CPP_CATCH(
            ec = make_error_code(error_code::system_error);
            return;
        )
        allocate_and_submit(st, std::move(cb), [&](void *cctx) noexcept {
            return zoo_acreate_ttl(zh,
                                   path.c_str(),
                                   data.data(),
                                   data.c_length(),
                                   &acl_storage.vector,
                                   c_mode,
                                   ttl_ms,
                                   &detail::ZOOKEEPER_CPP_C_NAME(string_completion_trampoline),
                                   cctx);
        }, ec);
    }

#if ZOOKEEPER_CPP_HAS_EXCEPTIONS
    // Raises `zookeeper::error` for a failed connect factory, capturing `os_errno` if nonzero.
    [[noreturn]] static void throw_connect_error(const std::error_code &ec,
                                                 const char *operation,
                                                 const string_arg &hosts,
                                                 int os_errno) {
        throw error(ec,
                    operation,
                    hosts.to_string(),
                    os_errno != 0 ? std::error_code(os_errno, std::generic_category())
                                  : std::error_code());
    }
#endif

    // Reject out-of-range timeouts (C accepts `int` ms) and unknown flag bits that C ignores.
    static bool options_valid(const connect_options &options) noexcept {
        const int known_flags =
            static_cast<int>(init_flags::readonly | init_flags::no_log_client_env);
        return options.recv_timeout.count() > 0 && options.recv_timeout.count() <= INT_MAX &&
               (static_cast<int>(options.flags) & ~known_flags) == 0;
    }

    // Allocates `session_core` and installs the initial session watcher (nullptr on OOM).
    static detail::session_core *make_core(const connect_options &options,
                                           std::error_code &ec) noexcept {
        detail::session_core *st = nullptr;
        ZOOKEEPER_CPP_TRY
            st = new detail::session_core();
            if (options.watcher) {
                st->session_watcher = std::make_shared<watcher_callback>(options.watcher);
            }
            return st;
        ZOOKEEPER_CPP_CATCH(
            delete st;
            ec = make_error_code(error_code::system_error);
            return nullptr;
        )
#if !ZOOKEEPER_CPP_HAS_EXCEPTIONS
        (void)ec;
#endif
    }

    // Converts `options.previous_session` to `clientid_t`, or nullptr for a new session.
    static const clientid_t *previous_session_ptr(const connect_options &options,
                                                  clientid_t &storage) noexcept {
        if (options.previous_session.empty()) {
            return nullptr;
        }
        storage = options.previous_session.to_c();
        return &storage;
    }

    // Finalizes a `zookeeper_init*()` call, freeing `st` and preserving C's `errno` on failure.
    static session finish_connect(zhandle_t *zh,
                                  detail::session_core *st,
                                  int init_errno,
                                  std::error_code &ec) noexcept {
        if (zh == nullptr) {
            delete st;
            ec = detail::init_error_from_errno(init_errno);
            errno = init_errno;
            return session();
        }
        ec = make_error_code(error_code::ok);
        return session(zh, st);
    }

    // Retires the live watch for `handle`, returning nullptr if already fired/removed/foreign.
    // Transfers the callable to `released` so the caller can destroy it as its final step.
    static detail::watch_context *take_watch_out_of_service(
        detail::session_core *st,
        const watch_handle &handle,
        std::shared_ptr<watcher_callback> &released) noexcept {
        std::lock_guard<std::mutex> lock(st->mutex);
        detail::watch_context *wctx =
            st->find_watch_locked(detail_shared::watch_handle_access::id(handle));
        if (wctx != nullptr) {
            released = st->retire_watch_locked(wctx);
        }
        return wctx;
    }

    // Copies the path of the live watch `id` into `out`. Leaves `out` empty if the watch is gone.
    // Can throw `std::bad_alloc`. The lock guard releases the mutex if it does.
    static void copy_watch_path(detail::session_core *st, std::uint64_t id, std::string &out) {
        std::lock_guard<std::mutex> lock(st->mutex);
        const detail::watch_context *wctx = st->find_watch_locked(id);
        if (wctx != nullptr) {
            out = wctx->path;
        }
    }

    // Links `cctx` before invoking `submit` so fast MT completions find it registered. Reclaims
    // `cctx` on submission failure without invoking the callback.
    template <typename Ctx, typename SubmitFn>
    static void link_and_submit(detail::session_core *st,
                                Ctx *cctx,
                                SubmitFn submit,
                                std::error_code &ec) noexcept {
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            st->link_completion_locked(cctx);
        }
        const int rc = submit(cctx);
        // Assign `ec` before `discard_unsubmitted()` destroys user callables that may own `ec`.
        ec = detail_shared::make_rc_error_code(rc);
        if (rc != ZOK) {
            detail::discard_unsubmitted(st, cctx, nullptr);
        }
    }

    // Allocates a callback completion context and delegates to `link_and_submit()`.
    template <typename Callback, typename SubmitFn>
    static void allocate_and_submit(detail::session_core *st,
                                    Callback cb,
                                    SubmitFn submit,
                                    std::error_code &ec) noexcept {
        auto *cctx = detail::allocate_completion_context(st, cb, nullptr, false);
        if (cctx == nullptr) {
            ec = make_error_code(error_code::system_error);
            return;
        }
        link_and_submit(st, cctx, std::move(submit), ec);
    }

    // Shared implementation for watched async reads. Allocates and links both watch and
    // completion contexts before calling C, reclaiming both on submission error. The completion
    // trampoline later marks the watch armed or frees it.
    template <typename Callback, typename SubmitFn>
    watch_handle async_watched_op_impl(string_arg path,
                                       watcher_callback watcher,
                                       Callback cb,
                                       bool watch_activates_on_nonode,
                                       int wtype,
                                       SubmitFn submit,
                                       std::error_code &ec) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::refuse_in_io_callback(st)) {
            ec = make_error_code(error_code::invalid_state);
            return watch_handle();
        }
        // Reject empty watchers instead of silently falling back to an unwatched read.
        if (!path.valid() || !watcher) {
            ec = make_error_code(error_code::bad_arguments);
            return watch_handle();
        }
        detail::watch_context *wctx =
            detail::allocate_watch_context(st, watcher, path.c_str(), wtype);
        if (wctx == nullptr) {
            ec = make_error_code(error_code::system_error);
            return watch_handle();
        }
        auto *cctx =
            detail::allocate_completion_context(st, cb, wctx, watch_activates_on_nonode);
        if (cctx == nullptr) {
            // Assign `ec` before deleting `wctx`. The watcher destructor may destroy the owner of
            // `ec`.
            ec = make_error_code(error_code::system_error);
            delete wctx;
            return watch_handle();
        }
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            st->link_watch_locked(wctx);
            st->link_completion_locked(cctx);
        }
        // Snapshot `watch_id` before C can arm, fire, and free `wctx`.
        const std::uint64_t watch_id = wctx->id;
        const int rc = submit(
            zh, path.c_str(), &detail::ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline), wctx, cctx);
        ec = detail_shared::make_rc_error_code(rc);
        if (rc != ZOK) {
            detail::discard_unsubmitted(st, cctx, wctx);
            return watch_handle();
        }
        return detail_shared::watch_handle_access::make(watch_id);
    }

    watch_handle async_exists_watcher_impl(string_arg path,
                                           watcher_callback watcher,
                                           stat_callback cb,
                                           std::error_code &ec) noexcept {
        return async_watched_op_impl(
            path,
            std::move(watcher),
            std::move(cb),
            true,
            ZWATCHTYPE_DATA,
            [](zhandle_t *zh, const char *p, watcher_fn wfn, void *wctx, void *cctx) noexcept {
                return zoo_awexists(
                    zh,
                    p,
                    wfn,
                    wctx,
                    &detail::ZOOKEEPER_CPP_C_NAME(stat_completion_trampoline),
                    cctx);
            },
            ec);
    }

    watch_handle async_get_watcher_impl(string_arg path,
                                        watcher_callback watcher,
                                        data_callback cb,
                                        std::error_code &ec) noexcept {
        return async_watched_op_impl(
            path,
            std::move(watcher),
            std::move(cb),
            false,
            ZWATCHTYPE_DATA,
            [](zhandle_t *zh, const char *p, watcher_fn wfn, void *wctx, void *cctx) noexcept {
                return zoo_awget(
                    zh,
                    p,
                    wfn,
                    wctx,
                    &detail::ZOOKEEPER_CPP_C_NAME(data_completion_trampoline),
                    cctx);
            },
            ec);
    }

    watch_handle async_get_children_watcher_impl(string_arg path,
                                                 watcher_callback watcher,
                                                 children_callback cb,
                                                 std::error_code &ec) noexcept {
        return async_watched_op_impl(
            path,
            std::move(watcher),
            std::move(cb),
            false,
            ZWATCHTYPE_CHILD,
            [](zhandle_t *zh, const char *p, watcher_fn wfn, void *wctx, void *cctx) noexcept {
                return zoo_awget_children(
                    zh,
                    p,
                    wfn,
                    wctx,
                    &detail::ZOOKEEPER_CPP_C_NAME(strings_completion_trampoline),
                    cctx);
            },
            ec);
    }

    watch_handle async_get_children2_watcher_impl(string_arg path,
                                                  watcher_callback watcher,
                                                  children2_callback cb,
                                                  std::error_code &ec) noexcept {
        return async_watched_op_impl(
            path,
            std::move(watcher),
            std::move(cb),
            false,
            ZWATCHTYPE_CHILD,
            [](zhandle_t *zh, const char *p, watcher_fn wfn, void *wctx, void *cctx) noexcept {
                return zoo_awget_children2(
                    zh,
                    p,
                    wfn,
                    wctx,
                    &detail::ZOOKEEPER_CPP_C_NAME(strings_stat_completion_trampoline),
                    cctx);
            },
            ec);
    }

#ifdef THREADED
    // Synchronous custom watcher reads link the watch node prior to entering C and track it by
    // watch ID afterward because C may fire and free the node as soon as it is armed.

    // Moves from `watcher` only on success, like `detail::allocate_watch_context()`.
    static detail::watch_context *link_new_watch(detail::session_core *st,
                                                 watcher_callback &watcher,
                                                 const char *path,
                                                 int wtype) noexcept {
        detail::watch_context *wctx = detail::allocate_watch_context(st, watcher, path, wtype);
        if (wctx != nullptr) {
            std::lock_guard<std::mutex> lock(st->mutex);
            st->link_watch_locked(wctx);
        }
        return wctx;
    }

    // Finalizes a synchronous watch after C returns. Looks up by ID, since an event may already
    // have freed the watch context, marks armed and populates `*out_handle`, or discards if unarmed.
    static void finish_sync_watch(detail::session_core *st,
                                  detail::watch_context *wctx,
                                  std::uint64_t watch_id,
                                  bool armed,
                                  watch_handle *out_handle) noexcept {
        if (!armed) {
            detail::discard_unsubmitted(st, nullptr, wctx);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            detail::watch_context *live = st->find_watch_locked(watch_id);
            if (live != nullptr) {
                live->armed = true;
            }
        }
        if (out_handle != nullptr) {
            *out_handle = detail_shared::watch_handle_access::make(watch_id);
        }
    }

    // Retires a watch armed during a synchronous read that subsequently failed (e.g., on resize
    // retry or reply copy), preventing an unreachable watch from firing. Called last because the
    // callable destructor may close or destroy the session.
    static void withdraw_sync_watch(detail::session_core *st,
                                    std::uint64_t watch_id,
                                    watch_handle *out_handle) noexcept {
        if (out_handle != nullptr) {
            *out_handle = watch_handle();
        }
        std::shared_ptr<watcher_callback> released;
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            detail::watch_context *live = st->find_watch_locked(watch_id);
            if (live != nullptr) {
                released = st->retire_watch_locked(live);
            }
        }
        st->wait_for_path_watcher_call(watch_id);
        released.reset();
    }

    // Translates C exists status.
    static bool exists_reply(int rc,
                             const struct Stat &c_stat,
                             znode_stat *out_stat,
                             std::error_code &ec) noexcept {
        if (rc == ZOK) {
            if (out_stat != nullptr) {
                *out_stat = znode_stat(c_stat);
            }
            ec = make_error_code(error_code::ok);
            return true;
        }
        if (rc == ZNONODE) {
            ec = make_error_code(error_code::ok);
            return false;
        }
        ec = detail_shared::make_rc_error_code(rc);
        return false;
    }

    static std::vector<std::string> children_reply(int rc,
                                                   const struct String_vector *strings,
                                                   std::error_code &ec) noexcept {
        ec = detail_shared::make_rc_error_code(rc);
        if (rc != ZOK) {
            return {};
        }
        std::vector<std::string> out;
        ZOOKEEPER_CPP_TRY
            ec = detail_shared::make_rc_error_code(detail::copy_string_vector(strings, out));
        ZOOKEEPER_CPP_CATCH(
            out.clear();
            ec = make_error_code(error_code::system_error);
        )
        return out;
    }

    static children_result children2_reply(int rc,
                                           const struct String_vector *strings,
                                           const struct Stat &c_stat,
                                           std::error_code &ec) noexcept {
        ec = detail_shared::make_rc_error_code(rc);
        if (rc != ZOK) {
            return children_result();
        }
        children_result out;
        int status = ZOK;
        ZOOKEEPER_CPP_TRY
            status = detail::copy_string_vector(strings, out.children);
        ZOOKEEPER_CPP_CATCH(
            status = ZSYSTEMERROR;
        )
        ec = detail_shared::make_rc_error_code(status);
        if (status != ZOK) {
            return children_result();
        }
        out.node_stat = znode_stat(c_stat);
        return out;
    }

    // A watched read clears its outputs before the first step that can fail. The public entry
    // points call this before they wrap the watcher, because that step can also fail. A caller
    // that reuses a handle variable then never gets the handle of an earlier watch after an error.
    static void clear_watch_outputs(watch_handle *out_handle,
                                    znode_stat *out_stat = nullptr) noexcept {
        if (out_handle != nullptr) {
            *out_handle = watch_handle();
        }
        if (out_stat != nullptr) {
            *out_stat = znode_stat();
        }
    }

    bool sync_exists_watcher_impl(string_arg path,
                                  watcher_callback watcher,
                                  std::error_code &ec,
                                  znode_stat *out_stat,
                                  watch_handle *out_handle) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return false;
        }
        if (!path.valid() || !watcher) {
            ec = make_error_code(error_code::bad_arguments);
            return false;
        }
        detail::watch_context *wctx =
            link_new_watch(st, watcher, path.c_str(), ZWATCHTYPE_DATA);
        if (wctx == nullptr) {
            ec = make_error_code(error_code::system_error);
            return false;
        }
        // Snapshot `watch_id` before C can arm, fire, and free `wctx`.
        const std::uint64_t watch_id = wctx->id;
        struct Stat c_stat{};
        const int rc = zoo_wexists(zh,
                                   path.c_str(),
                                   &detail::ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline),
                                   wctx,
                                   &c_stat);
        finish_sync_watch(st, wctx, watch_id, detail::watch_activated(rc, true), out_handle);
        return exists_reply(rc, c_stat, out_stat, ec);
    }

    get_result sync_get_watcher_impl(string_arg path,
                                     watcher_callback watcher,
                                     std::error_code &ec,
                                     std::size_t initial_buffer_size,
                                     watch_handle *out_handle) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return get_result();
        }
        if (!path.valid() || !watcher ||
            initial_buffer_size > static_cast<std::size_t>(INT_MAX)) {
            ec = make_error_code(error_code::bad_arguments);
            return get_result();
        }
        detail::watch_context *wctx =
            link_new_watch(st, watcher, path.c_str(), ZWATCHTYPE_DATA);
        if (wctx == nullptr) {
            ec = make_error_code(error_code::system_error);
            return get_result();
        }
        // Snapshot `watch_id` before C can arm, fire, and free `wctx`.
        const std::uint64_t watch_id = wctx->id;
        return sync_get_impl(
            zh, st, path.c_str(), 0, wctx, watch_id, out_handle, initial_buffer_size, ec);
    }

    std::vector<std::string> sync_get_children_watcher_impl(string_arg path,
                                                            watcher_callback watcher,
                                                            std::error_code &ec,
                                                            watch_handle *out_handle) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return {};
        }
        if (!path.valid() || !watcher) {
            ec = make_error_code(error_code::bad_arguments);
            return {};
        }
        detail::watch_context *wctx =
            link_new_watch(st, watcher, path.c_str(), ZWATCHTYPE_CHILD);
        if (wctx == nullptr) {
            ec = make_error_code(error_code::system_error);
            return {};
        }
        // Snapshot `watch_id` before C can arm, fire, and free `wctx`.
        const std::uint64_t watch_id = wctx->id;
        detail::string_vector_guard guard;
        const int rc = zoo_wget_children(zh,
                                         path.c_str(),
                                         &detail::ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline),
                                         wctx,
                                         &guard.vec);
        finish_sync_watch(st, wctx, watch_id, rc == ZOK, out_handle);
        std::vector<std::string> out = children_reply(rc, &guard.vec, ec);
        if (rc == ZOK && ec) {
            withdraw_sync_watch(st, watch_id, out_handle);
        }
        return out;
    }

    children_result sync_get_children2_watcher_impl(string_arg path,
                                                    watcher_callback watcher,
                                                    std::error_code &ec,
                                                    watch_handle *out_handle) noexcept {
        zhandle_t *zh = zh_;
        detail::session_core *st = state_;
        if (zh == nullptr || st == nullptr || detail::in_io_thread_callback_for(st)) {
            ec = make_error_code(error_code::invalid_state);
            return children_result();
        }
        if (!path.valid() || !watcher) {
            ec = make_error_code(error_code::bad_arguments);
            return children_result();
        }
        detail::watch_context *wctx =
            link_new_watch(st, watcher, path.c_str(), ZWATCHTYPE_CHILD);
        if (wctx == nullptr) {
            ec = make_error_code(error_code::system_error);
            return children_result();
        }
        // Snapshot `watch_id` before C can arm, fire, and free `wctx`.
        const std::uint64_t watch_id = wctx->id;
        detail::string_vector_guard guard;
        struct Stat c_stat{};
        const int rc = zoo_wget_children2(zh,
                                          path.c_str(),
                                          &detail::ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline),
                                          wctx,
                                          &guard.vec,
                                          &c_stat);
        finish_sync_watch(st, wctx, watch_id, rc == ZOK, out_handle);
        children_result out = children2_reply(rc, &guard.vec, c_stat, ec);
        if (rc == ZOK && ec) {
            withdraw_sync_watch(st, watch_id, out_handle);
        }
        return out;
    }

    // Shared synchronous `get()` implementation handling buffer growth and watch withdrawal if a
    // retry or reply copy fails after the initial read armed a watch.
    static get_result sync_get_impl(zhandle_t *zh,
                                    detail::session_core *st,
                                    const char *path,
                                    int bool_watch,
                                    detail::watch_context *wctx,
                                    std::uint64_t watch_id,
                                    watch_handle *out_handle,
                                    std::size_t initial_buffer_size,
                                    std::error_code &ec) noexcept {
        bool watch_armed = false;
        get_result out = sync_get_read(
            zh, st, path, bool_watch, wctx, watch_id, out_handle, initial_buffer_size, ec,
            watch_armed);
        if (watch_armed && ec) {
            withdraw_sync_watch(st, watch_id, out_handle);
        }
        return out;
    }

    static get_result sync_get_read(zhandle_t *zh,
                                    detail::session_core *st,
                                    const char *path,
                                    int bool_watch,
                                    detail::watch_context *wctx,
                                    std::uint64_t watch_id,
                                    watch_handle *out_handle,
                                    std::size_t initial_buffer_size,
                                    std::error_code &ec,
                                    bool &watch_armed) noexcept {
        // Tracks whether `finish_sync_watch()` has already claimed or freed `wctx`.
        bool watch_finished = false;
        (void)watch_finished;
        ZOOKEEPER_CPP_TRY
            std::vector<char> buf(initial_buffer_size);
            char dummy = '\0';
            int len = static_cast<int>(buf.size());
            struct Stat c_stat{};
            int rc = ZOK;

            if (wctx != nullptr) {
                rc = zoo_wget(zh,
                              path,
                              &detail::ZOOKEEPER_CPP_C_NAME(path_watcher_trampoline),
                              wctx,
                              buf.empty() ? &dummy : buf.data(),
                              &len,
                              &c_stat);
                watch_finished = true;
                watch_armed = rc == ZOK;
                finish_sync_watch(st, wctx, watch_id, watch_armed, out_handle);
            } else {
                rc = zoo_get(
                    zh,
                    path,
                    bool_watch,
                    buf.empty() ? &dummy : buf.data(),
                    &len,
                    &c_stat);
            }

            // `zoo_get()`/`zoo_wget()` truncate oversized payloads while reporting the full length
            // in `c_stat.dataLength`. Resize and retry when `len >= 0` (`len == -1` denotes absent
            // data), omitting the watcher on retries since the first call armed it.
            while (rc == ZOK && len >= 0 && c_stat.dataLength > len) {
                const std::size_t next_size = static_cast<std::size_t>(c_stat.dataLength);
                buf.resize(next_size);
                len = static_cast<int>(buf.size());
                rc = zoo_wget(
                    zh,
                    path,
                    nullptr,
                    nullptr,
                    buf.empty() ? &dummy : buf.data(),
                    &len,
                    &c_stat);
            }

            ec = detail_shared::make_rc_error_code(rc);
            if (rc != ZOK) {
                return get_result();
            }
            get_result out;
            const int status =
                detail::copy_c_payload(buf.empty() ? &dummy : buf.data(), len, out.data);
            ec = detail_shared::make_rc_error_code(status);
            if (status != ZOK) {
                return get_result();
            }
            out.node_stat = znode_stat(c_stat);
            return out;
        ZOOKEEPER_CPP_CATCH(
            if (wctx != nullptr && !watch_finished) {
                detail::discard_unsubmitted(st, nullptr, wctx);
            }
            ec = make_error_code(error_code::system_error);
            return get_result();
        )
    }
#endif // THREADED

    zhandle_t *zh_ = nullptr;
    detail::session_core *state_ = nullptr;
};

} // inline namespace ZOOKEEPER_CPP_ABI_NS
} // inline namespace v1
} // namespace zookeeper

namespace std {
/**
 * \brief Hash specialization enabling `zookeeper::watch_handle` keys in unordered containers.
 */
template <>
struct hash< ::zookeeper::v1::watch_handle > {
    std::size_t operator()(const ::zookeeper::v1::watch_handle &handle) const noexcept {
        return std::hash<std::uint64_t>()(
            ::zookeeper::v1::detail_shared::watch_handle_access::id(handle));
    }
};
} // namespace std

#undef ZOOKEEPER_CPP_TRY
#undef ZOOKEEPER_CPP_CATCH
#undef ZOOKEEPER_CPP_C_NAME
#undef ZOOKEEPER_CPP_C_PREFIX
#undef ZOOKEEPER_CPP_ABI_NS
#undef ZOOKEEPER_CPP_ABI_MODE
#undef ZOOKEEPER_CPP_ABI_REVISION
#undef ZOOKEEPER_CPP_CAT
#undef ZOOKEEPER_CPP_CAT2
#undef ZOOKEEPER_CPP_SHARED_STATE

#endif /* ZOOKEEPER_HPP_ */
