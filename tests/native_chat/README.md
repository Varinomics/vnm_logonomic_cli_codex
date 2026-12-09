# Native chat integration peers

These resources support Logonomic's Linux
`logonomic_actual_main_codex_chat_tests`. The actual application owns launcher
admission, its installed provider, the original terminal PTY, the stock Codex
relay/app-server/TUI tree, the authenticated presentation, and browser input.
This directory supplies only a disposable native configuration, a loopback
Responses endpoint, a normal stdio MCP server, and its HTML app.

The two scenarios have separate results:

| Scenario | Native peer assertions |
| --- | --- |
| `lifecycle_no_turn` | Zero Responses POSTs and no elicitation or app action. The host separately proves header toggling, explicit live selection, retained A across terminal `/new`, and shutdown. |
| `typed_local_services` | Four foreground Responses POSTs retain A/B/A/A identity: the preliminary assistant turn on A, the terminal probe on distinct B after `/new`, and the native tool turn plus continuation on retained A. The stock TUI also makes exactly two separate title requests for the first prompts on A and B. The host waits for a completed native assistant item and the rendered preliminary marker on A before hiding rich chat and submitting the B probe. The MCP peer receives integer `7` and boolean `true` from the form, then integer `8` and boolean `true` from the app with the original native thread ID. The app resource is read intact; no retired-frame action reaches the peer. |

The host's real Qt input and current-document observations provide the UI
oracle. Peer receipts provide the independent native oracle. A fixture process
exit, an emitted final response, or a displayed success message alone cannot
pass the integration test. Screenshots remain provisional visual evidence.

## Invocation and custody

After verifying the installed provider package and admitting the exact stock
binary from `stock.json`, the host supervisor runs:

```sh
python3 -B tests/codex_native_chat_fixture.py serve \
  --scenario typed_local_services \
  --directory /absolute/new/scenario-directory \
  --stock-executable /absolute/admitted/stock/codex \
  --fixture-id 0123456789abcdef0123456789abcdef
```

The directory must be new and absolute. The host chooses a unique 32-character
lowercase hexadecimal fixture ID for each scenario and passes the same ID to
the guarded browser observer. It owns the fixture process, product process
tree, temporary directory, and retained evidence. `serve` does not launch a
product adapter, relay, app-server, TUI, browser, or standalone substitute.

The fixture hashes the stock executable before invoking its bounded
`--version`, `--help`, and `app-server --help` probes. It checks the remote TUI
and stdio options and reports their output digests. The host's earlier intake
also verifies the archive's asset ID, size, digest, and sole regular member.
The release is not immutable; the version URL alone is insufficient.

The generated `profile/config.toml` selects only the loopback Responses
provider, disables provider authentication and inference WebSockets, disables
model retries, and configures the native stdio MCP child. Update checks,
analytics, and feedback uploads are disabled in this disposable profile.
The normal trusted workspace, read-only sandbox, and on-request approval
policy remain explicit. The fixture does not create a credential file or
replace the product's profile/account/grant admission.

Stock Codex starts this script's `mcp --config /absolute/private/mcp.json`
mode through that ordinary native configuration. Its stdout contains only
native JSON-RPC. A private receipt token lets that child report the values it
actually receives to the parent loopback service. The token is stored in a
private file and is omitted from stdout and the ready record.

## Supervisor protocol

Stdin and stdout use UTF-8 JSON objects separated by newlines. Records are at
most 64 KiB; IDs are nonempty strings of at most 128 characters. Each supervisor
command ID is unique. The fixture accepts at most 16 commands and retains at
most 512 ordered native events. Native MCP and Responses input records are
bounded to 4 MiB. HTTP reads time out after 10 seconds, receipt posts after five,
stock probes after ten each, and each active fixture process after 240 seconds.
The outer CTest owns the total 300-second bound across both scenarios.

Every stdout record carries:

```json
{"version":1,"fixture_id":"0123456789abcdef0123456789abcdef","scenario":"typed_local_services","type":"ready"}
```

The ready record also contains:

| Field | Meaning |
| --- | --- |
| `profile_path`, `working_directory` | New absolute native profile and workspace paths. |
| `stock_executable` | The admitted executable, normally named `codex` by intake. |
| `launcher_environment` | `CODEX_HOME`, a `PATH` prefixed by the admitted executable and Python directories, and loopback proxy exclusions. The host still owns its normal effective environment and launcher. |
| `stock_receipt` | Exact version output, source commit, asset ID, executable digest, and help-output digests. |
| `expected.establish_prompt`, `expected.established_marker` | `LOGONOMIC_NATIVE_CHAT_ESTABLISH_<fixture_id>` and `LOGONOMIC_NATIVE_CHAT_ESTABLISHED_<fixture_id>`. Submit the preliminary prompt through the actual rich composer on selected A, then independently observe a completed native assistant item and the rendered preliminary marker before hiding chat. |
| `expected.switch_prompt`, `expected.switch_marker` | `LOGONOMIC_NATIVE_CHAT_SWITCH_<fixture_id>` and `LOGONOMIC_NATIVE_CHAT_SWITCHED_<fixture_id>`. After terminal `/new`, submit the switch prompt through the original terminal while rich chat remains hidden. Await `terminal_switched` before reopening A. |
| `expected.prompt` | `LOGONOMIC_NATIVE_CHAT_<fixture_id>`; enter it through the actual rich composer. |
| `expected.server_name` | `logonomic_native_fixture`. |
| `expected.form_title` | `Native typed answer`; field titles are `Count` and `Confirmed`. |
| `expected.form_value` | `{"count":7,"confirmed":true}`. |
| `expected.action_tool`, `expected.action_value` | `logonomic_rich_action` and `{"count":8,"confirmed":true}`. |
| `expected.final_marker` | `LOGONOMIC_NATIVE_CHAT_COMPLETE_<fixture_id>`. |
| `expected.resource_uri`, `resource_bytes`, `resource_sha256` | Exact native HTML identity; inert comment padding crosses a 32-KiB opaque resource read boundary. |

Native events have strictly increasing `sequence`, an `event` name, and `data`:

| Event | Data and interpretation |
| --- | --- |
| `mcp_initialized` | `protocol_version`, native `elicitation` capability, and child `pid`. Multiple native thread environments may initialize separate children. |
| `responses_request` | `count`, bounded native `thread_id` header, request `sha256`. Counts every inference POST with a valid native thread header, including an unexpected request that fails the scenario. The request counter also counts a POST rejected for a missing or invalid thread header. |
| `responses_title` | Separate title `count`, temporary `thread_id`, canonical `thread_source`, exact `source_prompt` and title `prompt`, native output `format`, empty `tools`, and the associated total `responses_request` count. Emitted only after the frozen stock title contract is validated. |
| `native_tool_selected` | Actual advertised `name` and optional `namespace`; the script does not fabricate a tool call name. |
| `show_tool_call` | Native `name` and `arguments`. The MCP server then issues ordinary `elicitation/create`. |
| `elicitation_response` | Native `action`, untouched JSON `content`, and global event `count`. Integer/boolean types are checked exactly. |
| `resource_read` | Native `uri`, byte count, and SHA-256 of the returned HTML. |
| `widget_call` | Untouched `arguments`, native `_meta.threadId` as `thread_id`, and global event `count`. |
| `widget_late_attempt` | Same fields as `widget_call`, only when a schema-valid `late:true` call actually reaches MCP. Any occurrence fails the scenario. This is not the browser's teardown witness. |
| `responses_established` | `established_marker`, `model_posts:1`; the count identifies foreground stage 1 and the receipt is emitted after its SSE write. It proves only that the local response was written. The host must separately observe a completed native assistant item and the rendered preliminary marker before terminal `/new`. |
| `terminal_switched` | `original_thread_id`, `destination_thread_id`, `prompt`; emitted after foreground POST 2 validates the exact latest user message and native `thread-id` for a distinct B. Stock TUI adopts the new thread only after awaiting the navigation detach, so this witnesses a terminal turn after that handoff. It does not claim that A was unloaded or that an upstream unsubscribe occurred. |
| `responses_final` | `final_marker`, `model_posts:4`; the count identifies foreground stage 4 and the receipt is emitted after its SSE write. Actual frontend rendering remains a separate host assertion. |
| `mcp_failure` | Bounded `reason`; sticky scenario failure. |

After the host's UI and native oracles pass, send:

```json
{"version":1,"fixture_id":"0123456789abcdef0123456789abcdef","command":"assert_scenario","id":"assert-1","expected_thread_id":"native-original-thread-id"}
```

The typed scenario requires the original native thread ID from the actual
selection, exactly four foreground Responses POSTs, two native title POSTs,
one preliminary response receipt, one terminal-switch receipt, and one final
response receipt. The observed native header on foreground POSTs 1, 3, and 4
must be A; foreground POST 2 must identify a distinct B.
The host-provided selected thread must match the observed A. Once provided,
the expected thread ID cannot change.
The zero-turn scenario omits it.
The result echoes `id` and `command`, with `type:"result"`, `ok`, `errors`,
`counters`, and `receipts_sha256`. Counters are `responses_requests` (all POSTs),
`foreground_responses_requests`, `title_responses_requests`, `catalog_reads`,
`elicitation_responses`, `widget_calls`,
`widget_late_attempts`, `resource_reads`, and `native_events`.

The stock TUI generates automatic titles in ephemeral threads through the
same model provider. Those requests may interleave with the four foreground
requests, so their arrival order cannot select a foreground stage. The peer
recognizes only canonical
`client_metadata["x-codex-turn-metadata"]` with `thread_source:"thread_title"`
and a `thread_id` matching the HTTP header. It also requires the frozen
one-title JSON schema, strict output, no advertised tools, and the exact
automatic title prompt for the preliminary or terminal-switch prompt. Each
source prompt has one title request, with distinct temporary IDs disjoint
from A and B. It returns a bounded JSON title through the same Responses SSE
encoding used by foreground messages. Unknown, malformed, repeated, or excess
inference remains a sticky failure. The zero-turn scenario still permits no
inference of either kind.

Before `assert_scenario`, the supervisor joins the asynchronous title responses
for at most five seconds, bounded by the remaining fixture lifetime and below
the host's existing eight-second command budget. The HTTP thread remains live
and no state lock is held across that wait. Both title SSE writes must finish;
any sticky failure wakes the supervisor immediately. Expiry records an explicit
failure rather than treating unfinished title work as success. `finish` still
stops HTTP admission, drains the current request, and rechecks the full receipts.

The host next completes original-view retirement, rejects the old app's late
request, closes the real terminal, and waits for its owned product tree to
exit. It then sends `finish` with a fresh ID. `finish` stops HTTP admission,
drains the current bounded request, and checks the full retained receipt set
again. It requires an earlier successful `assert_scenario`. A successful
finish result followed by exit zero is required. A failed finish exits one.
Malformed input, stdin EOF without finish, or timeout is failure; an internal
fatal result uses `id:null,command:"fatal"`. Startup failure before ready can
exit one with stderr and no ready/result, which is also failure.

## Native form and app

The MCP show tool exposes an ordinary object form with required integer
`count` and boolean `confirmed`. There are no defaults. The host enters
`7` and explicitly checks the boolean through real browser input. The peer
records the native accepted response before returning its original tool result.
The fixture deliberately leaves the production adapter's uncertain mutation
receipt unchanged; the independent native peer establishes consumption.

The app uses the standard MCP Apps initialization handshake and normal
`tools/call`. A real click on `native-fixture-action` sends the typed action
once. The native result is stored in `action_result` and displayed. No hosted
account, synthetic connector key, app resource-read action, or model call is
needed for the button. The initial HTML still uses the native resource route
and the production opaque-resource path through the host/browser.

Read-only app observations use `logonomic.test/app-observe` and
`logonomic.test/app-observation`. Requests require the exact parent source and
`vnm-ui://sandbox` origin, version 1, fixture ID, nonce, and request ID. Replies
preserve those fields and include a fresh `document_id`, button identity,
clipped CSS bounds/enabled/visible/focused state, viewport dimensions and DPR,
scroll offsets, `initialized`, `status`, `tool_result`, `action_result`,
`action_count`, and `late_attempted`. The parent proxy and host additionally
validate exact current frame, origin, opaque resource ID/version, and document.
Observations never trigger input, mutate fields, or dispatch commands.

On actual `ui/resource-teardown`, an already observed document emits
`logonomic.test/app-teardown-observation` with version, fixture ID, cached nonce,
document ID, the native JSON-RPC `teardown_request_id` without type conversion,
`late_attempted:true`, and `action_count`. It then attempts a normal tools/call
with `{"count":8,"confirmed":true,"late":true}` and acknowledges teardown.
The optional boolean `late` is part of the native tool schema, so argument
rejection cannot impersonate authority revocation. The host distinguishes
capability-driven document replacement from final old-view retirement using
its current phase and captured document identity. The native peer must record
zero late calls in either case.

## Source oracle

`stock.json` records the frozen auxiliary input, not a production compatibility
ceiling. Its official source is
[`3abf31016e5dce07567454292571151829135df0`](https://github.com/openai/codex/tree/3abf31016e5dce07567454292571151829135df0).
The earlier inspected `839e4aa62184a81d2b38ae866a64c4966a51b9b8` is distinct.
The required stock protocol and lifecycle evidence lives in that release's
`app-server-protocol/src/protocol/v2/mcp.rs`,
`app-server/src/request_processors/mcp_processor.rs`,
`core/src/mcp_tool_call.rs`, and `tui/src/app/session_lifecycle.rs`.
The Responses function call's optional namespace is defined in
`protocol/src/models.rs`, alongside the message and input-text shapes used to
validate the latest user prompt. Native HTTP thread identity comes from
`codex-api/src/requests/headers.rs` and `core/src/client.rs`; the terminal
handoff ordering comes from `tui/src/app/session_lifecycle.rs`.
Automatic titles and their prompt/schema come from `tui/src/app/thread_title.rs`;
`tui/src/temporary_structured_request.rs` sets the ephemeral `thread_title`
source and disables tools. `protocol/src/protocol.rs` serializes that source
as a string, `core/src/responses_metadata.rs` places it in canonical request
metadata, and `codex-api/src/common.rs` defines the output-format wire shape.
The strict schema flag comes from `core/src/session/turn.rs`; the temporary
title is not a Guardian session. The focused `codex_native_chat_fixture_tests`
regression exercises these source-defined requests and the unchanged
foreground stages and rejection boundaries without substituting for a native run.
Only actual execution through the maintained
actual-main gate establishes native integration; inert script checks and
protocol stand-ins do not.
