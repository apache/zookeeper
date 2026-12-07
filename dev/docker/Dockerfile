#
# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.
#

FROM maven:3.8.8-eclipse-temurin-17-focal

RUN apt-get update
RUN apt-get install -y \
  g++ \
  cmake \
  autoconf \
  pkg-config \
  libcppunit-dev \
  libtool \
  openssl \
  libssl-dev \
  libsasl2-modules-gssapi-mit \
  libsasl2-modules \
  libsasl2-dev \
  gnupg \
  subversion

# Pin the Rust toolchain to match the "rust" job in .github/workflows/ci.yaml so local
# builds and strict lint checks (rustfmt, clippy) behave consistently with CI.
ARG RUST_VERSION=1.99.1

# Pin rustup-init from the versioned archive for reproducible image builds.
ARG RUSTUP_VERSION=1.29.3

# Install the toolchain under /usr/local and export its paths via ENV, since run.sh
# bind-mounts the host home directory over $HOME and starts a non-login shell.
ENV RUSTUP_HOME=/usr/local/rustup \
  CARGO_HOME=/usr/local/cargo \
  PATH=/usr/local/cargo/bin:$PATH

# Install the minimal toolchain with rustfmt and clippy, and make RUSTUP_HOME and
# CARGO_HOME writable so the non-root user created by run.sh can populate the Cargo cache.
RUN set -eux; \
  case "$(dpkg --print-architecture)" in \
    amd64) rust_arch=x86_64 ;; \
    arm64) rust_arch=aarch64 ;; \
    *) echo "no rustup-init for $(dpkg --print-architecture)" >&2; exit 1 ;; \
  esac; \
  url="https://static.rust-lang.org/rustup/archive/${RUSTUP_VERSION}"; \
  url="${url}/${rust_arch}-unknown-linux-gnu/rustup-init"; \
  tmp=$(mktemp -d); \
  curl --proto '=https' --tlsv1.2 -sSf -o "$tmp/rustup-init" "$url"; \
  curl --proto '=https' --tlsv1.2 -sSf -o "$tmp/rustup-init.sha256" "$url.sha256"; \
  echo "$(cut -d ' ' -f 1 "$tmp/rustup-init.sha256")  $tmp/rustup-init" | sha256sum -c -; \
  chmod +x "$tmp/rustup-init"; \
  "$tmp/rustup-init" -y --no-modify-path --profile minimal \
    --default-toolchain "$RUST_VERSION" --component rustfmt,clippy; \
  rm -rf "$tmp"; \
  chmod -R a+w "$RUSTUP_HOME" "$CARGO_HOME"; \
  rustup --version; \
  cargo --version; \
  rustc --version; \
  cargo fmt --version; \
  cargo clippy --version
