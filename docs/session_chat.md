# Native rich session chat

`session-chat@2` independently negotiates rich chat for a newly prepared native
interactive launch. The package uses the **stock Codex app-server and TUI**.
`helpers/codex_chat_relay` owns one `codex app-server --listen stdio://` process
and starts the original verified TUI with `--remote` and
`--remote-auth-token-env`. Both views use that same runtime. Codex is not forked.

The provider checks the selected executable's native help for the remote
transport before offering chat. Unsupported launch options or unavailable
transport leave chat unavailable while preserving ordinary launch. Explicit
profiles, extra `--add-dir` roots and an already remote launcher currently need
native remote-launch handling beyond this offer; preparation does not discard
those settings. Native configuration, selected account, working directory and
explicit sandbox/approval overrides stay with the owning runtime.

## Explicit live selection

The host lists live conversation candidates and opens the exact conversation
chosen by the user. A chat stream never follows terminal identity or attention
changes. Terminal `/new` and `/resume` can move the TUI to another conversation
while the selected rich conversation retains its own native subscription.

The relay holds the stock app-server subscription for each terminal/rich owner.
A terminal unsubscribe releases its terminal holder; the upstream unsubscribe
is sent when the final holder leaves. Selection and holder acquisition occur
atomically in the relay's event loop. Chat cannot call `thread/resume`, so a
saved conversation cannot be silently cold-loaded after a list/open race.
Native archive, deletion, closure, account changes and runtime shutdown revoke
affected rich authority. Closing the terminal stops the owned runtime. A
selected rich subscription stays bound independently of presentation visibility;
its native holder is released when that subscription closes.

Private loopback WebSocket connections use a per-launch bearer token and reject
browser Origin requests. The adapter discovers the endpoint from a user-only
registration file bound to its launch nonce. It watches registration creation
through native file notifications. **There are no transcript reads, transcript
watchers, directory scans or export-to-chat conversions.** Message acquisition
comes from the live native JSON-RPC connection.

## Native content and input

The provider retains native item and turn identities, source ordering, phase,
lifecycle state and structured values. It maps user/assistant Markdown,
reasoning, plans, command/file/tool activity, tool results and native media to
typed ordered blocks. Markdown code fences, including Mermaid, stay intact for
the shared renderer. Later native item updates increment block revisions; the
shared channel sends bounded acknowledged changes and text append chunks.
A confined conversation does not show that Codex has shortened its context.

Native resume snapshots are captured in the same subscription ordering as
subsequent events. A lazy TUI resume requests a bounded native full-item page.
The relay sends each item and pending request separately on the private
connection. The adapter replaces the view only after the final reset arrives.
The result explicitly distinguishes complete history from a retained window;
it never claims that a truncated page is the whole conversation. One that begins
with `thread/start` is complete, although Codex stores it in pages too. Native revert
events remove the known reverted suffix and reset content/resource authority.
An uncorrelated history replacement requires a fresh selection.

Text input uses native `turn/start`. Codex gives it to a running turn or starts
one. `turn/steer` would need the active turn, and a message sent while that ends
would be refused. Generic file input is unavailable because the inspected native
`UserInput` union has no arbitrary-file variant. The provider does not replace
or inject the TUI editor draft.

Since Codex takes input during a turn, `input_available` does not tell whether
it works. `session-chat-activity@1` does: `working` follows `turn/started` and
`turn/completed`, and in a thread that was loaded with a running turn the status
of its last turn.

`session-chat-interrupt@1` ends the running turn with `turn/interrupt`. Codex
answers that only when the turn is over, so the receipt does not wait for it. A
confined conversation finishes the calls of the host's tools first that the relay
has begun: the turn is interrupted when Codex has reported them complete, and
with that has their results. A call that comes after the request is answered with
the sentence that nothing was done, and shows as cancelled. Codex drops the
messages that it had taken into the turn and not yet put into the conversation.
The relay releases those messages and their attachments when Codex confirms
the interruption. The receipt identifies which turn took a message, even when
that receipt arrives after the interruption.

A note of `session-chat-note@2` goes with the turn as `additionalContext` of
the kind `application`. Codex gives it to the model as a message of the
developer and makes no item of it, so no view shows it. Codex leaves out a
context that is equal to the last one with the same name. The provider gives
each submitted message its own native client ID and uses it to name its note.
Two views may use the same operation ID without sharing a message or
suppressing an equal note. Replaying a submission in the same view returns
the recorded receipt without sending another message.

Native local media and inline image/audio data are captured as immutable opaque
resources. Missing media remains explicitly unavailable; native URLs are not
interpreted as host filesystem paths. Large tool data, schemas and widget data
use resource-backed JSON rather than truncation or string conversion. Resource
reads are bounded by the shared contract and revoked with their stream/reset.

Codex is given an attached picture or sound itself and not the path of its
file. The conversation therefore shows it, under its name, also when the file is
gone.

The shared contract allows 64 MiB per resource, measured before base64 encoding.
The provider rejects a larger attachment before sending the turn. Each picture
or sound has its own allowance, including in a view opened later. The private
transport checks each serialized message against Qt's WebSocket message limit.

## Questions, approvals and receipts

Native pending request IDs are separate from content blocks. The provider maps
command/file approvals, exact requested permission grants with turn/session
scope, `requestUserInput` questions, standard MCP schema forms and URL
elicitations. Other native requests remain visible as unsupported rich responses
and stay under the stock terminal's handling.

Approval choices retain native JSON values; a permission decision cannot grant
more than the profile in that request. Forms preserve booleans, numbers, arrays
and objects. Native request resolution removes the corresponding form in both
views. The relay claims each native request once, so a response already forwarded
from the terminal cannot later be replaced by a stale rich response.

All submissions, request responses and widget actions use the SDK's shared
operation-ID ledger. Turn submissions and widget actions require their matching
native RPC acknowledgement for an accepted receipt. Pending-request answers use
JSON-RPC responses, for which stock Codex provides no winning-answer
acknowledgement: `serverRequest/resolved` also follows native withdrawal. A
dispatched answer therefore retains an uncertain receipt even after resolution,
and the resolved request loses response authority. The provider does not infer
acceptance from a disappearing prompt. Transport loss or rich authority loss
after dispatch also remains uncertain and is never automatically retried.
Closing a view revokes new operations while retaining already-admitted receipts.
Request revisions advance when a request is withdrawn and reintroduced.

Rich projection failures and account notifications retire rich authority while
preserving a still-live terminal callback and its first-response claim. Native
resolution, thread teardown, revert and runtime exit retire the callback route.
Ordinary holder release alone does not establish that the native callback ended.

## MCP Apps and original authority

For a completed native MCP tool call with an app resource, the provider reads
HTML through `mcpServer/resource/read`. Hosted `codex_apps` reads use the original
`originCallId`; ordinary MCP reads use the exact native server/environment
registration. Returned CSP, permissions, metadata, structured tool input and
output remain available to the shared sandboxed MCP Apps renderer.

An app action carries the exact selected stream, message, record, widget,
tool-call and widget resource/version identities. The provider selects the
native server and environment from the original tool call. It advertises only
current app-visible tools and rechecks that native catalog before dispatch.
Native MCP startup/catalog changes retire old widget authority.

Hosted Apps additionally retain the original connector and account. Native
Codex resolves the account from catalog `_meta.link_id`, except when
`_meta._codex_apps.requires_explicit_link_id` requires `arguments.link_id`.
The provider applies those same rules: a catalog account must match the origin;
an explicit selector is locked to the original link and a conflicting supplied
selector is rejected. An explicitly unauthenticated origin is allowed only with
matching native catalog identity. The browser cannot supply server, environment,
account-routing metadata or an arbitrary resource URI. Missing original account
evidence leaves that widget's actions unavailable.

Supported native actions use `mcpServer/tool/call`. The browser bridge receives
native content, structured results, metadata and tool errors. A tool catalog
entry is permission to expose the native route, not a bypass of the native
runtime's enabled-tool or network policy checks.

## Confined launches

A launch with `tool-confinement@2` runs Codex in the person's own profile, with
the sign-in, the providers and the model that the person has set up there. Codex
renews the sign-in itself, as in any other session, and the package never reads
it. Only `codex` without options can be confined; the search offers every signed-in
profile, and `CODEX_HOME` of the launcher or of the environment selects one.

The packaged relay is the only client of the app-server then; no Codex terminal
page runs. It starts one ephemeral thread with `isolatedDynamicTools`, no
environments and the host's instructions. In such a thread Codex leaves out the
person's hooks, MCP servers, plug-ins, skills, instructions and memories, and it
has no tool of its own. The relay starts the host's MCP server, offers its tools
as dynamic tools, and passes on the calls. A tool that the server does not list,
or the end of the server, ends the program.

Before the launch the adapter asks this Codex with a private, empty home which
tools it offers a model in such a thread. The message goes to a receiver on the
loopback interface. Anything but exactly the host's tools gives
`tool_confinement_unavailable`. A Codex whose answer to `thread/start` does not
confirm the isolation gives `tool_confinement_capability_missing`. While the
conversation runs, any other kind of item or request ends it with
`tool_confinement_violated`.

Codex stores nothing of an ephemeral thread, neither in the profile nor elsewhere.
The relay therefore records the conversation in `conversation.jsonl` in the host's
conversation directory: the person's messages with their notes, pictures and sound,
the answers, and the calls of the host's tools with their results, as items of the
Responses API. A message is in it from the moment in which Codex puts it into the
conversation.
Codex's own thinking is not among them. When the host goes on with this
conversation, the relay gives these items to the new thread with
`thread/inject_items` before the first turn. Past calls are never executed again.
A call cut off before its result stays unanswered.

An explicit continuation requires a readable history containing a user message.
Missing or empty history, damaged records and a refusal of `thread/inject_items`
give the host `conversation_unavailable`. A developer note belongs to its
following user message. A second note in its place or invalid base64 in a
picture or sound causes refusal before injection, leaving the file intact.
If a write ended partway through the last line, even within a UTF-8 character
or a JSON escape, the relay restores the preceding usable records and removes
the unfinished suffix only after Codex accepts them. A complete note without
its user message still requires refusal. A conversation that cannot be recorded
ends the program.

Codex's database, its log and its temporary files go to the host's run directory,
and the person's own telemetry is switched off. Codex asks nobody but the person's provider. In the
profile it writes the identifier of its installation and the log of its sandbox,
which hold nothing of the conversation.

A profile without a sign-in gives `sign_in_required`. A sign-in that has ended, or
that a provider refuses, gives it with the first message.

## Packaging and focused verification

The actual Qt package recipe places the adapter in `adapter/` and native helpers
in `helpers/`, matching the host's helper-directory contract and launch tokens.
Linux helpers use an executable-relative RPATH to the single runtime closure in
`adapter/`; macOS uses the native deployer's loader-relative runtime paths;
Windows uses identical selected app-local DLL copies in each importing program
directory. Qt Network and WebSockets acquisition, source notices, SBOM inputs
and Linux runtime hashes are part of the owning package recipe.

`codex_chat_tests` launches the **actual packaged relay** and exercises the
production preparation and provider adapter against a deterministic native
app-server/TUI protocol fixture. It covers explicit live selection, original
conversation retention across terminal navigation, typed streaming blocks,
forms, replay and distinct native messages across views, terminal/rich
request arbitration, original-account widget actions,
opaque resources, final-holder release, cold-resume refusal and terminal exit.
Response-lifetime cases model both a consumed answer and withdrawal before the
late answer arrives, require uncertain receipts and unchanged operation replay,
and verify terminal callbacks after account changes and missing rich history.
Native revert, close and runtime-exit cases verify
the corresponding retirement. The fixture records callback consumption in its
own native stand-in; that observation is not exposed as an invented native ACK.
It replaces the old rollout-file/SQLite chat fixture.

`codex_chat_retention_tests` exercises continuation and refusal, interrupted
inputs, paged text, attachment limits and resource reads from a second view.
On Windows it also measures the relay's private memory after repeated
interruptions discard attachments.
`codex_chat_restoration_tests` checks note and message pairs across restarts,
including an interrupted turn shared by two views. It verifies refusal of
damaged records and recovery after a write ends within a character.

Stock interactive-runtime qualification uses Logonomic's actual launcher,
original terminal PTY and sandboxed browser with the packaged provider. Its
separate no-turn and established-conversation scenarios verify that the selected
rich conversation survives terminal navigation while hidden. Deterministic
loopback Responses and native MCP peers supply the turns, typed form and app
action described in [the native fixture contract](../tests/native_chat/README.md).
Externally connected Apps remain separate integration evidence.

Native mapping references are the installed `codex app-server generate-ts
--experimental` schema and the corresponding upstream
[app-server protocol and processors](https://github.com/openai/codex/tree/839e4aa62184a81d2b38ae866a64c4966a51b9b8/codex-rs/app-server),
[native pending-response and withdrawal handling](https://github.com/openai/codex/blob/839e4aa62184a81d2b38ae866a64c4966a51b9b8/codex-rs/app-server/src/thread_state.rs),
[stock remote TUI](https://github.com/openai/codex/blob/839e4aa62184a81d2b38ae866a64c4966a51b9b8/codex-rs/tui/src/lib.rs),
and [native Apps account-selection rules](https://github.com/openai/codex/blob/839e4aa62184a81d2b38ae866a64c4966a51b9b8/codex-rs/core/src/mcp_tool_call/account.rs).
