"""Affiche le flux graphique du prototype PS2RC Linux pendant son exécution."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
from queue import Empty, Queue
import struct
import subprocess
import tempfile
import threading
from time import perf_counter

from PIL import Image

from gs_preview import Preview
from gs_trace import replay
from vu_native import NativeVif1, compile_library
from vu_replay import VectorReplay

PAD_MASK = {
    "backspace": 0x0001, "f": 0x0002, "g": 0x0004, "return": 0x0008,
    "up": 0x0010, "right": 0x0020, "down": 0x0040, "left": 0x0080,
    "q": 0x0100, "e": 0x0200, "a": 0x0400, "d": 0x0800,
    "s": 0x1000, "c": 0x2000, "x": 0x4000, "z": 0x8000,
}


class LivePreview(Preview):
    def __init__(self, directory, snapshots, present):
        super().__init__(None, None)
        self.directory = directory
        self.snapshots = set(snapshots)
        self.present = present
        self.first_draw = None
        self.last_draw = None

    def end_frame(self, frame):
        if not self.dirty:
            return
        self.dirty = False
        now = perf_counter()
        if self.first_draw is None:
            self.first_draw = now
        self.last_draw = now
        self.stats["frames drawn"] += 1
        pixels = self.targets[self.last_target][:, :, :3].copy()
        if frame in self.snapshots:
            Image.fromarray(pixels).save(self.directory / f"frame-{frame:04d}.png")
            self.stats["frames saved"] += 1
        if self.present:
            self.present(frame, pixels)

    def rate(self):
        if self.first_draw is None or self.first_draw == self.last_draw:
            return 0.0
        return (self.stats["frames drawn"] - 1) / (self.last_draw - self.first_draw)


class Window:
    def __init__(self):
        import tkinter
        from PIL import ImageTk

        try:
            self.root = tkinter.Tk()
        except tkinter.TclError as error:
            raise ValueError(f"Impossible d'ouvrir la fenêtre ({error}).") from error
        self.root.title("PS2RC — Affichage expérimental")
        self.picture = tkinter.Label(self.root, text="Démarrage", bg="black", fg="white",
                                     width=80, height=25, borderwidth=0)
        self.picture.pack(side="top")
        tkinter.Label(self.root, text="Flèches · X Croix · C Rond · Z Carré · S Triangle · Entrée Start").pack()
        self.photo = None
        self.pixels = Queue(maxsize=1)
        self.buttons = set()
        self.last_mask = None
        self.presented = 0
        self.closed = False
        self.ImageTk = ImageTk
        self.root.protocol("WM_DELETE_WINDOW", self.close)
        self.root.bind("<Escape>", lambda event: self.close())
        self.root.bind("<KeyPress>", lambda event: self.button(event, True))
        self.root.bind("<KeyRelease>", lambda event: self.button(event, False))
        self.root.bind("<FocusOut>", lambda event: self.buttons.clear())

    def button(self, event, pressed):
        key = event.keysym.lower()
        if key in PAD_MASK:
            if pressed:
                self.buttons.add(key)
            else:
                self.buttons.discard(key)

    def close(self):
        self.closed = True
        self.root.quit()

    def submit(self, frame, pixels):
        try:
            self.pixels.get_nowait()
        except Empty:
            pass
        self.pixels.put_nowait((frame, pixels))

    def show(self, pad, finished):
        def update():
            mask = sum(PAD_MASK[key] for key in self.buttons)
            if self.last_mask != mask:
                try:
                    os.write(pad, struct.pack("<H", mask))
                except BlockingIOError:
                    pass
                except BrokenPipeError:
                    if finished.is_set():
                        self.root.quit()
                        return
                else:
                    self.last_mask = mask
            try:
                _, pixels = self.pixels.get_nowait()
            except Empty:
                pass
            else:
                image = Image.fromarray(pixels).resize((640, 480), Image.Resampling.BILINEAR)
                self.photo = self.ImageTk.PhotoImage(image)
                self.picture.configure(image=self.photo, width=640, height=480)
                self.presented += 1
            if finished.is_set():
                self.root.quit()
            else:
                self.root.after(12, update)

        try:
            self.root.after(0, update)
            self.root.mainloop()
        finally:
            self.root.destroy()


def launch(command, env, directory, window, snapshots, native_library):
    finished = threading.Event()
    errors = []
    rendered = LivePreview(directory, snapshots, window.submit if window else None)
    sink = rendered if native_library else VectorReplay(rendered)
    vif = NativeVif1(rendered, native_library) if native_library else None
    with ExitStack() as stack:
        trace_in, trace_out = os.pipe()
        reader = stack.enter_context(os.fdopen(trace_in, "rb"))
        pad_in, pad_out = os.pipe()
        pad = stack.enter_context(os.fdopen(pad_out, "wb", buffering=0))
        os.set_blocking(pad.fileno(), False)
        log = stack.enter_context((directory / "runtime.log").open("wb"))
        env = {**env, "PS2RC_GS_STREAM_FD": str(trace_out), "PS2RC_LIVE_PAD_FD": str(pad_in)}
        env.pop("PS2RC_GS_LAST_FRAME", None)
        try:
            process = subprocess.Popen(command, env=env, cwd=directory, stdout=log, stderr=log,
                                       pass_fds=(trace_out, pad_in))
        finally:
            os.close(trace_out)
            os.close(pad_in)

        def consume():
            try:
                with reader:
                    replay(reader, sink, vif1=vif)
            except Exception as error:
                errors.append(error)
            finally:
                finished.set()

        thread = threading.Thread(target=consume, daemon=True)
        thread.start()
        try:
            if window:
                window.show(pad.fileno(), finished)
            else:
                finished.wait()
        finally:
            if process.poll() is None and (not finished.is_set() or errors):
                process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            thread.join(timeout=2)

    if window and window.closed:
        return rendered
    if errors:
        raise ValueError(f"Flux graphique interrompu ({errors[0]}). Voir {directory / 'runtime.log'}.")
    if process.returncode:
        raise ValueError(f"Le runtime a quitté avec le code {process.returncode}. Voir {directory / 'runtime.log'}.")
    return rendered


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, help="Dossier créé avec run_experiment.py --target host")
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--frames", type=int)
    parser.add_argument("--seconds", type=int, default=600)
    parser.add_argument("--pad", default="")
    parser.add_argument("--snapshots", type=int, nargs="+", default=[])
    parser.add_argument("--python-graphics", action="store_true", help="Utiliser le traitement VIF1 et VU1 Python")
    args = parser.parse_args()
    try:
        work = args.work.resolve(strict=True)
        if any(git.is_file() or (git / "HEAD").is_file()
               for git in (parent / ".git" for parent in (work, *work.parents))):
            raise ValueError("Choisir un dossier de travail privé hors Git.")
        if args.seconds < 1 or (args.frames is not None and args.frames < 1):
            raise ValueError("Les limites de l'essai doivent être positives.")
        program = work / "build-host/ps2rc_host"
        discmap = work / "discmap.txt"
        elf = work / "disc/SLES_545.41"
        if not all(path.is_file() for path in (program, discmap, elf)):
            raise ValueError("Le dossier ne contient pas un build Linux Xena.")
        os.umask(0o077)
        run = Path(tempfile.mkdtemp(prefix="live-", dir=work))
        print(f"Session privée dans {run}", flush=True)
        command = [program, "--elf", elf, "--disc", work / "disc", "--discmap", discmap,
                   "--psp-layout", "--max-seconds", str(args.seconds), "--memcard", run / "card",
                   "--log", run / "guest.log"]
        if args.frames is not None:
            command += ["--max-frames", str(args.frames)]
        if args.pad:
            command += ["--pad", args.pad]
        native_library = None if args.python_graphics else compile_library(run / "vu1.so")
        window = None if args.headless else Window()
        rendered = launch(command, os.environ, run, window, args.snapshots, native_library)
        print(f"{rendered.stats['frames drawn']} images rendues, {rendered.rate():.1f} images/s")
        if window:
            print(f"{window.presented} images présentées dans la fenêtre")
        print(f"{rendered.stats['frames saved']} instantanés privés")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
