# About

Just run `dev/docker/run.sh` and you will have a Linux environment with all that is needed to build ZooKeeper, even on MacOs.

## Rust client

The image includes the Rust toolchain (`cargo`, `rustc`, `rustfmt`, and `clippy`) pinned to match the CI Rust job. It is installed under `/usr/local/rustup` and `/usr/local/cargo`, with `RUSTUP_HOME`, `CARGO_HOME`, and `PATH` configured in the image environment.

Because `run.sh` mounts your host home directory into the container, a host `~/.cargo` installation can still influence builds: if your host `~/.bashrc` sources `~/.cargo/env`, the container shell will put host `~/.cargo/bin` ahead of `/usr/local/cargo/bin` on `PATH`, and on Linux hosts Cargo will also inherit `~/.cargo/config.toml` whenever the checkout lives under `$HOME`.

To build ZooKeeper with the native clients and the optional Rust client inside the container:

```
mvn clean install -DskipTests -Pfull-build -Prust
```

See `zookeeper-client/zookeeper-client-rust/maven/README.md` for additional Rust build options.
