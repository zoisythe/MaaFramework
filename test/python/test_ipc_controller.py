import json
import mmap
import multiprocessing
import os
import secrets
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import contextmanager
from pathlib import Path

import numpy
import zmq

from maa.controller import IpcController
from maa.library import Library
from maa.resource import Resource
from maa.tasker import Tasker
from maa.toolkit import Toolkit


class IpcControllerTest(unittest.TestCase):
    def setUp(self):
        self.peer = zmq.Context.instance().socket(zmq.PAIR)
        self.peer.rcvtimeo = self.peer.sndtimeo = 5000
        self.addCleanup(self.peer.close, 0)
        self.peer.bind("tcp://127.0.0.1:*")
        endpoint = self.peer.get_string(zmq.LAST_ENDPOINT)
        self.controller = IpcController(json.dumps({"endpoint": endpoint, "token": "test-token"}))

    def request(self, op, args):
        request = self.peer.recv_json()
        self.assertEqual(request["_ControlRequest"], 1)
        self.assertEqual(request["op"], op)
        self.assertEqual(request["args"], args)
        return request["_req_id"]

    def reply(self, request_id, ok, result):
        self.peer.send_json({"_ControlResponse": 1, "_resp_id": request_id, "ok": ok, "result": result})

    def connect(self, ok=True, **capabilities):
        job = self.controller.post_connection()
        request_id = self.request("connect", {"version": 1, "token": "test-token"})
        self.reply(request_id, ok, {"uuid": "test-device", "features": "0", **capabilities} if ok else {})
        self.assertEqual(job.wait().succeeded, ok)

    def test_screenshot_and_input(self):
        self.connect()
        self.assertEqual(self.controller.uuid, "test-device")
        resource, tasker = Resource(), Tasker()
        self.assertTrue(tasker.bind(resource, self.controller))
        self.controller.set_screenshot_use_raw_size(True)
        job = self.controller.post_screencap()
        request_id = self.request("screencap", {})
        pixels = numpy.arange(18, dtype=numpy.uint8).reshape(2, 3, 3)
        self.peer.send_json({"_ImageHeader": 1, "uuid": "frame", "rows": 2, "cols": 3, "type": 16, "size": pixels.nbytes})
        self.peer.send(pixels.tobytes())
        self.reply(request_id, True, {"image": "frame"})
        numpy.testing.assert_array_equal(job.get(wait=True), pixels)

        job = self.controller.post_click(2, 1)
        self.reply(self.request("click", {"x": 2, "y": 1}), True, {})
        self.assertTrue(job.wait().succeeded)
        job = self.controller.post_start_app("test-app")
        self.reply(self.request("start_app", {"intent": "test-app"}), False, {})
        self.assertTrue(job.wait().failed)

    def shared_mapping(self):
        name = secrets.token_hex(32)
        mapping = mmap.mmap(-1, 32 << 20, tagname="Local\\MaaControllerImage-" + name)
        self.addCleanup(mapping.close)
        self.connect(win32_shm=name)
        self.assertTrue(self.controller.set_screenshot_use_raw_size(True))
        return mapping

    @unittest.skipUnless(sys.platform == "win32", "requires Windows file mappings")
    def test_shared_frames_survive_slot_reuse_and_resize(self):
        mapping = self.shared_mapping()
        frames = []
        for rows, cols in [(2, 3), (3, 5)]:
            job = self.controller.post_screencap()
            request_id = self.request("screencap", {"win32_shm": True})
            pixels = numpy.full((rows, cols, 3), request_id, dtype=numpy.uint8)
            mapping[:8 + pixels.nbytes] = struct.pack("<q", request_id) + pixels.tobytes()
            self.reply(request_id, True, {"win32_shm": True, "rows": rows, "cols": cols})
            frames.append((job.get(wait=True), pixels))
        self.assertEqual(self.controller.info["image_transport"], "win32_shm")
        mapping[:64] = bytes(64)
        for actual, expected in frames:
            numpy.testing.assert_array_equal(actual, expected)
        numpy.testing.assert_array_equal(self.controller.cached_image, frames[-1][1])

    @unittest.skipUnless(sys.platform == "win32", "requires Windows file mappings")
    def test_shared_stale_frame_disables_mapping(self):
        self.shared_mapping()
        job = self.controller.post_screencap()
        request_id = self.request("screencap", {"win32_shm": True})
        self.reply(request_id, True, {"win32_shm": True, "rows": 2, "cols": 3})
        self.assertTrue(job.wait().failed)
        self.check_wire_frame({})

    @unittest.skipUnless(sys.platform == "win32", "requires Windows file mappings")
    def test_shared_invalid_dimensions(self):
        mapping = self.shared_mapping()
        job = self.controller.post_screencap()
        request_id = self.request("screencap", {"win32_shm": True})
        mapping[:8] = struct.pack("<q", request_id)
        self.reply(request_id, True, {"win32_shm": True, "rows": 2147483647, "cols": 2147483647})
        self.assertTrue(job.wait().failed)

    def check_wire_frame(self, args):
        job = self.controller.post_screencap()
        request_id = self.request("screencap", args)
        self.peer.send_json({"_ImageHeader": 1, "uuid": "wire", "rows": 2, "cols": 3, "type": 16, "size": 18})
        self.peer.send(bytes(range(18)))
        self.reply(request_id, True, {"image": "wire"})
        numpy.testing.assert_array_equal(job.get(wait=True), numpy.arange(18, dtype=numpy.uint8).reshape(2, 3, 3))
        self.assertEqual(self.controller.info["image_transport"], "zmq")

    def test_missing_mapping_uses_wire(self):
        self.connect(win32_shm=secrets.token_hex(32))
        self.assertTrue(self.controller.set_screenshot_use_raw_size(True))
        self.check_wire_frame({})

    @unittest.skipUnless(sys.platform == "win32", "requires Windows file mappings")
    def test_shared_provider_can_fall_back_per_frame(self):
        self.shared_mapping()
        self.check_wire_frame({"win32_shm": True})

    def test_failed_handshake(self):
        self.connect(ok=False)
        self.assertFalse(self.controller.connected)

    def test_mismatched_response_id(self):
        job = self.controller.post_connection()
        request_id = self.request("connect", {"version": 1, "token": "test-token"})
        self.reply(request_id + 1, True, {"uuid": "other-device", "features": "0"})
        self.assertTrue(job.wait().failed)

    def test_truncated_image(self):
        self.connect()
        job = self.controller.post_screencap()
        self.request("screencap", {})
        self.peer.send_json({"_ImageHeader": 1, "uuid": "frame", "rows": 2, "cols": 3, "type": 16, "size": 18})
        self.peer.send(bytes(3))
        self.assertTrue(job.wait().failed)

    def test_inconsistent_image_header_fails_before_reading_pixels(self):
        self.connect()
        job = self.controller.post_screencap()
        self.request("screencap", {})
        self.peer.send_json({"_ImageHeader": 1, "uuid": "frame", "rows": 2, "cols": 3, "type": 16, "size": 3})

        # Leave the peer open without sending pixels. Waiting for the frame would take the 30 s transport timeout.
        deadline = time.monotonic() + 5
        while not job.done and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertTrue(job.failed)
        self.assertFalse(self.controller.connected)

    def test_disconnect_fails_queued_inputs(self):
        self.connect()
        first = self.controller.post_key_down(65)
        second = self.controller.post_key_down(66)
        self.request("key_down", {"key": 65})
        self.peer.close(0)
        self.assertTrue(first.wait().failed)
        self.assertTrue(second.wait().failed)
        self.assertFalse(self.controller.connected)


@contextmanager
def managed_process(args, **kwargs):
    with subprocess.Popen(args, **kwargs) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.kill()


def pass_image_mapping(connection, process, name):
    import ctypes
    from ctypes import wintypes
    from multiprocessing.reduction import duplicate

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenFileMappingW.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    tag = "Local\\MaaControllerImage-" + name
    with mmap.mmap(-1, 32 << 20, tagname=tag):
        handle = kernel.OpenFileMappingW(2, False, tag)  # FILE_MAP_WRITE
        if not handle:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            remote = duplicate(handle, process._handle)
            connection.send_bytes(struct.pack("<Q", remote))
        finally:
            kernel.CloseHandle(handle)


def exercise_launcher(provider, share, connect):
    import ctypes
    from multiprocessing.connection import Listener

    session = ctypes.c_ulong()
    if not ctypes.windll.kernel32.ProcessIdToSessionId(os.getpid(), ctypes.byref(session)):
        raise ctypes.WinError()
    address = rf"\\.\pipe\MaaProviderTest-{os.getpid()}"
    # Match Task Scheduler's fresh console so redirected CI output cannot mask stale console handles.
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    with Listener(address, family="AF_PIPE") as listener, managed_process(
        [provider, "--ready-pipe", address, str(session.value)], creationflags=subprocess.CREATE_NEW_CONSOLE, startupinfo=startup
    ) as process:
        with listener.accept() as connection:
            # AF_PIPE reads one Windows pipe message per WriteFile, including this raw JSON descriptor.
            descriptor = json.loads(connection.recv_bytes(4096))
            if not descriptor.get("token") or not descriptor.get("endpoint"):
                raise ValueError("Provider published an incomplete descriptor")
            if share:
                pass_image_mapping(connection, process, descriptor["win32_shm"])
            if connect:
                controller = IpcController(json.dumps(descriptor))
                try:
                    if not controller.post_connection().wait().succeeded or not controller.post_screencap().wait().succeeded:
                        raise RuntimeError("Could not capture the test desktop")
                    width, height = controller.resolution
                    expected = "win32_shm" if share and width * height * 3 + 8 <= (32 << 20) else "zmq"
                    if controller.info.get("image_transport") != expected:
                        raise AssertionError(f"Expected {expected} frame")
                finally:
                    del controller
        return process.wait(timeout=5)


@unittest.skipUnless(sys.platform == "win32", "requires the bundled Windows Provider")
class BundledProviderTest(unittest.TestCase):
    def test_reserved_child_session_rejects_startup(self):
        import ctypes
        from ctypes import wintypes

        executable = Library.toolkit_libpath.with_name("MaaControllerProvider.exe")
        self.assertTrue(executable.is_file(), f"Missing child-session executable: {executable}")

        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateMutexW.argtypes = [wintypes.LPVOID, wintypes.BOOL, wintypes.LPCWSTR]
        kernel.CreateMutexW.restype = wintypes.HANDLE
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        reservation = kernel.CreateMutexW(None, False, r"Global\MaaFramework.Win32ChildSession")
        self.assertTrue(reservation)
        self.addCleanup(kernel.CloseHandle, reservation)
        with self.assertRaises(RuntimeError):
            Toolkit.start_win32_child_session_provider()

    def check_launcher(self, connect):
        provider = Library.framework_libpath.with_name("MaaControllerProvider.exe")
        # Bound the entire exchange, including accept() if the Provider fails before publishing.
        with multiprocessing.get_context("spawn").Pool(1) as launcher:
            for share in (False, True):
                with self.subTest(share=share, connect=connect):
                    result = launcher.apply_async(exercise_launcher, (provider, share, connect))
                    self.assertEqual(result.get(timeout=20), 0)

    def test_launcher_can_close_without_a_controller(self):
        self.check_launcher(connect=False)

    def test_launcher_mapping_and_legacy_fallback(self):
        self.check_launcher(connect=True)

    @contextmanager
    def standalone_provider(self):
        provider = Library.framework_libpath.with_name("MaaControllerProvider.exe")
        with tempfile.TemporaryFile() as diagnostics, managed_process(
            [provider], stdout=subprocess.PIPE, stderr=diagnostics, text=True, encoding="utf-8"
        ) as process:
            yield process.stdout.readline()
            self.assertEqual(process.wait(timeout=10), 0)
            diagnostics.seek(0)
            self.assertNotIn(b"recv canceled", diagnostics.read())

    def test_provider_negotiates_shared_pixels_and_legacy_frames(self):
        with self.standalone_provider() as connection:
            descriptor = json.loads(connection)
            with zmq.Context.instance().socket(zmq.PAIR) as peer:
                peer.rcvtimeo = peer.sndtimeo = 5000
                peer.connect(descriptor["endpoint"])

                def send(i, op, args):
                    peer.send_json({"_ControlRequest": 1, "_req_id": i, "op": op, "args": args})

                send(1, "connect", {"version": 1, "token": descriptor["token"]})
                name = peer.recv_json()["result"]["win32_shm"]
                with mmap.mmap(-1, 32 << 20, tagname="Local\\MaaControllerImage-" + name, access=mmap.ACCESS_READ) as mapping:
                    send(2, "screencap", {"win32_shm": True})
                    response = peer.recv_json()
                    if "_ImageHeader" in response:
                        self.assertGreater(response["size"] + 8, 32 << 20)
                        self.assertEqual(len(peer.recv()), response["size"])
                        self.assertEqual(peer.recv_json()["result"]["image"], response["uuid"])
                        return
                    self.assertEqual(response["_resp_id"], 2)
                    self.assertTrue(response["result"]["win32_shm"])
                    self.assertEqual(struct.unpack("<q", mapping[:8]), (2,))
                    send(3, "screencap", {})
                    header = peer.recv_json()
                    self.assertEqual(len(peer.recv()), header["size"])
                    self.assertEqual(peer.recv_json()["result"]["image"], header["uuid"])

    def test_rejected_handshake_preserves_connection_string(self):
        with self.standalone_provider() as connection:
            descriptor = json.loads(connection)
            descriptor["token"] += "-stale"
            rejected = IpcController(json.dumps(descriptor))
            self.assertTrue(rejected.post_connection().wait().failed)
            controller = IpcController(connection)
            try:
                self.assertTrue(controller.post_connection().wait().succeeded)
                self.assertTrue(controller.post_screencap().wait().succeeded)
            finally:
                del controller

    def test_connect_and_exit_from_installed_package(self):
        with self.standalone_provider() as connection:
            controller = IpcController(connection)
            try:
                self.assertTrue(controller.post_connection().wait().succeeded)
                self.assertTrue(controller.post_screencap().wait().succeeded)
                with tempfile.TemporaryDirectory() as directory:
                    fixture = Path(directory, f"MaaStopApp-{os.getpid()}.exe")
                    shutil.copyfile(Path(os.environ["SystemRoot"], "System32", "ping.exe"), fixture)
                    with managed_process(
                        [str(fixture), "-n", "60", "127.0.0.1"], stdout=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW
                    ) as process:
                        self.assertTrue(controller.post_stop_app(fixture.name).wait().succeeded)
                        self.assertEqual(process.wait(timeout=5), 0)
            finally:
                del controller

    @unittest.skipUnless(os.getenv("MAA_TEST_WIN32_PROVIDER_DESKTOP") == "1", "uses the interactive Windows desktop")
    def test_input_on_provider_desktop(self):
        self.exercise_desktop(self.standalone_provider, child=False)

    @unittest.skipUnless(os.getenv("MAA_TEST_WIN32_CHILD_SESSION") == "1", "requires an interactive Windows child desktop")
    def test_click_on_child_desktop(self):
        @contextmanager
        def child_provider():
            with Toolkit.start_win32_child_session_provider() as session:
                with self.assertRaises(RuntimeError):
                    Toolkit.start_win32_child_session_provider()
                yield session.connection

        self.exercise_desktop(child_provider, child=True)

    def exercise_desktop(self, provider, child):
        import ctypes
        from ctypes import wintypes
        from textwrap import dedent

        def parent_cursor():
            point = wintypes.POINT()
            self.assertTrue(ctypes.windll.user32.GetPhysicalCursorPos(ctypes.byref(point)))
            return point.x, point.y

        def wait_for_color(controller, bgr):
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                image = controller.post_screencap().get(wait=True)
                if image is None:
                    time.sleep(0.1)
                    continue
                height, width = image.shape[:2]
                x, y = width // 2, height // 2
                if image[y, x].tolist() == bgr:
                    return x, y
                time.sleep(0.1)
            self.fail(f"Test window did not show BGR {bgr}")

        title = f"MaaChildDesktop-{os.getpid()}"
        # Keep the window alive through an interactive sign-in, and close it even if the test fails.
        lifetime = tempfile.NamedTemporaryFile()
        self.addCleanup(lifetime.close)
        clicked_rgb = b"\xbb" + os.urandom(2)
        clicked_bgr = list(reversed(clicked_rgb))
        keyed_rgb = b"\x77" + clicked_rgb[1:]
        keyed_bgr = list(reversed(keyed_rgb))
        typed_rgb = b"\x55" + clicked_rgb[1:]
        typed_bgr = list(reversed(typed_rgb))
        sample_text = "Maa42中文"
        app = dedent(f"""\
            import os
            import tkinter as tk

            w = tk.Tk()
            w.title({title!r})
            w.attributes('-fullscreen', True)
            w.attributes('-topmost', True)
            text = tk.StringVar()
            entry = tk.Entry(w, textvariable=text, bg='#1cbeaf')
            entry.pack(fill='both', expand=True)

            def click(event):
                entry.focus_force()
                entry.configure(bg='#{clicked_rgb.hex()}')

            def press_space(event):
                entry.configure(bg='#{keyed_rgb.hex()}')
                return 'break'

            def text_changed(*_):
                if text.get() == {sample_text!r}:
                    entry.configure(bg='#{typed_rgb.hex()}')

            def check_lifetime():
                if os.path.exists({lifetime.name!r}):
                    w.after(500, check_lifetime)
                else:
                    w.destroy()

            entry.bind('<Button-1>', click)
            entry.bind('<space>', press_space)
            text.trace_add('write', text_changed)
            check_lifetime()
            w.mainloop()
        """)
        pythonw = os.path.join(os.path.dirname(sys.executable), "pythonw.exe")
        launch = subprocess.list2cmdline([pythonw if os.path.isfile(pythonw) else sys.executable, "-c", app])
        with provider() as connection:
            controller = IpcController(connection)
            try:
                self.assertTrue(controller.post_connection().wait().succeeded)
                self.assertTrue(controller.set_screenshot_use_raw_size(True))
                self.assertTrue(controller.post_start_app(launch).wait().succeeded)

                x, y = wait_for_color(controller, [0xaf, 0xbe, 0x1c])
                if child:
                    self.assertFalse(ctypes.windll.user32.FindWindowW(None, title), "Test window appeared on the main desktop")
                if child and parent_cursor() == (x, y):
                    x //= 2
                self.assertTrue(controller.post_click(x, y).wait().succeeded)
                wait_for_color(controller, clicked_bgr)
                if child:
                    self.assertNotEqual(parent_cursor(), (x, y), "Child click moved the main desktop cursor")
                self.assertTrue(controller.post_click_key(0x20).wait().succeeded)  # VK_SPACE
                wait_for_color(controller, keyed_bgr)
                self.assertTrue(controller.post_input_text(sample_text).wait().succeeded)
                wait_for_color(controller, typed_bgr)
            finally:
                del controller

        if not child:
            return
        # Reconnecting to the child session should reveal the same application's last input.
        with provider() as connection:
            controller = IpcController(connection)
            try:
                self.assertTrue(controller.post_connection().wait().succeeded)
                self.assertTrue(controller.set_screenshot_use_raw_size(True))
                wait_for_color(controller, typed_bgr)
            finally:
                del controller


if __name__ == "__main__":
    unittest.main()
