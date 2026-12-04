import json
import os
import socket
import tempfile
import threading
import time
import unittest
from unittest.mock import Mock, patch

from bridge_client import BridgeClient, BridgeError, MAX_REQUEST_BYTES, encode_request, unix_socket_path


class RequestEncodingTests(unittest.TestCase):
    def test_legacy_request(self):
        self.assertEqual(encode_request("tempo 128"), b"tempo 128\n")

    def test_structured_utf8_and_escaped_newlines(self):
        arguments = {"name": "音楽", "text": "one\ntwo"}
        encoded = encode_request("rename_track", arguments)
        self.assertEqual(encoded.count(b"\n"), 1)
        self.assertEqual(json.loads(encoded), {"cmd": "rename_track", "args": arguments})

    def test_invalid_commands(self):
        for command in (None, 1, "", " ", "ping\nsong", "ping\rsong"):
            with self.subTest(command=command), self.assertRaises(ValueError):
                encode_request(command)

    def test_arguments_must_be_an_object(self):
        for arguments in ([], "{}", True, 12):
            with self.subTest(arguments=arguments), self.assertRaises(ValueError):
                encode_request("tempo", arguments)

    def test_nonfinite_values_are_rejected(self):
        for value in (float("nan"), float("inf"), -float("inf")):
            with self.subTest(value=value), self.assertRaises(ValueError):
                encode_request("set_parameter", {"value": value})

    def test_limit_counts_utf8_bytes(self):
        self.assertEqual(len(encode_request("p" * MAX_REQUEST_BYTES)), MAX_REQUEST_BYTES + 1)
        for command in ("p" * (MAX_REQUEST_BYTES + 1), "é" * MAX_REQUEST_BYTES):
            with self.subTest(length=len(command)), self.assertRaises(ValueError):
                encode_request(command)


class ClientFailureTests(unittest.TestCase):
    def client(self):
        client = BridgeClient(timeout=0.1)
        client.connect = Mock()
        client.close = Mock()
        return client

    def test_transport_failure_is_not_retried(self):
        client = self.client()
        client._write_some = Mock(side_effect=BridgeError("pipe completion failed (Windows error 109)"))
        with self.assertRaisesRegex(BridgeError, "indeterminate.*inspect"):
            client.call("set_tempo", {"bpm": 128})
        self.assertEqual(client._write_some.call_count, 1)
        client.close.assert_called_once()

    def test_malformed_reply_has_indeterminate_outcome(self):
        for response in (b"not-json\n", b"[]\n", b'{"ok":"true"}\n', b"\xff\n"):
            with self.subTest(response=response):
                client = self.client()
                client._write_some = lambda data, deadline: len(data)
                client._read_some = lambda size, deadline, response=response: response
                with self.assertRaisesRegex(BridgeError, "inspect.*retrying"):
                    client.call("ping")
                client.close.assert_called_once()

    def test_response_size_limit(self):
        client = self.client()
        client._write_some = lambda data, deadline: len(data)
        client._read_some = lambda size, deadline: b'{"ok":true}\n'
        with patch("bridge_client.MAX_RESPONSE_BYTES", 5), self.assertRaisesRegex(BridgeError, "response exceeds"):
            client.call("ping")
        client.close.assert_called_once()

    @unittest.skipUnless(os.name == "nt", "Windows named pipes")
    def test_local_pipe_names_only(self):
        for pipe in ("remote/pipe", "\\\\server\\pipe\\test", "bad\\name"):
            with self.subTest(pipe=pipe), self.assertRaises(ValueError):
                BridgeClient(pipe)
        self.assertEqual(BridgeClient("\\\\.\\pipe\\test").pipe, "\\\\.\\pipe\\test")

    def test_invalid_timeouts(self):
        for timeout in (0, -1, float("inf"), float("nan")):
            with self.subTest(timeout=timeout), self.assertRaises(ValueError):
                BridgeClient(timeout=timeout)



@unittest.skipIf(os.name == "nt", "Unix domain sockets")
class UnixSocketPathTests(unittest.TestCase):
    def test_default_socket_lives_in_xdg_runtime_dir(self):
        with patch.dict(os.environ, {"XDG_RUNTIME_DIR": "/run/user/1000"}):
            self.assertEqual(unix_socket_path("lmms-agent-bridge"), "/run/user/1000/lmms-agent-bridge")

    def environment_without_runtime_dir(self):
        return {key: value for key, value in os.environ.items() if key != "XDG_RUNTIME_DIR"}

    def test_without_runtime_dir_socket_falls_back_to_per_user_name_in_tmp(self):
        # /tmp is shared by all users, so the uid keeps two users' bridges apart
        with tempfile.TemporaryDirectory() as empty_root, \
                patch("bridge_client.SESSION_RUNTIME_ROOT", empty_root), \
                patch.dict(os.environ, self.environment_without_runtime_dir(), clear=True):
            expected = os.path.join(tempfile.gettempdir(), f"lmms-agent-bridge-{os.getuid()}")
            self.assertEqual(unix_socket_path("lmms-agent-bridge"), expected)

    def test_without_runtime_dir_socket_of_desktop_lmms_is_still_found(self):
        # MCP clients may start the server with a stripped environment (the mcp
        # package passes only HOME, PATH, ...), while LMMS started from the
        # desktop listens in XDG_RUNTIME_DIR = /run/user/<uid>
        with tempfile.TemporaryDirectory() as root, \
                patch("bridge_client.SESSION_RUNTIME_ROOT", root), \
                patch.dict(os.environ, self.environment_without_runtime_dir(), clear=True):
            runtime = os.path.join(root, str(os.getuid()))
            os.mkdir(runtime)
            listening = os.path.join(runtime, "lmms-agent-bridge")
            open(listening, "w").close()
            self.assertEqual(unix_socket_path("lmms-agent-bridge"), listening)

    def test_absolute_path_is_used_verbatim(self):
        self.assertEqual(unix_socket_path("/tmp/test-bridge.sock"), "/tmp/test-bridge.sock")

    def test_relative_names_with_a_directory_are_rejected(self):
        for name in ("", "sub/dir", "../escape"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                unix_socket_path(name)

    def test_client_resolves_pipe_name_from_environment(self):
        with patch.dict(os.environ, {"LMMS_AGENT_BRIDGE_PIPE": "/tmp/from-env.sock"}):
            self.assertEqual(BridgeClient().pipe, "/tmp/from-env.sock")


@unittest.skipIf(os.name == "nt", "Unix domain sockets")
class UnixSocketTransportTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = os.path.join(self.directory.name, "bridge.sock")

    def tearDown(self):
        self.directory.cleanup()

    def serve_once(self, reply_chunks):
        # Fake bridge: accepts one client, reads one request line, replies in
        # the given chunks (to exercise reassembly of partial reads).
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(self.path)
        server.listen(1)
        received = []

        def run():
            connection, _ = server.accept()
            with connection:
                data = b""
                while b"\n" not in data:
                    data += connection.recv(4096)
                received.append(data)
                for chunk in reply_chunks:
                    connection.sendall(chunk)
                    time.sleep(0.01)
            server.close()

        thread = threading.Thread(target=run, daemon=True)
        thread.start()
        return thread, received

    def test_request_and_reply_round_trip_over_the_socket(self):
        thread, received = self.serve_once([b'{"ok":true,', b'"tempo":128}\n'])
        with BridgeClient(self.path, timeout=2) as client:
            reply = client.call("set_tempo", {"bpm": 128})
        thread.join(2)
        self.assertEqual(reply, {"ok": True, "tempo": 128})
        self.assertEqual(json.loads(received[0]), {"cmd": "set_tempo", "args": {"bpm": 128}})

    def test_missing_socket_fails_after_timeout_with_a_hint(self):
        started = time.monotonic()
        with self.assertRaisesRegex(BridgeError, "cannot connect to .*bridge.sock"):
            BridgeClient(self.path, timeout=0.2).connect()
        self.assertLess(time.monotonic() - started, 1.5)

    def test_server_closing_without_reply_is_indeterminate(self):
        thread, _ = self.serve_once([])
        with self.assertRaisesRegex(BridgeError, "closed before replying.*inspect"):
            with BridgeClient(self.path, timeout=2) as client:
                client.call("ping")
        thread.join(2)


if __name__ == "__main__":
    unittest.main()
