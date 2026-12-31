# Third-party notices

Clippi's original contributions are licensed under the root `LICENSE` (MIT).
Upstream material retains its own copyright and license. These notices do not
claim ownership of upstream projects or their contributors' work.

## Statically linked CLI dependencies

| Component | Pin | License | Notice in runtime archives |
|---|---|---|---|
| [libcurl](https://curl.se/) | 8.14.1; archive SHA256 in `cmake/curl.cmake` | curl license (MIT/X-derived) | `licenses/curl/COPYING` |

The build copies these notices from the exact hash-pinned dependency sources,
not from a separate, potentially mismatched download.

Schannel, SecureTransport, and the operating system's certificate stores are
provided by Windows, macOS, or Linux, not redistributed in the archives.
Portable Linux release binaries statically link musl (MIT license) and OpenSSL
(Apache License 2.0) while using the host CA certificate bundle at runtime.
Local non-static Linux builds link against the system OpenSSL shared library.
Release Windows binaries use the static Microsoft C runtime; building and
distributing that runtime remains subject to the applicable Microsoft toolchain
license.

## Distribution

CLI archives and installed SDKs carry this file under `share/clippi` and the
project license under `share/clippi/licenses/clippi`. Only CLI distributions
contain libcurl (`share/clippi/licenses/curl/COPYING`); the core SDK has none.
