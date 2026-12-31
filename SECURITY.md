# Security policy

## Supported versions

Clippi is in public alpha. Only the latest published release receives fixes.

## Reporting a vulnerability

Please report vulnerabilities privately through GitHub's
[private vulnerability reporting](https://github.com/rodrigonso/clippi/security/advisories/new)
(**Security → Report a vulnerability**). Do not open a public issue, pull
request, or discussion for a suspected vulnerability.

Include the Clippi version (`clippi --version`), your OS, the permission mode in
use, and the steps or prompt needed to reproduce. Leave out real credentials,
session logs, and other private data; redact them if they are needed to show
the problem.

This is a small project maintained on a best-effort basis. Expect an initial
response within a week. Fixes are released as soon as practical, and reporters
are credited in the advisory unless they prefer otherwise.

## Scope

Clippi runs tools as your user. Its permission modes decide which commands run.
In Ask and Auto modes a separate OS sandbox limits what a running command can do,
but how much depends on the system:

| | File writes | Network | Reading `~/.ssh`, `~/.aws`, `auth.json` |
| --- | --- | --- | --- |
| macOS | limited | blocked unless approved | blocked |
| Linux, Landlock ABI 4+ | limited | TCP blocked unless approved | blocked, with [exceptions](docs/CONFIGURATION.md#credential-files-on-linux) |
| Linux, older Landlock | limited | not blocked | blocked, with the same exceptions |
| Linux without Landlock | not limited | not blocked | not blocked |
| Windows | not limited | not blocked | not blocked |

If Landlock is present but its rules can't be applied, the command is refused.
Yolo mode and `/dream` run without the sandbox. See
[Shell sandbox](docs/CONFIGURATION.md#shell-sandbox) for the details.

Reports are most useful when they show Clippi doing something it should have
refused or asked about, for example:

- a tool call that runs without approval in Ask mode, or that bypasses an
  external `PreToolUse` hook
- an Auto-mode action admitted without review that should not have been, such
  as a shell command that changes files or uses the network
- a sandboxed command that gets past a limit the table above says applies, or
  that has network access without an approval that said so
- a shell command that writes to a memory wiki's `journal.jsonl` or `.dream/`
- project prompt files, skills, or templates loaded without project trust
- credentials or API keys written to logs, the transcript, the clipboard, or
  anywhere other than the OS keychain or its fallback, `~/.clippi/auth.json`
- a release archive or install script that can be tampered with in a way its
  checksum verification does not catch

Out of scope: actions you approved, anything done in Yolo mode, behavior of the
chosen model or provider, and the fact that release builds are not yet signed.
