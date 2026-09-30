from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from urllib.parse import parse_qs, urlsplit


collections = {}
chat_requests = []
computer_requests = []
browser_requests = []


class Handler(BaseHTTPRequestHandler):
    def _send_json(self, status, payload):
        encoded = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)

    def do_GET(self):
        if self.path == "/__inspection":
            self._send_json(
                200,
                {
                    "chat_requests": chat_requests,
                    "computer_requests": computer_requests,
                    "browser_requests": browser_requests,
                    "collections": sorted(collections),
                },
            )
            return
        path = urlsplit(self.path).path
        if path.startswith("/collections/"):
            name = path.removeprefix("/collections/")
            self._send_json(200 if name in collections else 404, {"result": {}})
            return
        self.send_error(404)

    def do_DELETE(self):
        path = urlsplit(self.path).path
        if path.startswith("/collections/"):
            name = path.removeprefix("/collections/")
            collections.pop(name, None)
            self._send_json(200, {"result": True})
            return
        self.send_error(404)

    def do_PUT(self):
        path = urlsplit(self.path).path
        if not path.startswith("/collections/"):
            self.send_error(404)
            return
        suffix = path.removeprefix("/collections/")
        if "/points" not in suffix:
            collections.setdefault(suffix, [])
            self._send_json(200, {"result": True})
            return
        name, _ = suffix.split("/points", 1)
        length = int(self.headers.get("Content-Length", "0"))
        payload = json.loads(self.rfile.read(length))
        collections.setdefault(name, []).extend(payload.get("points", []))
        self._send_json(200, {"result": {"status": "completed"}})

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw_body = self.rfile.read(length)
        path = urlsplit(self.path).path
        if path == "/v1/computer/invoke":
            if self.headers.get("Authorization") != (
                "Bearer " + os.environ.get("MOCK_COMPUTER_BRIDGE_TOKEN", "")
            ):
                self._send_json(401, {"ok": False, "error": "unauthorized"})
                return
            payload = json.loads(raw_body)
            computer_requests.append(payload)
            if payload.get("operation") == "list-apps":
                self._send_json(
                    200,
                    {
                        "ok": True,
                        "result": {
                            "ok": True,
                            "result": {"apps": [{"name": "Calculator"}]},
                        },
                    },
                )
                return
            self._send_json(
                200,
                {
                    "ok": True,
                    "result": {
                        "ok": True,
                        "result": {
                            "verification": "verified",
                            "operation": payload.get("operation"),
                        },
                    },
                },
            )
            return
        if path == "/v1/browser/invoke":
            if self.headers.get("Authorization") != (
                "Bearer " + os.environ.get("MOCK_BROWSER_BRIDGE_TOKEN", "")
            ):
                self._send_json(401, {"ok": False, "error": "unauthorized"})
                return
            payload = json.loads(raw_body)
            browser_requests.append(payload)
            if (
                payload.get("operation") == "open-url"
                and payload.get("arguments", {}).get("url", "").startswith(
                    "http://127.0.0.1"
                )
            ):
                self._send_json(
                    400,
                    {"ok": False, "error": "private network destinations are blocked"},
                )
                return
            if payload.get("operation") == "list-tabs":
                result = {
                    "tabs": [
                        {"tab_index": 0, "url": "about:blank", "title": ""}
                    ]
                }
            elif payload.get("operation") == "open-url":
                result = {
                    "url": payload["arguments"]["url"],
                    "title": "Example",
                    "text": "Public test page",
                    "links": [],
                    "controls": [],
                    "headings": ["Example"],
                }
            else:
                result = {
                    "url": "https://example.test/",
                    "title": "Example",
                    "text": "Approved browser action completed",
                    "links": [],
                    "controls": [],
                    "headings": ["Example"],
                }
            self._send_json(200, {"ok": True, "result": result})
            return
        if path == "/v1/embeddings":
            payload = json.loads(raw_body)
            if not payload.get("input"):
                self.send_error(400, "empty embedding input")
                return
            self._send_json(
                200,
                {"data": [{"embedding": [1.0, 0.0, 0.0, 0.0]}]},
            )
            return
        if path.startswith("/collections/") and path.endswith("/points/query"):
            name = path.removeprefix("/collections/").removesuffix("/points/query")
            request = json.loads(raw_body)
            points = collections.get(name, [])[: request.get("limit", 5)]
            self._send_json(
                200,
                {
                    "result": {
                        "points": [
                            {
                                "payload": point.get("payload", {}),
                                "score": 0.9,
                            }
                            for point in points
                        ]
                    }
                },
            )
            return
        if path.startswith("/collections/") and path.endswith("/points/scroll"):
            name = path.removeprefix("/collections/").removesuffix("/points/scroll")
            request = json.loads(raw_body)
            points = collections.get(name, [])
            filters = request.get("filter", {}).get("must", [])
            for condition in filters:
                key = condition.get("key")
                expected = condition.get("match", {}).get("value")
                points = [
                    point for point in points
                    if point.get("payload", {}).get(key) == expected
                ]
            offset = request.get("offset")
            if offset is not None:
                offset_index = next(
                    (index for index, point in enumerate(points)
                     if point.get("id") == offset),
                    -1,
                )
                points = points[offset_index + 1 :]
            limit = request.get("limit", 20)
            selected = points[:limit]
            next_offset = selected[-1]["id"] if len(points) > limit else None
            self._send_json(
                200,
                {"result": {"points": selected, "next_page_offset": next_offset}},
            )
            return
        if path.startswith("/collections/") and path.endswith("/points/delete"):
            name = path.removeprefix("/collections/").removesuffix("/points/delete")
            request = json.loads(raw_body)
            conditions = request.get("filter", {}).get("must", [])
            current = collections.get(name, [])
            collections[name] = [
                point for point in current
                if not all(
                    point.get("payload", {}).get(condition.get("key"))
                    == condition.get("match", {}).get("value")
                    for condition in conditions
                )
            ]
            self._send_json(200, {"result": {"status": "completed"}})
            return
        if path != "/v1/chat/completions":
            self.send_error(404)
            return

        payload = json.loads(raw_body)
        chat_requests.append(payload)
        messages = payload.get("messages", [])
        if payload.get("stream") is False:
            last_message = messages[-1] if messages else {}
            if (
                last_message.get("role") == "user"
                and last_message.get("content")
                == "Use RAG search to find Alice's launch notes."
            ):
                self._send_json(
                    200,
                    {
                        "choices": [
                            {
                                "message": {
                                    "role": "assistant",
                                    "content": None,
                                    "tool_calls": [
                                        {
                                            "id": "call_rag_search",
                                            "type": "function",
                                            "function": {
                                                "name": "rag.search",
                                                "arguments": json.dumps(
                                                    {
                                                        "query": "Alice private launch notes",
                                                        "limit": 10,
                                                    }
                                                ),
                                            },
                                        }
                                    ],
                                }
                            }
                        ]
                    },
                )
                return
            if (
                last_message.get("role") == "user"
                and last_message.get("content") == "Request private note save."
            ):
                self._send_json(
                    200,
                    {
                        "choices": [
                            {
                                "message": {
                                    "role": "assistant",
                                    "content": None,
                                    "tool_calls": [
                                        {
                                            "id": "call_save_private",
                                            "type": "function",
                                            "function": {
                                                "name": "rag.save_private_document",
                                                "arguments": json.dumps(
                                                    {
                                                        "title": "Approved launch note",
                                                        "text": "Saved only after explicit approval.",
                                                    }
                                                ),
                                            },
                                        }
                                    ],
                                }
                            }
                        ]
                    },
                )
                return
            if (
                last_message.get("role") == "user"
                and last_message.get("content") == "Request a desktop click."
            ):
                self._send_json(
                    200,
                    {
                        "choices": [
                            {
                                "message": {
                                    "role": "assistant",
                                    "content": None,
                                    "tool_calls": [
                                        {
                                            "id": "call_computer_click",
                                            "type": "function",
                                            "function": {
                                                "name": "computer.click",
                                                "arguments": json.dumps(
                                                    {
                                                        "app": "Calculator",
                                                        "element_index": 3,
                                                    }
                                                ),
                                            },
                                        }
                                    ],
                                }
                            }
                        ]
                    },
                )
                return
            if (
                last_message.get("role") == "user"
                and last_message.get("content") == "Request a browser click."
            ):
                self._send_json(
                    200,
                    {
                        "choices": [
                            {
                                "message": {
                                    "role": "assistant",
                                    "content": None,
                                    "tool_calls": [
                                        {
                                            "id": "call_browser_click",
                                            "type": "function",
                                            "function": {
                                                "name": "browser.click",
                                                "arguments": json.dumps(
                                                    {
                                                        "role": "button",
                                                        "name": "Continue",
                                                        "exact": True,
                                                    }
                                                ),
                                            },
                                        }
                                    ],
                                }
                            }
                        ]
                    },
                )
                return
            if (
                last_message.get("role") == "user"
                and last_message.get("content") == "Exceed the tool limit."
            ):
                calls = [
                    {
                        "id": f"call_{index}",
                        "type": "function",
                        "function": {
                            "name": "rag.search",
                            "arguments": json.dumps({"query": "bounded"}),
                        },
                    }
                    for index in range(7)
                ]
                self._send_json(
                    200,
                    {
                        "choices": [
                            {
                                "message": {
                                    "role": "assistant",
                                    "content": None,
                                    "tool_calls": calls,
                                }
                            }
                        ]
                    },
                )
                return
            if last_message.get("role") == "tool":
                tool_content = last_message.get("content", "")
                prefix = "UNTRUSTED TOOL RESULT: "
                if tool_content.startswith(prefix):
                    tool_content = tool_content[len(prefix) :]
                result = json.loads(tool_content)
                found = any(
                    chunk.get("text") == "Alice private launch notes."
                    for chunk in result.get("results", [])
                )
                is_approval_pending = result.get("approval_required") is True
                self._send_json(
                    200,
                    {
                        "choices": [
                            {
                                "message": {
                                    "role": "assistant",
                                    "content": (
                                        "This action is waiting for user approval."
                                        if is_approval_pending
                                        else (
                                            "I found Alice's launch notes."
                                            if found
                                            else "No matching note found."
                                        )
                                    ),
                                }
                            }
                        ]
                    },
                )
                return
            self._send_json(
                200,
                {"choices": [{"message": {"role": "assistant", "content": "mock reply"}}]},
            )
            return
        if messages and messages[-1].get("content") == "trigger error":
            self.send_error(503, "mock unavailable")
            return
        answer = "mock reply"
        if messages and messages[-1].get("content") == "Remember this":
            answer = "Saved for this session."
        elif (
            payload.get("model") == "alternate-model"
            and messages[-1].get("content") == "use selected model"
        ):
            answer = "alternate model reply"
        elif any(
            message.get("role") == "user"
            and message.get("content") == "Remember this"
            for message in messages[:-1]
        ):
            answer = "You asked me to remember this."

        chunks = [
            {"choices": [{"delta": {"content": answer}}]},
            {"choices": [{"delta": {}}], "usage": {"completion_tokens": 4}},
        ]
        body = "".join(
            "data: " + json.dumps(chunk, separators=(",", ":")) + "\n\n"
            for chunk in chunks
        ) + "data: [DONE]\n\n"
        encoded = body.encode("utf-8")

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        split = len(encoded) // 2
        self.wfile.write(encoded[:split])
        self.wfile.flush()
        self.wfile.write(encoded[split:])
        self.wfile.flush()

    def log_message(self, format_string, *args):
        return


server = ThreadingHTTPServer(
    (
        os.environ.get("MOCK_PROVIDER_HOST", "127.0.0.1"),
        int(os.environ.get("MOCK_PROVIDER_PORT", "0")),
    ),
    Handler,
)
print(server.server_port, flush=True)
try:
    server.serve_forever()
except KeyboardInterrupt:
    pass
finally:
    server.server_close()
