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

//! Chroot prefix rules for client paths and server paths.
//!
//! This module holds reference copies of the legacy C functions `prepend_chroot` and
//! `sub_string`. It also holds the boundary-aware join and strip rules of the native client.
//!
//! The legacy C rules are as follows:
//! - Under a chroot, a client path must be absolute. A null, empty or relative path gives
//!   `ZBADARGUMENTS` before the client sends a request.
//! - The client root `/` maps to the chroot node. A sequential create of `/` sends
//!   `<chroot>/`, so the sequence node is a child of the chroot.
//! - Other client paths get the chroot prefix.
//! - The client strips the chroot from a server path only at a `/` component boundary.
//!   Thus `/app2/x` under `/app` is outside the chroot.
//! - A server path outside the chroot comes back unchanged and logs
//!   "server path %s does not include chroot path %s".
//!   The configuration node `/zookeeper/config` comes back unchanged with no log.
//!
//! The native rules use the same boundary strip. The native client rejects a sequential create
//! of `/` under a chroot, and it drops or fails server paths outside the chroot.

use std::borrow::Cow;

use super::path::{is_sequence, is_valid_path};

/// Reserved ZooKeeper cluster configuration znode path (`ZOO_CONFIG_NODE`).
pub const CONFIG_NODE: &[u8] = b"/zookeeper/config";

/// ZooKeeper error code constant indicating an invalid argument (`ZBADARGUMENTS`).
pub const ZBADARGUMENTS: i32 = -8;

/// Outcome of stripping a chroot prefix from a server-originated znode path.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Stripped<'a> {
    /// Normalized path presented to application callbacks and watchers.
    pub path: Cow<'a, [u8]>,
    /// Indicates whether the server-reported path fell outside the expected chroot namespace,
    /// prompting diagnostic logging matching C "server path %s does not include chroot path %s".
    pub mismatch: bool,
}

/// Reasons why an application path cannot be reconciled with the active chroot prefix.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum JoinError {
    /// Application path lacks a mandatory leading slash (`/`) required under active chroot.
    NotAbsolute,
    /// Combined path violates structural znode naming or character constraints.
    InvalidPath,
}

impl JoinError {
    /// Returns the corresponding ZooKeeper error code (`ZBADARGUMENTS`).
    pub fn rc(self) -> i32 {
        ZBADARGUMENTS
    }
}

/// Normalizes an optional chroot byte slice, filtering out empty slices and standalone root (`"/"`)
/// prefixes.
fn effective(chroot: Option<&[u8]>) -> Option<&[u8]> {
    chroot.filter(|c| c.len() > 1)
}

/// Evaluates whether the specified znode path targets the cluster dynamic configuration node
/// (`/zookeeper/config`).
pub fn is_config_node(path: &[u8]) -> bool {
    path == CONFIG_NODE
}

/// Reference copy of the legacy C `prepend_chroot`.
///
/// A missing chroot gives the client path unchanged. Under a chroot, a path that does not start
/// with `/` gives `None`. The client root maps to the chroot node, except for a sequential
/// create. That create keeps the slash, so the server makes a child of the chroot. This copy
/// does not filter the chroot value, so it stays byte-exact with C.
pub fn prepend_c<'a>(chroot: Option<&[u8]>, path: &'a [u8], mode: i32) -> Option<Cow<'a, [u8]>> {
    let Some(root) = chroot else {
        return Some(Cow::Borrowed(path));
    };
    if path.first() != Some(&b'/') {
        return None;
    }
    if path == b"/" && !is_sequence(mode) {
        return Some(Cow::Owned(root.to_vec()));
    }
    let mut out = Vec::with_capacity(root.len().saturating_add(path.len()));
    out.extend_from_slice(root);
    out.extend_from_slice(path);
    Some(Cow::Owned(out))
}

/// Reference copy of the legacy C `sub_string`.
///
/// The chroot matches only at a component boundary. An exact match gives `/`. Any other server
/// path comes back unchanged. It sets `mismatch` unless it is the configuration node, because
/// that node is not in the chroot namespace.
pub fn strip_c<'a>(chroot: Option<&[u8]>, server: &'a [u8]) -> Stripped<'a> {
    let Some(root) = chroot else {
        return Stripped {
            path: Cow::Borrowed(server),
            mismatch: false,
        };
    };
    match server.strip_prefix(root) {
        Some([]) => Stripped {
            path: Cow::Borrowed(b"/"),
            mismatch: false,
        },
        Some(rest) if rest.first() == Some(&b'/') => Stripped {
            path: Cow::Borrowed(rest),
            mismatch: false,
        },
        _ => Stripped {
            path: Cow::Borrowed(server),
            mismatch: !is_config_node(server),
        },
    }
}

/// Joins a client path with the chroot under the legacy C rules.
///
/// The join follows `prepend_chroot`, and the result must pass the legacy `isValidPath` check.
/// A chroot of `/` is the same as no chroot, as in legacy C.
pub fn join_legacy<'a>(
    chroot: Option<&[u8]>,
    path: &'a [u8],
    mode: i32,
) -> Result<Cow<'a, [u8]>, JoinError> {
    let joined = match effective(chroot) {
        None => Cow::Borrowed(path),
        Some(root) => prepend_c(Some(root), path, mode).ok_or(JoinError::NotAbsolute)?,
    };
    if is_valid_path(&joined, mode) {
        Ok(joined)
    } else {
        Err(JoinError::InvalidPath)
    }
}

/// Prepends the chroot prefix to a validated path along strict path component boundaries.
///
/// Designed for modern native drivers. Assumes `path` has already undergone canonical
/// validation and starts with an absolute root slash.
pub fn join_component<'a>(chroot: Option<&str>, path: &'a str) -> Cow<'a, str> {
    match chroot.filter(|c| c.len() > 1) {
        None => Cow::Borrowed(path),
        Some(root) if path == "/" => Cow::Owned(root.to_owned()),
        Some(root) => {
            let mut out = String::with_capacity(root.len().saturating_add(path.len()));
            out.push_str(root);
            out.push_str(path);
            Cow::Owned(out)
        }
    }
}

/// Determines the byte length of the chroot prefix if `server` resides strictly within the chroot
/// boundary.
fn boundary_prefix(root: &[u8], server: &[u8]) -> Option<usize> {
    let rest = server.strip_prefix(root)?;
    if rest.is_empty() || rest.first() == Some(&b'/') {
        Some(root.len())
    } else {
        None
    }
}

/// Strips the chroot prefix from a server path strictly along component boundaries.
///
/// Returns `"/"` if the path matches the chroot exactly. If the path does not reside within
/// the chroot namespace, the raw path is returned with `mismatch` flagged.
pub fn strip<'a>(chroot: Option<&[u8]>, server: &'a [u8]) -> Stripped<'a> {
    let Some(root) = effective(chroot) else {
        return Stripped {
            path: Cow::Borrowed(server),
            mismatch: false,
        };
    };
    match boundary_prefix(root, server) {
        None => Stripped {
            path: Cow::Borrowed(server),
            mismatch: true,
        },
        Some(n) => match server.get(n..) {
            Some([]) | None => Stripped {
                path: Cow::Borrowed(b"/"),
                mismatch: false,
            },
            Some(rest) => Stripped {
                path: Cow::Borrowed(rest),
                mismatch: false,
            },
        },
    }
}

/// Strips the chroot prefix from a UTF-8 string path along component boundaries for native client
/// consumption.
pub fn strip_str<'a>(chroot: Option<&str>, server: &'a str) -> (&'a str, bool) {
    let Some(root) = chroot.filter(|c| c.len() > 1) else {
        return (server, false);
    };
    match boundary_prefix(root.as_bytes(), server.as_bytes()) {
        None => (server, true),
        // The prefix terminates at a '/' boundary or string termination, guaranteeing valid UTF-8
        // character boundaries.
        Some(n) => match server.get(n..) {
            Some("") | None => ("/", false),
            Some(rest) => (rest, false),
        },
    }
}
