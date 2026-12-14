#!/usr/bin/env bash
set -eo pipefail

root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
config=Release
sanitize=none
build_dir= target= install_prefix= curl_archive=
core=0 examples=0 run_tests=0 package=0 clean=0 static_linux=0
test_args=()
fail() { echo "error: $*" >&2; exit 2; }
while (($#)); do
  case "$1" in
    --core-only) core=1; shift ;;
    --examples) examples=1; shift ;;
    --test) run_tests=1; shift ;;
    --package) package=1; shift ;;
    --clean) clean=1; shift ;;
    --static) static_linux=1; shift ;;
    --config|--build-dir|--target|--install-prefix|--curl-archive|--sanitize)
      (($# >= 2)) && [[ -n "$2" && "$2" != --* ]] || fail "$1 requires a value"
      case "$1" in
        --config) config="$2" ;;
        --build-dir) build_dir="$2" ;;
        --target) target="$2" ;;
        --install-prefix) install_prefix="$2" ;;
        --curl-archive) curl_archive="$2" ;;
        --sanitize) sanitize="$2" ;;
      esac
      shift 2 ;;
    --) shift; test_args=("$@"); run_tests=1; break ;;
    -h|--help)
      cat <<'HELP'
usage: bash tools/build.sh [--core-only] [--examples] [--test] [--clean]
       [--config Release|Debug|RelWithDebInfo|MinSizeRel] [--build-dir path]
       [--target clippi|clippi_core|clippi_tests|clippi_core_example]
       [--install-prefix path] [--package] [--static] [--curl-archive path]
       [-- suite...]

Requires macOS or Linux, CMake 3.28+, a C/C++23-capable toolchain and Make or Ninja.
CLI builds use SecureTransport on macOS and OpenSSL on Linux. On Windows, use tools\build.ps1 instead.
Core-only builds never fetch networking dependencies.
CC, CXX, CPPFLAGS, CFLAGS, CXXFLAGS, LDFLAGS and JOBS are honored. CMake caches
toolchain settings; use a new build directory when changing compilers.
Relative build/install paths are relative to the repository. Tests retain
the caller's working directory. --clean uses CMake's --clean-first without
deleting the build directory or downloaded dependencies.
Concurrent writers fail fast. An interrupted process can leave a *.lock.d
directory; remove it only after confirming that no builder still owns it.
Packages contain only the runtime and dependency notices.
HELP
      exit 0 ;;
    *) fail "unknown argument: $1" ;;
  esac
done
case "$config" in
  Release|Debug|RelWithDebInfo|MinSizeRel) ;;
  *) fail "invalid build configuration: $config" ;;
esac
case "$sanitize" in
  none|address|thread) ;;
  *) fail "invalid sanitizer: $sanitize (expected none, address, or thread)" ;;
esac
os="$(uname -s)"; arch="$(uname -m)"
[[ "$os" == Darwin || "$os" == Linux ]] || fail "this script supports only macOS and Linux; use tools\build.ps1 on Windows (host: $os)"
if [[ -z "$build_dir" ]]; then
  if ((core)); then build_dir=out/core; else build_dir=build; fi
fi
[[ "$build_dir" == /* ]] || build_dir="$root/$build_dir"
[[ -z "$install_prefix" || "$install_prefix" == /* ]] || install_prefix="$root/$install_prefix"
if [[ -z "$target" ]]; then
  if ((core)); then target=clippi_core; else target=clippi; fi
fi
want_tests=$run_tests; want_example=$examples
case "$target" in
  clippi) ((core == 0)) || fail "clippi is unavailable with --core-only" ;;
  clippi_core) ;;
  clippi_tests) want_tests=1 ;;
  clippi_core_example) want_example=1 ;;
  *) fail "unknown target: $target" ;;
esac
if ((package)); then
  ((core == 0)) || fail "--package requires the CLI; omit --core-only"
  [[ "$config" != Debug ]] || fail "Debug runtimes cannot be packaged"
  [[ "$sanitize" == none ]] || fail "Sanitized runtimes cannot be packaged"
fi
if ((static_linux)); then
  [[ "$os" == Linux ]] || fail "--static is only supported on Linux"
  [[ "$sanitize" == none ]] || fail "--static cannot be combined with sanitizers"
fi
[[ -z "${JOBS:-}" || "$JOBS" =~ ^[1-9][0-9]*$ ]] || fail "JOBS must be a positive integer"
source "$root/tools/package.sh"
command -v cmake >/dev/null || fail "required tool not found: cmake"

mkdir -p "$build_dir"
build_dir="$(cd "$build_dir" && pwd)"
lock_dir="$build_dir/build.lock.d"
mkdir "$lock_dir" 2>/dev/null || fail "lock busy or not writable: $lock_dir (retry after the other build exits; remove an abandoned lock only after confirming no builder is running)"
owned_dirs=() pending_files=()
cleanup() {
  local status=$? path
  set +e
  for path in "${pending_files[@]}"; do rm -f -- "$path"; done
  for path in "${owned_dirs[@]}"; do rm -rf -- "$path"; done
  rm -f "$lock_dir/owner"
  rmdir "$lock_dir"
  return "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
printf '%s\n' "$$" > "$lock_dir/owner"

cli_option=ON; ((core == 0)) || cli_option=OFF
tests_option=OFF; ((want_tests == 0)) || tests_option=ON
example_option=OFF; ((want_example == 0)) || example_option=ON
static_option=OFF; ((static_linux == 0)) || static_option=ON
configure_args=(-S "$root" -B "$build_dir"
  "-DCMAKE_BUILD_TYPE=$config"
  "-DCLIPPI_BUILD_CLI=$cli_option"
  "-DCLIPPI_BUILD_TESTS=$tests_option"
  "-DCLIPPI_BUILD_EXAMPLES=$example_option"
  "-DCLIPPI_STATIC_LINUX=$static_option"
  "-DCLIPPI_SANITIZE=$sanitize")
if [[ ! -f "$build_dir/CMakeCache.txt" && -z "${CMAKE_GENERATOR:-}" ]] && command -v ninja >/dev/null 2>&1; then
  configure_args+=(-G Ninja)
fi
if ((core == 0)); then
  if [[ -n "$curl_archive" ]]; then
    [[ "$curl_archive" == /* ]] || curl_archive="$PWD/$curl_archive"
    configure_args+=("-DCLIPPI_CURL_ARCHIVE:FILEPATH=$curl_archive")
  fi
fi
CFLAGS="${CPPFLAGS:-} ${CFLAGS:-}" CXXFLAGS="${CPPFLAGS:-} ${CXXFLAGS:-}" cmake "${configure_args[@]}"
targets=("$target")
((want_tests == 0)) || [[ "$target" == clippi_tests ]] || targets+=(clippi_tests)
((want_example == 0)) || [[ "$target" == clippi_core_example ]] || targets+=(clippi_core_example)
if [[ -n "$install_prefix" && "$target" != clippi_core ]]; then targets+=(clippi_core); fi
if ((core == 0)) && { ((package)) || [[ -n "$install_prefix" ]]; } && [[ "$target" != clippi ]]; then
  targets+=(clippi)
fi
if [[ "$os" == Darwin ]]; then
  default_jobs="$(sysctl -n hw.ncpu)"
else
  default_jobs="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)"
fi
jobs="${JOBS:-$default_jobs}"
build_args=(--build "$build_dir" --config "$config" --parallel "$jobs")
build_args+=(--target "${targets[@]}")
((clean == 0)) || build_args+=(--clean-first)
cmake "${build_args[@]}"

if ((run_tests)); then
  if [[ "$sanitize" == thread && "$os" == Linux ]] && command -v setarch >/dev/null 2>&1; then
    setarch "$(uname -m)" -R "$build_dir/clippi_tests" "${test_args[@]}"
  else
    "$build_dir/clippi_tests" "${test_args[@]}"
  fi
  if ((${#test_args[@]} == 0)); then cmake -P "$build_dir/generated/test_platform.cmake"; fi
fi
if ((examples)); then "$build_dir/examples/core/clippi_core_example"; fi
if [[ -n "$install_prefix" ]]; then install_clippi "$install_prefix"; fi
if ((package)); then package_clippi; fi
echo "Build complete: $build_dir ($config)"
