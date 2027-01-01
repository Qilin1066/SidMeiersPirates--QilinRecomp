"""Read-only lab witness for the production Win32 presenter's cursor confinement."""

import argparse
import ctypes
from ctypes import wintypes
from dataclasses import dataclass
import sys
import time


PRESENTATION_CLASS = "PiratesVulkanPresentationWindow"
Rect = tuple[int, int, int, int]


@dataclass(frozen=True)
class Snapshot:
    foreground: bool
    other_foreground: bool
    minimized: bool
    dpi: int
    client: Rect
    desktop: Rect
    clip: Rect

    def has_bounded_clip(self):
        clip = self.clip
        return (self.foreground and not self.minimized and clip != self.desktop and
                clip[0] < clip[2] and clip[1] < clip[3] and
                all(rect[0] <= clip[0] and rect[1] <= clip[1] and
                    clip[2] <= rect[2] and clip[3] <= rect[3] for rect in (self.client, self.desktop)))


class Handoff:
    def __init__(self):
        self.initial_dpi = None
        self.last_lock = None
        self.released = False
        self.returned = False
        self.relocked = False
        self.negative = False
        self.dpi_changed = False

    def observe(self, sample):
        self.returned |= self.released and sample.foreground and not sample.minimized
        if sample.has_bounded_clip():
            self.last_lock = sample.clip
            self.negative |= sample.clip[0] < 0 or sample.clip[1] < 0
            if self.initial_dpi is None:
                self.initial_dpi = sample.dpi
                return "foreground_lock"
            self.dpi_changed |= sample.dpi != self.initial_dpi
            if self.released and not self.relocked:
                self.relocked = True
                return "foreground_relock"
        elif self.initial_dpi is not None and sample.other_foreground:
            if sample.clip == sample.desktop and not self.released:
                self.released = True
                return "background_release"
            if sample.clip != sample.desktop:
                return "background_previous_bounds" if sample.clip == self.last_lock else "background_different_clip"
        return None

    def complete(self, require_negative=False, require_dpi_change=False):
        return (self.relocked and (self.negative or not require_negative) and
                (self.dpi_changed or not require_dpi_change))


class WindowsDesktop:
    def __init__(self):
        user32 = ctypes.WinDLL("user32", use_last_error=True)

        def bind(name, result, *args):
            function = getattr(user32, name)
            function.restype = result
            function.argtypes = args
            return function

        self.set_thread_dpi = bind("SetThreadDpiAwarenessContext", wintypes.HANDLE, wintypes.HANDLE)
        self.find_window = bind("FindWindowExW", wintypes.HWND, wintypes.HWND, wintypes.HWND,
                                wintypes.LPCWSTR, wintypes.LPCWSTR)
        self.get_process = bind("GetWindowThreadProcessId", wintypes.DWORD, wintypes.HWND,
                                ctypes.POINTER(wintypes.DWORD))
        self.get_class = bind("GetClassNameW", ctypes.c_int, wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
        self.get_foreground = bind("GetForegroundWindow", wintypes.HWND)
        self.is_iconic = bind("IsIconic", wintypes.BOOL, wintypes.HWND)
        self.get_dpi = bind("GetDpiForWindow", wintypes.UINT, wintypes.HWND)
        self.get_client = bind("GetClientRect", wintypes.BOOL, wintypes.HWND, ctypes.POINTER(wintypes.RECT))
        self.client_to_screen = bind("ClientToScreen", wintypes.BOOL, wintypes.HWND, ctypes.POINTER(wintypes.POINT))
        self.get_clip = bind("GetClipCursor", wintypes.BOOL, ctypes.POINTER(wintypes.RECT))
        self.metric = bind("GetSystemMetrics", ctypes.c_int, ctypes.c_int)

    def presenter(self, pid):
        window = None
        matches = []
        while window := self.find_window(None, window, PRESENTATION_CLASS, None):
            identity = self.identity(window)
            if identity and identity[0] == pid:
                matches.append((window, identity))
        if len(matches) != 1:
            raise RuntimeError(f"Expected one production presenter for that process, found {len(matches)}")
        return matches[0]

    def identity(self, window):
        owner = wintypes.DWORD()
        thread = self.get_process(window, ctypes.byref(owner))
        name = ctypes.create_unicode_buffer(128)
        if not thread or not self.get_class(window, name, len(name)) or name.value != PRESENTATION_CLASS:
            return None
        return (owner.value, thread)

    def snapshot(self, window, identity):
        if self.identity(window) != identity:
            raise RuntimeError("The production presenter window changed identity")
        foreground = self.get_foreground()
        dpi = self.get_dpi(window)
        client = wintypes.RECT()
        clip = wintypes.RECT()
        if not dpi or not self.get_client(window, ctypes.byref(client)):
            raise RuntimeError("The production presenter window is unavailable")
        first = wintypes.POINT(client.left, client.top)
        last = wintypes.POINT(client.right, client.bottom)
        if not self.client_to_screen(window, ctypes.byref(first)) or not self.client_to_screen(window, ctypes.byref(last)):
            raise ctypes.WinError(ctypes.get_last_error())
        if not self.get_clip(ctypes.byref(clip)):
            raise ctypes.WinError(ctypes.get_last_error())
        left, top = self.metric(76), self.metric(77)  # SM_XVIRTUALSCREEN, SM_YVIRTUALSCREEN
        width, height = self.metric(78), self.metric(79)  # SM_CXVIRTUALSCREEN, SM_CYVIRTUALSCREEN
        minimized = bool(self.is_iconic(window))
        if self.identity(window) != identity:
            raise RuntimeError("The production presenter window changed identity")
        if foreground != self.get_foreground() or dpi != self.get_dpi(window):
            return None
        if width <= 0 or height <= 0:
            raise RuntimeError("The virtual desktop rectangle is unavailable")
        return Snapshot(
            foreground == window, bool(foreground and foreground != window), minimized, dpi,
            (first.x, first.y, last.x, last.y), (left, top, left + width, top + height),
            (clip.left, clip.top, clip.right, clip.bottom),
        )


def watch(pid, seconds, require_negative, require_dpi_change):
    desktop = WindowsDesktop()
    previous_dpi = desktop.set_thread_dpi(ctypes.c_void_p(-4))  # DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    if not previous_dpi:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        window, identity = desktop.presenter(pid)
        deadline = time.monotonic() + seconds
        handoff = Handoff()
        previous = None
        while time.monotonic() < deadline:
            sample = desktop.snapshot(window, identity)
            if sample is not None and sample != previous:
                phase = handoff.observe(sample) or "sample"
                print(f"phase={phase} foreground={int(sample.foreground)} "
                      f"other_foreground={int(sample.other_foreground)} minimized={int(sample.minimized)} "
                      f"dpi={sample.dpi} client={sample.client} desktop={sample.desktop} clip={sample.clip}", flush=True)
                if handoff.complete(require_negative, require_dpi_change):
                    print("PASS: The presenter released its cursor clip in the background and relocked in the foreground")
                    return 0
                previous = sample
            time.sleep(0.025)
        if not handoff.released or not handoff.returned:
            print("SKIP: No complete foreground lock, unconfined background, and foreground return was observed")
            return 77
        if not handoff.relocked:
            print("FAIL: The presenter did not relock after the observed background release", file=sys.stderr)
            return 1
        print("SKIP: The requested negative coordinates or DPI transition were not observed")
        return 77
    finally:
        desktop.set_thread_dpi(previous_dpi)


def self_test():
    desktop = (-1920, -180, 2560, 1440)
    client = (-400, 20, 160, 360)
    first = Snapshot(True, False, False, 96, client, desktop, (-380, 60, 100, 300))
    handoff = Handoff()
    if handoff.observe(first) != "foreground_lock" or handoff.complete():
        raise RuntimeError("The first foreground lock was misclassified")
    for bad in (
        Snapshot(False, True, False, 96, client, desktop, first.clip),
        Snapshot(False, True, False, 96, client, desktop, (300, 300, 600, 600)),
        Snapshot(False, False, False, 96, client, desktop, desktop),
        first,
    ):
        handoff.observe(bad)
        if handoff.released or handoff.complete():
            raise RuntimeError("An unreleased clip or missing foreground change passed the handoff")
    if handoff.observe(Snapshot(False, True, False, 96, client, desktop, desktop)) != "background_release":
        raise RuntimeError("The background release was not recorded")
    for bad in (
        Snapshot(False, True, False, 96, client, desktop, first.clip),
        Snapshot(True, False, False, 96, client, desktop, (-401, 60, 100, 300)),
        Snapshot(True, False, True, 96, client, desktop, first.clip),
    ):
        handoff.observe(bad)
        if handoff.complete():
            raise RuntimeError("Background, outside-client or minimized confinement passed the relock proof")
    new_client = (100, 20, 750, 460)
    relock = Snapshot(True, False, False, 144, new_client, desktop, (120, 60, 700, 440))
    if handoff.observe(relock) != "foreground_relock" or not handoff.complete(True, True):
        raise RuntimeError("The valid signed-coordinate, mixed-DPI handoff did not pass")
    same_dpi = Handoff()
    same_dpi.observe(first)
    same_dpi.observe(Snapshot(False, True, False, 96, client, desktop, desktop))
    same_dpi.observe(first)
    if not same_dpi.complete(True) or same_dpi.complete(True, True):
        raise RuntimeError("A missing DPI transition was not distinguished from a complete handoff")

    # Stub the initial window lookup, then reuse its handle in a different process.
    desktop_api = WindowsDesktop.__new__(WindowsDesktop)
    desktop_api.find_window = lambda parent, previous, name, title: 41 if previous is None else None
    owner_pid = 101

    def get_process(window, owner):
        ctypes.cast(owner, ctypes.POINTER(wintypes.DWORD)).contents.value = owner_pid
        return 201

    def get_class(window, name, capacity):
        name.value = PRESENTATION_CLASS
        return len(PRESENTATION_CLASS)

    desktop_api.get_process = get_process
    desktop_api.get_class = get_class
    window, identity = desktop_api.presenter(owner_pid)
    owner_pid = 102
    try:
        desktop_api.snapshot(window, identity)
    except RuntimeError as error:
        if str(error) != "The production presenter window changed identity":
            raise
    else:
        raise RuntimeError("A reused presenter handle was accepted")
    print("PASS: signed bounds, foreground release and relock, mixed DPI, and reused HWND rejection")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--pid", type=int, help="process ID of the running production presenter")
    source.add_argument("--self-test", action="store_true", help="replay checked snapshots without desktop access")
    parser.add_argument("--seconds", type=int, default=30, choices=range(1, 121), metavar="1..120")
    parser.add_argument("--require-negative", action="store_true", help="require an observed clip with a negative origin")
    parser.add_argument("--require-dpi-change", action="store_true", help="require a change in the locked window's DPI")
    args = parser.parse_args()
    if args.pid is not None and (sys.platform != "win32" or not 0 < args.pid < 2**32):
        parser.error("--pid requires Windows and a positive 32-bit process ID")
    try:
        if args.self_test:
            return self_test()
        return watch(args.pid, args.seconds, args.require_negative, args.require_dpi_change)
    except (OSError, RuntimeError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
