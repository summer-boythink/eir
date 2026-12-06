# Installing Eir

Eir targets 64-bit Linux. Prebuilt release archives are produced on
Ubuntu 24.04 x86_64; source builds also work on other 64-bit Linux systems.

## From a release archive

A release tarball has this layout:

```text
eir-<version>-linux-<arch>/
├── bin/eir
├── lib/libeirrt.a
├── include/eir/eir_hotswap.h
└── share/doc/eir/
    ├── README.md
    ├── CHANGELOG.md
    ├── design.md
    ├── INSTALL.md
    └── examples/
```

Requirements:

- LLVM 18 runtime library (`llvm-18` on Ubuntu/Debian)
- A C++ compiler (`g++`/`c++`) for linking programs compiled by Eir
- pthread / libstdc++

Ubuntu/Debian:

```bash
sudo apt-get update
sudo apt-get install -y llvm-18 g++
tar xf eir-0.2.0-linux-x86_64.tar.gz
export PATH="$PWD/eir-0.2.0-linux-x86_64/bin:$PATH"
eir --version
eir run "$PWD/eir-0.2.0-linux-x86_64/share/doc/eir/examples/hello.eir"
```

The compiler locates `libeirrt.a` relative to its own executable
(`../lib/libeirrt.a`). It can be overridden:

```bash
export EIR_RUNTIME_LIB=/opt/eir/lib/libeirrt.a
export EIR_CXX=/usr/bin/g++
```

Other environment variables:

| Variable | Meaning |
|---|---|
| `EIR_SCHEDULERS=N` | scheduler thread count (default: CPU count) |
| `EIR_GC_TRACE=1` | print per-process GC statistics to stderr |
| `EIR_RUNTIME_LIB` | override `libeirrt.a` path |
| `EIR_CXX` | override the linker C++ compiler |

## Build from source

```bash
sudo apt-get install -y llvm-18-dev cmake g++ make
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
./tests/run_tests.sh ./build/eir ./examples
```

Install into a prefix:

```bash
cmake --install build --prefix "$HOME/.local/eir"
"$HOME/.local/eir/bin/eir" run examples/hello.eir
```

## Reproducible local release package

```bash
./scripts/package.sh 0.2.0
# dist/eir-0.2.0-linux-<arch>.tar.gz
# dist/SHA256SUMS
```

The packaging script builds Release, runs the full test suite, installs into a
staging prefix, creates the tarball, and writes SHA-256 checksums.
