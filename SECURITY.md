# Security policy

## Supported versions

Only the latest release and the current `master` branch receive security fixes.

## Reporting a vulnerability

Please do not open a public issue for security problems. Report them privately
through GitHub security advisories:

<https://github.com/calafite/novus/security/advisories/new>

Include the version or commit, how to reproduce the problem, and its impact.
You can expect an initial response within a week.

Areas of particular interest are memory safety in file, regex and configuration
parsing, terminal escape handling, and the handling of language server and
filter child processes.
