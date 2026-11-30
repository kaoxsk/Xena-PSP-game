"""Connect the portable VIF1 and VU1 cores to the Linux graphics tools."""

import ctypes as c
import os
from pathlib import Path
import shlex
import subprocess
import weakref

from gs_trace import GifDecoder

RUNTIME = Path(__file__).resolve().parents[1] / "runtime"
GIF_CALLBACK = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint, c.c_void_p, c.c_size_t)
VIF_STATUS = ("ok", "invalid stream block", "unsupported command", "microprogram failed", "GIF callback failed")
VU_STATUS = ("ok", "invalid microcode upload", "unsupported or missing instruction",
             "instruction limit reached", "invalid XGKICK packet", "GIF callback failed")


def compile_library(destination):
    command = shlex.split(os.environ.get("CC", "cc"))
    subprocess.run([*command, "-std=c99", "-O2", "-fno-fast-math", "-ffp-contract=off",
                    "-shared", "-fPIC", RUNTIME / "vu1.c", RUNTIME / "vif1.c", "-lm",
                    "-o", destination], check=True)
    return destination


def release(lib, vif, vu):
    lib.vif1_destroy(vif)
    lib.vu1_destroy(vu)


class NativeVif1:
    def __init__(self, sink, library):
        self.lib = lib = c.CDLL(str(library))
        lib.vu1_create.argtypes = []
        lib.vu1_create.restype = c.c_void_p
        lib.vu1_destroy.argtypes = [c.c_void_p]
        lib.vu1_destroy.restype = None
        lib.vu1_pc.argtypes = [c.c_void_p]
        lib.vu1_pc.restype = c.c_uint
        lib.vif1_create.argtypes = [c.c_void_p]
        lib.vif1_create.restype = c.c_void_p
        lib.vif1_destroy.argtypes = [c.c_void_p]
        lib.vif1_destroy.restype = None
        lib.vif1_command.argtypes = [c.c_void_p]
        lib.vif1_command.restype = c.c_uint
        lib.vif1_vu_status.argtypes = [c.c_void_p]
        lib.vif1_vu_status.restype = c.c_int
        lib.vif1_feed.argtypes = [c.c_void_p, c.c_char_p, c.c_size_t, GIF_CALLBACK, c.c_void_p]
        lib.vif1_feed.restype = c.c_int
        self.vu = lib.vu1_create()
        self.vif = lib.vif1_create(self.vu)
        if not self.vif:
            lib.vu1_destroy(self.vu)
            raise ValueError("Impossible d'allouer les états VIF1 et VU1.")
        self.release = weakref.finalize(self, release, lib, self.vif, self.vu)
        self.paths = {path: GifDecoder(sink, path) for path in (1, 2)}

    def feed(self, frame, data):
        failure = None

        @GIF_CALLBACK
        def gif(user, path, address, size):
            nonlocal failure
            try:
                self.paths[path].feed(frame, c.string_at(address, size))
            except Exception as error:
                failure = error
                return 0
            return 1

        status = self.lib.vif1_feed(self.vif, data, len(data), gif, None)
        if failure is not None:
            raise failure
        if status:
            command = self.lib.vif1_command(self.vif)
            detail = VIF_STATUS[status]
            if status == 3:
                pc = self.lib.vu1_pc(self.vu)
                detail = f"{VU_STATUS[self.lib.vif1_vu_status(self.vif)]} (VU1 PC {pc:#x})"
            raise ValueError(f"Frame {frame}, VIF1 command {command:#x}: {detail}")
