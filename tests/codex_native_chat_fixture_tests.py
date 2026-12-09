"""Source-defined stock title requests must not consume the four chat stages.

Wire shapes follow openai/codex@3abf31016e5dce07567454292571151829135df0:
tui/src/app/thread_title.rs, tui/src/temporary_structured_request.rs,
core/src/responses_metadata.rs, and codex-api/src/common.rs.
These local peer tests do not claim actual-main or stock runtime qualification.
"""

import copy
import io
import json
import threading
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import codex_native_chat_fixture as fixture


FIXTURE_ID = "0123456789abcdef0123456789abcdef"
TITLE_PREFIX = (
    "Generate a concise, single-line task title of at most 36 characters and under five words where possible. "
    "Start with an imperative verb. Capitalize only the first word unless the user's language, proper nouns, "
    "acronyms, or code terms require otherwise. Preserve ticket references exactly. Write in the user's language. "
    "Do not use quotes, markdown, or trailing punctuation. Do not answer the request.\n\nUser prompt:\n")


def native_request(prompt, thread_id, title=False):
    request = {
        "stream": True,
        "input": [{"type": "message", "role": "user", "content": [
            {"type": "input_text", "text": TITLE_PREFIX + prompt if title else prompt}]}],
        "tools": [],
        "client_metadata": {"x-codex-turn-metadata": json.dumps({
            "thread_id": thread_id, "thread_source": "thread_title" if title else "user"})},
    }
    if title:
        request["text"] = {"format": {
            "type": "json_schema", "strict": True, "name": "codex_output_schema",
            "schema": {"type": "object", "properties": {
                "title": {"type": "string", "minLength": 1, "maxLength": 36}},
                "required": ["title"], "additionalProperties": False},
        }}
    return request


def completed_response(body):
    events = [json.loads(line[6:]) for line in body.splitlines() if line.startswith(b"data: ")]
    return next(event["response"] for event in events if event["type"] == "response.completed")


class Native_title_fixture_tests(unittest.TestCase):
    def setUp(self):
        self.state = fixture.State("typed_local_services", FIXTURE_ID)
        self.output_patch = patch.object(fixture, "output")
        self.output_patch.start()
        self.addCleanup(self.output_patch.stop)

    def post(self, request, thread_id):
        body = fixture.encoded(request)
        handler = object.__new__(fixture.Local_services)
        handler.server = SimpleNamespace(state=self.state)
        handler.path = "/v1/responses"
        handler.headers = {"Content-Length": str(len(body)), "thread-id": thread_id}
        handler.rfile = io.BytesIO(body)
        replies = []
        handler.reply = lambda status, data, content_type="application/json": replies.append((status, data))
        handler.do_POST()
        self.assertEqual(len(replies), 1)
        return replies[0]

    def finish_foreground(self):
        request = native_request(self.state.prompt, "A")
        request["tools"] = [{"type": "function", "name": "mcp__native__logonomic_rich_fixture"}]
        rich = self.post(request, "A")
        self.state.record("elicitation_response", {"action": "accept", "content": {"count": 7, "confirmed": True}})
        request["input"].append({"type": "function_call_output", "call_id": "call_" + FIXTURE_ID,
                                 "output": json.dumps({"fixture_id": FIXTURE_ID})})
        final = self.post(request, "A")
        self.state.resource_bytes = b"x" * 32769
        self.state.record("resource_read", {"uri": self.state.resource_uri,
            "sha256": fixture.hashlib.sha256(self.state.resource_bytes).hexdigest()})
        self.state.record("widget_call", {"arguments": {"count": 8, "confirmed": True}, "thread_id": "A"})
        return rich, final

    def exercise_interleaving(self, titles_first=False):
        establish = native_request(self.state.establish_prompt, "A")
        title_a = native_request(self.state.establish_prompt, "C", title=True)
        switch = native_request(self.state.switch_prompt, "B")
        title_b = native_request(self.state.switch_prompt, "D", title=True)
        requests = [(establish, "A"), (title_a, "C"), (switch, "B"), (title_b, "D")]
        if titles_first:
            requests = [requests[index] for index in (1, 0, 3, 2)]
        replies = [self.post(request, thread_id) for request, thread_id in requests]
        replies.extend(self.finish_foreground())
        failures = [json.loads(body) for status, body in replies if status != 200]
        self.assertEqual(failures, [])
        for index in ((0, 2) if titles_first else (1, 3)):
            message = completed_response(replies[index][1])["output"][0]
            title = json.loads(message["content"][0]["text"])
            self.assertEqual(set(title), {"title"})
            self.assertTrue(1 <= len(title["title"]) <= 36)
        result = self.state.assertions("A")
        self.assertTrue(result["ok"], result["errors"])
        self.assertEqual(result["counters"]["responses_requests"], 6)
        self.assertEqual(result["counters"]["foreground_responses_requests"], 4)
        self.assertEqual(result["counters"]["title_responses_requests"], 2)
        self.assertEqual(self.state.records("terminal_switched"), [{
            "original_thread_id": "A", "destination_thread_id": "B", "prompt": self.state.switch_prompt}])
        self.assertEqual(len(self.state.records("responses_established")), 1)
        self.assertEqual(len(self.state.records("responses_final")), 1)
        self.assertEqual({value["thread_id"] for value in self.state.records("responses_title")}, {"C", "D"})

    def test_interleaved_stock_titles_preserve_the_four_foreground_requests(self):
        self.exercise_interleaving()
        status, _ = self.post(native_request(self.state.prompt, "A"), "A")
        self.assertEqual(status, 400)
        self.assertFalse(self.state.assertions("A")["ok"])

    def test_asynchronous_titles_can_arrive_before_their_foreground_request(self):
        self.exercise_interleaving(titles_first=True)

    def test_invalid_title_contracts_are_sticky_failures(self):
        base = native_request(self.state.establish_prompt, "C", title=True)
        variants = []
        for field, value in (("type", "text"), ("strict", False), ("name", "another_schema")):
            request = copy.deepcopy(base)
            request["text"]["format"][field] = value
            variants.append(request)
        request = copy.deepcopy(base)
        request["text"]["format"]["schema"]["properties"]["title"]["maxLength"] = 100
        variants.append(request)
        request = copy.deepcopy(base)
        request["text"]["format"]["schema"]["properties"]["title"]["minLength"] = True
        variants.append(request)
        request = copy.deepcopy(base)
        request["text"]["format"]["schema"]["additionalProperties"] = 0
        variants.append(request)
        request = copy.deepcopy(base)
        request["tools"] = [{"type": "function", "name": fixture.SHOW_TOOL}]
        variants.append(request)
        request = copy.deepcopy(base)
        request["input"][0]["content"][0]["text"] = TITLE_PREFIX + "unrelated prompt"
        variants.append(request)
        for source, identity in (("system", "C"), ("user", "C"), ("thread_title", "another-thread")):
            request = copy.deepcopy(base)
            request["client_metadata"]["x-codex-turn-metadata"] = json.dumps({
                "thread_id": identity, "thread_source": source})
            variants.append(request)
        request = copy.deepcopy(base)
        del request["client_metadata"]
        variants.append(request)
        for index, request in enumerate(variants):
            with self.subTest(contract=index):
                self.state = fixture.State("typed_local_services", FIXTURE_ID)
                self.assertEqual(self.post(request, "C")[0], 400)
                self.assertTrue(self.state.errors)
                self.assertFalse(self.state.assertions("A")["ok"])

    def test_title_duplicates_and_foreground_identity_reuse_fail(self):
        for prompt, thread_id in (("establish", "D"), ("switch", "C"), ("switch", "A")):
            with self.subTest(prompt=prompt, thread_id=thread_id):
                self.state = fixture.State("typed_local_services", FIXTURE_ID)
                self.assertEqual(self.post(native_request(self.state.establish_prompt, "A"), "A")[0], 200)
                self.assertEqual(self.post(native_request(self.state.establish_prompt, "C", title=True), "C")[0], 200)
                source = self.state.establish_prompt if prompt == "establish" else self.state.switch_prompt
                self.assertEqual(self.post(native_request(source, thread_id, title=True), thread_id)[0], 400)
        self.state = fixture.State("typed_local_services", FIXTURE_ID)
        self.assertEqual(self.post(native_request(self.state.establish_prompt, "C", title=True), "C")[0], 200)
        self.assertEqual(self.post(native_request(self.state.establish_prompt, "C"), "C")[0], 400)

    def test_zero_turn_inference_and_missing_titles_cannot_pass(self):
        self.state = fixture.State("lifecycle_no_turn", FIXTURE_ID)
        self.assertTrue(self.state.assertions()["ok"])
        self.assertEqual(self.post(native_request(self.state.establish_prompt, "C", title=True), "C")[0], 400)
        result = self.state.assertions()
        self.assertFalse(result["ok"])
        self.assertEqual(result["counters"]["responses_requests"], 1)
        self.state = fixture.State("typed_local_services", FIXTURE_ID)
        self.assertEqual(self.post(native_request(self.state.establish_prompt, "A"), "A")[0], 200)
        self.assertEqual(self.post(native_request(self.state.switch_prompt, "B"), "B")[0], 200)
        self.assertTrue(all(status == 200 for status, _ in self.finish_foreground()))
        self.assertFalse(self.state.assertions("A")["ok"])

    def test_assertion_joins_delayed_titles_without_blocking_native_requests(self):
        self.assertEqual(self.post(native_request(self.state.establish_prompt, "A"), "A")[0], 200)
        self.assertEqual(self.post(native_request(self.state.switch_prompt, "B"), "B")[0], 200)
        self.assertTrue(all(status == 200 for status, _ in self.finish_foreground()))
        replies = []

        def deliver_titles():
            replies.append(self.post(native_request(self.state.establish_prompt, "C", title=True), "C"))
            replies.append(self.post(native_request(self.state.switch_prompt, "D", title=True), "D"))

        delivery = threading.Timer(0.02, deliver_titles)
        delivery.start()
        try:
            self.state.await_titles(time.monotonic() + 1)
            result = self.state.assertions("A")
        finally:
            delivery.join(timeout=2)
        self.assertFalse(delivery.is_alive())
        self.assertEqual([status for status, _ in replies], [200, 200])
        self.assertTrue(result["ok"], result["errors"])

    def test_title_join_deadline_is_a_sticky_failure(self):
        self.state.await_titles(time.monotonic())
        self.assertIn("native title responses did not finish before the assertion deadline", self.state.errors)
        self.assertFalse(self.state.assertions("A")["ok"])


if __name__ == "__main__":
    unittest.main()
