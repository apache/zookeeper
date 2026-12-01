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

//! Request submission and validation pipeline tests exercising the public [`Connection`] API.

#![allow(
    missing_docs,
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::panic,
    clippy::indexing_slicing,
    clippy::arithmetic_side_effects
)]
#![allow(clippy::disallowed_macros)]

mod common;

use common::{Tk, conn_with};
use zk_jute::rc::{ZBADARGUMENTS, ZNOWATCHER};
use zk_jute::{JBuffer, JVec};
use zk_proto::{
    Connection,
    compat::Compat,
    config::Config,
    legacy::watchers::WATCH_TYPE_DATA,
    request::{InputDefect, MultiOp, Op, PathIn, Request, Route, Stage, Submitted},
    time::Millis,
};

fn legacy() -> Connection<Tk> {
    conn_with(Config::legacy(30_000), Compat::LEGACY_C)
}

fn lp(p: &str) -> PathIn {
    PathIn::Legacy(Some(p.as_bytes().to_vec()))
}

fn req(op: Op<u32>, defect: InputDefect) -> Request<Tk> {
    Request {
        op,
        token: 7,
        route: Route::Queued,
        defect,
    }
}

/// Submits an operation expected to fail synchronously and returns its rejection stage and error
/// code.
fn fails(c: &mut Connection<Tk>, op: Op<u32>, defect: InputDefect) -> (Stage, i32) {
    match c.submit(req(op, defect), Millis(0)) {
        Err(e) => {
            assert_eq!(e.token, 7);
            (e.stage, e.code)
        }
        Ok(s) => panic!("submit passed: {s:?}"),
    }
}

fn queued(c: &mut Connection<Tk>, op: Op<u32>) -> i32 {
    match c.submit(req(op, InputDefect::default()), Millis(0)) {
        Ok(Submitted::Queued { xid }) => xid,
        Ok(Submitted::Local(_)) => panic!("local"),
        Err(e) => panic!("submit failed: {e:?}"),
    }
}

/// Mode of a persistent TTL create, `ZOO_PERSISTENT_WITH_TTL` in legacy C.
const CREATE_PERSISTENT_WITH_TTL: i32 = 5;

/// Returns a set of calls that each fail validation. The set has a NULL path, a relative path
/// and a TTL create with no TTL. It also has a multi with a bad sub-op and a local removal with
/// no watcher.
fn failing_calls() -> Vec<(Op<u32>, i32)> {
    vec![
        (
            Op::Sync {
                path: PathIn::Legacy(None),
            },
            ZBADARGUMENTS,
        ),
        (
            Op::GetData {
                path: lp("a"),
                watch: None,
            },
            ZBADARGUMENTS,
        ),
        (
            Op::Create {
                path: lp("/t"),
                data: JBuffer::Null,
                acl: JVec::Items(Vec::new()),
                mode: CREATE_PERSISTENT_WITH_TTL,
                ttl: 0,
                create2: false,
            },
            ZBADARGUMENTS,
        ),
        (
            Op::Multi {
                ops: vec![MultiOp::Check {
                    path: PathIn::Legacy(None),
                    version: 0,
                    defect: InputDefect::default(),
                }],
            },
            ZBADARGUMENTS,
        ),
        (
            Op::RemoveWatches {
                path: lp("/a"),
                wtype: WATCH_TYPE_DATA,
                watcher: None,
                local: true,
                all: true,
            },
            ZNOWATCHER,
        ),
    ]
}

/// The legacy profile uses one xid for each call, also for a call that fails validation. Legacy
/// C `get_xid` does the same in the request header initializer.
#[test]
fn legacy_failed_calls_use_an_xid() {
    let mut c = legacy();
    let calls = failing_calls();
    let n = i32::try_from(calls.len()).unwrap();
    for (op, code) in calls {
        assert_eq!(fails(&mut c, op, InputDefect::default()).1, code);
    }
    assert_eq!(queued(&mut c, Op::Sync { path: lp("/a") }), n + 1);
    assert_eq!(queued(&mut c, Op::Sync { path: lp("/b") }), n + 2);
}

/// The native profile takes an xid only for a queued request, so failed calls leave no gaps.
#[test]
fn native_failed_calls_use_no_xid() {
    let mut c = conn_with(Config::legacy(30_000), Compat::NATIVE);
    for (op, code) in failing_calls() {
        assert_eq!(fails(&mut c, op, InputDefect::default()).1, code);
    }
    assert_eq!(queued(&mut c, Op::Sync { path: lp("/a") }), 1);
    assert_eq!(queued(&mut c, Op::Sync { path: lp("/b") }), 2);
}

/// Both profiles start the request xids of a new connection at 1.
#[test]
fn first_request_xid_is_one() {
    for compat in [Compat::LEGACY_C, Compat::NATIVE] {
        let mut c = conn_with(Config::legacy(30_000), compat);
        assert_eq!(queued(&mut c, Op::Sync { path: lp("/a") }), 1);
    }
}
