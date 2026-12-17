# Security Policy

## Supported versions

This project is a work in progress. Only the latest commit on `main` is supported.

## Scope

Vexx Recompiled is a hobby game port that loads game data supplied by the user. Examples of issues worth reporting privately:

- Memory-safety bugs (buffer overflows, out-of-bounds reads/writes) in the runtime, file loaders or parsers that could be triggered by a crafted game file, save file or archive
- Path traversal or unsafe file handling
- Unsafe behavior in the build scripts (e.g. downloading or running unexpected code)
- Leaked secrets or credentials committed to the repository

Ordinary crashes and glitches caused by incomplete recompilation are not security issues; please use the [bug report template](../../issues/new/choose).

## Reporting a vulnerability

Please **do not open a public issue** for security problems. Instead, use GitHub's private reporting:

1. Go to the repository's **Security** tab.
2. Click **Report a vulnerability**.

Include a description, steps to reproduce, and the affected commit. Do not attach game files or copyrighted assets; describe how to craft a triggering input instead.

I'll aim to acknowledge reports within about a week and will credit reporters in the fix unless you prefer to stay anonymous. This is a volunteer project, so response times may vary.

## Issues in XboxRecomp

Vulnerabilities in the upstream [XboxRecomp](https://github.com/sp00nznet/xboxrecomp) framework should be reported to that project.
