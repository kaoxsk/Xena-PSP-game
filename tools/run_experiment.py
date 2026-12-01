"""Rebuild the experimental Linux or PSP port from a privately supplied disc."""

import argparse
import json
import os
from pathlib import Path
import pickle
import re
import shutil
import signal
import subprocess
import sys
import tomllib

PROJECT = Path(__file__).resolve().parents[1]
UPSTREAM_REV = "8cd56bb6feee32f963d6e430ff0eda85565d1005"
PATCHES = ("ps2rc-irx-bss.patch", "ps2rc-ee-timers.patch", "ps2rc-gs-capture.patch",
           "ps2rc-gs-live.patch", "ps2rc-gs-device.patch", "ps2rc-idle-wait.patch")
PROFILE_FILES = ("hooks.def", "mmio.txt", "callbacks.txt", "hle_xena_cd.c")
MISSING_CALLBACK = re.compile(
    r"call target ([0-9a-f]{8}) is inside the nop padding of fn_([0-9a-f]{8})"
    r" - entered there \(discovery: entry \1 missing\)"
)
BOOT_PAD = (
    "0.3-0.8:4000,1-1.5:0008,2-2.5:4000,3-3.5:0008,5-5.5:4000,"
    "8-8.5:0008,12-12.5:4000,18-18.5:0008,27-27.5:4000,45-45.5:0008"
)


def stage_upstream(checkout, source):
    archive = source.parent / "ps2rc-source.tar"
    with archive.open("wb") as output:
        subprocess.run(["git", "-C", checkout, "archive", UPSTREAM_REV], stdout=output, check=True)
    source.mkdir()
    subprocess.run(["tar", "-xf", archive, "-C", source], check=True)
    archive.unlink()
    for name in PATCHES:
        subprocess.run(["git", "apply", PROJECT / "patches" / name], cwd=source, check=True)


def run_logged(work, name, command, source, env, seconds):
    log = work / "logs" / f"{name}.log"
    with log.open("wb") as output:
        with subprocess.Popen(command, cwd=source, env=env, stdout=output,
                              stderr=subprocess.STDOUT, start_new_session=True) as process:
            try:
                status = process.wait(timeout=seconds)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                raise ValueError(f"{name} a dépassé le délai de {seconds} secondes. Voir {log}.") from None
    if status:
        raise ValueError(f"{name} a échoué (code {status}). Voir {log}.")


def configure_wait_loops(profile_dir, sources, pack):
    """Keep the loop addresses and callback slots in the local build."""
    path = profile_dir / "wait-loops.toml"
    if not path.is_file():
        return pack

    settings = tomllib.loads(path.read_text())
    loops = settings.get("wait")
    if set(settings) != {"wait"} or not isinstance(loops, list) or not loops:
        raise ValueError("wait-loops.toml doit contenir au moins une table [[wait]].")
    code_start, code_end = tomllib.loads(pack)["memory"]["code"]
    addresses = set()
    guard = []
    for loop in loops:
        if not isinstance(loop, dict) or loop.keys() - {"address", "callback_gp_offset"}:
            raise ValueError("Table [[wait]] invalide dans le profil privé.")
        address = loop.get("address")
        if (type(address) is not int or address % 4 or not code_start <= address < code_end
                or address in addresses):
            raise ValueError("Chaque adresse d’attente doit être distincte et située dans le code.")
        addresses.add(address)
        offset = loop.get("callback_gp_offset")
        if offset is None:
            continue
        if type(offset) is not int or offset % 4 or not -32768 <= offset < 32768:
            raise ValueError("Le décalage du callback doit être un entier signé sur 16 bits aligné sur quatre.")
        guard.extend((
            f"    case {address:#010x}u: {{",
            f"        uint32_t slot = (uint32_t)c->r[28].d[0] + (uint32_t)({offset});",
            "        return !(slot & 3) && slot <= c->ram_mask - 3 && rt_lw(c, slot) == 0;",
            "    }",
        ))

    if guard:
        (sources / "hle_wait_guard.c").write_text("\n".join((
            '#include "hle.h"',
            "",
            "int hle_pack_can_fast_forward_wait(R5900Ctx *c, uint32_t address)",
            "{",
            "    switch (address) {",
            *guard,
            "    default: return 1;",
            "    }",
            "}",
            "",
        )))
    table = ", ".join(f"{address:#010x}" for address in sorted(addresses))
    return pack.replace("[runtime]\n", f"[runtime]\nwait_loops = [{table}]\n", 1)


def callbacks_from_logs(logs, image, code):
    """Accept logged targets that start with an aligned stack frame and save ra."""
    entries = set()
    lo, hi = code
    for path in logs:
        with path.open(encoding="utf-8", errors="replace") as stream:
            for line in stream:
                match = MISSING_CALLBACK.fullmatch(line.rstrip())
                if match is None:
                    continue
                address, previous = (int(value, 16) for value in match.groups())
                if address & 3 or not lo <= previous < address < hi or image.word(address - 4):
                    continue
                instruction = image.word(address)
                size = 0x10000 - (instruction & 0xFFFF)
                if instruction >> 16 != 0x27BD or not 16 <= size <= 4096 or size % 16:
                    continue
                for pc in range(address + 4, min(address + 56, hi), 4):
                    word = image.word(pc)
                    # sq, sw and sd of the return address at an offset within the frame.
                    saves_return_address = word >> 26 in (0x1F, 0x2B, 0x3F) and (word >> 16) & 0x3FF == 0x3BF
                    if saves_return_address and (word & 0xFFFF) < size:
                        entries.add(address)
                        break
    return entries


def prepare_pack(iso, work, source, env, experiment, callback_logs):
    sys.path.insert(0, str(source))
    from recon import prepare
    from ps2rc.analysis.functions import discover_functions
    from ps2rc.image import load_elf
    pack = prepare(iso, work, extract=True)
    report = json.loads((work / "recon.json").read_text())
    if not all(item["matches"] for item in report["previous_observations"].values()):
        raise ValueError("Le disque diffère du profil expérimental vérifié. Consulter recon.json.")

    for name in ("hooks.def", "mmio.txt"):
        shutil.copyfile(experiment / name, pack / name)
    source_dir = pack / "src"
    source_dir.mkdir()
    shutil.copyfile(experiment / "hle_xena_cd.c", source_dir / "hle_xena_cd.c")
    for name in ("hle_iop_host.c", "hle_iop_host.h"):
        shutil.copyfile(PROJECT / "runtime" / name, source_dir / name)
    psp = source_dir / "psp"
    psp.mkdir()
    for name in ("gif", "gs_raster", "gs_texture", "vif1", "vu1"):
        for suffix in ("c", "h"):
            filename = f"{name}.{suffix}"
            shutil.copyfile(PROJECT / "runtime" / filename, psp / filename)
    shutil.copyfile(PROJECT / "runtime/psp/gs_psp.c", psp / "gs_psp.c")
    for name in ("iop_rt.c", "iop_rt.h", "iop_rt_int.h", "iop_rt_libs.c"):
        shutil.copyfile(source / "ps2rc/iop/rt" / name, source_dir / name)
    for name in ("spu2_lite.c", "spu2_lite.h"):
        shutil.copyfile(source / "audio" / name, source_dir / name)
    for irx, symbol in (
        ("RTFSSIOP.IRX", "xena_filesystem"),
        ("STREAM62.IRX", "xena_stream62"),
    ):
        run_logged(
            work, irx, [sys.executable, "-m", "ps2rc.iop", "gen", work / "disc" / irx,
                        "--sym", symbol, "-o", source_dir / f"{symbol}.c"], source, env, 120,
        )

    profile = pack / "pack.toml"
    text = profile.read_text()
    text = text.replace('main_loop = ""', 'main_loop = "scene_update"')
    text = text.replace('unit = "main"', 'unit = "main"\nfunctions = "{work}/functions.pkl"')
    text = text.replace('hooks = "hooks.def"', 'hooks = "hooks.def"\nsources = ["src"]\ntrapset = "mmio.txt"')
    text = text.replace("[stage]\n", '[stage]\ninclude = ["*"]\n')
    text = configure_wait_loops(experiment, source_dir, text)
    profile.write_text(text)

    settings = tomllib.loads(text)
    elf = work / "disc" / settings["id"]["boot_elf"]
    image = load_elf(str(elf)).stripped()
    code = tuple(settings["memory"]["code"])
    callbacks = {int(number, 16) for number in (experiment / "callbacks.txt").read_text().split()}
    additional = callbacks_from_logs(callback_logs, image, code) - callbacks
    if additional:
        (work / "callbacks-from-logs.txt").write_text("".join(f"{address:08x}\n" for address in sorted(additional)))
    callbacks |= additional
    functions = discover_functions(image, [code], extra_seeds=[image.entry, *sorted(callbacks)]).functions
    if callbacks - functions.keys():
        raise ValueError("Le traducteur n'a pas retrouvé tous les points d'entrée attendus.")
    (work / "functions.pkl").write_bytes(pickle.dumps(functions))
    return pack, elf


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("--upstream", type=Path, required=True, help="Clone Git de PS2RC")
    parser.add_argument("--profile", type=Path, required=True, help="Dossier du profil expérimental privé")
    parser.add_argument("--work", type=Path, required=True, help="Nouveau dossier privé hors Git")
    parser.add_argument("--target", choices=("prepare", "host", "psp"), default="host")
    parser.add_argument("--jobs", type=int, choices=range(1, 7), default=2)
    parser.add_argument("--frames", type=int)
    parser.add_argument("--pad", help="Séquence de boutons en temps virtuel")
    parser.add_argument("--callback-log", action="append", type=Path, default=[],
                        help="Journal privé de PS2RC à vérifier pour retrouver les entrées indirectes")
    graphics = parser.add_mutually_exclusive_group()
    graphics.add_argument("--psp-software", action="store_true", help="Afficher le diagnostic PSP via le rasteriseur logiciel")
    graphics.add_argument("--psp-software-half", action="store_true", help="Dessiner en 240 × 136 puis agrandir l’image PSP")
    graphics.add_argument("--psp-headless", action="store_true", help="Tester le moteur PSP sans traiter les commandes graphiques")
    parser.add_argument("--psp-render-from", type=int, help="Différer le dessin PSP jusqu’à cette image pour un diagnostic")
    parser.add_argument("--capture", action="store_true", help="Capturer les commandes graphiques sous Linux")
    args = parser.parse_args()
    try:
        iso = args.iso.resolve(strict=True)
        work = args.work.resolve()
        experiment = args.profile.resolve(strict=True)
        if not iso.is_file():
            raise ValueError("L'image ISO n'est pas un fichier lisible.")
        missing = [name for name in PROFILE_FILES if not (experiment / name).is_file()]
        if missing:
            raise ValueError(f"Fichiers manquants dans le profil privé ({', '.join(missing)}).")
        if any(git.is_file() or (git / "HEAD").is_file()
               for git in (parent / ".git" for parent in (work, *work.parents))):
            raise ValueError("Choisir un dossier de travail hors d'un dépôt Git.")
        if (args.capture and args.target != "host") or (args.frames is not None and args.frames < 1):
            raise ValueError("La capture est réservée à Linux et la limite d'images doit être positive.")
        has_psp_options = (args.psp_software or args.psp_software_half or args.psp_headless
                           or args.psp_render_from is not None)
        if has_psp_options and args.target != "psp":
            raise ValueError("Les options de rendu PSP requièrent la cible psp.")
        if args.psp_render_from is not None and (args.psp_headless or not 0 <= args.psp_render_from < (args.frames or 120)):
            raise ValueError("Le début du dessin doit précéder la limite d’images et requiert le rendu PSP.")
        os.umask(0o077)
        work.mkdir(mode=0o700)
        (work / "logs").mkdir()
        source = work / "ps2rc"
        stage_upstream(args.upstream.resolve(), source)
        env = {**os.environ, "PS2RC_WORK": str(work), "PS2RC_DISC": str(work / "disc"),
               "PS2RC_LOCAL": str(work / "local.toml"), "BDIR": str(work / f"build-{args.target}"),
               "PYTHONPATH": str(source), "SPLASH": "0", "MENU": "0"}
        pack, elf = prepare_pack(iso, work, source, env, experiment, args.callback_log)
        if args.target == "prepare":
            print(f"Profil privé préparé dans {pack}.")
            return
        run_logged(work, "translate", [sys.executable, "-m", "ps2rc.pipeline.translate", "--pack", pack],
                   source, env, 300)
        run_logged(work, "build", ["bash", "mk/build.sh", "--pack", pack, args.target, str(args.jobs)],
                   source, env, 1800)
        if args.target == "psp":
            stage = [sys.executable, "-m", "ps2rc.pipeline.stage", "--pack", pack,
                     "--out", work / "psp-probe", "--cfg", f"max_frames={args.frames or 120}",
                     "--cfg", "max_seconds=95", "--cfg", "log_sync=0",
                     "--cfg", "pace=0", "--cfg", "screen=0", "--cfg", "results=1"]
            if args.psp_software:
                stage.extend(("--cfg", "gs_software=1"))
            elif args.psp_software_half:
                stage.extend(("--cfg", "gs_software=2"))
            elif args.psp_headless:
                stage.extend(("--cfg", "gs_headless=1"))
            if args.psp_render_from is not None:
                stage.extend(("--cfg", f"gs_render_from={args.psp_render_from}"))
            if args.pad is not None:
                stage.extend(("--cfg", f"pad_script={args.pad}"))
            run_logged(work, "stage", stage, source, env, 180)
            print(f"Paquet de diagnostic privé dans {work / 'psp-probe'}.")
            return
        if args.capture:
            env.update(PS2RC_GS_CAPTURE=str(work / "graphics.ps2g"), PS2RC_GS_LAST_FRAME="940")
        run_logged(
            work, "host-run", [Path(env["BDIR"]) / "ps2rc_host", "--elf", elf,
                                "--disc", work / "disc", "--discmap", work / "discmap.txt",
                                "--psp-layout", "--max-frames", str(args.frames or 3000), "--max-seconds", "90",
                                "--pad", args.pad if args.pad is not None else BOOT_PAD,
                                "--memcard", work / "test-card",
                                "--log", work / "host.log", "--alias-report", work / "alias.txt"],
            Path(env["BDIR"]), env, 120,
        )
        print(f"Essai Linux terminé. Vérifier les jalons dans {work / 'host.log'}.")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
