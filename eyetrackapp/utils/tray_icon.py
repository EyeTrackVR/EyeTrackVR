"""
A notification area ("system tray") icon for Windows, with plain ctypes: no extra package.

Runs on its own thread with a hidden window that receives the icon's mouse messages.
Clicking the icon calls ``on_open``; right-clicking shows a menu (Open, a status line,
Quit). The callbacks run on the tray thread: the app hands them to its UI thread.

A second copy of the app finds the first one's tray window by its class name
(``signal_existing``) and asks it to show its window instead of starting.

Elsewhere ``supported()`` is False and the app minimizes to the taskbar instead.
"""

from __future__ import annotations

import logging
import sys
import threading

logger = logging.getLogger(__name__)

WINDOW_CLASS = "EyeTrackVRTrayWindow"
TIP_MAX = 127  # szTip holds 128 characters with the terminator


def supported() -> bool:
    return sys.platform == "win32"


if supported():
    import ctypes
    from ctypes import wintypes

    _user32 = ctypes.WinDLL("user32", use_last_error=True)
    _shell32 = ctypes.WinDLL("shell32", use_last_error=True)
    _kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    LRESULT = ctypes.c_ssize_t
    WNDPROC = ctypes.WINFUNCTYPE(LRESULT, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)

    class _WNDCLASSW(ctypes.Structure):
        _fields_ = [
            ("style", wintypes.UINT),
            ("lpfnWndProc", WNDPROC),
            ("cbClsExtra", ctypes.c_int),
            ("cbWndExtra", ctypes.c_int),
            ("hInstance", wintypes.HINSTANCE),
            ("hIcon", wintypes.HICON),
            ("hCursor", wintypes.HANDLE),
            ("hbrBackground", wintypes.HBRUSH),
            ("lpszMenuName", wintypes.LPCWSTR),
            ("lpszClassName", wintypes.LPCWSTR),
        ]

    class _NOTIFYICONDATAW(ctypes.Structure):
        _fields_ = [
            ("cbSize", wintypes.DWORD),
            ("hWnd", wintypes.HWND),
            ("uID", wintypes.UINT),
            ("uFlags", wintypes.UINT),
            ("uCallbackMessage", wintypes.UINT),
            ("hIcon", wintypes.HICON),
            ("szTip", wintypes.WCHAR * 128),
            ("dwState", wintypes.DWORD),
            ("dwStateMask", wintypes.DWORD),
            ("szInfo", wintypes.WCHAR * 256),
            ("uVersion", wintypes.UINT),
            ("szInfoTitle", wintypes.WCHAR * 64),
            ("dwInfoFlags", wintypes.DWORD),
            ("guidItem", ctypes.c_byte * 16),
            ("hBalloonIcon", wintypes.HICON),
        ]

    _user32.DefWindowProcW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    _user32.DefWindowProcW.restype = LRESULT
    _user32.RegisterClassW.argtypes = [ctypes.POINTER(_WNDCLASSW)]
    _user32.RegisterClassW.restype = wintypes.ATOM
    _user32.CreateWindowExW.argtypes = [
        wintypes.DWORD,
        wintypes.LPCWSTR,
        wintypes.LPCWSTR,
        wintypes.DWORD,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        wintypes.HWND,
        wintypes.HMENU,
        wintypes.HINSTANCE,
        wintypes.LPVOID,
    ]
    _user32.CreateWindowExW.restype = wintypes.HWND
    _user32.DestroyWindow.argtypes = [wintypes.HWND]
    _user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    _user32.PostMessageW.restype = wintypes.BOOL
    _user32.GetMessageW.argtypes = [ctypes.POINTER(wintypes.MSG), wintypes.HWND, wintypes.UINT, wintypes.UINT]
    _user32.GetMessageW.restype = wintypes.BOOL
    _user32.TranslateMessage.argtypes = [ctypes.POINTER(wintypes.MSG)]
    _user32.DispatchMessageW.argtypes = [ctypes.POINTER(wintypes.MSG)]
    _user32.DispatchMessageW.restype = LRESULT
    _user32.PostQuitMessage.argtypes = [ctypes.c_int]
    _user32.RegisterWindowMessageW.argtypes = [wintypes.LPCWSTR]
    _user32.RegisterWindowMessageW.restype = wintypes.UINT
    _user32.FindWindowW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR]
    _user32.FindWindowW.restype = wintypes.HWND
    _user32.LoadImageW.argtypes = [
        wintypes.HINSTANCE,
        wintypes.LPCWSTR,
        wintypes.UINT,
        ctypes.c_int,
        ctypes.c_int,
        wintypes.UINT,
    ]
    _user32.LoadImageW.restype = wintypes.HANDLE
    _user32.LoadIconW.argtypes = [wintypes.HINSTANCE, wintypes.LPVOID]
    _user32.LoadIconW.restype = wintypes.HICON
    _user32.DestroyIcon.argtypes = [wintypes.HICON]
    _user32.GetSystemMetrics.argtypes = [ctypes.c_int]
    _user32.CreatePopupMenu.restype = wintypes.HMENU
    _user32.AppendMenuW.argtypes = [wintypes.HMENU, wintypes.UINT, ctypes.c_size_t, wintypes.LPCWSTR]
    _user32.SetMenuDefaultItem.argtypes = [wintypes.HMENU, wintypes.UINT, wintypes.UINT]
    _user32.TrackPopupMenu.argtypes = [
        wintypes.HMENU,
        wintypes.UINT,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        wintypes.HWND,
        wintypes.LPVOID,
    ]
    _user32.TrackPopupMenu.restype = ctypes.c_int
    _user32.DestroyMenu.argtypes = [wintypes.HMENU]
    _user32.GetCursorPos.argtypes = [ctypes.POINTER(wintypes.POINT)]
    _user32.SetForegroundWindow.argtypes = [wintypes.HWND]
    _user32.AllowSetForegroundWindow.argtypes = [wintypes.DWORD]
    _shell32.Shell_NotifyIconW.argtypes = [wintypes.DWORD, ctypes.POINTER(_NOTIFYICONDATAW)]
    _shell32.Shell_NotifyIconW.restype = wintypes.BOOL
    _kernel32.GetModuleHandleW.argtypes = [wintypes.LPCWSTR]
    _kernel32.GetModuleHandleW.restype = wintypes.HMODULE

WM_NULL = 0x0000
WM_DESTROY = 0x0002
WM_CLOSE = 0x0010
WM_LBUTTONUP = 0x0202
WM_RBUTTONUP = 0x0205
WM_CONTEXTMENU = 0x007B
WM_APP = 0x8000
WM_TRAY = WM_APP + 1  # the icon's mouse messages
WM_TRAY_UPDATE = WM_APP + 2  # the tooltip changed
WM_TRAY_SHOW = WM_APP + 3  # another copy of the app asks this one to show its window
NIM_ADD, NIM_MODIFY, NIM_DELETE = 0, 1, 2
NIF_MESSAGE, NIF_ICON, NIF_TIP = 0x1, 0x2, 0x4
MF_STRING, MF_GRAYED, MF_SEPARATOR = 0x0, 0x1, 0x800
TPM_RIGHTBUTTON, TPM_NONOTIFY, TPM_RETURNCMD = 0x2, 0x80, 0x100
IMAGE_ICON, LR_LOADFROMFILE = 1, 0x10
SM_CXSMICON, SM_CYSMICON = 49, 50
IDI_APPLICATION = 32512
ASFW_ANY = 0xFFFFFFFF
ERROR_CLASS_ALREADY_EXISTS = 1410

CMD_OPEN, CMD_STATUS, CMD_QUIT = 1, 2, 3

# One window class for the process; its procedure finds the icon by window handle.
_instances: dict = {}
_class_lock = threading.Lock()
_class_registered = False
_wndproc_ref = None  # the ctypes callback must outlive every window of the class


def _wndproc(hwnd, msg, wparam, lparam):
    tray = _instances.get(hwnd)
    if tray is not None:
        try:
            handled = tray._on_message(hwnd, msg, wparam, lparam)
        except Exception:
            logger.exception("Tray icon message failed")
            handled = None
        if handled is not None:
            return handled
    return _user32.DefWindowProcW(hwnd, msg, wparam, lparam)


def _register_class(instance) -> None:
    global _class_registered, _wndproc_ref
    with _class_lock:
        if _class_registered:
            return
        _wndproc_ref = WNDPROC(_wndproc)
        wc = _WNDCLASSW()
        wc.lpfnWndProc = _wndproc_ref
        wc.hInstance = instance
        wc.lpszClassName = WINDOW_CLASS
        if not _user32.RegisterClassW(ctypes.byref(wc)):
            error = ctypes.get_last_error()
            if error != ERROR_CLASS_ALREADY_EXISTS:
                raise OSError(error, "RegisterClassW failed")
        _class_registered = True


def signal_existing() -> bool:
    """Ask a running copy's tray icon to show its window. True if one was there."""
    if not supported():
        return False
    try:
        hwnd = _user32.FindWindowW(WINDOW_CLASS, None)
        if not hwnd:
            return False
        _user32.AllowSetForegroundWindow(ASFW_ANY)  # so it may bring its window to the front
        return bool(_user32.PostMessageW(hwnd, WM_TRAY_SHOW, 0, 0))
    except Exception:
        logger.debug("Could not reach the running copy's tray icon", exc_info=True)
        return False


class TrayIcon:
    def __init__(self, tooltip: str, icon_path: str, on_open, on_quit, labels: dict | None = None):
        self._tooltip = tooltip[:TIP_MAX]
        self._icon_path = icon_path
        self._on_open = on_open
        self._on_quit = on_quit
        labels = labels or {}
        self._open_label = labels.get("open", "Open")
        self._quit_label = labels.get("quit", "Quit")
        self._status = ""
        self._hwnd = None
        self._icon = None
        self._own_icon = False
        self._taskbar_created = 0
        self._thread: threading.Thread | None = None
        self._ready = threading.Event()
        self._added = False

    # ---------------------------------------------------------------- public

    def start(self, timeout: float = 3.0) -> bool:
        """Show the icon. False if it could not be created."""
        if not supported():
            return False
        if self._thread is not None:
            return self._hwnd is not None
        self._thread = threading.Thread(target=self._run, name="TrayIcon", daemon=True)
        self._thread.start()
        self._ready.wait(timeout)
        return self._hwnd is not None and self._added

    def stop(self) -> None:
        """Remove the icon now (from any thread), then end the tray thread."""
        hwnd = self._hwnd
        if hwnd is None:
            return
        self._delete_icon()
        _user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
        thread = self._thread
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=1.0)

    def set_status(self, status: str, tooltip: str | None = None) -> None:
        """The menu's status line, and the hover text."""
        self._status = status or ""
        if tooltip is not None:
            tooltip = tooltip[:TIP_MAX]
            if tooltip != self._tooltip:
                self._tooltip = tooltip
                if self._hwnd:
                    _user32.PostMessageW(self._hwnd, WM_TRAY_UPDATE, 0, 0)

    @property
    def status(self) -> str:
        return self._status

    @property
    def running(self) -> bool:
        return self._hwnd is not None

    # ---------------------------------------------------------------- tray thread

    def _run(self) -> None:
        try:
            instance = _kernel32.GetModuleHandleW(None)
            _register_class(instance)
            hwnd = _user32.CreateWindowExW(0, WINDOW_CLASS, "EyeTrackVR", 0, 0, 0, 0, 0, None, None, instance, None)
            if not hwnd:
                raise OSError(ctypes.get_last_error(), "CreateWindowExW failed")
            self._hwnd = hwnd
            _instances[hwnd] = self
            # Explorer restarted: every icon must be added again.
            self._taskbar_created = _user32.RegisterWindowMessageW("TaskbarCreated")
            self._load_icon()
            self._added = self._notify(NIM_ADD)
            if not self._added:
                logger.warning("Could not add the tray icon")
        except Exception:
            logger.exception("Could not create the tray icon")
            self._ready.set()
            return
        self._ready.set()
        msg = wintypes.MSG()
        try:
            while _user32.GetMessageW(ctypes.byref(msg), None, 0, 0) > 0:
                _user32.TranslateMessage(ctypes.byref(msg))
                _user32.DispatchMessageW(ctypes.byref(msg))
        finally:
            self._delete_icon()
            _instances.pop(hwnd, None)
            self._hwnd = None
            if self._icon and self._own_icon:
                _user32.DestroyIcon(self._icon)
            self._icon = None

    def _load_icon(self) -> None:
        icon = None
        try:
            cx = _user32.GetSystemMetrics(SM_CXSMICON)
            cy = _user32.GetSystemMetrics(SM_CYSMICON)
            icon = _user32.LoadImageW(None, self._icon_path, IMAGE_ICON, cx, cy, LR_LOADFROMFILE)
        except Exception:
            logger.debug("Could not load the tray icon image", exc_info=True)
        self._own_icon = bool(icon)
        self._icon = icon or _user32.LoadIconW(None, ctypes.c_void_p(IDI_APPLICATION))

    def _data(self, flags: int) -> "_NOTIFYICONDATAW":
        data = _NOTIFYICONDATAW()
        data.cbSize = ctypes.sizeof(_NOTIFYICONDATAW)
        data.hWnd = self._hwnd
        data.uID = 1
        data.uFlags = flags
        data.uCallbackMessage = WM_TRAY
        data.hIcon = self._icon
        data.szTip = self._tooltip
        return data

    def _notify(self, action: int) -> bool:
        if not self._hwnd:
            return False
        data = self._data(NIF_MESSAGE | NIF_ICON | NIF_TIP)
        return bool(_shell32.Shell_NotifyIconW(action, ctypes.byref(data)))

    def _delete_icon(self) -> None:
        if self._added and self._hwnd:
            self._added = False
            data = self._data(0)
            _shell32.Shell_NotifyIconW(NIM_DELETE, ctypes.byref(data))

    def _call(self, callback) -> None:
        try:
            callback()
        except Exception:
            logger.exception("Tray icon action failed")

    def _show_menu(self, hwnd) -> None:
        menu = _user32.CreatePopupMenu()
        if not menu:
            return
        try:
            _user32.AppendMenuW(menu, MF_STRING, CMD_OPEN, self._open_label)
            _user32.SetMenuDefaultItem(menu, CMD_OPEN, 0)
            if self._status:
                _user32.AppendMenuW(menu, MF_STRING | MF_GRAYED, CMD_STATUS, self._status)
            _user32.AppendMenuW(menu, MF_SEPARATOR, 0, None)
            _user32.AppendMenuW(menu, MF_STRING, CMD_QUIT, self._quit_label)
            point = wintypes.POINT()
            _user32.GetCursorPos(ctypes.byref(point))
            # Without this the menu doesn't close when clicking elsewhere (KB135788).
            _user32.SetForegroundWindow(hwnd)
            command = _user32.TrackPopupMenu(
                menu, TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_RETURNCMD, point.x, point.y, 0, hwnd, None
            )
            _user32.PostMessageW(hwnd, WM_NULL, 0, 0)
        finally:
            _user32.DestroyMenu(menu)
        if command == CMD_OPEN:
            self._call(self._on_open)
        elif command == CMD_QUIT:
            self._call(self._on_quit)

    def _on_message(self, hwnd, msg, wparam, lparam):
        if msg == WM_TRAY:
            event = lparam & 0xFFFF
            if event == WM_LBUTTONUP:
                self._call(self._on_open)
            elif event in (WM_RBUTTONUP, WM_CONTEXTMENU):
                self._show_menu(hwnd)
            return 0
        if msg == WM_TRAY_UPDATE:
            if self._added:
                self._notify(NIM_MODIFY)
            return 0
        if msg == WM_TRAY_SHOW:
            self._call(self._on_open)
            return 0
        if self._taskbar_created and msg == self._taskbar_created:
            self._added = self._notify(NIM_ADD)
            return 0
        if msg == WM_CLOSE:
            _user32.DestroyWindow(hwnd)
            return 0
        if msg == WM_DESTROY:
            _user32.PostQuitMessage(0)
            return 0
        return None
