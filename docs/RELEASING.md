# Development, CI, and Releasing

## Building and testing

Requires CMake 3.28+ and a C++23 toolchain (MSVC on Windows; Clang/GCC +
Make/Ninja on macOS and Linux; `libssl-dev` on Linux for CLI builds). CLI builds
fetch SHA256-pinned static libcurl 8.14.1 (`cmake/curl.cmake`).

```powershell
.\tools\build.ps1 -Test                                  # Windows: build + offline suites
.\tools\build.ps1 -Test -TestArgs session,tools          # named suites
.\tools\build.ps1 -CoreOnly -Examples -Test              # dependency-free core SDK
.\tools\build.ps1 -BuildDir out\release -Test -Package   # ZIP + SHA256
```

```sh
bash tools/build.sh --build-dir out/release --test --package
```

- Pass `-CurlArchive` / `--curl-archive` for offline builds.
- Use distinct build directories across OSes (`-CoreOnly` defaults to `out/core`).
- `clippi_tests` flags: `--list`, `<suite...>`, `--filter <substr>`, `--all`
  (includes `network` suites), `--benchmark`.
- CI policy tests: `node --test tools/ci/ci.test.cjs`.

## Packaging & Release

`-Package` / `--package` produces a Release runtime archive (`ZIP` on Windows,
`tar.gz` on macOS/Linux) + `.sha256` bundling `LICENSE`, `THIRD_PARTY_NOTICES.md`,
`licenses/curl/COPYING`, and `share/clippi/DISTRIBUTION.txt`.

Native CI (`.github/workflows/native.yml`) builds and tests. Outside pull
requests it also packages archives and smoke-tests them outside the checkout.
Tag pushes (`vX.Y.Z` matching `VERSION`) create
or update a **draft release only** (non-prerelease) and generate GitHub SLSA
build provenance attestations (`gh attestation verify <archive> -R rodrigonso/clippi`).

Before publishing a draft manually:
1. Verify `LICENSE`, `THIRD_PARTY_NOTICES.md`, and clean git history.
2. Require green native CI and manually smoke-test TUI, `/auth`, permissions,
   `shell`, session resume, and HTTPS on target OSes.
3. Verify draft filenames, checksums, and release notes (publishing immediately
   serves `install.ps1`, `install.sh`, and `clippi upgrade`).
