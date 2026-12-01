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

//! Authentication credential registration, wire transmission ordering, and completion dispatch
//! integration tests exercising the public [`Connection`] API.

#![allow(
    missing_docs,
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::panic,
    clippy::indexing_slicing,
    clippy::arithmetic_side_effects,
    clippy::large_stack_frames
)]
#![allow(clippy::disallowed_macros)]

mod common;

use common::{Tk, conn_with};
use zk_jute::{
    JBuffer, JString, Record,
    proto::{AuthPacket, RequestHeader},
    rc, xid,
};
use zk_proto::{
    Connection,
    action::{ConnectStart, TransportFailure},
    compat::Compat,
    config::Config,
    log::{LogArg, LogSite},
    output::{Output, Stopped},
    request::{AddAuthError, InputDefect, Op, PathIn, Request, Route},
    secret::SecretBytes,
    state::State,
    time::Millis,
};

fn conn(compat: Compat, sasl: bool) -> Connection<Tk> {
    let mut cfg = Config::legacy(30_000);
    cfg.sasl = sasl;
    conn_with(cfg, compat)
}

/// Unmarshals a framed `AuthPacket` into its transaction ID, opcode, and authentication scheme,
/// asserting that the wire length prefix and credential payload match `cred`.
fn decode_auth(bytes: &[u8], cred: &[u8]) -> (i32, i32, JString) {
    let mut r = zk_jute::Reader::new(bytes);
    let len = r.read_i32().unwrap();
    assert_eq!(usize::try_from(len).unwrap(), bytes.len() - 4);
    let hdr = RequestHeader::decode(&mut r).unwrap();
    let pkt = AuthPacket::decode(&mut r).unwrap();
    assert_eq!(pkt.r#type, 0);
    assert_eq!(pkt.auth.as_bytes(), Some(cred));
    assert_eq!(r.remaining(), 0);
    (hdr.xid, hdr.r#type, pkt.scheme)
}

fn add(c: &mut Connection<Tk>, scheme: &str, tok: u32) -> Result<(), AddAuthError<Tk>> {
    c.add_auth(
        JString::from(scheme),
        SecretBytes::from_slice(b"pw"),
        Some(tok),
        Millis(0),
    )
}

/// Observable protocol output event recorded during authentication reply verification.
#[derive(Debug, PartialEq, Eq)]
enum Ev {
    /// Emitted diagnostic log entry recording scheme authentication outcome.
    Scheme(LogSite, JString),
    /// Authentication completion delivery containing tokens, status code, and barrier flag.
    Auth(Vec<u32>, i32, bool),
    /// Thread synchronization lockpoint boundary (`Output::AuthLockpoint`).
    Lockpoint,
    /// Session state transition event carrying the integer state code.
    Session(i32),
    /// Warning for an authentication reply without a pending request, with its status code.
    Unmatched(i64),
}

/// Drains all pending connection outputs and advances across suspended synchronization barriers,
/// collecting authentication-related events.
fn run(c: &mut Connection<Tk>) -> Vec<Ev> {
    let mut evs = Vec::new();
    loop {
        if let Some(o) = c.poll_output() {
            match o {
                Output::Log(r)
                    if matches!(
                        r.site,
                        LogSite::AuthSchemeSucceeded | LogSite::AuthSchemeFailed
                    ) =>
                {
                    let scheme = match r.args.as_slice() {
                        [LogArg::Str(s)] => s.clone(),
                        a => panic!("unexpected args {a:?}"),
                    };
                    evs.push(Ev::Scheme(r.site, scheme));
                }
                Output::Log(r) if r.site == LogSite::AuthReplyUnmatched => {
                    let err = match r.args.as_slice() {
                        [LogArg::I64(e)] => *e,
                        a => panic!("unexpected args {a:?}"),
                    };
                    evs.push(Ev::Unmatched(err));
                }
                Output::Auth {
                    tokens,
                    rc,
                    barrier,
                } => evs.push(Ev::Auth(tokens, rc, barrier)),
                Output::AuthLockpoint => evs.push(Ev::Lockpoint),
                Output::Session { state, .. } => evs.push(Ev::Session(state.code())),
                _ => {}
            }
            continue;
        }
        match c.take_stopped() {
            Some(s) => c.resume(s, Millis(0)),
            None => break,
        }
    }
    evs
}

fn ok(scheme: &str) -> Ev {
    Ev::Scheme(LogSite::AuthSchemeSucceeded, JString::from(scheme))
}

fn failed(scheme: &str) -> Ev {
    Ev::Scheme(LogSite::AuthSchemeFailed, JString::from(scheme))
}

/// Polls up to `max` outbound bytes from the transmit queue, acknowledges transmission, and
/// returns the serialized wire bytes.
fn send_some(c: &mut Connection<Tk>, max: usize) -> Vec<u8> {
    let mut out = Vec::new();
    let n = c.poll_transmit(&mut out, max);
    c.handle_transmitted(n, Millis(0));
    out
}

/// Partitions a serialized byte stream into individual length-prefixed frames, extracting the
/// authentication scheme for `AUTH` packets and yielding `None` for standard request frames.
fn wire(bytes: &[u8]) -> Vec<Option<Vec<u8>>> {
    let mut frames = Vec::new();
    let mut rest = bytes;
    while !rest.is_empty() {
        let len = i32::from_be_bytes(rest[..4].try_into().unwrap());
        let (frame, tail) = rest.split_at(4 + usize::try_from(len).unwrap());
        let auth = frame[4..8] == xid::AUTH.to_be_bytes();
        frames.push(auth.then(|| decode_auth(frame, b"pw").2.into_bytes().unwrap()));
        rest = tail;
    }
    frames
}

/// Drains all pending outbound bytes from `c` and decodes the resulting sequence of wire frames.
fn send(c: &mut Connection<Tk>) -> Vec<Option<Vec<u8>>> {
    wire(&send_some(c, usize::MAX))
}

fn schemes(names: &[&str]) -> Vec<Option<Vec<u8>>> {
    names.iter().map(|n| Some(n.as_bytes().to_vec())).collect()
}

/// Simulates transport establishment and flushes the initial `ConnectRequest` handshake frame.
fn connect(c: &mut Connection<Tk>) {
    c.handle_connect_started(ConnectStart::InProgress, Millis(0));
    c.handle_tcp_connected(Millis(0));
    c.handle_transport_ready(Millis(0));
    assert_eq!(send(c), vec![None]);
}

/// Injects a server `ConnectResponse` for session `0x55` and drives resulting state transitions
/// (entering the SASL negotiation phase when SASL is enabled, or running session finalization).
fn respond(c: &mut Connection<Tk>, read_only: bool) -> Vec<Ev> {
    let body = response(30_000, 0x55, read_only);
    let mut frame = i32::try_from(body.len()).unwrap().to_be_bytes().to_vec();
    frame.extend_from_slice(&body);
    assert_eq!(c.handle_read(&frame, Millis(0)).frames, 1);
    run(c)
}

/// Establishes the transport connection and completes the session handshake exchange.
fn establish(c: &mut Connection<Tk>, read_only: bool) -> Vec<Ev> {
    connect(c);
    respond(c, read_only)
}

/// Injects an inbound `AUTH` reply header carrying status code `err` and drains resulting events.
fn reply(c: &mut Connection<Tk>, err: i32) -> Vec<Ev> {
    let mut frame = 16_i32.to_be_bytes().to_vec();
    frame.extend_from_slice(&xid::AUTH.to_be_bytes());
    frame.extend_from_slice(&0_i64.to_be_bytes());
    frame.extend_from_slice(&err.to_be_bytes());
    assert_eq!(c.handle_read(&frame, Millis(0)).frames, 1);
    run(c)
}

/// Constructs a 37-byte serialized `ConnectResponse` payload.
fn response(timeout: i32, session_id: i64, read_only: bool) -> Vec<u8> {
    let mut b = Vec::new();
    b.extend_from_slice(&0i32.to_be_bytes());
    b.extend_from_slice(&timeout.to_be_bytes());
    b.extend_from_slice(&session_id.to_be_bytes());
    b.extend_from_slice(&16i32.to_be_bytes());
    b.extend_from_slice(&[0xAB; 16]);
    b.push(u8::from(read_only));
    b
}

/// Injects the `ConnectResponse` and drains outputs until the session finalization stops at
/// its authentication lockpoint. The state is then connected, but the resend is not done yet.
fn respond_to_lockpoint(c: &mut Connection<Tk>) -> Stopped {
    let body = response(30_000, 0x55, false);
    let mut frame = i32::try_from(body.len()).unwrap().to_be_bytes().to_vec();
    frame.extend_from_slice(&body);
    assert_eq!(c.handle_read(&frame, Millis(0)).frames, 1);
    let mut established = false;
    loop {
        while let Some(o) = c.poll_output() {
            if let Output::Log(r) = o {
                established |= r.site == LogSite::SessionEstablished;
            }
        }
        let stopped = c.take_stopped().unwrap();
        if established {
            assert_eq!(c.state(), State::Connected);
            return stopped;
        }
        c.resume(stopped, Millis(0));
    }
}

/// Verifies that an add before the session opens only stores the credential. The resend sends
/// it once, and its reply completes the request.
#[test]
fn an_add_before_the_connect_send_goes_out_once() {
    for compat in [Compat::LEGACY_C, Compat::NATIVE] {
        let mut c = conn(compat, false);
        c.handle_connect_started(ConnectStart::InProgress, Millis(0));
        c.handle_tcp_connected(Millis(0));
        c.handle_transport_ready(Millis(0));
        add(&mut c, "a", 1).unwrap();
        assert_eq!(send(&mut c), vec![None]);
        let _ = respond(&mut c, false);
        assert_eq!(send(&mut c), schemes(&["a"]));
        let evs = reply(&mut c, 0);
        assert!(
            evs.ends_with(&[ok("a"), Ev::Auth(vec![1], 0, false)]),
            "{evs:?}"
        );
        assert_eq!(c.state(), State::Connected);
    }
}

#[test]
fn native_failure_completes_only_the_rejected_token() {
    let mut c = conn(Compat::NATIVE, false);
    let _ = establish(&mut c, false);
    add(&mut c, "a", 1).unwrap();
    add(&mut c, "bogus", 2).unwrap();
    add(&mut c, "c", 3).unwrap();
    assert_eq!(send(&mut c), schemes(&["a", "bogus", "c"]));
    assert_eq!(reply(&mut c, 0), vec![ok("a"), Ev::Auth(vec![1], 0, false)]);
    let evs = reply(&mut c, rc::ZAUTHFAILED);
    assert_eq!(
        evs,
        vec![
            failed("bogus"),
            Ev::Auth(vec![2], rc::ZAUTHFAILED, false),
            Ev::Session(State::AuthFailed.code()),
            Ev::Auth(vec![3], rc::ZAUTHFAILED, false),
        ]
    );
    assert_eq!(c.state(), State::AuthFailed);
}

/// Verifies that each reply completes only the oldest pending request. A rejection then tears
/// down the session, and the teardown fails the later pending request.
#[test]
fn legacy_failure_completes_only_the_rejected_token() {
    let mut c = conn(Compat::LEGACY_C, false);
    let _ = establish(&mut c, false);
    add(&mut c, "a", 1).unwrap();
    add(&mut c, "bogus", 2).unwrap();
    add(&mut c, "c", 3).unwrap();
    assert_eq!(send(&mut c), schemes(&["a", "bogus", "c"]));
    assert_eq!(
        reply(&mut c, 0),
        vec![Ev::Lockpoint, ok("a"), Ev::Auth(vec![1], 0, false)]
    );
    let evs = reply(&mut c, rc::ZAUTHFAILED);
    assert_eq!(
        evs,
        vec![
            Ev::Lockpoint,
            failed("bogus"),
            Ev::Auth(vec![2], rc::ZAUTHFAILED, true),
            Ev::Session(State::AuthFailed.code()),
            Ev::Lockpoint,
            Ev::Auth(vec![3], rc::ZAUTHFAILED, true),
        ]
    );
    assert_eq!(c.state(), State::AuthFailed);
}

/// Verifies that both profiles ignore an authentication reply without a pending request. The
/// client logs a warning, keeps the session and completes no request.
#[test]
fn a_reply_without_a_request_is_ignored() {
    for compat in [Compat::LEGACY_C, Compat::NATIVE] {
        let lockpoint = compat == Compat::LEGACY_C;
        for err in [0, rc::ZAUTHFAILED] {
            let mut c = conn(compat, false);
            let _ = establish(&mut c, false);
            let mut want = Vec::new();
            if lockpoint {
                want.push(Ev::Lockpoint);
            }
            want.push(Ev::Unmatched(i64::from(err)));
            assert_eq!(reply(&mut c, err), want);
            assert_eq!(c.state(), State::Connected);
            add(&mut c, "a", 1).unwrap();
            assert_eq!(send(&mut c), schemes(&["a"]));
            let evs = reply(&mut c, 0);
            assert!(
                evs.ends_with(&[ok("a"), Ev::Auth(vec![1], 0, false)]),
                "{evs:?}"
            );
        }
    }
}

/// Verifies that stored credentials complete separately, in wire order. The legacy profile
/// resends them in reverse order, so the last stored credential goes out first.
#[test]
fn stored_credentials_complete_separately() {
    for (compat, order, first, second) in [
        (Compat::LEGACY_C, ["good", "bad"], 2, 1),
        (Compat::NATIVE, ["bad", "good"], 1, 2),
    ] {
        let mut c = conn(compat, false);
        connect(&mut c);
        add(&mut c, "bad", 1).unwrap();
        add(&mut c, "good", 2).unwrap();
        let _ = respond(&mut c, false);
        assert_eq!(send(&mut c), schemes(&order));
        let mut got = Vec::new();
        for err in [0, rc::ZAUTHFAILED] {
            for e in reply(&mut c, err) {
                if let Ev::Auth(tokens, rc, _) = e {
                    got.push((tokens, rc));
                }
            }
        }
        assert_eq!(got, vec![(vec![first], 0), (vec![second], rc::ZAUTHFAILED)]);
        assert_eq!(c.state(), State::AuthFailed);
    }
}

/// Verifies that a reconnect resend completes no request. A request without a reply before the
/// connection loss gets `ZCONNECTIONLOSS`, and its credential stays for the resend.
#[test]
fn a_reconnect_resend_completes_no_request() {
    for (compat, order) in [(Compat::LEGACY_C, ["b", "a"]), (Compat::NATIVE, ["a", "b"])] {
        let mut c = conn(compat, false);
        let _ = establish(&mut c, false);
        add(&mut c, "a", 1).unwrap();
        add(&mut c, "b", 2).unwrap();
        assert_eq!(send(&mut c), schemes(&["a", "b"]));
        let evs = reply(&mut c, 0);
        assert!(evs.contains(&Ev::Auth(vec![1], 0, false)), "{evs:?}");
        let _ = c.handle_transport_failed(TransportFailure::Eof, Millis(0));
        let evs = run(&mut c);
        let lost: Vec<_> = evs
            .iter()
            .filter_map(|e| match e {
                Ev::Auth(t, rc, _) => Some((t.clone(), *rc)),
                _ => None,
            })
            .collect();
        assert_eq!(lost, vec![(vec![2], rc::ZCONNECTIONLOSS)]);
        let _ = establish(&mut c, false);
        assert_eq!(send(&mut c), schemes(&order));
        for _ in order {
            let evs = reply(&mut c, 0);
            assert!(!evs.iter().any(|e| matches!(e, Ev::Auth(..))), "{evs:?}");
        }
        assert_eq!(c.state(), State::Connected);
    }
}

/// Collects the authentication completions of `evs` as token lists with their return codes.
fn auth_results(evs: &[Ev]) -> Vec<(Vec<u32>, i32)> {
    evs.iter()
        .filter_map(|e| match e {
            Ev::Auth(t, rc, _) => Some((t.clone(), *rc)),
            _ => None,
        })
        .collect()
}

/// Verifies that a connection loss completes the resent requests in wire order, as legacy C
/// `get_auth_completions` does. The legacy resend sends the last credential first.
#[test]
fn a_loss_after_the_resend_completes_in_wire_order() {
    for (compat, order, tokens) in [
        (Compat::LEGACY_C, ["c", "b", "a"], vec![3, 2, 1]),
        (Compat::NATIVE, ["a", "b", "c"], vec![1, 2, 3]),
    ] {
        let mut c = conn(compat, false);
        connect(&mut c);
        add(&mut c, "a", 1).unwrap();
        add(&mut c, "b", 2).unwrap();
        add(&mut c, "c", 3).unwrap();
        let _ = respond(&mut c, false);
        assert_eq!(send(&mut c), schemes(&order));
        let _ = c.handle_transport_failed(TransportFailure::Eof, Millis(0));
        assert_eq!(
            auth_results(&run(&mut c)),
            vec![(tokens, rc::ZCONNECTIONLOSS)]
        );
    }
}

/// Verifies that the teardown after a rejected resend completes the remaining requests in wire
/// order. The rejected credential goes out first in both profiles.
#[test]
fn a_rejected_resend_fails_the_rest_in_wire_order() {
    for (compat, added, rest) in [
        (Compat::LEGACY_C, ["a", "b", "bogus"], vec![2, 1]),
        (Compat::NATIVE, ["bogus", "a", "b"], vec![2, 3]),
    ] {
        let mut c = conn(compat, false);
        connect(&mut c);
        for (tok, scheme) in (1..).zip(added) {
            add(&mut c, scheme, tok).unwrap();
        }
        let _ = respond(&mut c, false);
        assert_eq!(send(&mut c)[0], Some(b"bogus".to_vec()));
        let rejected = if compat == Compat::LEGACY_C { 3 } else { 1 };
        assert_eq!(
            auth_results(&reply(&mut c, rc::ZAUTHFAILED)),
            vec![(vec![rejected], rc::ZAUTHFAILED), (rest, rc::ZAUTHFAILED)]
        );
        assert_eq!(c.state(), State::AuthFailed);
    }
}

/// Verifies that an add between the state change and the resend goes out once. The resend
/// sends the stored credential, and its reply completes the request.
#[test]
fn an_add_during_finalize_goes_out_once() {
    let mut c = conn(Compat::LEGACY_C, false);
    connect(&mut c);
    let stopped = respond_to_lockpoint(&mut c);
    add(&mut c, "a", 1).unwrap();
    c.resume(stopped, Millis(0));
    let _ = run(&mut c);
    assert_eq!(send(&mut c), schemes(&["a"]));
    assert_eq!(
        reply(&mut c, 0),
        vec![Ev::Lockpoint, ok("a"), Ev::Auth(vec![1], 0, false)]
    );
    assert_eq!(c.state(), State::Connected);
}

/// Submits a `SetData` request carrying a payload of `len` bytes.
fn queue_set(c: &mut Connection<Tk>, len: usize) {
    let req = Request {
        op: Op::SetData {
            path: PathIn::Legacy(Some(b"/a".to_vec())),
            data: JBuffer::Bytes(vec![0x5a; len]),
            version: -1,
        },
        token: 7,
        route: Route::Queued,
        defect: InputDefect::default(),
    };
    assert!(c.submit(req, Millis(0)).is_ok());
}

/// Verifies that outbound transmit buffer reallocation after copying a secret authentication frame
/// preserves contiguous wire byte ordering across subsequent request copies.
#[test]
fn secret_copies_keep_the_wire_order() {
    let mut c = conn(Compat::LEGACY_C, false);
    establish(&mut c, false);

    add(&mut c, "digest", 1).unwrap();
    queue_set(&mut c, 4096);
    let mut out = Vec::new();
    let n = c.poll_transmit(&mut out, usize::MAX);
    assert_eq!(n, out.len());
    assert_eq!(wire(&out), vec![Some(b"digest".to_vec()), None]);
    // The serialized data payload immediately precedes the trailing 4-byte version field.
    assert_eq!(out[out.len() - 4 - 4096..out.len() - 4], [0x5a; 4096]);
    c.handle_transmitted(n, Millis(0));
    out.clear();

    // Appending a subsequent frame into a buffer already holding a secret frame preserves both.
    add(&mut c, "digest", 2).unwrap();
    let first = c.poll_transmit(&mut out, usize::MAX);
    out.shrink_to_fit();
    queue_set(&mut c, 8192);
    let second = c.poll_transmit(&mut out, usize::MAX);
    assert_eq!(first + second, out.len());
    assert_eq!(wire(&out), vec![Some(b"digest".to_vec()), None]);
    assert_eq!(out[out.len() - 4 - 8192..out.len() - 4], [0x5a; 8192]);
}
