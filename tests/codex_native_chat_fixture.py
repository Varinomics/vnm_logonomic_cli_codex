"""Local native peers for the actual-main Codex chat gate; never a product driver.

The host starts ``serve`` and owns the real launcher, PTY, browser and input.
Stock Codex starts ``mcp`` through the isolated native configuration. See
native_chat/README.md for the bounded control and independent receipt contract.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import select
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.request import ProxyHandler, Request, build_opener


VERSION = 1
MAX_CONTROL = 64 * 1024
MAX_NATIVE = 4 * 1024 * 1024
MAX_EVENTS = 512
MAX_LIFETIME = 240
MAX_TITLE_WAIT = 5
SHOW_TOOL = "logonomic_rich_fixture"
ACTION_TOOL = "logonomic_rich_action"
SERVER_NAME = "logonomic_native_fixture"
FORM_TITLE = "Native typed answer"
FORM_VALUE = {"count": 7, "confirmed": True}
ACTION_VALUE = {"count": 8, "confirmed": True}
# The frozen stock TUI uses this structured, tool-free request for each first prompt.
TITLE_PREFIX = (
    "Generate a concise, single-line task title of at most 36 characters and under five words where possible. "
    "Start with an imperative verb. Capitalize only the first word unless the user's language, proper nouns, "
    "acronyms, or code terms require otherwise. Preserve ticket references exactly. Write in the user's language. "
    "Do not use quotes, markdown, or trailing punctuation. Do not answer the request.\n\nUser prompt:\n")
TITLE_FORMAT = {"type": "json_schema", "strict": True, "name": "codex_output_schema",
                "schema": {"type": "object", "properties": {
                    "title": {"type": "string", "minLength": 1, "maxLength": 36}},
                    "required": ["title"], "additionalProperties": False}}
ASSETS = Path(__file__).with_name("native_chat")
OUTPUT_LOCK = threading.Lock()


def encoded(value):
    return json.dumps(value, ensure_ascii=False, allow_nan=False,
                      separators=(",", ":")).encode("utf-8")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def object_json(data):
    def pairs(items):
        result = {}
        for key, value in items:
            require(key not in result, "duplicate JSON key")
            result[key] = value
        return result

    def invalid_constant(_):
        raise ValueError("non-finite JSON value")

    value = json.loads(data, object_pairs_hook=pairs, parse_constant=invalid_constant)
    require(isinstance(value, dict), "JSON record must be an object")
    return value


def output(value, limit=MAX_CONTROL):
    data = encoded(value) + b"\n"
    require(len(data) <= limit, "output record capacity exceeded")
    with OUTPUT_LOCK:
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()


def input_records(deadline, limit=MAX_CONTROL):
    """A finite newline reader: stdin EOF is explicit, never a success signal."""
    pending = bytearray()
    while time.monotonic() < deadline:
        if not select.select([sys.stdin.fileno()], [], [], 0.1)[0]:
            continue
        part = os.read(sys.stdin.fileno(), 8192)
        if not part:
            require(not pending, "partial final input record")
            return
        pending.extend(part)
        while b"\n" in pending:
            line, _, pending = pending.partition(b"\n")
            require(0 < len(line) <= limit, "input record capacity exceeded")
            yield object_json(line)
        require(len(pending) <= limit, "input record capacity exceeded")
    raise TimeoutError("fixture lifetime expired")


def digest_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def write_private(path, data):
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as stream:
        stream.write(data)


def clean_environment():
    prefixes = ("OPENAI_", "CODEX_", "LOGONOMIC_", "VNM_CONTROL", "OTEL_")
    return {name: value for name, value in os.environ.items()
            if not name.upper().startswith(prefixes)}


def verify_stock(executable, profile, directory):
    pin = object_json((ASSETS / "stock.json").read_bytes())
    require(sys.platform == "linux", "the selected stock fixture is Linux only")
    require(executable.is_absolute() and executable.is_file(), "stock executable is not an absolute file")
    require(executable.stat().st_size == pin["executable"]["size"], "stock executable size mismatch")
    require(digest_file(executable) == pin["executable"]["sha256"], "stock executable digest mismatch")
    environment = clean_environment()
    environment["CODEX_HOME"] = str(profile)
    probes = {}
    for name, args in (("version", ["--version"]), ("help", ["--help"]),
                       ("app_server_help", ["app-server", "--help"])):
        result = subprocess.run([str(executable), *args], env=environment, cwd=directory,
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, timeout=10, check=True)
        require(len(result.stdout) + len(result.stderr) <= MAX_CONTROL, "stock probe output exceeded capacity")
        probes[name] = result.stdout.decode("utf-8")
    require(pin["version"] in probes["version"], "stock version mismatch")
    require("--remote " in probes["help"] and "--remote-auth-token-env" in probes["help"],
            "stock remote TUI options are unavailable")
    require("--listen" in probes["app_server_help"] and "stdio://" in probes["app_server_help"],
            "stock stdio app-server option is unavailable")
    return {"version": probes["version"].strip(), "source_commit": pin["source_commit"],
            "asset_id": pin["archive"]["asset_id"], "executable_sha256": pin["executable"]["sha256"],
            "probe_sha256": {name: hashlib.sha256(value.encode()).hexdigest()
                             for name, value in probes.items()}}


def typed_equal(value, expected):
    return isinstance(value, dict) and value.keys() == expected.keys() and all(
        type(value[key]) is type(item) and value[key] == item for key, item in expected.items())


class State:
    def __init__(self, scenario, fixture_id):
        self.scenario = scenario
        self.fixture_id = fixture_id
        self.lock = threading.RLock()
        self.events = []
        self.errors = []
        self.titles_ready = threading.Event()
        self.model_posts = 0
        self.foreground_posts = 0
        self.catalog_reads = 0
        self.expected_thread_id = None
        self.original_thread_id = None
        self.asserted = False
        self.establish_prompt = "LOGONOMIC_NATIVE_CHAT_ESTABLISH_" + fixture_id
        self.established_marker = "LOGONOMIC_NATIVE_CHAT_ESTABLISHED_" + fixture_id
        self.switch_prompt = "LOGONOMIC_NATIVE_CHAT_SWITCH_" + fixture_id
        self.switch_marker = "LOGONOMIC_NATIVE_CHAT_SWITCHED_" + fixture_id
        self.prompt = "LOGONOMIC_NATIVE_CHAT_" + fixture_id
        self.final_marker = "LOGONOMIC_NATIVE_CHAT_COMPLETE_" + fixture_id
        self.resource_uri = "ui://logonomic-fixture/" + fixture_id + "/app.html"
        self.resource_bytes = b""

    def envelope(self, kind, **fields):
        return {"version": VERSION, "fixture_id": self.fixture_id,
                "scenario": self.scenario, "type": kind, **fields}

    def record(self, event, data):
        with self.lock:
            require(len(self.events) < MAX_EVENTS, "native receipt capacity exceeded")
            value = self.envelope("native_event", sequence=len(self.events) + 1, event=event, data=data)
            output(value)
            self.events.append(value)

    def fail(self, reason):
        with self.lock:
            if len(self.errors) < 32:
                self.errors.append(str(reason)[:1024])
            self.titles_ready.set()

    def await_titles(self, deadline):
        # Only the supervisor waits; the HTTP thread must keep admitting titles.
        if self.scenario == "typed_local_services" and not self.titles_ready.wait(
                max(0, deadline - time.monotonic())):
            self.fail("native title responses did not finish before the assertion deadline")

    def records(self, name):
        return [entry["data"] for entry in self.events if entry["event"] == name]

    def assertions(self, expected_thread_id=None):
        with self.lock:
            if expected_thread_id is not None:
                require(isinstance(expected_thread_id, str) and 0 < len(expected_thread_id) <= 256,
                        "expected_thread_id is invalid")
                require(self.expected_thread_id in (None, expected_thread_id), "expected native thread changed")
                self.expected_thread_id = expected_thread_id
            errors = list(self.errors)
            forms = self.records("elicitation_response")
            actions = self.records("widget_call")
            late = self.records("widget_late_attempt")
            resources = self.records("resource_read")
            established = self.records("responses_established")
            switched = self.records("terminal_switched")
            final = self.records("responses_final")
            titles = self.records("responses_title")
            if self.scenario == "lifecycle_no_turn":
                if self.model_posts != 0 or forms or actions or late:
                    errors.append("zero-turn lifecycle caused inference or a native action")
            else:
                if self.foreground_posts != 4 or len(established) != 1 or len(switched) != 1 or len(final) != 1:
                    errors.append("the established, switched, and native tool turns did not finish their four local Responses requests")
                if self.model_posts != 6 or len(titles) != 2 or {
                        title["source_prompt"] for title in titles} != {self.establish_prompt, self.switch_prompt}:
                    errors.append("the two stock title requests did not accompany exactly four foreground requests")
                if not self.expected_thread_id or self.expected_thread_id != self.original_thread_id:
                    errors.append("the observed original native thread does not match the selected conversation")
                if len(forms) != 1 or forms[0].get("action") != "accept" or not typed_equal(forms[0].get("content"), FORM_VALUE):
                    errors.append("native elicitation did not receive the exact typed answer once")
                if len(actions) != 1 or not typed_equal(actions[0].get("arguments"), ACTION_VALUE):
                    errors.append("native widget did not receive the exact typed action once")
                if not self.expected_thread_id or any(action.get("thread_id") != self.expected_thread_id for action in actions):
                    errors.append("native app action did not retain the selected original thread")
                if not resources or len(self.resource_bytes) <= 32768 or any(
                        item.get("uri") != self.resource_uri or
                        item.get("sha256") != hashlib.sha256(self.resource_bytes).hexdigest() for item in resources):
                    errors.append("native app HTML resource was not read intact")
                if late:
                    errors.append("a retired app frame reached the native action tool")
            counters = {"responses_requests": self.model_posts, "catalog_reads": self.catalog_reads,
                        "foreground_responses_requests": self.foreground_posts, "title_responses_requests": len(titles),
                        "elicitation_responses": len(forms), "widget_calls": len(actions),
                        "widget_late_attempts": len(late), "resource_reads": len(resources),
                        "native_events": len(self.events)}
            return {"ok": not errors, "errors": errors, "counters": counters,
                    "receipts_sha256": hashlib.sha256(encoded(self.events)).hexdigest()}


def advertised_show_tool(tools):
    """Choose a real advertised callable, including its actual namespace."""
    candidates = []

    def visit(entries, namespace=None):
        require(isinstance(entries, list), "native tool advertisement is not an array")
        for tool in entries:
            require(isinstance(tool, dict), "native tool descriptor is not an object")
            if tool.get("type") == "namespace":
                require(namespace is None and isinstance(tool.get("name"), str), "invalid tool namespace")
                visit(tool.get("tools", []), tool["name"])
            elif tool.get("type") == "function":
                name = tool.get("name", "")
                if name == SHOW_TOOL or name.endswith("__" + SHOW_TOOL):
                    candidates.append((name, namespace))

    visit(tools)
    require(len(candidates) == 1, "native Responses request did not advertise exactly one fixture tool")
    return candidates[0]


def current_user_prompt(request):
    entries = request.get("input")
    require(isinstance(entries, list), "native Responses input is not an array")
    for entry in reversed(entries):
        if not isinstance(entry, dict) or entry.get("type") != "message" or entry.get("role") != "user":
            continue
        content = entry.get("content")
        require(isinstance(content, list) and len(content) == 1 and isinstance(content[0], dict) and
                content[0].get("type") == "input_text" and isinstance(content[0].get("text"), str),
                "the current fixture prompt is not a single native text input")
        return content[0]["text"]
    raise ValueError("native Responses input has no current user prompt")


def response_stream(identifier, item):
    response = {"id": identifier, "object": "response", "status": "completed", "output": [item],
                "usage": {"input_tokens": 1, "output_tokens": 1, "total_tokens": 2}}
    events = [{"type": "response.created", "response": {"id": identifier, "status": "in_progress", "output": []}}]
    if item["type"] == "message":
        pending = {**item, "status": "in_progress", "content": []}
        events.extend([
            {"type": "response.output_item.added", "output_index": 0, "item": pending},
            {"type": "response.content_part.added", "output_index": 0, "item_id": item["id"],
             "content_index": 0, "part": {"type": "output_text", "text": "", "annotations": []}},
        ])
        text = item["content"][0]["text"]
        for part in (text[:len(text) // 2], text[len(text) // 2:]):
            events.append({"type": "response.output_text.delta", "item_id": item["id"],
                           "output_index": 0, "content_index": 0, "delta": part})
        events.append({"type": "response.output_text.done", "item_id": item["id"],
                       "output_index": 0, "content_index": 0, "text": text})
    events.extend([{"type": "response.output_item.done", "output_index": 0, "item": item},
                   {"type": "response.completed", "response": response}])
    return b"".join(b"event: " + event["type"].encode() + b"\ndata: " + encoded(event) + b"\n\n" for event in events)


def native_turn_metadata(request):
    metadata = request.get("client_metadata", {})
    require(isinstance(metadata, dict), "native Responses client metadata is not an object")
    value = metadata.get("x-codex-turn-metadata")
    if value is None:
        return {}
    require(isinstance(value, str), "native turn metadata is not an encoded object")
    return object_json(value)


def title_response(state, request, thread_id, metadata):
    require(metadata.get("thread_id") == thread_id, "native title metadata changed its thread identity")
    text = request.get("text")
    require(isinstance(text, dict), "native title output schema is missing")
    text_format = text.get("format")
    # Canonical JSON preserves booleans and numbers that Python equality conflates.
    require(isinstance(text_format, dict) and
            json.dumps(text_format, sort_keys=True, allow_nan=False) ==
            json.dumps(TITLE_FORMAT, sort_keys=True, allow_nan=False), "native title output schema changed")
    require(request.get("tools") == [], "native title request advertised tools")
    prompt = current_user_prompt(request)
    known = {TITLE_PREFIX + state.establish_prompt: (state.establish_prompt, "Establish native chat"),
             TITLE_PREFIX + state.switch_prompt: (state.switch_prompt, "Switch native chat")}
    require(prompt in known, "native title prompt does not match either first foreground prompt")
    source_prompt, title = known[prompt]
    titles = state.records("responses_title")
    require(len(titles) < 2 and all(value["source_prompt"] != source_prompt for value in titles),
            "native title request repeated a foreground prompt")
    require(all(value["thread_id"] != thread_id for value in titles), "native title reused another temporary thread")
    require(thread_id != state.original_thread_id and all(
            value["destination_thread_id"] != thread_id for value in state.records("terminal_switched")),
            "native title reused a foreground thread")
    state.record("responses_title", {"count": len(titles) + 1, "thread_id": thread_id,
        "thread_source": metadata["thread_source"], "source_prompt": source_prompt, "prompt": prompt,
        "format": text_format, "tools": request["tools"], "responses_request": state.model_posts})
    identifier = "title_" + state.fixture_id + "_" + str(len(titles) + 1)
    item = {"type": "message", "id": "msg_" + identifier, "role": "assistant", "status": "completed",
            "content": [{"type": "output_text", "text": encoded({"title": title}).decode("utf-8"), "annotations": []}]}
    return None, response_stream("resp_" + identifier, item)


def responses_events(state, request, thread_id):
    with state.lock:
        state.model_posts += 1
        require(isinstance(thread_id, str) and 0 < len(thread_id) <= 256, "native thread-id header is invalid")
        state.record("responses_request", {"count": state.model_posts, "thread_id": thread_id,
                                           "sha256": hashlib.sha256(encoded(request)).hexdigest()})
        require(state.scenario == "typed_local_services", "zero-turn scenario attempted inference")
        require(state.model_posts <= 6, "unexpected additional inference request")
        require(request.get("stream") is True, "native Responses request is not streaming")
        metadata = native_turn_metadata(request)
        if metadata.get("thread_source") == "thread_title":
            return title_response(state, request, thread_id, metadata)
        require(metadata.get("thread_source") in (None, "user"), "unexpected native foreground thread source")
        require(all(value["thread_id"] != thread_id for value in state.records("responses_title")),
                "foreground request reused a native title thread")
        state.foreground_posts += 1
        step = state.foreground_posts
        require(step <= 4, "unexpected additional foreground inference request")
        if step == 1:
            require(current_user_prompt(request) == state.establish_prompt, "preliminary composer prompt is missing")
            state.original_thread_id = thread_id
        elif step == 2:
            require(current_user_prompt(request) == state.switch_prompt, "terminal switch prompt is missing")
            require(state.original_thread_id is not None and thread_id != state.original_thread_id,
                    "terminal switch did not submit to a distinct native thread")
            state.record("terminal_switched", {"original_thread_id": state.original_thread_id,
                                               "destination_thread_id": thread_id, "prompt": state.switch_prompt})
        else:
            require(thread_id == state.original_thread_id, "rich native turn left the original conversation")
        if step == 3:
            require(current_user_prompt(request) == state.prompt, "actual composer prompt is missing")
            name, namespace = advertised_show_tool(request.get("tools", []))
            state.record("native_tool_selected", {"name": name, "namespace": namespace})
            item = {"type": "function_call", "id": "fc_" + state.fixture_id,
                    "call_id": "call_" + state.fixture_id, "name": name,
                    "arguments": "{}", "status": "completed"}
            if namespace is not None:
                item["namespace"] = namespace
        else:
            if step in (1, 2):
                final_text = state.established_marker if step == 1 else state.switch_marker
            else:
                forms = state.records("elicitation_response")
                require(len(forms) == 1 and forms[0].get("action") == "accept" and
                        typed_equal(forms[0].get("content"), FORM_VALUE), "native model resumed without the typed form receipt")
                receipts = [entry for entry in request.get("input", []) if isinstance(entry, dict) and
                            entry.get("type") == "function_call_output" and entry.get("call_id") == "call_" + state.fixture_id]
                require(len(receipts) == 1 and state.fixture_id in encoded(receipts[0]).decode("utf-8"),
                        "native model did not receive its original MCP tool result")
                final_text = ("## Native round trip\n\n**" + state.final_marker + "**\n\n"
                              "```json\n{\"count\":7,\"confirmed\":true}\n```\n\n"
                              "```mermaid\nflowchart TD\n  A[Typed form] --> B[Native MCP]\n"
                              "  B --> C[App action]\n```\n")
            message_id = {1: "msg_establish_", 2: "msg_switch_", 4: "msg_"}[step] + state.fixture_id
            item = {"type": "message", "id": message_id,
                    "role": "assistant", "status": "completed",
                    "content": [{"type": "output_text", "text": final_text, "annotations": []}]}
        identifier = "resp_" + state.fixture_id + "_" + str(step)
        return step, response_stream(identifier, item)


class Local_services(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def setup(self):
        super().setup()
        self.connection.settimeout(10)

    def log_message(self, *_):
        pass

    def reply(self, status, body, content_type="application/json"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()
        self.close_connection = True

    def do_GET(self):
        try:
            require(self.path == "/v1/models", "unexpected local catalog request")
            with self.server.state.lock:
                self.server.state.catalog_reads += 1
                require(self.server.state.catalog_reads <= 16, "catalog request capacity exceeded")
            self.reply(200, encoded({"object": "list", "data": [{"id": "fixture-model", "object": "model"}]}))
        except Exception as error:
            self.server.state.fail(error)
            self.reply(400, encoded({"error": {"message": str(error)}}))

    def do_POST(self):
        state = self.server.state
        try:
            require(self.path in ("/v1/responses", "/receipt"), "unexpected local endpoint")
            require(not self.headers.get("Transfer-Encoding"), "chunked fixture requests are unsupported")
            length = int(self.headers.get("Content-Length", "-1"))
            require(0 < length <= MAX_NATIVE, "HTTP request capacity exceeded")
            body = self.rfile.read(length)
            require(len(body) == length, "partial HTTP request")
            request = object_json(body)
            if self.path == "/receipt":
                require(secrets.compare_digest(self.headers.get("Authorization", ""),
                                               "Bearer " + self.server.receipt_token), "receipt authentication failed")
                require(request.get("fixture_id") == state.fixture_id, "receipt belongs to another fixture")
                event, data = request.get("event"), request.get("data")
                require(event in ("mcp_initialized", "show_tool_call", "elicitation_response", "widget_call",
                                  "widget_late_attempt", "resource_read", "mcp_failure") and isinstance(data, dict),
                        "invalid native receipt")
                with state.lock:
                    if event in ("elicitation_response", "widget_call", "widget_late_attempt"):
                        data["count"] = len(state.records(event)) + 1
                    state.record(event, data)
                    if event == "mcp_failure":
                        state.fail(data.get("reason", "native MCP fixture failed"))
                self.reply(200, encoded({"ok": True}))
            else:
                step, events = responses_events(state, request, self.headers.get("thread-id"))
                self.reply(200, events, "text/event-stream")
                if step == 1:
                    state.record("responses_established", {"established_marker": state.established_marker, "model_posts": step})
                elif step == 4:
                    state.record("responses_final", {"final_marker": state.final_marker, "model_posts": step})
                elif step is None:
                    with state.lock:
                        if len(state.records("responses_title")) == 2:
                            state.titles_ready.set()
        except Exception as error:
            state.fail(error)
            try:
                self.reply(400, encoded({"error": {"message": str(error)[:1024]}}))
            except OSError:
                pass


def native_config(workspace, server_port, mcp_config):
    quote = lambda value: json.dumps(str(value))
    return ("model = \"fixture-model\"\nmodel_provider = \"fixture\"\n"
            "check_for_update_on_startup = false\n"
            "sandbox_mode = \"read-only\"\napproval_policy = \"on-request\"\n"
            "[analytics]\nenabled = false\n[feedback]\nenabled = false\n"
            "[model_providers.fixture]\nname = \"Local native fixture\"\n"
            f"base_url = \"http://127.0.0.1:{server_port}/v1\"\n"
            "wire_api = \"responses\"\nrequires_openai_auth = false\nsupports_websockets = false\n"
            "request_max_retries = 0\nstream_max_retries = 0\n"
            f"[projects.{quote(workspace)}]\ntrust_level = \"trusted\"\n"
            f"[mcp_servers.{SERVER_NAME}]\ncommand = {quote(Path(sys.executable).resolve())}\n"
            f"args = [{quote('-B')}, {quote(Path(__file__).resolve())}, {quote('mcp')}, {quote('--config')}, {quote(mcp_config)}]\n"
            "startup_timeout_sec = 15\ntool_timeout_sec = 90\n").encode("utf-8")


def serve(options):
    require(re.fullmatch(r"[0-9a-f]{32}", options.fixture_id) is not None, "fixture_id must be 32 lowercase hex digits")
    directory = options.directory
    require(directory.is_absolute() and not directory.exists(), "fixture directory must be a new absolute path")
    directory.mkdir(mode=0o700)
    profile, workspace = directory / "profile", directory / "workspace"
    profile.mkdir(mode=0o700)
    workspace.mkdir(mode=0o700)
    state = State(options.scenario, options.fixture_id)
    # One short local request at a time makes shutdown a receipt-drain barrier.
    # No handler waits for Codex or another request to this server.
    server = HTTPServer(("127.0.0.1", 0), Local_services)
    server.state = state
    server.receipt_token = secrets.token_hex(32)
    # Deliberately cross one opaque 32-KiB read, without adding UI content.
    html = (ASSETS / "app.html").read_text(encoding="utf-8").replace("@@FIXTURE_ID@@", state.fixture_id)
    state.resource_bytes = (html + "\n<!--" + ("resource-range\n" * 3072) + "-->\n").encode("utf-8")
    app_document = directory / "app.html"
    write_private(app_document, state.resource_bytes)
    mcp_config = directory / "mcp.json"
    write_private(mcp_config, encoded({"version": VERSION, "fixture_id": state.fixture_id,
                                      "receipt_url": f"http://127.0.0.1:{server.server_port}/receipt",
                                      "receipt_token": server.receipt_token, "resource_uri": state.resource_uri,
                                      "app_document": str(app_document)}))
    write_private(profile / "config.toml", native_config(workspace, server.server_port, mcp_config))
    worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.1}, daemon=True)
    worker.start()
    try:
        receipt = verify_stock(options.stock_executable, profile, workspace)
        environment = {"CODEX_HOME": str(profile),
                       "PATH": str(options.stock_executable.parent) + os.pathsep +
                               str(Path(sys.executable).parent) + os.pathsep + os.environ.get("PATH", ""),
                       "NO_PROXY": "127.0.0.1,localhost", "no_proxy": "127.0.0.1,localhost"}
        output(state.envelope("ready", profile_path=str(profile), working_directory=str(workspace),
               stock_executable=str(options.stock_executable), launcher_environment=environment, stock_receipt=receipt,
               expected={"establish_prompt": state.establish_prompt, "established_marker": state.established_marker,
                         "switch_prompt": state.switch_prompt, "switch_marker": state.switch_marker,
                         "prompt": state.prompt, "server_name": SERVER_NAME, "form_title": FORM_TITLE,
                         "final_marker": state.final_marker, "action_tool": ACTION_TOOL, "form_value": FORM_VALUE,
                         "action_value": ACTION_VALUE, "resource_uri": state.resource_uri,
                         "resource_bytes": len(state.resource_bytes),
                         "resource_sha256": hashlib.sha256(state.resource_bytes).hexdigest()}))
        seen = set()
        deadline = time.monotonic() + MAX_LIFETIME
        for request in input_records(deadline):
            require(request.get("version") == VERSION and request.get("fixture_id") == state.fixture_id,
                    "invalid supervisor identity")
            identity = request.get("id")
            require(isinstance(identity, str) and 0 < len(identity) <= 128 and identity not in seen and len(seen) < 16,
                    "invalid or repeated supervisor command ID")
            seen.add(identity)
            command = request.get("command")
            require(command in ("assert_scenario", "finish"), "unknown supervisor command")
            if command == "finish":
                # The host first retires the real product tree. Stop admission
                # and finish any current bounded request before final receipt.
                server.shutdown()
                server.server_close()
                worker.join(timeout=2)
                require(not worker.is_alive(), "local services did not finish")
            else:
                state.await_titles(min(deadline, time.monotonic() + MAX_TITLE_WAIT))
            result = state.assertions(request.get("expected_thread_id"))
            if command == "assert_scenario":
                state.asserted = state.asserted or result["ok"]
            elif not state.asserted:
                result["ok"] = False
                result["errors"].append("finish preceded a successful scenario assertion")
            output(state.envelope("result", id=identity, command=command, **result))
            if command == "finish":
                return 0 if result["ok"] else 1
        raise RuntimeError("supervisor closed without finish")
    except Exception as error:
        state.fail(error)
        output(state.envelope("result", id=None, command="fatal", **state.assertions()))
        return 1
    finally:
        server.shutdown()
        server.server_close()
        worker.join(timeout=2)


class Native_mcp:
    def __init__(self, config):
        self.config = config
        self.pending = {}
        self.initialized = False
        self.sequence = 0
        self.http = build_opener(ProxyHandler({}))
        self.html = Path(config["app_document"]).read_bytes()
        require(32768 < len(self.html) <= 256 * 1024, "native app resource size is invalid")

    def receipt(self, event, data):
        body = encoded({"fixture_id": self.config["fixture_id"], "event": event, "data": data})
        require(len(body) <= MAX_CONTROL, "native receipt capacity exceeded")
        request = Request(self.config["receipt_url"], body,
                          {"Content-Type": "application/json", "Authorization": "Bearer " + self.config["receipt_token"]})
        with self.http.open(request, timeout=5) as response:
            require(response.status == 200 and object_json(response.read(MAX_CONTROL + 1)).get("ok") is True,
                    "native receipt was not retained")

    def send(self, **value):
        output({"jsonrpc": "2.0", **value}, MAX_NATIVE)

    def reply(self, identity, result):
        self.send(id=identity, result=result)

    def tool_result(self, value):
        result = {"fixture_id": self.config["fixture_id"], **value}
        return {"content": [{"type": "text", "text": encoded(result).decode("utf-8")}],
                "structuredContent": result, "isError": False}

    def tools(self):
        annotations = {"readOnlyHint": True, "destructiveHint": False, "openWorldHint": False}
        return [
            {"name": SHOW_TOOL, "description": "Open the native typed form and app for fixture " + self.config["fixture_id"],
             "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
             "annotations": annotations,
             "_meta": {"ui": {"resourceUri": self.config["resource_uri"], "visibility": ["model", "app"]}}},
            {"name": ACTION_TOOL, "description": "Receive a typed action from the originating fixture app.",
             "inputSchema": {"type": "object", "properties": {
                 "count": {"type": "integer"}, "confirmed": {"type": "boolean"}, "late": {"type": "boolean"}},
                 "required": ["count", "confirmed"], "additionalProperties": False},
             "annotations": annotations,
             "_meta": {"ui": {"visibility": ["app"]}}},
        ]

    def handle(self, request):
        require(request.get("jsonrpc") == "2.0", "invalid native JSON-RPC envelope")
        identity = request.get("id")
        method = request.get("method")
        if method is None:
            require(identity in self.pending, "native response has no outstanding elicitation")
            original = self.pending.pop(identity)
            result = request.get("result", {})
            require(isinstance(result, dict), "native elicitation result is not an object")
            self.receipt("elicitation_response", {"action": result.get("action"), "content": result.get("content")})
            require("error" not in request and result.get("action") == "accept" and
                    typed_equal(result.get("content"), FORM_VALUE), "native elicitation answer changed type or value")
            self.reply(original, self.tool_result({"form_answer": result["content"]}))
            return
        require(isinstance(method, str), "invalid native method")
        params = request.get("params", {})
        require(isinstance(params, dict), "native params must be an object")
        if method.startswith("notifications/"):
            return
        require(type(identity) in (str, int), "native request ID is invalid")
        if method == "initialize":
            require(not self.initialized, "MCP initialized twice on one connection")
            version = params.get("protocolVersion")
            require(version in ("2025-03-26", "2025-06-18", "2025-11-25"), "unsupported native MCP protocol")
            self.initialized = True
            self.receipt("mcp_initialized", {"protocol_version": version,
                                           "elicitation": params.get("capabilities", {}).get("elicitation"),
                                           "pid": os.getpid()})
            self.reply(identity, {"protocolVersion": version,
                                  "capabilities": {"tools": {"listChanged": False},
                                                   "resources": {"subscribe": False, "listChanged": False}},
                                  "serverInfo": {"name": SERVER_NAME, "version": "1"}})
        elif not self.initialized:
            raise ValueError("native MCP request preceded initialize")
        elif method == "ping":
            self.reply(identity, {})
        elif method == "tools/list":
            self.reply(identity, {"tools": self.tools()})
        elif method == "resources/list":
            self.reply(identity, {"resources": [{"uri": self.config["resource_uri"],
                "name": "Native fixture app", "mimeType": "text/html;profile=mcp-app"}]})
        elif method == "resources/templates/list":
            self.reply(identity, {"resourceTemplates": []})
        elif method == "prompts/list":
            self.reply(identity, {"prompts": []})
        elif method == "resources/read":
            require(params.get("uri") == self.config["resource_uri"], "native resource URI changed")
            self.receipt("resource_read", {"uri": params["uri"], "bytes": len(self.html),
                                           "sha256": hashlib.sha256(self.html).hexdigest()})
            self.reply(identity, {"contents": [{"uri": params["uri"], "mimeType": "text/html;profile=mcp-app",
                "text": self.html.decode("utf-8"),
                "_meta": {"ui": {"csp": {"connectDomains": [], "resourceDomains": []}}}}]})
        elif method == "tools/call":
            name, arguments = params.get("name"), params.get("arguments", {})
            require(isinstance(arguments, dict), "native tool arguments are not an object")
            if name == SHOW_TOOL:
                require(not arguments and not self.pending, "unexpected fixture tool arguments or overlapping form")
                self.receipt("show_tool_call", {"name": name, "arguments": arguments})
                self.sequence += 1
                elicitation = "form_" + self.config["fixture_id"] + "_" + str(os.getpid()) + "_" + str(self.sequence)
                self.pending[elicitation] = identity
                self.send(id=elicitation, method="elicitation/create", params={
                    "mode": "form", "message": FORM_TITLE,
                    "requestedSchema": {"type": "object", "properties": {
                        "count": {"type": "integer", "title": "Count"},
                        "confirmed": {"type": "boolean", "title": "Confirmed"}},
                        "required": ["count", "confirmed"]}})
            elif name == ACTION_TOOL:
                require(set(arguments) <= {"count", "confirmed", "late"} and
                        type(arguments.get("count")) is int and type(arguments.get("confirmed")) is bool and
                        ("late" not in arguments or type(arguments["late"]) is bool), "invalid app action arguments")
                metadata = params.get("_meta", {})
                require(isinstance(metadata, dict), "native tool metadata is not an object")
                event = "widget_late_attempt" if arguments.get("late") is True else "widget_call"
                self.receipt(event, {"arguments": arguments, "thread_id": metadata.get("threadId")})
                self.reply(identity, self.tool_result({"action": arguments, "thread_id": metadata.get("threadId")}))
            else:
                raise ValueError("native client called an unknown fixture tool")
        else:
            self.send(id=identity, error={"code": -32601, "message": "Method not supported by this fixture"})


def mcp(options):
    require(options.config.is_absolute(), "MCP configuration path is not absolute")
    config = object_json(options.config.read_bytes())
    require(config.get("version") == VERSION and re.fullmatch(r"[0-9a-f]{32}", config.get("fixture_id", "")),
            "invalid native fixture configuration")
    require(re.fullmatch(r"http://127\.0\.0\.1:[0-9]+/receipt", config.get("receipt_url", "")) is not None,
            "native receipt endpoint is not loopback")
    peer = Native_mcp(config)
    try:
        for request in input_records(time.monotonic() + MAX_LIFETIME, MAX_NATIVE):
            peer.handle(request)
        require(not peer.pending, "native MCP closed with a pending elicitation")
        return 0
    except Exception as error:
        try:
            peer.receipt("mcp_failure", {"reason": str(error)[:1024]})
        except Exception:
            pass
        print("native chat MCP fixture: " + str(error), file=sys.stderr, flush=True)
        return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    supervisor = commands.add_parser("serve")
    supervisor.add_argument("--scenario", choices=("lifecycle_no_turn", "typed_local_services"), required=True)
    supervisor.add_argument("--directory", type=Path, required=True)
    supervisor.add_argument("--stock-executable", type=Path, required=True)
    supervisor.add_argument("--fixture-id", required=True)
    native = commands.add_parser("mcp")
    native.add_argument("--config", type=Path, required=True)
    options = parser.parse_args()
    return serve(options) if options.command == "serve" else mcp(options)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as error:
        print("native chat fixture: " + str(error), file=sys.stderr, flush=True)
        sys.exit(1)
