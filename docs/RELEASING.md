# Releasing Eir

Eir uses semantic versioning (`MAJOR.MINOR.PATCH`) and tag-driven releases.

## Version source of truth

`CMakeLists.txt`:

```cmake
project(Eir VERSION 0.2.0 LANGUAGES CXX)
```

The version is compiled into `eir --version` and checked by the release
workflow against the tag/input version. Update it together with
`CHANGELOG.md`.

## CI

`.github/workflows/ci.yml` runs on every push to `main` and every pull request:

- Release and Debug builds on Ubuntu 24.04 with LLVM 18
- `ctest` (hot-swap runtime unit test + language smoke test)
- Full language suite with 1 and 8 scheduler threads
- Install-prefix smoke test (`cmake --install`, run installed `eir`)
- Packaging smoke test with `scripts/package.sh` and SHA-256 verification

## Release

`.github/workflows/release.yml` runs on tags matching `v*` and supports manual
dispatch with a version input.

A release:

1. Verifies the tag/input version equals `project(Eir VERSION ...)`
2. Builds and tests Release
3. Installs into a staging prefix and packages:
   - `eir-<version>-linux-<arch>.tar.gz`
   - `eir-<version>-src.tar.gz`
   - `SHA256SUMS`
4. Publishes a GitHub Release with generated notes and the assets

The binary archive layout:

```text
eir-<version>-linux-<arch>/
├── bin/eir
├── lib/libeirrt.a
├── include/eir/eir_hotswap.h
└── share/doc/eir/
```

The compiler locates `libeirrt.a` relative to itself (`../lib/libeirrt.a`),
so the archive is relocatable. LLVM 18 is a runtime dependency.

## Release checklist

Before the first public release, add a `LICENSE` file and reference it from
`README.md`; the repository currently does not select a license.

```bash
# 1. Update CMakeLists.txt VERSION and CHANGELOG.md
# 2. Verify locally
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
./tests/run_tests.sh ./build/eir ./examples
./scripts/package.sh

# 3. Commit and tag
git add -A
git commit -m "release: v0.2.0"
git tag -a v0.2.0 -m "Eir 0.2.0"
git push origin main
git push origin v0.2.0
```

The tag push triggers the release workflow. To retry a failed release, rerun
the workflow or use **Run workflow** with the same version; existing releases
are updated with `gh release upload --clobber`.

## Local packaging

`scripts/package.sh [version]` builds Release, runs all tests, installs into
`dist/eir-<version>-linux-<arch>/`, verifies the installed compiler, creates
the tarball, and writes `dist/SHA256SUMS`.

Useful overrides:

```bash
BUILD_DIR=/tmp/eir-build DIST_DIR=/tmp/eir-dist ./scripts/package.sh 0.2.0
```
