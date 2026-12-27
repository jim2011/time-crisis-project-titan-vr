"""Starts Time Crisis: Project Titan and its VR view together.

Waits for SteamVR, starts this folder's game (straight in, without its settings
window), runs the VR view, and closes the game when the VR view ends. Anything
typed after the file name is passed on to the game.
"""
import ctypes
import os
import subprocess
import sys
import threading
import time
import traceback
from ctypes import wintypes

HERE = os.path.dirname(os.path.abspath(__file__))
GAME_DIR = os.path.join(os.path.dirname(HERE), "build-dev")
GAME = os.path.join(GAME_DIR, "time_crisis_project_titan.exe")
QUIET = subprocess.CREATE_NO_WINDOW

user32, kernel32 = ctypes.WinDLL("user32"), ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.OpenProcess.restype = wintypes.HANDLE
kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
kernel32.CloseHandle.argtypes = kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE]
kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
kernel32.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR,
                                                ctypes.POINTER(wintypes.DWORD)]
ENUM = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]


TITLE = "Time Crisis: Project Titan VR"
user32.FindWindowW.argtypes, user32.FindWindowW.restype = [wintypes.LPCWSTR, wintypes.LPCWSTR], wintypes.HWND


def box(text, icon=0x40):
    """A message for whoever started this without a command window."""
    user32.MessageBoxW(None, text, TITLE, icon | 0x50000)      # in front, on top


def tell(text):
    print(text, flush=True)
    if not sys.stdout:
        box(text, 0x10)


def only_one():
    """Without a window it is easy to start this twice."""
    ctypes.set_last_error(0)
    kernel32.CreateMutexW.restype = wintypes.HANDLE
    only_one.mutex = kernel32.CreateMutexW(None, False, "Local\\tc_titan_vr_start")
    return ctypes.get_last_error() != 183


def wait_for_steamvr():
    """Returns whether SteamVR came up; without a command window the message can be closed to give up."""
    text = "Start SteamVR now. The game will start by itself once it is running."
    if sys.stdout:
        print(text, flush=True)
        while not steamvr_running():
            time.sleep(1)
        return True
    asked = threading.Thread(target=box, args=(text + "\n\nPress OK to cancel.",), daemon=True)
    asked.start()
    while not steamvr_running():
        asked.join(1)
        if not asked.is_alive():
            return False
    hwnd = user32.FindWindowW("#32770", TITLE)
    if hwnd:
        user32.PostMessageW(hwnd, 0x10, 0, 0)
    return True


def windows():
    """(window, process) for every window that is showing."""
    found = []

    def one(hwnd, _):
        if user32.IsWindowVisible(hwnd):
            pid = wintypes.DWORD()
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
            found.append((hwnd, pid.value))
        return True
    user32.EnumWindows(ENUM(one), 0)
    return found


def program(pid):
    handle = kernel32.OpenProcess(0x1000, False, pid)
    if not handle:
        return ""
    name, size = ctypes.create_unicode_buffer(1024), wintypes.DWORD(1024)
    kernel32.QueryFullProcessImageNameW(handle, 0, name, ctypes.byref(size))
    kernel32.CloseHandle(handle)
    return name.value


class Game:
    """This folder's game: the one already open, or a new one."""

    def __init__(self):
        self.ours, self.pid = False, None
        for pid in {pid for _, pid in windows()}:
            if os.path.normcase(program(pid)) == os.path.normcase(GAME):
                self.pid = pid
                print("The game is already open.", flush=True)
        if self.pid is None:
            print("Starting the game", flush=True)
            self.ours = True
            self.pid = subprocess.Popen(
                [GAME, "--no-launcher", "--set", "video.fast_boot=true", *sys.argv[1:]], cwd=GAME_DIR,
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                creationflags=subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP).pid
        self.handle = kernel32.OpenProcess(0x100000, False, self.pid)

    def running(self):
        return bool(self.handle) and kernel32.WaitForSingleObject(self.handle, 0) == 0x102

    def close(self):
        """Ask it to close, as its own close button would."""
        if self.ours and self.running():
            for hwnd, pid in windows():
                if pid == self.pid:
                    user32.PostMessageW(hwnd, 0x10, 0, 0)


def steamvr_running():
    found = subprocess.run(["tasklist", "/fi", "imagename eq vrserver.exe", "/nh"], creationflags=QUIET,
                           capture_output=True, text=True, errors="replace").stdout
    return "vrserver.exe" in found.lower()


def main():
    import tcvr
    if not steamvr_running():
        if not wait_for_steamvr():
            return 0
        time.sleep(5)              # let it finish starting
    game = Game()
    try:
        tcvr.run(game.running)
        return 0
    except KeyboardInterrupt:
        return 0
    except BaseException:
        tcvr.log(traceback.format_exc())
        if not sys.stdout:
            box("The VR view stopped because of a problem. The details are in\n" + os.path.join(HERE, "tcvr_log.txt"), 0x10)
        return 1
    finally:
        game.close()


if __name__ == "__main__":
    if not only_one():
        tell("The VR version is already running or starting.")
        raise SystemExit(0)
    try:
        raise SystemExit(main())
    except ImportError as error:
        traceback.print_exc()
        tell(f"{error}\n\nIf it says openvr is missing, run:  py -m pip install openvr")
        raise SystemExit(1)
