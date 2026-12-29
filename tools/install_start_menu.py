#!/usr/bin/env python3
"""Create the OpenDisplay Win shortcut in the Windows Start Menu.

Uses IShellLinkW + IPersistFile via ctypes (no pywin32 / PowerShell COM needed),
so the shortcut gets a canonical Shell ItemID list and embedded exe icon.
"""
from __future__ import annotations

import ctypes
import os
import subprocess
import sys
import time
import ctypes.wintypes as wt

ole32 = ctypes.windll.ole32
ole32.CoInitializeEx(None, 2)


class GUID(ctypes.Structure):
    _fields_ = [("Data1", wt.DWORD), ("Data2", wt.USHORT), ("Data3", wt.USHORT), ("Data4", wt.BYTE * 8)]

    @classmethod
    def from_hex(cls, h: str) -> "GUID":
        g = cls()
        ctypes.memmove(ctypes.byref(g), bytes.fromhex(h), 16)
        return g


def vfn(ppv, index: int, restype, *argtypes):
    vtbl = ctypes.cast(ppv, ctypes.POINTER(ctypes.c_void_p))[0]
    addr = ctypes.cast(vtbl, ctypes.POINTER(ctypes.c_void_p))[index]
    return ctypes.WINFUNCTYPE(restype, wt.LPVOID, *argtypes)(addr)


def create_shortcut(target: str, workdir: str, lnk_path: str, description: str) -> None:
    clsid = GUID.from_hex("0114020000000000C000000000000046")  # CLSID_ShellLink
    iid_sl = GUID.from_hex("f914020000000000c000000000000046")  # IID_IShellLinkW
    iid_pf = GUID.from_hex("0b01000000000000c000000000000046")  # IID_IPersistFile

    ole32.CoCreateInstance.argtypes = [
        ctypes.POINTER(GUID), wt.LPVOID, wt.DWORD, ctypes.POINTER(GUID), ctypes.POINTER(wt.LPVOID)
    ]
    ole32.CoCreateInstance.restype = ctypes.HRESULT

    p_sl = wt.LPVOID()
    hr = ole32.CoCreateInstance(ctypes.byref(clsid), None, 1, ctypes.byref(iid_sl), ctypes.byref(p_sl))
    if hr != 0 or not p_sl.value:
        raise OSError(f"CoCreateInstance failed: {hr:#x}")

    os.makedirs(os.path.dirname(lnk_path), exist_ok=True)
    if os.path.exists(lnk_path):
        os.remove(lnk_path)

    try:
        vfn(p_sl, 20, ctypes.HRESULT, wt.LPCWSTR)(p_sl, target)  # SetPath
        vfn(p_sl, 9, ctypes.HRESULT, wt.LPCWSTR)(p_sl, workdir)  # SetWorkingDirectory
        vfn(p_sl, 17, ctypes.HRESULT, wt.LPCWSTR, ctypes.c_int)(p_sl, target, 0)  # SetIconLocation
        vfn(p_sl, 7, ctypes.HRESULT, wt.LPCWSTR)(p_sl, description)  # SetDescription

        p_pf = wt.LPVOID()
        hr = vfn(p_sl, 0, ctypes.HRESULT, ctypes.POINTER(GUID), ctypes.POINTER(wt.LPVOID))(
            p_sl, ctypes.byref(iid_pf), ctypes.byref(p_pf)
        )
        if hr != 0:
            raise OSError(f"QueryInterface(IPersistFile) failed: {hr:#x}")
        hr = vfn(p_pf, 6, ctypes.HRESULT, wt.LPCWSTR, wt.BOOL)(p_pf, lnk_path, True)  # Save
        vfn(p_pf, 2, ctypes.c_ulong)(p_pf)  # Release
        if hr != 0:
            raise OSError(f"IPersistFile::Save failed: {hr:#x}")
    finally:
        vfn(p_sl, 2, ctypes.c_ulong)(p_sl)  # Release


def main() -> int:
    workspace = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
    shared = os.path.join(workspace, "shared", "opendisplay-win")
    target = os.path.join(shared, "opendisplay-win-gui.exe")
    if not os.path.isfile(target):
        print(f"GUI executable not found: {target}", file=sys.stderr)
        return 1

    lnk_path = os.path.join(os.environ["APPDATA"], "Microsoft", "Windows", "Start Menu", "Programs", "OpenDisplay Win.lnk")
    create_shortcut(target, shared, lnk_path, "OpenDisplay Win - iPad 副屏控制面板")
    print("Created:", lnk_path, f"({os.path.getsize(lnk_path)} bytes)")

    subprocess.run([os.path.join(os.environ["WINDIR"], "System32", "ie4uinit.exe"), "-show"], capture_output=True)
    if "--launch" in sys.argv:
        r = ctypes.windll.shell32.ShellExecuteW(None, "open", lnk_path, None, shared, 1)
        print("ShellExecute result:", r)
        if r <= 32:
            return 2
        time.sleep(3)
    return 0


if __name__ == "__main__":
    sys.exit(main())
