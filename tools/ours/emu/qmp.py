"""A client of the QEMU Machine Protocol, which `./ours qemu` serves when QMP=
names a socket."""
from __future__ import annotations

import json
import socket


class QmpError(Exception):
    pass


class Qmp:
    """One QMP session over a Unix socket: the greeting, the negotiate, and
    one command at a time, each answered by exactly one response."""

    def __init__(self, path: str, timeout: float | None = None) -> None:
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        # A second client is not greeted until the first leaves.
        self.sock.settimeout(timeout)
        self.sock.connect(path)
        self.file = self.sock.makefile("rw", encoding="utf-8")
        # The greeting, then the negotiate's empty reply.
        self._read()
        self.command("qmp_capabilities")

    def _read(self) -> dict:
        while True:
            line = self.file.readline()
            if not line:
                raise QmpError("the socket closed")
            message = json.loads(line)
            # Events ride the same stream; the response to a command never
            # carries one.
            if "event" in message:
                continue
            return message

    def command(self, name: str, **arguments) -> dict:
        self.file.write(json.dumps({"execute": name, "arguments": arguments}) + "\n")
        self.file.flush()
        response = self._read()
        if "error" in response:
            raise QmpError(f"{name} answered {response['error']['desc']}")
        return response.get("return", {})

    def close(self) -> None:
        self.file.close()
        self.sock.close()
