# Dependencies and provenance

DBExplorer has no bundled dependency managers and no network fetches at build
time. Everything comes from one of three places: the system, Homebrew, or a
vendored copy that is committed to this repository.

| Dependency | Version used | How it is obtained | Licence | Used by |
| --- | --- | --- | --- | --- |
| SQLite3 | the library provided by the platform (macOS SDK) or Homebrew | `find_package(SQLite3)`, target `SQLite::SQLite3` | public domain | `dbexplorer_core` |
| FTXUI | 7.0.3 (Homebrew) | `find_package(ftxui)`, target `ftxui::ftxui` | MIT | `dbexplorer_ui`, `dbexplorer` |
| nlohmann/json | 3.12.0 (Homebrew) | `find_package(nlohmann_json)`, target `nlohmann_json::nlohmann_json` | MIT | core (query history, exports) |
| Catch2 | 3.8.1 amalgamation | vendored in `third_party/catch2/` | BSL-1.0 | test targets only |

## Versions actually verified

- macOS 15.7.2 on x86_64, Apple clang 17, CMake 3.31.9, Homebrew prefix
  `/usr/local`: ftxui 7.0.3, nlohmann-json 3.12.0, SQLite3 from the macOS SDK.
  Debug, Release, sanitizer and no-UI configurations all build and pass.
- The project requires CMake ≥ 3.21 and a C++20 compiler (Clang or GCC). 3.21 is
  the release that reads the preset schema version this project ships; the
  advertised minimum and the preset file are kept aligned deliberately.
- FTXUI was verified against the 7.x component API. `find_package` reports a
  version where the package provides one, and CMake warns at configure time when
  it is outside 7.x; the warning is not a claim that other versions fail, only
  that nothing here has been run against them.

## Untested platforms

These combinations are *not* verified and should be treated as unknown, not as
"probably fine":

- Apple Silicon macOS (arm64) — the CI workflow targets it (`macos-14`) but no
  run has been recorded for this repository, and the machine used for
  development is Intel only. The workflow being present is not evidence that the
  job passes.
- Linux (any distribution) — FTXUI and nlohmann-json are expected from the
  distribution packages; nothing here has been run on Linux.
- Windows — untested; the build assumes a POSIX shell for `tests/cli_check.sh`.
- Older FTXUI releases than 7.0.3. The UI uses `ftxui::ScreenInteractive`,
  `ftxui::Component` and `ftxui::Element`; the package is found without a version
  constraint because the installed package does not report a version to CMake in
  every configuration.

## Vendored code

`third_party/catch2/` contains `catch_amalgamated.hpp` and
`catch_amalgamated.cpp` from the Catch2 3.8.1 release, taken from
<https://github.com/catchorg/Catch2> under the Boost Software License 1.0. It is
used by the test executables only and is never linked into the application.
