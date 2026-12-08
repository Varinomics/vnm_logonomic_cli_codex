# Live session chat

`session-chat@1` is independently negotiated at launch. Its private preparation
binds the verified original executable, account and SQLite store. It does not
derive availability from conversation export or mailbox wake. Ordinary launches
remain available when the live contract cannot be established. The host can
show its header toggle before the first native session ID, while the provider
waits for authoritative native identity and a supported current rollout.

The add-on resolves that exact UUID through the prepared `state_5.sqlite` store,
arms native observation of the selected rollout and store metadata, then captures
initial history. It preserves native record order, phases, tool blocks and
supported rollback semantics. Compressed, referenced or unsupported histories
report explicit unavailability; they do not fall back to another profile or
terminal text. A store row selecting another rollout invalidates the subscription
so reopening can bind a fresh source.

The shared filesystem Service delivers real changes. Idle observe-window expiry
performs no transcript read, directory scan or export. Native JSONL acquisition
retains decoding state; unchanged records are not parsed or sent again. Because
an OS modified event cannot prove that a file was only appended, each actual
transcript mutation verifies the complete retained prefix with SHA256. A changed
prefix, replacement, truncation or lost native detail rebuilds the projection.
This verification costs O(retained file bytes) per coalesced real change; it is
distinct from incremental decoding and bounded update delivery. Store-only
events recheck native source selection without rereading the rollout.

Human submission uses native `thread/queue/add` with the original thread UUID
and a `logonomic-chat:` client message identity. The short control connection
does not load or resume a conversation. Codex's original external-queue watcher
owns delivery into its existing TUI; draft text and native approvals remain
under Codex's control. Mailbox reminder suppression does not suppress deliberate
human input. The original process must have the verified queue watcher support
introduced in 0.149.0; installing a newer executable cannot upgrade an already
running older process.

Accepted means a matching native queue receipt was received. It does not mean a
model turn finished. A lost or mismatched response after dispatch is uncertain
and is never automatically retried. Closing chat releases observation while an
already-dispatched request retains its final or uncertain result. Native ID,
launch generation and host activation changes require a new subscription.

The SDK bounds retained normalized records to 8MiB/16384 records, pages to 16
changes and 96KiB encoded JSON, and admitted message IDs to 1024 per stream.
Native JSONL acquisition is bounded to 64MiB with 8MiB rows; exceeding a bound
requires resynchronization instead of silent truncation. Provider registries
bound active streams and retired identities; closed IDs cannot be reused.

`codex_chat_tests` uses real file notifications and a native-schema SQLite
fixture. `codex_session_wake_tests` exercises the genuine provider input path
against the fixture native CLI. Passing them qualifies these contracts, not a
live installed CLI, every native version or another operating system.

Native queue behavior is documented against
[Codex's external queue](https://github.com/openai/codex/tree/rust-v0.160.0/codex-rs/core/src)
and the package's existing [wake integration](integration.md#live-session-wake).
