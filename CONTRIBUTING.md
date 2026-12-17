# Contributing to Vexx Recompiled

Thanks for your interest in helping out! This is a static recompilation port of the original Xbox game Vexx, built on [XboxRecomp](https://github.com/sp00nznet/xboxrecomp).

## Ground rules

- **Never commit game files.** That includes `default.xbe`, `.tre` archives, `.xmv` videos, audio, textures, and any other asset from the game. You must supply your own legally obtained copy.
- **Never commit generated code.** `vexx/src/recomp/gen/` is produced by the recompiler from the XBE and is gitignored. Fixes belong in the recompiler pipeline, the hand-written overrides, or the runtime, not in the generated output.
- **Don't paste dumps of original code or data** (large disassembly listings, byte arrays extracted from the game) into issues, PRs or commits.
- Be respectful and constructive.

## Getting set up

Follow the build steps in the [README](README.md): clone XboxRecomp, apply `patches/xboxrecomp-local-changes.patch`, add your game files, then run scripts `02`, `03` and `04` in order.

Requirements: Python 3, CMake, and Visual Studio (MSVC) on Windows.

## Where changes go

| Kind of change | Location |
|----------------|----------|
| Hand-written replacements for recompiled functions | `vexx/src/recomp_manual.c` |
| Startup, paths, runtime glue | `vexx/src/main.c` |
| Graphics (NV2A to Direct3D 11) | `vexx/src/nv2a_d3d11_backend.c` |
| Build configuration | `vexx/CMakeLists.txt` |
| Function entry points the detector missed | `vexx_seeds.json` (in your local `xboxrecomp/game_files/`) |
| Changes to the XboxRecomp framework itself | Regenerate `patches/xboxrecomp-local-changes.patch` (see below), or contribute upstream |

If you change XboxRecomp, regenerate the patch against the commit pinned in the README:

```
git -C xboxrecomp diff > patches/xboxrecomp-local-changes.patch
```

## Code of conduct

Participation is governed by the [Code of Conduct](CODE_OF_CONDUCT.md).

## Reporting bugs

Open an issue with:

- What you expected and what happened (crash, glitch, missing audio, etc.)
- Where in the game it happens
- Your Windows version and GPU/driver
- Relevant log output or a stack trace (symbolized if you can)
- Which pipeline step failed, if it's a build problem

Screenshots are welcome. Please don't attach game files.

## Submitting changes

1. Fork the repo and create a branch from `main`.
2. Keep each pull request focused on one fix or feature.
3. Make sure scripts `02` and `03` still run cleanly and the game still launches.
4. Describe what you changed and how you tested it, including where in the game.
5. Match the existing code style, and comment non-obvious hand-written overrides (what the original function does and why it needed replacing).

## License

By contributing, you agree your contributions are licensed under the [MIT License](LICENSE).
