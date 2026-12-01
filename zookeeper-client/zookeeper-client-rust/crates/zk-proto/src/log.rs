// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

//! Structured diagnostic logging framework and historical C log site metadata.
//!
//! To maintain absolute decoupling from string formatting, I/O streams, and logging runtimes,
//! the protocol engine emits structured [`LogRecord`] instances referencing static [`LogSite`]
//! descriptors with strongly typed arguments. Legacy C client shims format these events
//! using exact printf specifiers, while native drivers ingest them directly into structured
//! diagnostic logging frameworks (such as `tracing`).
//!
//! Each log site captures historical source metadata (file, enclosing function, source line,
//! and C format template). Line numbers for `LOG_*` macros reference invocation locations, while
//! `handle_socket_error_msg` sites capture the corresponding `__LINE__` expansion point.

use std::net::SocketAddr;

use zk_jute::JString;

use crate::hooks::LogFilter;

/// Diagnostic log severity levels conforming to legacy C client definitions (`ZOO_LOG_LEVEL_*`).
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum LogLevel {
    /// Severe runtime errors and unrecoverable protocol failures (`ZOO_LOG_LEVEL_ERROR`).
    Error = 1,
    /// Non-fatal conditions, network retry backoffs, and protocol timeouts (`ZOO_LOG_LEVEL_WARN`).
    Warn = 2,
    /// High-level session lifecycle transitions and connection state updates
    /// (`ZOO_LOG_LEVEL_INFO`).
    Info = 3,
    /// Verbose protocol frame exchange details, ping intervals, and watcher notifications
    /// (`ZOO_LOG_LEVEL_DEBUG`).
    Debug = 4,
}

impl LogLevel {
    /// Returns the corresponding legacy C integer representation for this severity level.
    #[must_use]
    pub const fn code(self) -> i32 {
        match self {
            Self::Error => 1,
            Self::Warn => 2,
            Self::Info => 3,
            Self::Debug => 4,
        }
    }
}

/// Typed argument payload associated with a structured log record.
///
/// Enables external shims to render diagnostic messages using exact printf conversions without
/// string allocations in the core.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum LogArg {
    /// Signed 64-bit integer mapped to printf `%d`, `%x`, or `%#x`.
    I64(i64),
    /// Unsigned 64-bit integer mapped to printf `%u`.
    U64(u64),
    /// Hexadecimal 64-bit identifier (such as a session ID) mapped to printf `%#llx`.
    Ptr(u64),
    /// String argument mapped to printf `%s`, where `JString::Null` renders as `(null)`.
    Str(JString),
    /// Network socket address mapped to printf `%s` matching `zoo_get_current_server`.
    Endpoint(Option<SocketAddr>),
    /// System error description string mapped from an operating system errno value.
    ErrnoStr(i32),
    /// Address resolution error description string mapped from `getaddrinfo` return codes.
    GaiStr {
        /// Return code returned by `getaddrinfo`.
        gai_rc: i32,
        /// Operating system errno associated with the resolution failure.
        errno: i32,
    },
}

/// Static compilation metadata associated with a historical C log emission site.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct SiteInfo {
    /// Symbolic variant identifier.
    pub name: &'static str,
    /// Diagnostic severity level of the log site.
    pub level: LogLevel,
    /// Originating C source file path in the ZooKeeper codebase.
    pub file: &'static str,
    /// Originating C function name as captured by `__func__`.
    pub func: &'static str,
    /// Line number in the legacy C source file.
    pub line: u32,
    /// Historical printf format string template.
    pub format: &'static str,
}

macro_rules! log_sites {
    ($( $name:ident => ($level:ident, $file:literal, $func:literal, $line:literal, $fmt:literal); )*) => {
        /// Enumeration of historical C client logging locations and their associated format
        /// specifiers.
        #[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
        #[non_exhaustive]
        pub enum LogSite {
            $(
                #[doc = concat!("`", $fmt, "`")]
                $name,
            )*
        }

        impl LogSite {
            /// Exhaustive slice of all defined log emission sites in declaration order.
            pub const ALL: &'static [Self] = &[$(Self::$name,)*];

            /// Retrieves the static source location and format metadata for this log site.
            #[must_use]
            pub const fn info(self) -> SiteInfo {
                match self {
                    $(
                        Self::$name => SiteInfo {
                            name: stringify!($name),
                            level: LogLevel::$level,
                            file: $file,
                            func: $func,
                            line: $line,
                            format: $fmt,
                        },
                    )*
                }
            }
        }
    };
}

log_sites! {
    ResolveNoPort => (Error, "zookeeper.c", "resolve_hosts", 868, "no port in %s");
    ResolveBadPort => (Error, "zookeeper.c", "resolve_hosts", 877, "invalid port in %s");
    ResolveWin32 => (Error, "zookeeper.c", "resolve_hosts", 975, "Win32 message: %s\n");
    ResolveGai => (Error, "zookeeper.c", "resolve_hosts", 977, "getaddrinfo: %s\n");
    ResolveGaiErrno => (Error, "zookeeper.c", "resolve_hosts", 979, "getaddrinfo: %s\n");
    ResolveSkipFamily => (Warn, "zookeeper.c", "resolve_hosts", 1008, "skipping unknown address family %x for %s");
    SetServersEmpty => (Error, "zookeeper.c", "zoo_set_servers", 1548, "New server list cannot be empty");
    ResolveDelayInvalid => (Error, "zookeeper.c", "zoo_set_servers_resolution_delay", 1573, "Resolution delay cannot be %d");
    ReconfigOld => (Debug, "zookeeper.c", "get_next_server_in_reconfig", 1607, "[OLD] count=%d capacity=%d next=%d hasnext=%d");
    ReconfigNew => (Debug, "zookeeper.c", "get_next_server_in_reconfig", 1610, "[NEW] count=%d capacity=%d next=%d hasnext=%d");
    ReconfigUseNew => (Debug, "zookeeper.c", "get_next_server_in_reconfig", 1621, "Using next from NEW=%s");
    ReconfigUseOld => (Debug, "zookeeper.c", "get_next_server_in_reconfig", 1628, "Using next from OLD=%s");
    ReconfigNone => (Debug, "zookeeper.c", "get_next_server_in_reconfig", 1632, "Failed to find either new or old");
    ChrootMismatch => (Error, "zookeeper.c", "sub_string", 1775, "server path %s does not include chroot path %s");
    CleanupSessionState => (Debug, "zookeeper.c", "cleanup", 2147, "Calling a watcher for a ZOO_SESSION_EVENT and the state=%s");
    CleanupSessionConnecting => (Debug, "zookeeper.c", "cleanup", 2151, "Calling a watcher for a ZOO_SESSION_EVENT and the state=CONNECTING_STATE");
    CleanupPrevious => (Debug, "zookeeper.c", "cleanup", 2156, "Previous connection=%s delay=%d");
    AuthReplyUnmatched => (Warn, "zookeeper.c", "auth_completion_func", 2210, "Ignoring an authentication reply (rc=%d) that has no pending request");
    AuthSchemeFailed => (Error, "zookeeper.c", "auth_completion_func", 2221, "Authentication scheme %s failed. Connection closed.");
    AuthSchemeSucceeded => (Info, "zookeeper.c", "auth_completion_func", 2225, "Authentication scheme %s succeeded");
    SendAllAuth => (Debug, "zookeeper.c", "send_auth_info", 2352, "Sending all auth info request to %s");
    AddAuthSend => (Debug, "zookeeper.c", "zoo_add_auth", 5567, "Sending auth info request to %s");
    SendSetWatches => (Debug, "zookeeper.c", "send_set_watches", 2401, "Sending set watches request to %s");
    SockHandshakeSend => (Error, "zookeeper.c", "prime_connection", 2496, "Socket %s zk retcode=%d, errno=%d(%s): failed to send a handshake packet: %s");
    TcpNoDelay => (Warn, "zookeeper.c", "zookeeper_set_sock_nodelay", 2675, "Unable to set TCP_NODELAY, latency may be effected");
    ZkConnect => (Debug, "zookeeper.c", "zookeeper_connect", 2697, "[zk] connect()\n");
    DeadlineExceeded => (Warn, "zookeeper.c", "zookeeper_interest", 2749, "Exceeded deadline by %dms");
    DelayingConnection => (Warn, "zookeeper.c", "zookeeper_interest", 2779, "Delaying connection after exhaustively trying all servers [%s]");
    SockSocketFailed => (Error, "zookeeper.c", "zookeeper_interest", 2792, "Socket %s zk retcode=%d, errno=%d(%s): socket() call failed");
    SockConnectFailed => (Error, "zookeeper.c", "zookeeper_interest", 2816, "Socket %s zk retcode=%d, errno=%d(%s): connect() call failed");
    InitiatedConnection => (Info, "zookeeper.c", "zookeeper_interest", 2837, "Initiated connection to server %s");
    SockTimedOut => (Error, "zookeeper.c", "zookeeper_interest", 2867, "Socket %s zk retcode=%d, errno=%d(%s): connection to %s timed out (exceeded timeout by %dms)");
    PingSendFailed => (Error, "zookeeper.c", "zookeeper_interest", 2882, "failed to send PING request (zk retcode=%d)");
    RwServerFound => (Info, "zookeeper.c", "zookeeper_interest", 2902, "r/w server found at %s");
    TlsContextNew => (Error, "zookeeper.c", "init_ssl_for_socket", 2975, "error creating ssl context");
    SockTlsContextNew => (Error, "zookeeper.c", "init_ssl_for_socket", 2977, "Socket %s zk retcode=%d, errno=%d(%s): error creating ssl context");
    TlsCaFile => (Error, "zookeeper.c", "init_ssl_for_socket", 2989, "Failed to load CA file %s");
    TlsDefaultVerifyPaths => (Error, "zookeeper.c", "init_ssl_for_socket", 2996, "Call to SSL_CTX_set_default_verify_paths failed");
    TlsClientCertChain => (Error, "zookeeper.c", "init_ssl_for_socket", 3006, "Failed to load client certificate chain from %s");
    TlsClientKey => (Error, "zookeeper.c", "init_ssl_for_socket", 3015, "Failed to load client private key from %s");
    TlsCheckPrivateKey => (Error, "zookeeper.c", "init_ssl_for_socket", 3023, "SSL_CTX_check_private_key failed");
    SockTlsConnectionNew => (Error, "zookeeper.c", "init_ssl_for_socket", 3036, "Socket %s zk retcode=%d, errno=%d(%s): error creating ssl context");
    TlsConnectionNew => (Error, "zookeeper.c", "init_ssl_for_socket", 3038, "error creating ssl context");
    SockTlsConnect => (Error, "zookeeper.c", "init_ssl_for_socket", 3067, "Socket %s zk retcode=%d, errno=%d(%s): error in ssl connect");
    TlsConnect => (Error, "zookeeper.c", "init_ssl_for_socket", 3069, "error in ssl connect");
    SockTlsConnectSelect => (Error, "zookeeper.c", "init_ssl_for_socket", 3076, "Socket %s zk retcode=%d, errno=%d(%s): error in ssl connect (after select)");
    TlsConnectSelect => (Error, "zookeeper.c", "init_ssl_for_socket", 3078, "error in ssl connect (after select)");
    SessionEstablished => (Info, "zookeeper.c", "finalize_session_establishment", 3098, "session establishment complete on server %s, sessionId=%#llx, negotiated timeout=%d %s");
    FinalizeSessionEvent => (Debug, "zookeeper.c", "finalize_session_establishment", 3108, "Calling a watcher for a ZOO_SESSION_EVENT and the state=ZOO_CONNECTED_STATE");
    SaslQueued => (Debug, "zookeeper.c", "queue_sasl_request", 3145, "SASL: Queued request len=%d rc=%d");
    SaslProcessed => (Debug, "zookeeper.c", "process_sasl_response", 3173, "SASL: Processed response len=%d rc=%d");
    SockRefusedTls => (Error, "zookeeper.c", "check_events", 3197, "Socket %s zk retcode=%d, errno=%d(%s): server refused to accept the client");
    SockRefused => (Error, "zookeeper.c", "check_events", 3217, "Socket %s zk retcode=%d, errno=%d(%s): server refused to accept the client");
    InitiatedConnectionLate => (Info, "zookeeper.c", "check_events", 3224, "initiated connection to server %s");
    SockFlushFailed => (Error, "zookeeper.c", "check_events", 3232, "Socket %s zk retcode=%d, errno=%d(%s): failed while flushing send queue");
    SockRecvFailed => (Error, "zookeeper.c", "check_events", 3243, "Socket %s zk retcode=%d, errno=%d(%s): failed while receiving a server response");
    SockSessionExpired => (Error, "zookeeper.c", "check_events", 3280, "Socket %s zk retcode=%d, errno=%d(%s): sessionId=%#llx has expired.");
    MultiMoreResults => (Error, "zookeeper.c", "deserialize_multi", 3453, "Multi reply xid=%#x has more results than operations");
    MultiFewerResults => (Error, "zookeeper.c", "deserialize_multi", 3482, "Multi reply xid=%#x has fewer results than operations");
    CompletionData => (Debug, "zookeeper.c", "deserialize_response", 3495, "Calling COMPLETION_DATA for xid=%#x failed=%d rc=%d");
    CompletionStat => (Debug, "zookeeper.c", "deserialize_response", 3508, "Calling COMPLETION_STAT for xid=%#x failed=%d rc=%d");
    CompletionStringList => (Debug, "zookeeper.c", "deserialize_response", 3520, "Calling COMPLETION_STRINGLIST for xid=%#x failed=%d rc=%d");
    CompletionStringListStat => (Debug, "zookeeper.c", "deserialize_response", 3532, "Calling COMPLETION_STRINGLIST_STAT for xid=%#x failed=%d rc=%d");
    CompletionString => (Debug, "zookeeper.c", "deserialize_response", 3544, "Calling COMPLETION_STRING for xid=%#x failed=%d, rc=%d");
    CompletionStringStat => (Debug, "zookeeper.c", "deserialize_response", 3560, "Calling COMPLETION_STRING_STAT for xid=%#x failed=%d, rc=%d");
    CompletionAclList => (Debug, "zookeeper.c", "deserialize_response", 3575, "Calling COMPLETION_ACLLIST for xid=%#x failed=%d rc=%d");
    CompletionVoid => (Debug, "zookeeper.c", "deserialize_response", 3587, "Calling COMPLETION_VOID for xid=%#x failed=%d rc=%d");
    CompletionMulti => (Debug, "zookeeper.c", "deserialize_response", 3593, "Calling COMPLETION_MULTI for xid=%#x failed=%d rc=%d");
    CompletionUnsupported => (Debug, "zookeeper.c", "deserialize_response", 3604, "Unsupported completion type=%d");
    CallingWatcher => (Debug, "zookeeper.c", "process_completions", 3628, "Calling a watcher for node [%s], type = %d event=%s");
    ResponseLatency => (Debug, "zookeeper.c", "checkResponseLatency", 3677, "The following server response has spent at least %dms sitting in the client socket recv buffer");
    PingResponse => (Debug, "zookeeper.c", "zookeeper_process", 3711, "Got ping response in %d ms");
    ProcessingWatcherEvent => (Debug, "zookeeper.c", "zookeeper_process", 3719, "Processing WATCHER_EVENT");
    ProcessingSetWatches => (Debug, "zookeeper.c", "zookeeper_process", 3735, "Processing SET_WATCHES");
    ProcessingAuth => (Debug, "zookeeper.c", "zookeeper_process", 3738, "Processing AUTH_XID");
    ClearedByClose => (Debug, "zookeeper.c", "zookeeper_process", 3758, "Completion queue has been cleared by zookeeper_close()");
    UnexpectedResponse => (Debug, "zookeeper.c", "zookeeper_process", 3766, "Processing unexpected or out-of-order response!");
    SockUnexpectedXid => (Error, "zookeeper.c", "zookeeper_process", 3775, "Socket %s zk retcode=%d, errno=%d(%s): unexpected server response: expected %#x, but received %#x");
    QueueingAsync => (Debug, "zookeeper.c", "zookeeper_process", 3790, "Queueing asynchronous response");
    CloseWaitTimeout => (Warn, "zookeeper.c", "wait_for_session_to_be_closed", 4140, "Timed out (%dms) during waiting for server's reply after sending a close request, sessionId=%#llx\n");
    CloseWaitError => (Warn, "zookeeper.c", "wait_for_session_to_be_closed", 4143, "System error (%d) happened while waiting for server's reply, sessionId=%#llx\n");
    Closing => (Info, "zookeeper.c", "zookeeper_close", 4186, "Closing zookeeper sessionId=%#llx to %s\n");
    CloseError => (Debug, "zookeeper.c", "zookeeper_close", 4194, "Error during closing zookeeper session, sessionId=%#llx to %s (error: %d)\n");
    Freeing => (Info, "zookeeper.c", "zookeeper_close", 4209, "Freeing zookeeper resources for sessionId=%#llx\n");
    SendGetData => (Debug, "zookeeper.c", "zoo_awget", 4362, "Sending request xid=%#x for path [%s] to %s");
    SendGetConfig => (Debug, "zookeeper.c", "zoo_awgetconfig", 4409, "Sending request xid=%#x for path [%s] to %s");
    SendReconfig => (Debug, "zookeeper.c", "zoo_areconfig", 4446, "Sending Reconfig request xid=%#x to %s");
    SendSetData => (Debug, "zookeeper.c", "zoo_aset", 4490, "Sending request xid=%#x for path [%s] to %s");
    SendCreate => (Debug, "zookeeper.c", "zoo_acreate_ttl", 4617, "Sending request xid=%#x for path [%s] to %s");
    SendCreate2 => (Debug, "zookeeper.c", "zoo_acreate2_ttl", 4684, "Sending request xid=%#x for path [%s] to %s");
    SendDelete => (Debug, "zookeeper.c", "zoo_adelete", 4724, "Sending request xid=%#x for path [%s] to %s");
    SendExists => (Debug, "zookeeper.c", "zoo_awexists", 4763, "Sending request xid=%#x for path [%s] to %s");
    SendGetChildren => (Debug, "zookeeper.c", "zoo_awget_children_", 4796, "Sending request xid=%#x for path [%s] to %s");
    SendGetChildren2 => (Debug, "zookeeper.c", "zoo_awget_children2_", 4844, "Sending request xid=%#x for path [%s] to %s");
    SendSync => (Debug, "zookeeper.c", "zoo_async", 4887, "Sending request xid=%#x for path [%s] to %s");
    SendGetAcl => (Debug, "zookeeper.c", "zoo_aget_acl", 4917, "Sending request xid=%#x for path [%s] to %s");
    SendSetAcl => (Debug, "zookeeper.c", "zoo_aset_acl", 4948, "Sending request xid=%#x for path [%s] to %s");
    MultiUnimplemented => (Error, "zookeeper.c", "zoo_amulti", 5124, "Unimplemented sub-op type=%d in multi-op");
    SendMulti => (Debug, "zookeeper.c", "zoo_amulti", 5157, "Sending multi request xid=%#x with %d subrequests to %s");
    SendRemoveWatches => (Debug, "zookeeper.c", "aremove_watches", 5269, "Sending request xid=%#x for path [%s] to %s");
    SyncCompletion => (Debug, "zookeeper.c", "process_sync_completion", 5647, "Processing sync_completion with type=%d xid=%#x rc=%d");
    SyncUnsupported => (Debug, "zookeeper.c", "process_sync_completion", 5763, "Unsupported completion type=%d");
    SaslFailed => (Error, "zk_sasl.c", "_zsasl_fail", 151, "SASL authentication failed. rc=%d");
    SaslGetsockname => (Error, "zk_sasl.c", "zoo_sasl_connect", 224, "getsockname");
    SaslGetpeername => (Error, "zk_sasl.c", "zoo_sasl_connect", 236, "getpeername");
    SaslStartError => (Error, "zk_sasl.c", "zoo_sasl_client_start", 287, "Starting SASL negotiation: %s %s");
    SaslStart => (Debug, "zk_sasl.c", "zoo_sasl_client_start", 294, "SASL start sr:%d mech:%s client_data_len:%d");
    SaslRefuseReauth => (Debug, "zk_sasl.c", "zoo_sasl_client_start", 316, "SASL start %s: refusing reauthenticate");
    SaslServerData => (Debug, "zk_sasl.c", "zoo_sasl_client_step", 358, "SASL intermediate server_data_len:%d");
    SaslIntermediate => (Debug, "zk_sasl.c", "zoo_sasl_client_step", 371, "SASL intermediate sr:%d client_data_len:%d");
    SaslStepError => (Error, "zk_sasl.c", "zoo_sasl_client_step", 376, "During SASL negotiation: %s %s");
    WatcherOom => (Error, "zk_hashtable.c", "do_insert_watcher_object", 198, "Out of memory: dropped the watcher for path %s");
    PipeFailed => (Error, "mt_adaptor.c", "adaptor_init", 245, "Can't make a pipe %d");
}

impl LogSite {
    /// Returns the diagnostic severity level associated with this logging site.
    #[must_use]
    pub const fn level(self) -> LogLevel {
        self.info().level
    }
}

/// Structured diagnostic log event emitted by the protocol state engine.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LogRecord {
    /// Symbolic identifier indicating the originating log site.
    pub site: LogSite,
    /// Diagnostic severity level inherited from the log site.
    pub level: LogLevel,
    /// Positional argument parameters conforming to the site's printf format specifier.
    pub args: Vec<LogArg>,
}

/// Internal connection logger responsible for filtering and creating structured log events.
///
/// Encapsulates the active [`LogFilter`]. Argument construction closures are evaluated
/// strictly when the corresponding log severity level is enabled by the filter.
pub(crate) struct Logger {
    filter: Box<dyn LogFilter>,
}

impl Logger {
    /// Constructs a logger instance utilizing the specified severity filter.
    pub(crate) fn new(filter: Box<dyn LogFilter>) -> Self {
        Self { filter }
    }

    /// Evaluates whether the logger's filter permits emission for the specified log site.
    pub(crate) fn enabled(&self, site: LogSite) -> bool {
        self.filter.enabled(site.level())
    }

    /// Constructs a structured log record if the target site's severity level is enabled.
    ///
    /// The argument generation closure `args` is skipped entirely when the level is disabled.
    pub(crate) fn record<F>(&self, site: LogSite, args: F) -> Option<LogRecord>
    where
        F: FnOnce() -> Vec<LogArg>,
    {
        if self.enabled(site) {
            Some(LogRecord {
                site,
                level: site.level(),
                args: args(),
            })
        } else {
            None
        }
    }
}

impl core::fmt::Debug for Logger {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.write_str("Logger")
    }
}

/// Wraps a raw byte slice into a structured [`LogArg::Str`] log argument.
#[must_use]
pub fn str_arg(bytes: &[u8]) -> LogArg {
    LogArg::Str(JString::Bytes(bytes.to_vec()))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::hooks::{AllLevels, NoLevels};

    #[test]
    fn filter_skips_closure() {
        let off = Logger::new(Box::new(NoLevels));
        assert!(
            off.record(LogSite::PingResponse, || -> Vec<LogArg> {
                unreachable!("args must not be built")
            })
            .is_none()
        );
        let on = Logger::new(Box::new(AllLevels));
        let r = on.record(LogSite::PingResponse, || vec![LogArg::I64(3)]);
        assert_eq!(r.map(|r| r.level), Some(LogLevel::Debug));
    }
}
