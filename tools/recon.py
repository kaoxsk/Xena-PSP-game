"""Read a PS2 ISO and prepare an isolated PS2RC host experiment."""

import argparse
from collections import Counter, defaultdict
from contextlib import closing
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import sys
import tomllib

from elftools.common.exceptions import ELFError
from elftools.elf.elffile import ELFFile
from ps2rc.analysis.vucode import find_mpg_packets
from ps2rc.convert.disc import DiscError, open_disc
from ps2rc.convert.iso9660 import IsoError, boot_file, serial_of
from ps2rc.image import Image, Segment
from ps2rc.r5900.decode import decode


REPO = Path(__file__).resolve().parents[1]
PACK = REPO / "packs" / "SLES-54541_v1.02"
MARKERS = (
    "FBI_ReadRenderwarePakFile", "RwTexDictionaryStreamRead",
    "RpClumpStreamRead", "RpWorldAddClump", "lua_open", "luaL_load",
    "sceSifBindRpc", "sceSifCallRpc", "sceSifLoadModule", "scePad",
    "sceCd", "sceGs", "sceVif", "sceSd", "sceMc",
)
HARDWARE_REGIONS = {
    0x1000: "EE MMIO", 0x1100: "VU memory", 0x1200: "GS registers",
    0x1C00: "IOP RAM", 0x1F80: "IOP MMIO", 0x7000: "EE scratchpad",
}
# SHT_DVP_OVERLAY is a processor-specific section type used by GNU DVP tools.
DVP_OVERLAY_TYPE = 0x7FFFF421


def executable_section_kind(section, segment, code_end):
    address, offset, size = (section[key] for key in ("sh_addr", "sh_offset", "sh_size"))
    if (
        section.name == ".vutext" and section["sh_type"] == "SHT_PROGBITS"
        and section["sh_flags"] & 2
        and not (address | size) & 7
        and code_end <= address < address + size <= segment["p_vaddr"] + segment["p_filesz"]
        and offset - segment["p_offset"] == address - segment["p_vaddr"]
    ):
        return "vu_microcode"
    if (
        section.name.startswith(".DVP.overlay.") and section["sh_type"] == DVP_OVERLAY_TYPE
        and not section["sh_flags"] & 2 and address == 0 and size % 8 == 0
    ):
        return "vu_overlay"
    return "unknown"


def elf_layout(data):
    elf = ELFFile(io.BytesIO(data))
    if (elf.elfclass, elf.little_endian, elf["e_machine"], elf["e_type"]) != (
        32, True, "EM_MIPS", "ET_EXEC"
    ):
        raise ValueError("Exécutable attendu : ELF32 MIPS little-endian de type ET_EXEC.")
    segments = [segment for segment in elf.iter_segments() if segment["p_type"] == "PT_LOAD"]
    if len(segments) != 1:
        raise ValueError(f"Le profil initial exige un PT_LOAD. Trouvé : {len(segments)}.")
    segment = segments[0]
    base, filesz, memsz = (segment[key] for key in ("p_vaddr", "p_filesz", "p_memsz"))
    if not 0 < filesz <= memsz or segment["p_offset"] + filesz > len(data):
        raise ValueError("Le PT_LOAD est incohérent ou tronqué.")
    text = elf.get_section_by_name(".text")
    if text is None or not text["sh_flags"] & 4 or text["sh_type"] != "SHT_PROGBITS":
        raise ValueError("Une section .text exécutable est nécessaire pour établir le profil.")
    start = text["sh_addr"]
    end = start + text["sh_size"]
    entry = elf["e_entry"]
    if not (
        base == start <= entry < end <= base + filesz
        and text["sh_offset"] == segment["p_offset"]
        and not (start | end | entry) & 3
    ):
        raise ValueError("Le point d'entrée, la section .text et le PT_LOAD ne correspondent pas.")
    layout = {
        "machine": elf["e_machine"], "flags": elf["e_flags"], "entry": entry,
        "load_segments": len(segments), "code": [start, end],
        "data_end": base + filesz, "bss_end": base + memsz,
        "other_executable_sections": [
            {"section": section.name, "address": section["sh_addr"], "size": section["sh_size"],
             "kind": executable_section_kind(section, segment, end)}
            for section in elf.iter_sections()
            if section.name != ".text" and section["sh_flags"] & 4 and section["sh_size"]
        ],
    }
    image = Image("boot ELF", entry, 0, [Segment(base, filesz, memsz, segment["p_flags"], segment.data())], [])
    return layout, image, text.data()


def instruction_summary(code, start):
    counts = Counter()
    syscall_hints = defaultdict(list)
    hardware_hints = defaultdict(list)
    previous = None
    invalid_samples = []
    for index, (word,) in enumerate(struct.iter_unpack("<I", code)):
        pc = start + 4 * index
        insn = decode(word, pc)
        counts[insn.mnem] += 1
        if not insn.valid and len(invalid_samples) < 32:
            invalid_samples.append(pc)
        if insn.mnem == "syscall":
            hint = "unknown"
            if previous and previous.mnem in {"addi", "addiu", "daddiu", "ori"}:
                dest, source, immediate = previous.ops
                if dest == ("r", 3) and source == ("r", 0):
                    hint = str(immediate[1])
            syscall_hints[hint].append(pc)
        if insn.mnem == "lui":
            upper = word & 0xFFFF
            physical = upper & 0x1FFF if 0x8000 <= upper < 0xC000 else upper
            if physical in HARDWARE_REGIONS:
                hardware_hints[HARDWARE_REGIONS[physical]].append(pc)
        previous = insn
    return {
        "mnemonics": dict(counts.most_common()),
        "undecoded_samples": invalid_samples,
        "syscalls_by_preceding_v1_immediate": dict(syscall_hints),
        "hardware_lui_candidates": dict(hardware_hints),
    }


def extract_image(disc, work):
    seen = set()
    for entry, file in zip(disc.iso.files(), disc.files, strict=True):
        for name in (file.iso, file.rel):
            if len(name) > 95 or any(
                not re.fullmatch(r"[!-~]+", part) or part in {".", ".."} or "\\" in part or ":" in part
                for part in name.split("/")
            ):
                raise ValueError("Un chemin ISO ne peut pas être représenté dans la carte PS2RC.")
        key = file.rel.upper()
        if key in seen or len(entry.extents) != 1:
            raise ValueError("La carte PS2RC exige des chemins distincts et des fichiers à une seule étendue.")
        seen.add(key)
    for file in disc.files:
        disc.copy_to(file, str(work / "disc" / file.rel))
    (work / "discmap.txt").write_text(disc.discmap_text(), encoding="ascii")
    with (work / "iso_meta.bin").open("wb") as metadata:
        first = min(file.lsn for file in disc.files)
        for sector in range(0, first, 512):
            metadata.write(disc.iso.read_sectors(sector, min(first - sector, 512)))


def write_pack(work, template, profile_dir, identity, layout):
    pack = work / profile_dir.name
    pack.mkdir()
    original = (profile_dir / "pack.toml").read_text(encoding="utf-8")
    replacements = {
        "elf_size": str(identity["elf_size"]),
        "code": "[" + ", ".join(f"0x{bound:08X}" for bound in layout["code"]) + "]",
        "data_end": f"0x{layout['data_end']:08X}",
        "bss_end": f"0x{layout['bss_end']:08X}",
    }
    for key, value in replacements.items():
        original, count = re.subn(rf"(?m)^{key} = .*", f"{key} = {value}", original)
        if count != 1:
            raise ValueError(f"Le profil doit déclarer {key} une seule fois.")
    if layout["bss_end"] > template["memory"]["ram_end_psp"]:
        raise ValueError("La BSS dépasse la fenêtre de RAM PSP provisoire.")
    verify = f'[verify]\nelf_sha256 = "{identity["elf_sha256"]}"\n'
    verify += f'system_cnf_boot2 = {json.dumps(identity["boot2"])}\n'
    (pack / "pack.toml").write_text(original.replace("[verify]\n", verify, 1), encoding="utf-8")
    shutil.copyfile(profile_dir / "hooks.def", pack / "hooks.def")
    return pack


def prepare(iso, work, extract, profile_dir=PACK):
    template = tomllib.loads((profile_dir / "pack.toml").read_text(encoding="utf-8"))
    expected = template["id"]
    with closing(open_disc(str(iso))) as disc:
        if disc.kind != "iso":
            raise ValueError("Ce programme attend une image ISO.")
        cnf = disc.system_cnf()
        boot2 = cnf.get("BOOT2", "")
        boot = boot_file(boot2)
        found = (serial_of(boot), cnf.get("VER"), cnf.get("VMODE", "").upper(), boot.upper())
        keys = ("serial", "version", "region", "boot_elf")
        if found != tuple(expected[key] for key in keys):
            raise ValueError(f"Édition inattendue. Identité lue : {found!r}.")
        boot_entry = disc.find(boot)
        if boot_entry is None:
            raise ValueError("Le fichier indiqué par BOOT2 est absent de l'image.")
        if boot_entry.rel != expected["boot_elf"]:
            raise ValueError("Le nom de l'exécutable sur le disque ne correspond pas au profil.")
        data = disc.read(boot_entry)
        layout, image, code = elf_layout(data)
        identity = dict(zip(keys, found, strict=True))
        identity.update(boot2=boot2, iso_size=iso.stat().st_size, elf_size=len(data),
                        elf_sha256=hashlib.sha256(data).hexdigest(), file_count=len(disc.files))
        candidates = defaultdict(list)
        for file in disc.files:
            path = file.iso.upper()
            if path.endswith(".IRX") or "IOPRP" in path:
                candidates["iop_names"].append(file.iso)
            if path.endswith((".LUA", ".LUC")):
                candidates["lua_names"].append(file.iso)
            header = next(disc.iter_chunks(file, chunk=16), b"")
            if header.startswith((b"\x7fELF", b"MWo3")):
                candidates["elf_or_overlay_headers"].append(file.iso)
            if header.startswith(b"\x1bLua"):
                candidates["lua_magic"].append(file.iso)
        checks = {
            "elf_size": (template["verify"]["elf_size"], identity["elf_size"]),
            "file_count": (460, identity["file_count"]),
            "entry": (0x00100008, layout["entry"]),
            **{key: (template["memory"][key], layout[key]) for key in ("code", "data_end", "bss_end")},
        }
        report = {
            "identity": identity,
            "elf": layout,
            "previous_observations": {
                key: {"reported": old, "actual": actual, "matches": old == actual}
                for key, (old, actual) in checks.items()
            },
            "candidates": dict(candidates),
            "elf_markers": [marker for marker in MARKERS if marker.encode("ascii") in data],
            "vif_mpg_candidates": [
                {"address": packet.vifcode_addr, "load": packet.load, "pairs": packet.num}
                for packet in find_mpg_packets(image)
            ],
            "instructions": instruction_summary(code, layout["code"][0]),
        }
        (work / "recon.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        if extract:
            if any(section["kind"] == "unknown" for section in layout["other_executable_sections"]):
                raise ValueError("recon.json signale des sections exécutables supplémentaires à examiner.")
            extract_image(disc, work)
            return write_pack(work, template, profile_dir, identity, layout)
    return None


def host_test(work, pack, jobs):
    import ps2rc.config

    upstream = Path(ps2rc.config.repo_root())
    env = os.environ.copy()
    env.update(PS2RC_WORK=str(work), PS2RC_DISC=str(work / "disc"),
               PS2RC_LOCAL=str(work / "local.toml"), BDIR=str(work / "host"),
               TRANS=str(work / "trans"), OUT=str(work / "runs"))
    for stage, command, seconds in (
        ("translate", [sys.executable, "-m", "ps2rc.pipeline.translate", "--pack", str(pack)], 1200),
        ("build", ["bash", "mk/build.sh", "--pack", str(pack), "host", str(jobs)], 1200),
        ("boot", ["bash", "mk/run_host.sh", "--pack", str(pack), "30", "0", "first"], 90),
    ):
        with (work / f"{stage}.log").open("wb") as log:
            with subprocess.Popen(command, cwd=upstream, env=env, stdout=log,
                                  stderr=subprocess.STDOUT, start_new_session=True) as process:
                try:
                    status = process.wait(timeout=seconds)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    raise
            if status:
                raise ValueError(f"L'étape {stage} a échoué (code {status}). Voir {stage}.log.")
    check_host_boot(work)


def check_host_boot(work):
    # mk/run_host.sh returns grep's status, and the harness can exit 0 on a time limit.
    boot_log = (work / "boot.log").read_text(encoding="utf-8", errors="replace")
    if re.search(r"(?m)^FATAL\b", boot_log):
        raise ValueError("Le runtime a signalé un blocage. Voir runs/host_first.log.")
    if not re.search(r"(?m)^exit code 0,", boot_log):
        raise ValueError("Le programme invité a échoué. Voir boot.log et runs/host_first.log.")
    run_log = (work / "runs" / "host_first.log").read_text(encoding="utf-8", errors="replace")
    if not re.search(r"(?m)^(guest Exit\(0\)|main-loop iterations \(.*? calls\): [1-9][0-9]*)$", run_log):
        raise ValueError("Aucun jalon de démarrage confirmé. Voir boot.log et runs/host_first.log.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("--work", type=Path, required=True, help="Nouveau dossier privé hors Git")
    parser.add_argument("--extract", action="store_true")
    parser.add_argument("--host", action="store_true", help="Extraire, traduire, compiler et tenter un démarrage Linux")
    parser.add_argument("--jobs", type=int, choices=range(1, 7), default=2)
    args = parser.parse_args()
    try:
        work = args.work.resolve()
        if not args.iso.is_file():
            raise ValueError("L'image ISO n'est pas un fichier lisible.")
        if any(git.is_file() or (git / "HEAD").is_file()
               for git in (parent / ".git" for parent in (work, *work.parents))):
            raise ValueError("Choisir un dossier de travail hors d'un dépôt Git.")
        os.umask(0o077)
        work.mkdir(mode=0o700)
        pack = prepare(args.iso, work, args.extract or args.host)
        if args.host:
            host_test(work, pack, args.jobs)
    except (ValueError, OSError, DiscError, IsoError, ELFError, subprocess.SubprocessError) as error:
        parser.exit(1, f"{error}\n")
    print("Rapport privé écrit dans recon.json.")
    if args.host:
        print("Tentative Linux terminée. Les jalons et le statut se trouvent dans boot.log.")


if __name__ == "__main__":
    main()
