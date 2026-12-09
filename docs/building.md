# Building and qualification

`CMakeLists.txt` fetches the SDK from `vnm_logonomic_cli_addon` on `master`. Set
`LOGONOMIC_CLI_ADDON_SDK_SOURCE` to an explicit local
`sdk/logonomic_cli_addon_sdk` directory for coordinated development. The
`codex_package` target produces an indexed package under
`package/logonomic.cli.codex` in a single-configuration build directory, or
`package/<config>/logonomic.cli.codex` with a multi-configuration generator.

The provider links Qt 6.12 Core, Network and WebSockets. The maintained filesystem
observation component observes finite registration/lifecycle changes; rich chat
uses the native app-server event stream. `CODEX_OBSERVATION_SOURCE` can select an explicit local
checkout; otherwise CMake uses an installed component or its owned `master`
source. The SDK's shared Qt package recipe stages the adapter/helper runtime
closure and notices. Set `CODEX_QTBASE_SOURCE` to the matching qtbase notice
source, `CODEX_QTWEBSOCKETS_SOURCE` for matching qtwebsockets notices,
`CODEX_RUNTIME_NOTICES_DIRECTORY` for external library notices, and
`CODEX_LINUX_RUNTIME_MATERIAL` when supplying explicit Linux source provenance.
The observation Service owns its backend threads and does not require the
adapter request thread to run a Qt event loop.

Use `cmake --install` to export the indexed package to a fresh directory. See [SDK package export](https://github.com/Varinomics/vnm_logonomic_cli_addon/blob/master/sdk/logonomic_cli_addon_sdk/docs/package_contract.md#exporting-a-package).

Package validation, conformance, preparation, startup-observer, lifecycle,
implementation-protocol, account/probe and usage contract fixtures are registered
with CTest. Run them from the configured build directory after building the
corresponding targets.

`codex_chat_tests` launches the actual packaged relay and exercises the production
adapter against deterministic app-server and TUI stand-ins. It covers both
installed launch paths, live-only explicit selection, native streaming, typed
requests, app origin/account authority, opaque resources, terminal navigation,
callback arbitration and uncertain receipt lifetimes. `codex_session_wake_tests`
retains its separate mailbox wake contract. These fixture and package gates do
not execute the stock Codex app-server/TUI. See [native chat qualification](session_chat.md#packaging-and-focused-verification).

## Stock rich-chat smoke without a model turn

This procedure is the remaining actual-runtime check; it has no automated CTest
runner in this repository. It requires a compatible indexed provider package and
SDK, a Logonomic build with the `session-chat@2` host/browser surface, and a stock
Codex executable whose actual help exposes `--remote`,
`--remote-auth-token-env` and `app-server --listen`. The inspected native version
is `0.172.0-alpha.2`. Use an isolated, configured native profile and working
directory; complete any native profile/trust onboarding before measuring the
chat assertions. Authentication or model-provider setup must permit native
startup. The procedure submits no prompt and invokes no model or external app.

1. Install the indexed package through normal host package custody. Start a new
   interactive Codex terminal with rich chat offered and a supported launcher
   configuration. The production preparation path must select
   `helpers/codex_chat_relay` and retain the original stock invocation behind it;
   an unavailable offer is an unmet prerequisite, not a passing smoke check.
2. Observe one stock `codex app-server --listen stdio://` child and its stock TUI
   attached through the relay's authenticated loopback `--remote` endpoint. Keep
   bearer tokens out of retained logs. Wait for the native TUI's live thread to
   appear in the provider's `list` result; do not cold-resume a saved thread to
   manufacture a candidate.
3. Use the header toggle and explicitly select that live conversation. Record
   the `open` result's exact `conversation_id` and subscription. Observe its
   initial content/state without sending a message. The selection must use that
   original live runtime, with no second app-server process.
4. Enter `/new` in the stock terminal. Verify the terminal has a different live
   thread while the existing chat subscription keeps its original
   `conversation_id`. It must remain available until its own holder is released;
   terminal navigation must not issue a cold resume or silently retarget it.
5. Explicitly close the rich subscription, then exit the stock terminal. Verify
   final-holder release, chat unavailability after runtime exit, native child
   termination and removal of the relay registration. A delayed operation using
   the closed subscription must not reach the native runtime.

Retain the package/SDK/native versions and the observed selection, process and
teardown evidence separately from protocol-fixture results. Automating this
exact sequence with a real PTY and the packaged adapter remains the bounded
runner gap. The existing opt-in
`python tests/codex_native_wake_tests.py --codex <native-executable> --driver <codex_session_wake_tests>`
executes the stock app-server queue engine with a disposable profile and a
loopback model stub; it does not prove remote-TUI or rich-chat behavior.

## Other native qualification

To check standalone execution against an installed native Codex, run
`python tests/codex_native_structured_tests.py --package <indexed-package> --codex <native-executable> --scratch-root <test-directory>`.
Choose a scratch directory readable by the native command sandbox.
The test uses disposable profiles and a loopback Responses server. Each run
checks a shell read, verifies whether the native sandbox allowed the repository
write, and inspects the final Codex output through the packaged adapter.

`codex_terminal_identity_tests` is a standalone provider contract target with
the real provider and SQLite dependencies. Its idle `/clear` regression does
not require a packaged artifact or a model turn. Passing it does not establish
package assembly, native TUI delivery or the host's card/Note behavior; those
retain their existing independent gates.

## Manual CI

The repository's CI workflow builds the standalone package and runs its existing
provider contract tests on Windows/Linux x86-64 and macOS ARM64. The SDK's
compiler-target proof excludes macOS Intel and FreeBSD package builds.

Run the workflow manually in GitHub Actions. The maintainer workflow in Logonomic consumes SDK
source from `vnm_logonomic_cli_addon` using its configured repository read token. Provider credentials are not required. Retained
artifacts are development packages and validation evidence; official bundle
assembly and publication remain separate operations.
