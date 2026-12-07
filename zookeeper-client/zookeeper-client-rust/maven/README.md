<!--
Licensed to the Apache Software Foundation (ASF) under one
or more contributor license agreements.  See the NOTICE file
distributed with this work for additional information
regarding copyright ownership.  The ASF licenses this file
to you under the Apache License, Version 2.0 (the
"License"); you may not use this file except in compliance
with the License.  You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
//-->

# Maven Integration for the Rust Client

The optional `zookeeper-client-rust` Maven module integrates the Cargo workspace
into the Apache ZooKeeper Maven reactor. The module is always in the reactor.
Without `-Prust`, it runs no work and needs no Rust toolchain.

Execution is delegated to `rust-module.sh` via `exec-maven-plugin`, which
propagates Maven properties through environment variables.

## Build Properties and Activation

The `full-build` profile builds the native clients. The property
`skipRust` is `true` by default and skips all executions of this module,
also the executions of its other profiles. The `rust` profile of this
module sets `skipRust` to `false`, so `-Prust` also builds the optional
Rust client. Do not use `-DskipRust=false` in place of `-Prust`. The Rust
build needs the `rust` profile of `zookeeper-jute` and the dependencies of
the `rust` profile of this module. The `rust` profile of `zookeeper-jute` generates
the Rust Jute records into `crates/zk-jute/src/generated/`. It also
runs the `RustGeneratorTest` checks of the generated code and of the
fixtures in `crates/zk-jute/tests/fixtures`. Without `-Prust`,
`zookeeper-jute` does not write into the Rust tree and does not check
the Rust fixtures. These properties configure the build.

| Property | Default | Description |
|---|---|---|
| `rust-dropin` | `yes` | `yes` builds the drop-in C client libraries; `no` builds only the crates. |
| `rust-tls` | `no` | `yes` enables TLS support in the Rust core. |
| `rust-tls-provider` | `ring` | `rustls` provider: `ring`, `aws-lc-rs`, or `aws-lc-rs-fips`. |
| `rust-target-cpu` | `auto` | `-C target-cpu` of the `zk-ffi` staticlib: `auto` follows the C compiler (`$CC` with `$CFLAGS`), `no` adds no flag, else a CPU name. |
| `rust-cargo-vendor` | empty | Absolute path to a `cargo vendor` directory for offline builds. |
| `rust-system-crates` | empty | Absolute path to system crates (updates `Cargo.lock`). |
| `c-client-openssl` | `yes` | OpenSSL configuration forwarded to the C client TLS header probe. |
| `c-client-sasl` | `yes` | Cyrus SASL configuration forwarded to the C client SASL library probe. |

`rust-cargo-vendor` and `rust-system-crates` are mutually exclusive. All Cargo
build artifacts are placed under `target/cargo` within this module.

The Maven Enforcer plugin validates `rust-dropin` during the `validate` phase of
this module (rejecting values other than `yes` or `no`).

## Maven Lifecycle Mapping

| Phase | Execution ID | Action |
|---|---|---|
| `validate` | `rust-dropin-value` | Validates `rust-dropin` via `maven-enforcer-plugin`. |
| `process-sources` | `rust-prepare` | Checks the MSRV, probes TLS/SASL, runs `cargo fetch`. |
| `compile` | `rust-build` | Builds `zk-ffi` (`capi` profile) and workspace crates (`--release`). |
| `test` | `rust-test` | Runs unit and integration tests for workspace and FFI crates. |
| `integration-test` | `rust-curator-interop` | Runs the Curator interop suite. |
| `verify` | `rust-lint` | Runs `cargo fmt --check` and `cargo clippy`. |

`rust-prepare` verifies options and the minimum supported Rust version ($\ge 1.85$),
then persists resolved feature flags,
the Rust target CPU and probe outcomes to `target/rust-build.env` (and any local crate source replacement
to `target/cargo-sources.toml`), ensuring consistent configuration across
subsequent lifecycle phases.

## Build Profiles

These profiles take effect only together with `-Prust`.

| Profile | Activation | Action |
|---|---|---|
| `cargo-test` | Default (skip via `-DskipCargoTest` or `-DskipTests`) | Runs Cargo test suites. |
| `rust-lint` | Default (skip via `-DskipRustLint`) | Runs `cargo fmt --check` and `cargo clippy`. |
| `rust-integration` | `-Prust-integration` | Executes `dev/run-curator-interop.sh`. |
| `rust-test-coverage` | `-Prust-test-coverage` | Generates `llvm-cov` reports in `target/`. |
| `rust-test-asan` | `-Prust-test-asan` | Runs test suites under nightly AddressSanitizer. |

## Live-Server and Interoperability Tests

Live-server integration tests are skipped by default during `cargo test`.
Passing `-Drust-test-port-base=PORT` enables them; the test harness launches
local ZooKeeper servers via `dev/test-server.sh` across ports `PORT..PORT+19`
(requiring `zookeeper-server` to be compiled beforehand).

The Apache Curator interoperability suite uses `-Drust-it-port-base` (default
`23400`), `-Drust-it-server-versions` (default `head`), and optional extra Maven
arguments via `-Drust-it-mvn-args`.

## Example Invocations

```sh
# The drop-in C client libraries, with TLS through ring.
mvn -Pfull-build -Prust -Drust-tls=yes install

# The link tests and the public-API suites of the drop-in libraries.
mvn -Prust -Drust-dropin-check -Drust-test-port-base=23700 \
  -DskipCargoTest -pl zookeeper-client/zookeeper-client-rust -am install

# The Rust module only. Build zookeeper-jute with -Prust and zookeeper-server first.
mvn -Prust -pl zookeeper-client/zookeeper-client-rust verify

# The real-server tests.
mvn -Prust -Drust-test-port-base=23700 \
  -pl zookeeper-client/zookeeper-client-rust verify

# An offline build from a cargo vendor directory.
mvn -Prust -Drust-cargo-vendor=/path/to/vendor \
  -pl zookeeper-client/zookeeper-client-rust verify

# The Curator interop test.
mvn -Prust -Prust-integration -DskipCargoTest \
  -pl zookeeper-client/zookeeper-client-rust verify
```

## Versions

The Cargo manifests and the lockfiles carry no ZooKeeper version. The
internal crates refer to one another by path only.

The module POM inherits the project version from its parent. The module is
a reactor module, so every release goal (`release:prepare`,
`release:branch`, `release:update-versions` and `release:rollback`)
updates its parent version together with the other reactor POMs.

`rust-module.sh` gives the project version to cargo in the environment
variable `ZOOKEEPER_VERSION`. Rust code that reports a version reads it at
compile time, for example the `srvr` reply of the fake server. A plain
cargo build has no value, and the code reports `unknown`.

The drop-in libraries report `ZOO_VERSION` from
`zookeeper-client-c/include/zookeeper_version.h`, because they share the
public headers of the legacy C client. The drop-in `configure.ac` and
`CMakeLists.txt` read their version from that header. With `-Pfull-build`,
`release:prepare` runs the execution `replace-cclient-files-during-release`
of the legacy C client, which writes the header. The other release goals do
not write it. After a branch cut, change `ZOO_VERSION`, `CMakeLists.txt` and
`configure.ac` of the legacy C client manually.
