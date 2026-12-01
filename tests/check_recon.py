"""Integration check using the public PS2RC example instead of a retail game."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import tomllib
import unittest
from unittest.mock import patch

from ps2rc.convert.disc import DiscFile, SECTOR, synthetic_meta
from ps2rc.pack import Pack

from tools.recon import DVP_OVERLAY_TYPE, check_host_boot, executable_section_kind, host_test, instruction_summary, prepare
from tools.gs_trace import FRAME_END, Stats, records, replay
from tools.run_experiment import callbacks_from_logs, configure_wait_loops


EXAMPLE_ELF = Path(os.environ["EXAMPLE_ELF"])
GS_PACK_BOOT_MODULE = """\
#include "hle.h"

void hle_pack_frame_tick(void)
{
    static int sent;
    if (sent)
        return;
    sent = 1;
    const R5900Reg128 gif[] = {
        {.d = {0x1000000000008002ull, 0xE}},  /* two packed address/data writes */
        {.d = {0x14, 0}},                     /* textured triangle strip */
        {.d = {0x00200010, 5}},               /* XYZ2 */
    };
    for (unsigned i = 0; i < sizeof gif / sizeof gif[0]; i++)
        hle_mem_write128(NULL, 0x10006000u, &gif[i]);
}
"""


def write_image(path, elf, version="1.02"):
    cfg = f"BOOT2 = cdrom0:\\SLES_545.41;1\r\nVER = {version}\r\nVMODE = PAL\r\n"
    files = [(24, "SYSTEM.CNF", cfg.encode("ascii")), (25, "SLES_545.41", elf)]
    last = 25 + (len(elf) + SECTOR - 1) // SECTOR
    image = bytearray(last * SECTOR)
    rows = [DiscFile(lsn, len(data), name, name) for lsn, name, data in files]
    meta = synthetic_meta(rows, {"volume_space": last})
    image[:len(meta)] = meta
    for lsn, _, data in files:
        image[lsn * SECTOR:lsn * SECTOR + len(data)] = data
    path.write_bytes(image)


class ReconTest(unittest.TestCase):
    def test_callback_log_checks_original_stack_prologue(self):
        class Image:
            words = {
                0x100020: 0x27BDFFD0, 0x100024: 0x7FBF0020,
                0x10003C: 0x24020001, 0x100040: 0x27BDFFD0, 0x100044: 0x7FBF0020,
                0x100060: 0x27BDFFD0,
            }

            def word(self, address):
                return self.words.get(address, 0)

        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "session.log"
            log.write_text("".join(
                f"call target {address:08x} is inside the nop padding of fn_00100000"
                f" - entered there (discovery: entry {address:08x} missing)\n"
                for address in (0x100020, 0x100020, 0x100040, 0x100060, 0x200000)
            ))
            self.assertEqual(callbacks_from_logs([log], Image(), (0x100000, 0x100080)), {0x100020})

    def test_wait_loops_are_local_and_validated(self):
        text = "[memory]\ncode = [0x100000, 0x108000]\n[runtime]\n"
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            spec = work / "wait-loops.toml"
            guard = work / "hle_wait_guard.c"
            self.assertEqual(configure_wait_loops(work, work, text), text)
            self.assertFalse(guard.exists())
            spec.write_text(
                "[[wait]]\naddress = 0x100020\ncallback_gp_offset = -16\n"
                "[[wait]]\naddress = 0x100008\n"
            )
            edited = tomllib.loads(configure_wait_loops(work, work, text))
            self.assertEqual(edited["runtime"]["wait_loops"], [0x100008, 0x100020])
            self.assertIn("rt_lw(c, slot) == 0", guard.read_text())
            self.assertNotIn("case 0x00100008", guard.read_text())

            spec.write_text("[[wait]]\naddress = 0x100002\n")
            with self.assertRaisesRegex(ValueError, "adresse"):
                configure_wait_loops(work, work, text)
            spec.write_text("[[wait]]\naddress = 0x100008\ncallback_gp_offset = 1\n")
            with self.assertRaisesRegex(ValueError, "aligné"):
                configure_wait_loops(work, work, text)

    def test_host_time_limit_is_not_a_boot_milestone(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            (work / "boot.log").write_text("exit code 0, wall 30 s, log 200 bytes\nhost time limit reached (30 s)\n")
            (work / "runs").mkdir()
            (work / "runs/host_first.log").write_text("main-loop iterations (0xFFFFFFFF calls): 0\n")
            with self.assertRaisesRegex(ValueError, "Aucun jalon de démarrage"):
                check_host_boot(work)

    def test_vector_sections_are_distinguished_from_ee_code(self):
        class Section(dict):
            pass

        segment = {"p_vaddr": 0x100000, "p_offset": 0x1000, "p_filesz": 0x9000}
        vu = Section(sh_addr=0x108000, sh_offset=0x9000, sh_size=0x80, sh_flags=6, sh_type="SHT_PROGBITS")
        vu.name = ".vutext"
        self.assertEqual(executable_section_kind(vu, segment, 0x108000), "vu_microcode")
        self.assertEqual(executable_section_kind(vu, segment, 0x108080), "unknown")
        overlay = Section(sh_addr=0, sh_offset=0xA000, sh_size=0x80, sh_flags=5, sh_type=DVP_OVERLAY_TYPE)
        overlay.name = ".DVP.overlay.synthetic"
        self.assertEqual(executable_section_kind(overlay, segment, 0x108000), "vu_overlay")
        overlay["sh_flags"] |= 2
        self.assertEqual(executable_section_kind(overlay, segment, 0x108000), "unknown")

    def test_analysis_and_extraction(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            iso = work / "synthetic.iso"
            elf = EXAMPLE_ELF.read_bytes()
            write_image(iso, elf)
            pack = prepare(iso, work, extract=True)
            self.assertIsInstance(pack, Path)
            report = json.loads((work / "recon.json").read_text())
            self.assertEqual(report["identity"]["file_count"], 2)
            self.assertEqual(report["elf"]["code"], [0x100000, 0x108000])
            self.assertEqual(report["elf"]["data_end"], 0x109000)
            self.assertEqual(report["elf"]["bss_end"], 0x10A000)
            self.assertEqual(report["elf"]["load_segments"], 1)
            self.assertFalse(report["previous_observations"]["file_count"]["matches"])
            self.assertGreater(report["instructions"]["mnemonics"]["syscall"], 0)
            self.assertEqual((work / "disc/SLES_545.41").read_bytes(), elf)
            self.assertEqual((work / "iso_meta.bin").stat().st_size, 24 * SECTOR)
            self.assertIn(f"25 {len(elf)} SLES_545.41 SLES_545.41", (work / "discmap.txt").read_text())
            self.assertEqual(Pack(str(pack)).get("verify.elf_sha256"), hashlib.sha256(elf).hexdigest())
            self.assertEqual(Pack(str(pack)).get("memory.code"), [0x100000, 0x108000])

    def test_other_edition_is_rejected_before_extraction(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            iso = work / "synthetic.iso"
            write_image(iso, EXAMPLE_ELF.read_bytes(), version="1.00")
            with self.assertRaisesRegex(ValueError, "Édition inattendue"):
                prepare(iso, work, extract=True)
            self.assertFalse((work / "disc").exists())

    def test_instruction_hints(self):
        words = (0x24030004, 0x0000000C, 0x3C02B200)  # addiu v1,zero,4; syscall; lui v0,0xB200
        code = b"".join(word.to_bytes(4, "little") for word in words)
        summary = instruction_summary(code, 0x100000)
        self.assertEqual(summary["syscalls_by_preceding_v1_immediate"], {"4": [0x100004]})
        self.assertEqual(summary["hardware_lui_candidates"], {"GS registers": [0x100008]})

    def test_host_pipeline(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            iso = work / "synthetic.iso"
            write_image(iso, EXAMPLE_ELF.read_bytes())
            pack = prepare(iso, work, extract=True)
            # The example already has known hooks. These stand-ins never enter the Xena profile.
            example_pack = Path(os.environ["PS2RC_ROOT"]) / "games/example"
            (pack / "hooks.def").write_bytes((example_pack / "hooks.def").read_bytes())
            profile = pack / "pack.toml"
            settings = profile.read_text().replace('main_loop = ""', 'main_loop = "example_frame"')
            test_capture = os.environ.get("PS2RC_TEST_GS_CAPTURE") == "1"
            if test_capture:
                (pack / "test_src").mkdir()
                (pack / "test_src/gs_smoke.c").write_text(GS_PACK_BOOT_MODULE)
                settings = settings.replace("[build]\n", '[build]\nsources = ["test_src"]\n')
            profile.write_text(settings)
            capture = work / "test.ps2g"
            extra_env = {"PS2RC_GS_CAPTURE": str(capture), "PS2RC_GS_LAST_FRAME": "1024"} if test_capture else {}
            with patch.dict(os.environ, extra_env):
                host_test(work, pack, jobs=2)
            if test_capture:
                stats = Stats()
                with capture.open("rb") as stream:
                    replay(stream, stats)
                self.assertEqual(stats.registers[3, 5], 1)
                self.assertEqual(stats.draws[4, 1], 1)
                with tempfile.TemporaryFile() as stream:
                    env = {**os.environ, "PS2RC_GS_STREAM_FD": str(stream.fileno())}
                    subprocess.run(
                        [work / "host/ps2rc_host", "--elf", work / "disc/SLES_545.41",
                         "--disc", work / "disc", "--discmap", work / "discmap.txt",
                         "--max-frames", "3", "--max-seconds", "5", "--psp-layout",
                         "--log", work / "live.log"],
                        env=env, cwd=work, pass_fds=(stream.fileno(),), check=True, timeout=10,
                        stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
                    )
                    stream.seek(0)
                    markers = [frame for frame, channel, _ in records(stream) if channel == FRAME_END]
                    self.assertEqual(markers, [0, 1, 2])
                    stream.seek(0)
                    live_stats = Stats()
                    replay(stream, live_stats)
                    self.assertEqual(live_stats.draws[4, 1], 1)
            boot = (work / "boot.log").read_text()
            self.assertIn("MILESTONE example_frame", boot)
            self.assertIn("state 90afa006 000006ea c069b4d7 00011242 fffff8da", boot)
            self.assertIn("alias check: 0", boot)
            self.assertIn("code-region hole check: 0 words changed", boot)


if __name__ == "__main__":
    unittest.main()
