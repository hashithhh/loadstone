"""Minimal Python client for lodestone_server (docs/api.md). Standard library only.

    from lodestone_client import Client
    c = Client("http://127.0.0.1:7070")
    c.upsert(7, [0.1] * 128, metadata=b"chunk-7")   # returns once durable
    c.search([0.1] * 128, k=10, ef=64)              # [(id, distance), ...]

Errors from the server raise LodestoneError with .status (HTTP) and .code
(e.g. "invalid_argument", "not_found", "io_error").
"""
from __future__ import annotations

import base64
import json
import urllib.error
import urllib.request
from typing import Optional, Sequence


class LodestoneError(Exception):
    def __init__(self, status: int, code: str, message: str):
        super().__init__(f"{status} {code}: {message}")
        self.status = status
        self.code = code
        self.message = message


class Client:
    def __init__(self, base_url: str = "http://127.0.0.1:7070", timeout: float = 30.0):
        self.base = base_url.rstrip("/")
        self.timeout = timeout

    def _call(self, method: str, path: str, body: Optional[dict] = None) -> dict:
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(self.base + path, data=data, method=method)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as r:
                return json.loads(r.read())
        except urllib.error.HTTPError as e:
            raw = e.read()
            try:
                err = json.loads(raw)["error"]
                raise LodestoneError(e.code, err.get("code", "?"), err.get("message", "")) from None
            except (ValueError, KeyError, TypeError):
                raise LodestoneError(e.code, "http_error", raw.decode(errors="replace")) from None

    def health(self) -> bool:
        return bool(self._call("GET", "/healthz").get("ok"))

    def stats(self) -> dict:
        return self._call("GET", "/v1/stats")

    def upsert(self, id: int, vector: Sequence[float], metadata: bytes = b"") -> None:
        body = {"vector": [float(x) for x in vector]}
        if metadata:
            body["metadata"] = base64.b64encode(metadata).decode()
        self._call("PUT", f"/v1/vectors/{int(id)}", body)

    def get(self, id: int) -> tuple[list[float], bytes]:
        r = self._call("GET", f"/v1/vectors/{int(id)}")
        return r["vector"], base64.b64decode(r["metadata"])

    def delete(self, id: int) -> None:
        self._call("DELETE", f"/v1/vectors/{int(id)}")

    def search(self, vector: Sequence[float], k: int = 10, ef: Optional[int] = None,
               exact: bool = False) -> list[tuple[int, float]]:
        body = {"vector": [float(x) for x in vector], "k": int(k), "exact": bool(exact)}
        if ef is not None:
            body["ef"] = int(ef)
        r = self._call("POST", "/v1/search", body)
        return [(h["id"], h["distance"]) for h in r["hits"]]

    def checkpoint(self) -> None:
        self._call("POST", "/v1/checkpoint", {})

    def compact(self) -> None:
        self._call("POST", "/v1/compact", {})
