# Contributing

Thank you for your interest! Bug reports, files that compress badly, documentation fixes
and code are all welcome.

## Before you start

- **Bugs:** open an issue with the smallest file or command that shows the problem.
- **Security problems:** please report them [privately](SECURITY.md).
- **Larger changes:** open an issue first, especially if the output of the encoder or the
  file format would change.

## Building and testing

| Part | Build | Test |
|---|---|---|
| C library and tool | `cmake -S c -B build && cmake --build build --parallel` | `ctest --test-dir build --output-on-failure` |
| Rust | `cd rust && cargo build --release` | `cargo test --release` |
| Go | `cd go && go build ./...` | `go test ./...` |
| C# | `cd csharp && dotnet build -c Release` | `dotnet test -c Release` |

`tools/check.sh` runs all of this the way CI does, sanitizers included. Useful extras:

```sh
tools/check.sh windows fuzz                                                      # MinGW and Wine; fuzzing
cmake -S c -B build-san -DSCHEAT_SANITIZE=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo   # memory errors
cmake -S c -B build-fuzz -DCMAKE_C_COMPILER=clang -DSCHEAT_BUILD_FUZZERS=ON -DSCHEAT_SANITIZE=ON
tools/fuzz.sh build-fuzz 60                                                      # one minute of fuzzing
```

## The one special rule

There are four implementations, and **all of them must produce exactly the same bytes**. The
files in `testdata/vectors` define the expected results.

- A change that does not alter the output (speed, clarity, robustness) can be made in one
  language alone.
- A change that alters the output has to be made in C, Rust, Go and C#, followed by
  `python3 tools/make_vectors.py build/scheat`. If you only know one of the languages, say so
  in the pull request; someone will help with the others.
- A change that old decoders cannot read needs a new format version. That is a big step and
  needs a good reason.

[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) explains the structure and the rules for ports.

## Style

- Follow the code around you. C: C11, four spaces, no compiler warnings. The other languages:
  their standard formatter.
- Comments explain *why*. Names say *what*.
- No dependencies in the libraries.
- Claims about compression need numbers: run `bench/bench.py`, and also report the files that got
  worse.

## Pull requests

Keep them focused, describe the reason, add a test, and update `CHANGELOG.md`. By contributing
you agree that your work is released under the [MIT license](LICENSE).

## Releases (maintainer)

1. First release only: remove the note *not released yet* from both READMEs.
2. `python3 tools/version.py --set X.Y.Z`, move the *Unreleased* notes in `CHANGELOG.md`, commit.
3. Rehearse: start the *Release* workflow by hand. It builds and tests everything and publishes nothing.
4. `git tag vX.Y.Z && git push origin vX.Y.Z`. The workflow builds, tests and creates a **draft** release.
5. Check the draft and publish it. Only then are the Go module tagged and the packages uploaded, if
   `CARGO_REGISTRY_TOKEN` and `NUGET_API_KEY` are configured in the `registries` environment.
