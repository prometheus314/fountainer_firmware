#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
"""test_tools.py — Tests der Werkzeuge in tools/ (stdlib unittest).

    ~/.platformio/penv/bin/python -B -m unittest -v tools/test_tools.py
    python3 -B tools/test_tools.py

Kein Netz, kein Geraet, kein Server: jeder Test arbeitet in einem eigenen
Temp-Verzeichnis. Skripte, die beim Import sofort laufen (PlatformIO-Pre-
Skripte), werden dorthin kopiert und als Prozess gestartet oder mit einer
nachgebildeten SCons-Umgebung ausgefuehrt; die uebrigen werden importiert und
ihre Pfad-Konstanten auf das Temp-Verzeichnis umgebogen. Serielle Schnittstelle,
esptool und der NVS-Generator sind durch Attrappen ersetzt. Tests, die ein
optionales Werkzeug brauchen (openssl, espsecure, NVS-Generator der
PlatformIO-Umgebung), werden uebersprungen, wenn es fehlt.

-B verhindert, dass der Lauf ein __pycache__ neben den Quellen ablegt.
"""
import configparser
import contextlib
import importlib.util
import io
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True

TOOLS = Path(__file__).resolve().parent
REPO = TOOLS.parent
PENV_PY = Path.home() / ".platformio" / "penv" / "bin" / "python"
ESPSECURE = Path.home() / ".platformio" / "packages" / "tool-esptoolpy" / "espsecure.py"

GOOD_DEF = """\
/* Testkatalog */
// DP( Auskommentiert, U8, RW, NVS, 9, 0, 0, 1, 0 )
DP(   Device_SW_Version,     STR,  RO, STATIC,   0, 0,     NAN,   NAN,   0     )
DP(   Fon_Current_Pressure,  F32,  RO, VOLATILE, 0, 0,     0.0f,  10.0f, 0.01f )   /*@ unit=bar dec=2 @*/
DP(   Fon_Min_Pressure,      F32,  RW, NVS,      1, 2.0f,  0.5f,  9.0f,  0     )   /*@ unit=bar dec=1 @*/
DP(   Fon_Max_On_Time,       U16,  RW, NVS,      2, 240,   0,     3600,  0     )   /*@ unit=s @*/
DP(   Network_Password,      STR,  RW, NVS,      3, 0,     NAN,   NAN,   0     )
DP(   Fon_Demand_State,      ENUM, RO, VOLATILE, 0, 0,     NAN,   NAN,   0     )   /*@ map=demand @*/
DP(   Backup_Count,          U32,  RO, NVS,      4, 0,     NAN,   NAN,   0     )
"""
TS_LINES = ("CreationTime", "CreationDate", "ModificationTime", "ModificationDate")


def load_tool(name):
    """Werkzeugmodul aus tools/ unter eigenem Namen frisch laden."""
    spec = importlib.util.spec_from_file_location(f"fnt_tool_{name}", TOOLS / f"{name}.py")
    mod = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(TOOLS))          # build_device importiert gen_factory_nvs
    try:
        spec.loader.exec_module(mod)
    finally:
        sys.path.remove(str(TOOLS))
    return mod


def run_script(path, *args, env=None):
    """Skript als eigenen Prozess starten (ohne Bytecode-Cache)."""
    full_env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
    for key in ("PIOENV", "FOUNTAINER_BUILD_VERSION", "FOUNTAINER_BUILD_PROFILE"):
        full_env.pop(key, None)
    full_env.update(env or {})
    return subprocess.run([sys.executable, "-B", str(path), *args],
                          capture_output=True, text=True, env=full_env)


class FakeNode:
    """SCons-Knoten: nur get_abspath()."""

    def __init__(self, path):
        self._path = str(path)

    def get_abspath(self):
        """Absoluter Pfad des Knotens."""
        return self._path


class FakePlatform:
    """PlatformIO-Plattform: liefert das Paketverzeichnis."""

    def __init__(self, package_dir):
        self._dir = str(package_dir)

    def get_package_dir(self, name):
        """Verzeichnis des Pakets (hier fuer jedes Paket dasselbe)."""
        return self._dir


class FakeEnv(dict):
    """SCons-Environment der PlatformIO-Skripte: env[...], PioPlatform(),
    AddPostAction()."""

    def __init__(self, project_dir, pioenv="esp32s3", package_dir=None):
        super().__init__(PROJECT_DIR=str(project_dir), PIOENV=pioenv)
        self.package_dir = package_dir
        self.post_actions = []

    def PioPlatform(self):
        """Plattform-Objekt mit get_package_dir()."""
        return FakePlatform(self.package_dir)

    def AddPostAction(self, target, action):
        """Post-Action nur merken."""
        self.post_actions.append((target, action))


def run_scons(script, env):
    """Skript so ausfuehren, wie SCons es tut: exec() ohne __file__, mit
    Import() und env im Namensraum. Liefert (Namensraum, Ausgabe)."""
    source = (TOOLS / script).read_text(encoding="utf-8")
    scope = {"Import": lambda *names: None, "env": env, "__name__": "scons_script"}
    out = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
        exec(compile(source, script, "exec"), scope)
    return scope, out.getvalue()


def call_main(mod, argv):
    """mod.main() mit gesetztem sys.argv; liefert (Rueckgabe oder Exit-Code, Ausgabe)."""
    out = io.StringIO()
    with mock.patch.object(sys, "argv", [mod.__name__] + [str(a) for a in argv]), \
         contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
        try:
            result = mod.main()
        except SystemExit as exc:
            result = exc.code
    return result, out.getvalue()


class TempTree(unittest.TestCase):
    """Basisklasse: Arbeitsbaum <tmp>/ws/fw (fw = Firmware-Root, ws nimmt die
    Schwester-Checkouts auf)."""

    def setUp(self):
        """Temp-Verzeichnis anlegen."""
        self._tmp = tempfile.TemporaryDirectory(prefix="fnt_tools_test_")
        self.addCleanup(self._tmp.cleanup)
        self.ws = Path(self._tmp.name) / "ws"
        self.fw = self.ws / "fw"
        (self.fw / "tools").mkdir(parents=True)

    def copy_tool(self, name):
        """Werkzeug in den Arbeitsbaum kopieren; liefert den Pfad."""
        dst = self.fw / "tools" / name
        shutil.copyfile(TOOLS / name, dst)
        return dst

    def write(self, rel, text):
        """Datei relativ zum Firmware-Root schreiben."""
        path = self.fw / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path


# ---------------------------------------------------------------------------
# lint_datapoints.py
# ---------------------------------------------------------------------------
class LintDatapoints(TempTree):
    """Regeln L1/L3/L4/L5 und der Meta-Export."""

    DEF = "src/components/datapoints/dp_list.def"

    def lint(self, text):
        """Katalog schreiben und den Linter als Prozess laufen lassen."""
        self.write(self.DEF, text)
        return run_script(self.copy_tool("lint_datapoints.py"))

    def assert_rejected(self, line, fragment):
        """Guter Katalog plus eine fehlerhafte Zeile: Exit 1 mit passender Meldung."""
        r = self.lint(GOOD_DEF + line + "\n")
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("LINT ERROR", r.stderr)
        self.assertIn(fragment, r.stderr)

    def test_good_catalog_passes(self):
        """Gueltiger Katalog: Exit 0, Zusammenfassung, Export uebersprungen."""
        r = self.lint(GOOD_DEF)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("7 datapoints (4 NVS", r.stdout)
        self.assertIn("meta export skipped", r.stdout)

    def test_meta_export(self):
        """Mit Server-Checkout entsteht datapoints_meta.json; ein zweiter Lauf
        schreibt die unveraenderte Datei nicht neu."""
        static = self.ws / "fountainer_server" / "server" / "static"
        static.mkdir(parents=True)
        r = self.lint(GOOD_DEF)
        self.assertEqual(r.returncode, 0, r.stderr)
        meta_file = static / "datapoints_meta.json"
        meta = json.loads(meta_file.read_text())
        self.assertEqual(len(meta), 7)
        self.assertEqual(meta["Fon_Current_Pressure"],
                         {"type": "F32", "access": "RO", "persist": "VOLATILE", "unit": "bar", "dec": 2})
        self.assertEqual(meta["Fon_Demand_State"]["map"], "demand")
        self.assertEqual(meta["Backup_Count"], {"type": "U32", "access": "RO", "persist": "NVS"})
        os.utime(meta_file, (1000000000, 1000000000))
        r = self.lint(GOOD_DEF)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn("exported", r.stdout)
        self.assertEqual(int(meta_file.stat().st_mtime), 1000000000)

    def test_rejects_rule_violations(self):
        """Jede Regel einzeln verletzt."""
        cases = [
            ("DP( Fon_Min_Pressure, F32, RW, VOLATILE, 0, 0, 0, 1, 0 )", "duplicate name"),
            ("DP( " + "X" * 31 + ", U8, RW, VOLATILE, 0, 0, 0, 1, 0 )", "name longer than"),
            ("DP( Bad_Type, U128, RW, VOLATILE, 0, 0, 0, 1, 0 )", "unknown type"),
            ("DP( Bad_Access, U8, RX, VOLATILE, 0, 0, 0, 1, 0 )", "unknown access"),
            ("DP( Bad_Persist, U8, RW, FLASH, 0, 0, 0, 1, 0 )", "unknown persist"),
            ("DP( Min_Above_Max, U8, RW, VOLATILE, 0, 0, 5, 1, 0 )", "min (5.0) > max (1.0)"),
            ("DP( Default_Low, U8, RW, NVS, 10, 0, 1, 5, 0 )", "below min"),
            ("DP( Default_High, F32, RW, NVS, 10, 9.5f, 1.0f, 5.0f, 0 )", "above max"),
            ("DP( Neg_Deadband, F32, RW, VOLATILE, 0, 0, 0, 1, -0.1f )", "negative deadband"),
            ("DP( Int_Deadband, U8, RW, VOLATILE, 0, 0, 0, 1, 2 )", "deadband only has effect on F32"),
            ("DP( Ro_Nvs, U8, RO, NVS, 10, 0, 0, 1, 0 )", "RO+NVS is reserved"),
            ("DP( Static_Rw, U8, RW, STATIC, 0, 0, 0, 1, 0 )", "STATIC points must be RO"),
            ("DP( Nvs_No_Id, U8, RW, NVS, 0, 0, 0, 1, 0 )", "outside 1..65534"),
            ("DP( Nvs_Big_Id, U8, RW, NVS, 65535, 0, 0, 1, 0 )", "outside 1..65534"),
            ("DP( Nvs_Dup_Id, U8, RW, NVS, 2, 0, 0, 1, 0 )", "duplicate NVS id 2"),
            ("DP( Volatile_Id, U8, RW, VOLATILE, 7, 0, 0, 1, 0 )", "only NVS points carry an id"),
            ("DP( Too_Few_Fields, U8, RW, VOLATILE, 0, 0 )", "not parseable"),
        ]
        for line, fragment in cases:
            with self.subTest(fragment=fragment):
                self.assert_rejected(line, fragment)

    def test_empty_catalog_is_an_error(self):
        """Datei ohne DP()-Zeilen deutet auf einen falschen Pfad."""
        r = self.lint("/* leer */\n")
        self.assertEqual(r.returncode, 1)
        self.assertIn("no DP() entries", r.stderr)

    def test_scons_context_fails_the_build(self):
        """Im SCons-Kontext (kein __file__) kommt der Projektpfad aus env; ein
        Verstoss endet als SystemExit(1) und bricht damit den Build ab."""
        self.write(self.DEF, GOOD_DEF)
        _, out = run_scons("lint_datapoints.py", FakeEnv(self.fw))
        self.assertIn("dp lint: OK", out)
        self.write(self.DEF, GOOD_DEF + "DP( Static_Rw, U8, RW, STATIC, 0, 0, 0, 1, 0 )\n")
        with self.assertRaises(SystemExit) as ctx:
            run_scons("lint_datapoints.py", FakeEnv(self.fw))
        self.assertEqual(ctx.exception.code, 1)

    def test_repository_catalog_is_clean(self):
        """Der eingecheckte Katalog besteht den Linter."""
        real = REPO / self.DEF
        if not real.is_file():
            self.skipTest("dp_list.def nicht vorhanden")
        r = self.lint(real.read_text(encoding="utf-8"))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("dp lint: OK", r.stdout)


# ---------------------------------------------------------------------------
# gen_canopen_eds.py
# ---------------------------------------------------------------------------
class GenCanopenEds(TempTree):
    """EDS/JSON-Erzeugung: Inhalt, Determinismus, Spiegel."""

    def setUp(self):
        """Katalog und Version in den Arbeitsbaum legen."""
        super().setUp()
        self.write("src/components/datapoints/dp_list.def", GOOD_DEF)
        self.write("version.txt", "4.44.0\n")
        self.script = self.copy_tool("gen_canopen_eds.py")

    def generate(self, out, *extra):
        """Generator starten; liefert das Prozessergebnis."""
        r = run_script(self.script, "--out", str(out), *extra)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r

    @staticmethod
    def parse_eds(path):
        """EDS als INI lesen (doppelte Abschnitte/Schluessel sind ein Fehler)."""
        cfg = configparser.ConfigParser(interpolation=None, strict=True)
        cfg.optionxform = str
        cfg.read_string(path.read_text(encoding="utf-8"))
        return cfg

    def test_eds_content(self):
        """Indizes, Typen, Zugriffsrechte und Defaults folgen dem Katalog."""
        out = self.ws / "out"
        self.generate(out, "--no-mirror")
        eds = self.parse_eds(out / "fountainer.eds")
        self.assertEqual(eds["DeviceInfo"]["RevisionNumber"], str((4 << 16) | (44 << 8)))
        self.assertEqual(eds["100A"]["DefaultValue"], "4.44.0")
        # 7 Werte + Zaehler + 7 Deskriptoren
        self.assertEqual(eds["ManufacturerObjects"]["SupportedObjects"], "15")
        self.assertEqual(eds["2FFF"]["DefaultValue"], "7")

        self.assertEqual(eds["2000"]["ParameterName"], "Device_SW_Version")
        self.assertEqual(eds["2000"]["DataType"], "0x0009")
        self.assertEqual(eds["2000"]["PDOMapping"], "0")
        self.assertEqual(eds["2001"]["DataType"], "0x0008")
        self.assertEqual(eds["2001"]["AccessType"], "ro")
        self.assertEqual(eds["2001"]["DefaultValue"], "0")       # VOLATILE: kein Default
        self.assertEqual(eds["2002"]["AccessType"], "rw")
        self.assertEqual(eds["2002"]["DefaultValue"], "2.0")
        self.assertEqual(eds["2003"]["DataType"], "0x0006")
        self.assertEqual(eds["2003"]["DefaultValue"], "240")
        # Passwoerter sind ueber CAN nur schreibbar, auch im Deskriptor.
        self.assertEqual(eds["2004"]["AccessType"], "wo")
        self.assertEqual(eds["3004sub1"]["DefaultValue"], "Network_Password")
        self.assertEqual(eds["3004sub2"]["DefaultValue"], "10")
        self.assertEqual(eds["3004sub3"]["DefaultValue"], "2")
        self.assertEqual(eds["3002sub3"]["DefaultValue"], "1")
        self.assertEqual(eds["3000sub3"]["DefaultValue"], "0")
        self.assertEqual(eds["3000"]["SubNumber"], "4")
        # Jeder gelistete Index hat einen Abschnitt.
        for group in ("MandatoryObjects", "OptionalObjects", "ManufacturerObjects"):
            count = int(eds[group]["SupportedObjects"])
            for i in range(1, count + 1):
                self.assertIn(f"{int(eds[group][str(i)], 16):04X}", eds, group)

    def test_json_sidecar(self):
        """fountainer_od.json beschreibt dieselben Punkte."""
        out = self.ws / "out"
        self.generate(out, "--no-mirror")
        od = json.loads((out / "fountainer_od.json").read_text(encoding="utf-8"))
        self.assertEqual(od["firmware_version"], "4.44.0")
        self.assertEqual(od["datapoint_count"], 7)
        self.assertEqual([d["index"] for d in od["datapoints"]], [0x2000 + i for i in range(7)])
        by_name = {d["name"]: d for d in od["datapoints"]}
        self.assertEqual(by_name["Fon_Current_Pressure"]["unit"], "bar")
        self.assertEqual(by_name["Fon_Current_Pressure"]["dec"], 2)
        self.assertIsNone(by_name["Fon_Max_On_Time"]["dec"])
        self.assertEqual(by_name["Network_Password"]["access"], "WO")
        self.assertEqual(by_name["Fon_Demand_State"]["map"], "demand")
        self.assertEqual(by_name["Backup_Count"]["descriptor_index"], 0x3006)

    def test_deterministic(self):
        """Zwei Laeufe unterscheiden sich hoechstens in den Zeitstempelzeilen;
        ein Wiederholungslauf schreibt nichts neu."""
        a, b = self.ws / "a", self.ws / "b"
        first = self.generate(a, "--no-mirror")
        self.assertIn("updated", first.stdout)
        self.generate(b, "--no-mirror")

        def stable(path):
            return [l for l in path.read_text(encoding="utf-8").splitlines() if not l.startswith(TS_LINES)]

        self.assertEqual(stable(a / "fountainer.eds"), stable(b / "fountainer.eds"))
        self.assertEqual((a / "fountainer_od.json").read_bytes(), (b / "fountainer_od.json").read_bytes())

        for name in ("fountainer.eds", "fountainer_od.json"):
            os.utime(a / name, (1000000000, 1000000000))
        again = self.generate(a, "--no-mirror")
        self.assertIn("unchanged", again.stdout)
        self.assertEqual(int((a / "fountainer.eds").stat().st_mtime), 1000000000)

        # Eine neue Version aendert die Ausgabe.
        self.write("version.txt", "4.45.1\n")
        changed = self.generate(a, "--no-mirror")
        self.assertIn("updated", changed.stdout)
        self.assertEqual(self.parse_eds(a / "fountainer.eds")["DeviceInfo"]["RevisionNumber"],
                         str((4 << 16) | (45 << 8) | 1))

    def test_mirror_into_master_checkout(self):
        """Existiert der Master-Checkout, landet dort eine Kopie; --no-mirror
        unterdrueckt sie."""
        master = self.ws / "fountainer_can_master_linux"
        master.mkdir()
        self.generate(self.ws / "out", "--no-mirror")
        self.assertFalse((master / "eds").exists())
        self.generate(self.ws / "out")
        self.assertTrue((master / "eds" / "fountainer.eds").is_file())
        self.assertEqual((master / "eds" / "fountainer_od.json").read_bytes(),
                         (self.ws / "out" / "fountainer_od.json").read_bytes())

    def test_empty_catalog_fails(self):
        """Ohne Datenpunkte bricht der Generator ab und schreibt nichts."""
        self.write("src/components/datapoints/dp_list.def", "/* leer */\n")
        r = run_script(self.script, "--out", str(self.ws / "out"), "--no-mirror")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("no datapoints parsed", r.stderr)
        self.assertFalse((self.ws / "out").exists())


# ---------------------------------------------------------------------------
# gen_build_info.py
# ---------------------------------------------------------------------------
class GenBuildInfo(TempTree):
    """Build-Stempel und statischer Header."""

    def setUp(self):
        """Minimalen Projektbaum anlegen."""
        super().setUp()
        self.write("version.txt", "1.2.3\n")
        (self.fw / "src" / "main").mkdir(parents=True)
        self.script = self.copy_tool("gen_build_info.py")
        self.gen = self.fw / "src/main/build_info_gen.h"
        self.static = self.fw / "src/main/build_info_static_gen.h"

    @staticmethod
    def defines(path):
        """#define-Zeilen eines Headers als dict."""
        return dict(re.findall(r"^#define (\w+)\s+(.+)$", path.read_text(), flags=re.MULTILINE))

    def test_dev_build(self):
        """Ohne Vorgaben: Build-Version = Zeitstempel, Profil dev."""
        before = int(time.time() * 1000)
        r = run_script(self.script)
        self.assertEqual(r.returncode, 0, r.stderr)
        gen, static = self.defines(self.gen), self.defines(self.static)
        self.assertEqual(gen["BUILD_TIMESTAMP_MS"], gen["FOUNTAINER_BUILD_VERSION"])
        stamp = int(gen["BUILD_TIMESTAMP_MS"].removesuffix("ULL"))
        self.assertGreaterEqual(stamp, before)
        self.assertLessEqual(stamp, int(time.time() * 1000))
        self.assertEqual(static["FOUNTAINER_FW_VERSION"], '"1.2.3"')
        self.assertEqual(static["FOUNTAINER_BUILD_PROFILE"], '"dev"')
        self.assertRegex(static["FOUNTAINER_BUILD_GIT_SHA"], r'^"(nogit|[0-9a-f]{4,40}(-dirty)?)"$')
        self.assertIn("#pragma once", self.gen.read_text())

    def test_pinned_release_build(self):
        """Gepinnte Build-Version und Produktionsprofil (Environment bzw. Variable)."""
        r = run_script(self.script, env={"FOUNTAINER_BUILD_VERSION": "1700000000123", "PIOENV": "esp32s3_prod"})
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.defines(self.gen)["FOUNTAINER_BUILD_VERSION"], "1700000000123ULL")
        self.assertEqual(self.defines(self.static)["FOUNTAINER_BUILD_PROFILE"], '"production"')
        r = run_script(self.script, env={"FOUNTAINER_BUILD_PROFILE": "production"})
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.defines(self.static)["FOUNTAINER_BUILD_PROFILE"], '"production"')

    def test_static_header_only_rewritten_on_change(self):
        """Der statische Header behaelt seine mtime, der Stempel-Header nicht."""
        self.assertEqual(run_script(self.script).returncode, 0)
        for path in (self.gen, self.static):
            os.utime(path, (1000000000, 1000000000))
        self.assertEqual(run_script(self.script).returncode, 0)
        self.assertEqual(int(self.static.stat().st_mtime), 1000000000)
        self.assertGreater(self.gen.stat().st_mtime, 1000000000)
        self.write("version.txt", "1.2.4\n")
        self.assertEqual(run_script(self.script).returncode, 0)
        self.assertGreater(self.static.stat().st_mtime, 1000000000)
        self.assertEqual(self.defines(self.static)["FOUNTAINER_FW_VERSION"], '"1.2.4"')

    def test_scons_context(self):
        """Im SCons-Kontext kommen Projektpfad und Environment aus env."""
        with mock.patch.dict(os.environ):
            for key in ("FOUNTAINER_BUILD_VERSION", "FOUNTAINER_BUILD_PROFILE"):
                os.environ.pop(key, None)
            run_scons("gen_build_info.py", FakeEnv(self.fw, "esp32s3_prod"))
        self.assertEqual(self.defines(self.static)["FOUNTAINER_BUILD_PROFILE"], '"production"')
        self.assertEqual(self.defines(self.static)["FOUNTAINER_FW_VERSION"], '"1.2.3"')


# ---------------------------------------------------------------------------
# ensure_network_json.py / gen_web_pages.py (C-String-Einbettung)
# ---------------------------------------------------------------------------
def c_unescape(literal):
    """Umkehrung von c_escape() der Generatoren."""
    return re.sub(r"\\(.)", lambda m: "\n" if m.group(1) == "n" else m.group(1), literal)


class EnsureNetworkJson(TempTree):
    """network.json -> network_json_gen.c, Zertifikate -> certs_gen.c."""

    EXAMPLE = '{\n  "ssid": "Beispiel \\"Netz\\"",\n  "path": "C:\\\\x"\n}\n'

    def setUp(self):
        """Nur die eingecheckte Beispieldatei liegt vor."""
        super().setUp()
        self.net = self.fw / "src" / "network"
        self.write("src/network/network.json.example", self.EXAMPLE)

    def c_string(self, file_name, symbol):
        """Inhalt des generierten C-Strings (noch escaped)."""
        text = (self.net / file_name).read_text(encoding="utf-8")
        return re.search(rf'^const char {symbol}\[\] = "(.*)";$', text, flags=re.MULTILINE).group(1)

    def test_fresh_checkout(self):
        """network.json entsteht aus dem Beispiel; ohne Zertifikate bleiben die
        TLS-Strings leer und es gibt eine Warnung."""
        _, out = run_scons("ensure_network_json.py", FakeEnv(self.fw))
        self.assertEqual((self.net / "network.json").read_text(), self.EXAMPLE)
        escaped = self.c_string("network_json_gen.c", "g_network_json")
        self.assertNotIn("\n", escaped)
        self.assertEqual(c_unescape(escaped), self.EXAMPLE)
        for symbol in ("g_tls_ca_pem", "g_tls_client_cert_pem", "g_tls_client_key_pem"):
            self.assertEqual(self.c_string("certs_gen.c", symbol), "")
        self.assertIn("WARNUNG", out)

    def test_existing_network_json_is_kept(self):
        """Eine vorhandene network.json wird nie ueberschrieben."""
        self.write("src/network/network.json", '{"ssid":"echt"}\n')
        run_scons("ensure_network_json.py", FakeEnv(self.fw))
        self.assertEqual((self.net / "network.json").read_text(), '{"ssid":"echt"}\n')
        self.assertEqual(c_unescape(self.c_string("network_json_gen.c", "g_network_json")), '{"ssid":"echt"}\n')

    def test_certificates_and_production_rules(self):
        """Dev-Build bettet alles ein; der Produktions-Build nur die CA und
        bricht ohne CA ab."""
        for name in ("ca.crt.pem", "client.crt.pem", "client.key.pem"):
            self.write(f"src/network/certs/{name}", f"-----BEGIN {name}-----\nAAAA\n-----END-----\n")
        _, out = run_scons("ensure_network_json.py", FakeEnv(self.fw, "esp32s3"))
        self.assertNotIn("WARNUNG", out)
        self.assertEqual(c_unescape(self.c_string("certs_gen.c", "g_tls_client_key_pem")),
                         "-----BEGIN client.key.pem-----\nAAAA\n-----END-----\n")
        self.assertIn("ca.crt.pem", self.c_string("certs_gen.c", "g_tls_ca_pem"))

        run_scons("ensure_network_json.py", FakeEnv(self.fw, "esp32s3_prod"))
        self.assertIn("ca.crt.pem", self.c_string("certs_gen.c", "g_tls_ca_pem"))
        self.assertEqual(self.c_string("certs_gen.c", "g_tls_client_cert_pem"), "")
        self.assertEqual(self.c_string("certs_gen.c", "g_tls_client_key_pem"), "")

        (self.net / "certs" / "ca.crt.pem").unlink()
        with self.assertRaises(SystemExit):
            run_scons("ensure_network_json.py", FakeEnv(self.fw, "esp32s3_prod"))

    def test_unchanged_files_keep_mtime(self):
        """Ein zweiter Lauf fasst die generierten Dateien nicht an."""
        run_scons("ensure_network_json.py", FakeEnv(self.fw))
        for name in ("network_json_gen.c", "certs_gen.c"):
            os.utime(self.net / name, (1000000000, 1000000000))
        _, out = run_scons("ensure_network_json.py", FakeEnv(self.fw))
        self.assertNotIn("regeneriert", out)
        for name in ("network_json_gen.c", "certs_gen.c"):
            self.assertEqual(int((self.net / name).stat().st_mtime), 1000000000)


class GenWebPages(TempTree):
    """index.html -> web_pages_gen.c."""

    HTML = '<html>\n<body class="a">Gr\u00fc\u00dfe \\ Ende</body>\n</html>\n'

    def setUp(self):
        """Web-Quelle in den Arbeitsbaum legen."""
        super().setUp()
        self.write("src/components/web_ui/web/index.html", self.HTML)
        (self.fw / "src/components/web_ui/src").mkdir(parents=True)
        self.dst = self.fw / "src/components/web_ui/src/web_pages_gen.c"

    def check_output(self):
        """Generierte Datei gegen die Quelle pruefen."""
        text = self.dst.read_text(encoding="utf-8")
        body = text[text.index("g_web_index_html[] =") :text.index("const unsigned")]
        pieces = re.findall(r'^\s*"(.*)"[;]?$', body, flags=re.MULTILINE)
        self.assertEqual(c_unescape("".join(pieces)), self.HTML)
        length = int(re.search(r"g_web_index_html_len = (\d+)u;", text).group(1))
        self.assertEqual(length, len(self.HTML.encode("utf-8")))

    def test_standalone(self):
        """Als Skript: Projektpfad aus dem Skriptort; unveraendert = kein Schreiben."""
        script = self.copy_tool("gen_web_pages.py")
        r = run_script(script)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("regeneriert", r.stdout)
        self.check_output()
        os.utime(self.dst, (1000000000, 1000000000))
        r = run_script(script)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, "")
        self.assertEqual(int(self.dst.stat().st_mtime), 1000000000)

    def test_scons_context(self):
        """Im SCons-Kontext kommt der Projektpfad aus env."""
        run_scons("gen_web_pages.py", FakeEnv(self.fw))
        self.check_output()


# ---------------------------------------------------------------------------
# sign_firmware.py
# ---------------------------------------------------------------------------
FAKE_ESPSECURE = """\
import json, sys
args = sys.argv[1:]
out = args[args.index("--output") + 1]
key = args[args.index("--keyfile") + 1]
data = open(args[-1], "rb").read()
open(out, "wb").write(data + b"|SIGNED|" + open(key, "rb").read())
json.dump(args, open(out + ".args.json", "w"))
"""


class SignFirmware(TempTree):
    """Post-Action: Signieren, fehlender Schluessel, Produktionsabbruch."""

    def setUp(self):
        """Build-Verzeichnis mit einem Image anlegen."""
        super().setUp()
        self.build = self.ws / "build"
        self.build.mkdir()
        self.bin = self.build / "firmware.bin"
        self.bin.write_bytes(b"\xe9" + bytes(range(256)) * 32)
        self.key = self.ws / "DO_NOT_COMMIT" / "CA" / "ota_signing" / "ota_signing_key.pem"

    def load(self, pioenv, package_dir):
        """Skript im SCons-Kontext laden; liefert (env, Aktion)."""
        env = FakeEnv(self.fw, pioenv, package_dir)
        scope, _ = run_scons("sign_firmware.py", env)
        self.assertEqual(len(env.post_actions), 1)
        target, action = env.post_actions[0]
        self.assertEqual(target, "$BUILD_DIR/${PROGNAME}.bin")
        self.assertIs(action, scope["sign_firmware"])
        return env, action

    def sign(self, env, action):
        """Aktion ausfuehren; liefert die Ausgabe."""
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            action([], [FakeNode(self.bin)], env)
        return out.getvalue()

    def test_missing_key_dev_build_stays_unsigned(self):
        """Dev-Build ohne Schluessel: Warnung, Image unveraendert."""
        before = self.bin.read_bytes()
        env, action = self.load("esp32s3", self.ws / "pkg")
        self.assertIn("UNSIGNIERT", self.sign(env, action))
        self.assertEqual(self.bin.read_bytes(), before)

    def test_missing_key_aborts_production_build(self):
        """Produktions-Build ohne Schluessel bricht ab."""
        env, action = self.load("esp32s3_prod", self.ws / "pkg")
        with self.assertRaises(SystemExit) as ctx:
            self.sign(env, action)
        self.assertIn("Produktions-Build abgebrochen", str(ctx.exception.code))

    def test_signs_in_place(self):
        """Mit Schluessel: espsecure-Aufruf mit den richtigen Argumenten, das
        signierte Image ersetzt firmware.bin, keine Zwischendatei bleibt."""
        pkg = self.ws / "pkg"
        pkg.mkdir()
        (pkg / "espsecure.py").write_text(FAKE_ESPSECURE)
        self.key.parent.mkdir(parents=True)
        self.key.write_text("TESTKEY")
        before = self.bin.read_bytes()
        env, action = self.load("esp32s3_prod", pkg)
        self.assertIn("signiert", self.sign(env, action))
        self.assertEqual(self.bin.read_bytes(), before + b"|SIGNED|TESTKEY")
        signed = self.build / "firmware.signed.bin"
        self.assertFalse(signed.exists())
        args = json.loads((self.build / "firmware.signed.bin.args.json").read_text())
        self.assertEqual(args[:3], ["sign_data", "--version", "2"])
        self.assertEqual(Path(args[args.index("--keyfile") + 1]).resolve(), self.key.resolve())
        self.assertEqual(args[-1], str(self.bin))

    def test_failing_signer_propagates(self):
        """Scheitert espsecure, bleibt das Image unsigniert und der Build bricht ab."""
        pkg = self.ws / "pkg"
        pkg.mkdir()
        (pkg / "espsecure.py").write_text("import sys\nsys.exit(3)\n")
        self.key.parent.mkdir(parents=True)
        self.key.write_text("TESTKEY")
        before = self.bin.read_bytes()
        env, action = self.load("esp32s3", pkg)
        with self.assertRaises(subprocess.CalledProcessError):
            self.sign(env, action)
        self.assertEqual(self.bin.read_bytes(), before)

    def test_real_signature_with_throwaway_key(self):
        """Echter Lauf: Wegwerf-RSA-3072-Schluessel, espsecure signiert, die
        Signatur laesst sich mit demselben Schluessel pruefen."""
        if not ESPSECURE.is_file():
            self.skipTest("espsecure.py (tool-esptoolpy) nicht installiert")
        if shutil.which("openssl") is None:
            self.skipTest("openssl nicht installiert")
        probe = subprocess.run([sys.executable, "-B", str(ESPSECURE), "--help"], capture_output=True)
        if probe.returncode != 0:
            self.skipTest("espsecure laeuft mit diesem Python nicht (cryptography/ecdsa fehlen)")
        self.key.parent.mkdir(parents=True)
        subprocess.run(["openssl", "genrsa", "-out", str(self.key), "3072"], check=True, capture_output=True)
        before = self.bin.read_bytes()
        env, action = self.load("esp32s3_prod", ESPSECURE.parent)
        with mock.patch.dict(os.environ, {"PYTHONDONTWRITEBYTECODE": "1"}):
            self.sign(env, action)
        signed = self.bin.read_bytes()
        self.assertTrue(signed.startswith(before))
        self.assertEqual(len(signed) % 4096, 0)
        self.assertGreaterEqual(len(signed), len(before) + 4096)
        verify = subprocess.run([sys.executable, "-B", str(ESPSECURE), "verify_signature", "--version", "2",
                                 "--keyfile", str(self.key), str(self.bin)], capture_output=True, text=True)
        self.assertEqual(verify.returncode, 0, verify.stdout + verify.stderr)
        # Ein veraendertes Image faellt durch.
        tampered = bytearray(signed)
        tampered[10] ^= 0xFF
        bad = self.build / "tampered.bin"
        bad.write_bytes(bytes(tampered))
        verify = subprocess.run([sys.executable, "-B", str(ESPSECURE), "verify_signature", "--version", "2",
                                 "--keyfile", str(self.key), str(bad)], capture_output=True, text=True)
        self.assertNotEqual(verify.returncode, 0)


# ---------------------------------------------------------------------------
# Fertigungswerkzeuge: create_devices, gen_factory_nvs, build_device,
# register_server_devices, flash_device, verify_device
# ---------------------------------------------------------------------------
FAKE_ISSUE_CERT = """\
#!/bin/bash
# Attrappe von issue_device_cert.sh: <device_id> <zielordner> <profil>
set -e
printf -- '-----BEGIN CERTIFICATE-----\\n%s %s\\n-----END CERTIFICATE-----\\n' "$1" "$3" > "$2/client.crt"
printf -- '-----BEGIN PRIVATE KEY-----\\nAAAA\\n-----END PRIVATE KEY-----\\n' > "$2/client.key"
"""


class Production(TempTree):
    """Basis fuer die Fertigungswerkzeuge: Geraetedatenbank und Secrets im
    Arbeitsbaum, Modulkonstanten dorthin umgebogen."""

    VERSION = "9.8.7"

    def setUp(self):
        """Datenbank mit einem Geraet (FNT-000001) samt Wegwerf-Secrets anlegen."""
        super().setUp()
        self.devices_json = self.fw / "production" / "devices.json"
        self.secrets = self.ws / "secrets"
        self.write("version.txt", self.VERSION + "\n")
        sdir = self.secrets / "FNT-000001"
        sdir.mkdir(parents=True)
        (sdir / "client.crt").write_text("-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n")
        (sdir / "client.key").write_text("-----BEGIN PRIVATE KEY-----\nBBBB\n-----END PRIVATE KEY-----\n")
        (sdir / "hmac.key").write_text("ab" * 32 + "\n")
        self.db = {
            "schema_version": 1,
            "defaults": {"server_host": "server.example", "server_port": 8443, "server_path": "/ws",
                         "hw_revision": "HW1.0", "secrets_root": str(self.secrets)},
            "devices": [{
                "record_id": 0, "serial": "FNT-000001", "serial_u64": "0x00464E5400000001",
                "device_id": "esp32-0011223344aa", "hw_revision": "HW1.0",
                "server": {"host": "server.example", "port": 8443},
                "security": {"client_cert": "FNT-000001/client.crt", "client_key": "FNT-000001/client.key",
                             "hmac_key": "FNT-000001/hmac.key", "hmac_key_id": "1",
                             "bearer_token": "token-000001"},
                "manufacturing": {"batch": "2026-T", "status": "allocated", "created": "2026-01-02"},
            }],
        }
        self.save_db()

    def save_db(self):
        """self.db nach production/devices.json schreiben."""
        self.devices_json.parent.mkdir(parents=True, exist_ok=True)
        self.devices_json.write_text(json.dumps(self.db, indent=2) + "\n")

    def read_db(self):
        """production/devices.json lesen."""
        return json.loads(self.devices_json.read_text())

    def status(self, serial="FNT-000001"):
        """Fertigungsstatus eines Geraets aus der Datei."""
        return next(d for d in self.read_db()["devices"] if d["serial"] == serial)["manufacturing"]["status"]

    def tool(self, name):
        """Werkzeug laden und seine Pfade auf den Arbeitsbaum zeigen lassen."""
        mod = load_tool(name)
        for attr, value in (("FW_ROOT", self.fw), ("DEVICES_JSON", self.devices_json),
                            ("PROD_LOG", self.fw / "production" / "production.log")):
            if hasattr(mod, attr):
                patcher = mock.patch.object(mod, attr, value)
                patcher.start()
                self.addCleanup(patcher.stop)
        return mod

    def write_release(self, build_version=1700000000000):
        """dist/<version>/release mit Artefakten und Manifest; liefert das Manifest."""
        release = self.fw / "dist" / self.VERSION / "release"
        release.mkdir(parents=True)
        artifacts = {}
        import hashlib
        for name in ("firmware.bin", "bootloader.bin", "partitions.bin", "ota_data_initial.bin"):
            data = name.encode() * 100
            (release / name).write_bytes(data)
            artifacts[name] = hashlib.sha256(data).hexdigest()
        manifest = {
            "firmware_version": self.VERSION, "build_version": build_version, "git_commit": "abc1234",
            "firmware": {"file": "firmware.bin", "sha256": artifacts["firmware.bin"]},
            "artifacts": artifacts,
            "flash_settings": {"flash_mode": "qio", "flash_freq": "40m", "flash_size": "8MB"},
        }
        (release / "build_manifest.json").write_text(json.dumps(manifest))
        return manifest

    def write_device_dir(self, manifest, serial="FNT-000001"):
        """dist/<version>/devices/<serial> mit factory.bin und Manifest."""
        import hashlib
        devdir = self.fw / "dist" / self.VERSION / "devices" / serial
        devdir.mkdir(parents=True)
        factory = b"\xff" * 4096
        (devdir / "factory.bin").write_bytes(factory)
        mm = {"serial": serial,
              "firmware": {"version": manifest["firmware_version"], "build": manifest["build_version"],
                           "git": manifest["git_commit"]},
              "images": {"firmware_sha256": manifest["firmware"]["sha256"],
                         "factory_sha256": hashlib.sha256(factory).hexdigest()}}
        (devdir / "manufacturing_manifest.json").write_text(json.dumps(mm))
        return devdir


class CreateDevices(Production):
    """Anlegen neuer Geraete-Datensaetze."""

    def setUp(self):
        """Werkzeug laden, CA-Attrappe bereitstellen."""
        super().setUp()
        self.mod = self.tool("create_devices")
        self.ca = self.ws / "ca"
        self.ca.mkdir()
        (self.ca / "issue_device_cert.sh").write_text(FAKE_ISSUE_CERT)

    def create(self, *args):
        """main() mit CA-/Secrets-Ordner des Arbeitsbaums aufrufen."""
        return call_main(self.mod, ["--ca-dir", self.ca, "--secrets-root", self.secrets, *args])

    def test_normalize_mac(self):
        """Schreibweisen der MAC sind gleichwertig, Unsinn bricht ab."""
        for raw in ("02:00:5E:10:20:30", "02-00-5e-10-20-30", "0200.5e10.2030", "02005e102030"):
            self.assertEqual(self.mod.normalize_mac(raw), "02005e102030")
        for raw in ("", "02005e1020", "02005e10203g", "02:00:5e:10:20:30:00"):
            with self.subTest(raw=raw), self.assertRaises(SystemExit):
                self.mod.normalize_mac(raw)

    def test_next_number_and_uniqueness(self):
        """Naechste Nummer = hoechste + 1 (Luecken werden nicht gefuellt);
        doppelte Schluessel werden erkannt."""
        self.assertEqual(self.mod.next_fnt_number({"devices": []}), 1)
        self.assertEqual(self.mod.next_fnt_number(self.db), 2)
        sparse = {"devices": [{"serial": "FNT-000007"}, {"serial": "LEGACY-1"}, {"serial": "FNT-000003"}]}
        self.assertEqual(self.mod.next_fnt_number(sparse), 8)

        self.mod.check_unique(self.db)
        for field, value in (("serial", "FNT-000001"), ("serial_u64", "0x00464E5400000001"),
                             ("record_id", 0), ("device_id", "esp32-0011223344aa")):
            clone = json.loads(json.dumps(self.db["devices"][0]))
            clone.update({"serial": "FNT-000002", "serial_u64": "0x00464E5400000002", "record_id": 1,
                          "device_id": "esp32-other"})
            clone["security"]["client_cert"] = "FNT-000002/client.crt"
            clone[field] = value
            with self.subTest(field=field), self.assertRaises(SystemExit):
                self.mod.check_unique({"devices": [self.db["devices"][0], clone]})
        clone = json.loads(json.dumps(self.db["devices"][0]))
        clone.update({"serial": "FNT-000002", "serial_u64": "0x00464E5400000002", "record_id": 1,
                      "device_id": "esp32-other"})
        with self.assertRaises(SystemExit):          # gleicher Zertifikatspfad
            self.mod.check_unique({"devices": [self.db["devices"][0], clone]})

    def test_load_and_save(self):
        """Fehlende Datei -> Geruest; Speichern ist verlustfrei und laesst
        keine Temp-Datei zurueck; fremde Schema-Version bricht ab."""
        self.devices_json.unlink()
        empty = self.mod.load_db()
        self.assertEqual(empty["devices"], [])
        self.assertEqual(empty["schema_version"], self.mod.SCHEMA_VERSION)
        self.mod.save_db_atomic(self.db)
        self.assertEqual(self.mod.load_db(), self.db)
        self.assertEqual([p.name for p in self.devices_json.parent.iterdir()], ["devices.json"])
        self.db["schema_version"] = 99
        self.save_db()
        with self.assertRaises(SystemExit):
            self.mod.load_db()

    def test_creates_records_and_secrets(self):
        """Zwei MACs -> zwei Datensaetze mit fortlaufender Nummer, eigenem
        HMAC-Schluessel, Zertifikat und Token; Rechte der Secrets sind eng."""
        code, out = self.create("--batch", "2026-X", "--mac", "02:00:5e:10:20:30", "--mac", "AABBCCDDEEFF",
                                "--port", "9443")
        self.assertIsNone(code, out)
        devices = self.read_db()["devices"]
        self.assertEqual([d["serial"] for d in devices], ["FNT-000001", "FNT-000002", "FNT-000003"])
        self.assertEqual(devices[0], self.db["devices"][0])           # Bestand unveraendert
        new = devices[1]
        self.assertEqual(new["device_id"], "esp32-02005e102030")
        self.assertEqual(new["serial_u64"], "0x00464E5400000002")
        self.assertEqual(new["record_id"], 1)
        self.assertEqual(devices[2]["record_id"], 2)
        self.assertEqual(new["server"], {"host": "server.example", "port": 9443})
        self.assertEqual(new["hw_revision"], "HW1.0")
        self.assertEqual(new["manufacturing"]["batch"], "2026-X")
        self.assertEqual(new["manufacturing"]["status"], "allocated")
        self.assertNotEqual(new["security"]["bearer_token"], devices[2]["security"]["bearer_token"])
        self.assertGreaterEqual(len(new["security"]["bearer_token"]), 40)

        sdir = self.secrets / "FNT-000002"
        self.assertEqual(stat.S_IMODE(sdir.stat().st_mode), 0o700)
        self.assertEqual(stat.S_IMODE((sdir / "hmac.key").stat().st_mode), 0o600)
        key_a = (sdir / "hmac.key").read_text().strip()
        key_b = (self.secrets / "FNT-000003" / "hmac.key").read_text().strip()
        self.assertEqual(len(bytes.fromhex(key_a)), 32)
        self.assertNotEqual(key_a, key_b)
        # Die CA wird mit device_id und dem Kombi-Profil gerufen.
        self.assertIn("esp32-02005e102030 v3_device", (sdir / "client.crt").read_text())

    def test_refuses_duplicates_and_bad_arguments(self):
        """Doppelte MAC, bereits vergebene device_id, falsche --count-Angabe und
        ein schon vorhandener Secrets-Ordner brechen ab, ohne die Datenbank zu aendern."""
        before = self.devices_json.read_text()
        cases = [
            ["--batch", "B", "--mac", "aabbccddeeff", "--mac", "AA:BB:CC:DD:EE:FF"],
            ["--batch", "B", "--mac", "0011223344aa"],
            ["--batch", "B", "--mac", "aabbccddeeff", "--count", "2"],
        ]
        for argv in cases:
            with self.subTest(argv=argv):
                code, _ = self.create(*argv)
                self.assertIsInstance(code, str)
                self.assertIn("FEHLER", code)
                self.assertEqual(self.devices_json.read_text(), before)
        (self.secrets / "FNT-000002").mkdir()
        code, _ = self.create("--batch", "B", "--mac", "aabbccddeeff")
        self.assertIn("existiert bereits", code)
        self.assertEqual(self.devices_json.read_text(), before)

    def test_missing_ca_script(self):
        """Ohne issue_device_cert.sh passiert nichts."""
        (self.ca / "issue_device_cert.sh").unlink()
        code, _ = self.create("--batch", "B", "--mac", "aabbccddeeff")
        self.assertIn("issue_device_cert.sh", code)
        self.assertFalse((self.secrets / "FNT-000002").exists())


class GenFactoryNvs(Production):
    """CSV fuer den NVS-Generator und die Pruefungen davor/danach."""

    def setUp(self):
        """Werkzeug laden."""
        super().setUp()
        self.mod = self.tool("gen_factory_nvs")
        self.csv_text = None
        self.csv_dir = None
        self.out = self.ws / "out" / "factory.bin"

    def fake_generator(self, size=0x10000, fail=False):
        """Ersatz fuer subprocess.run: merkt sich das CSV, schreibt `size` Bytes."""
        def run(cmd, **kwargs):
            self.cmd = cmd
            csv = Path(cmd[4])
            self.csv_dir = csv.parent
            self.csv_text = csv.read_text()
            self.csv_mode = stat.S_IMODE(csv.parent.stat().st_mode)
            if fail:
                raise subprocess.CalledProcessError(1, cmd, stderr="kaputt")
            Path(cmd[5]).write_bytes(b"\xff" * size)
            return subprocess.CompletedProcess(cmd, 0, "", "")
        return mock.patch.object(self.mod.subprocess, "run", side_effect=run)

    def test_csv_rows(self):
        """Schluessel, Typen und Werte entsprechen dem Datensatz; das CSV liegt
        in einem 0700-Verzeichnis und ist danach geloescht."""
        with self.fake_generator():
            result = self.mod.generate("FNT-000001", self.out)
        self.assertEqual(result, self.out)
        self.assertEqual(self.out.stat().st_size, 0x10000)
        self.assertEqual(self.cmd[1:4], ["-m", "esp_idf_nvs_partition_gen", "generate"])
        self.assertEqual(self.cmd[5:], [str(self.out), "0x10000"])
        rows = [line.split(",", 3) for line in self.csv_text.splitlines()]
        self.assertEqual(rows[0], ["key", "type", "encoding", "value"])
        self.assertEqual(rows[1], ["device", "namespace", "", ""])
        table = {r[0]: r[1:] for r in rows[2:]}
        sdir = self.secrets / "FNT-000001"
        self.assertEqual(table, {
            "serial": ["data", "u64", str(0x00464E5400000001)],
            "device_id": ["data", "string", "esp32-0011223344aa"],
            "hw_rev": ["data", "string", "HW1.0"],
            "server": ["data", "string", "server.example"],
            "server_port": ["data", "u16", "8443"],
            "bearer": ["data", "string", "token-000001"],
            "hmac_key": ["data", "hex2bin", "ab" * 32],
            "hmac_kid": ["data", "string", "1"],
            "batch": ["data", "string", "2026-T"],
            "prod_date": ["data", "string", "2026-01-02"],
            "client_cert": ["file", "string", str(sdir / "client.crt")],
            "client_key": ["file", "string", str(sdir / "client.key")],
        })
        self.assertTrue(self.csv_text.endswith("\n"))
        self.assertEqual(self.csv_mode, 0o700)
        self.assertFalse(self.csv_dir.exists())

    def test_custom_size(self):
        """--size wird an den Generator durchgereicht und geprueft."""
        with self.fake_generator(size=0x6000):
            code, out = call_main(self.mod, ["--serial", "FNT-000001", "--out", self.out, "--size", "0x6000"])
        self.assertIsNone(code, out)
        self.assertEqual(self.cmd[6], "0x6000")
        self.assertIn("24576 B", out)

    def test_rejects_bad_input(self):
        """Unbekanntes Geraet, falscher HMAC-Schluessel, leeres oder zu grosses
        PEM: Abbruch, bevor der Generator laeuft."""
        sdir = self.secrets / "FNT-000001"
        with self.fake_generator() as run:
            with self.assertRaises(SystemExit) as ctx:
                self.mod.generate("FNT-999999", self.out)
            self.assertIn("FNT-999999", str(ctx.exception.code))

            (sdir / "hmac.key").write_text("abcd\n")
            with self.assertRaises(SystemExit) as ctx:
                self.mod.generate("FNT-000001", self.out)
            self.assertIn("32-Byte", str(ctx.exception.code))
            (sdir / "hmac.key").write_text("ab" * 32 + "\n")

            good_key = (sdir / "client.key").read_text()
            (sdir / "client.key").write_text("")
            with self.assertRaises(SystemExit) as ctx:
                self.mod.generate("FNT-000001", self.out)
            self.assertIn("fehlt/leer", str(ctx.exception.code))
            (sdir / "client.key").write_text(good_key)

            (sdir / "client.crt").write_text("A" * 3072)
            with self.assertRaises(SystemExit) as ctx:
                self.mod.generate("FNT-000001", self.out)
            self.assertIn("3072", str(ctx.exception.code))
            (sdir / "client.crt").write_text("A" * 3071)
            self.assertEqual(run.call_count, 0)
            self.mod.generate("FNT-000001", self.out)       # knapp unter der Grenze ist erlaubt
            self.assertEqual(run.call_count, 1)

    def test_generator_failure_and_wrong_size(self):
        """Generatorfehler und falsche Ausgabegroesse brechen ab; das CSV mit
        dem privaten Schluessel ist in jedem Fall weg."""
        with self.fake_generator(fail=True):
            with self.assertRaises(SystemExit) as ctx:
                self.mod.generate("FNT-000001", self.out)
        self.assertIn("kaputt", str(ctx.exception.code))
        self.assertFalse(self.csv_dir.exists())
        with self.fake_generator(size=100):
            with self.assertRaises(SystemExit) as ctx:
                self.mod.generate("FNT-000001", self.out)
        self.assertIn("100 B statt 65536", str(ctx.exception.code))
        self.assertFalse(self.csv_dir.exists())

    def test_real_generator(self):
        """Mit dem NVS-Generator der PlatformIO-Umgebung: 64-kB-Partition, die
        die Klartext-Eintraege enthaelt."""
        if not PENV_PY.exists():
            self.skipTest("PlatformIO-Python nicht installiert")
        probe = subprocess.run([str(PENV_PY), "-B", "-c", "import esp_idf_nvs_partition_gen"], capture_output=True)
        if probe.returncode != 0:
            self.skipTest("esp_idf_nvs_partition_gen nicht installiert")
        with mock.patch.dict(os.environ, {"PYTHONDONTWRITEBYTECODE": "1"}):
            self.mod.generate("FNT-000001", self.out)
        blob = self.out.read_bytes()
        self.assertEqual(len(blob), 0x10000)
        for needle in (b"device_id", b"esp32-0011223344aa", b"server.example", b"hmac_key", b"client_cert",
                       b"BEGIN CERTIFICATE", bytes.fromhex("ab" * 32)):
            self.assertIn(needle, blob)


class BuildTools(Production):
    """Hilfsfunktionen von build_release.py und build_device.py."""

    def test_embedded_version_and_sha256(self):
        """Version aus dem App-Descriptor (32 Bytes ab Offset 48), SHA-256."""
        mod = self.tool("build_release")
        image = self.ws / "fw.bin"
        image.write_bytes(b"\xe9" + b"\0" * 47 + b"4.44.0".ljust(32, b"\0") + b"rest")
        self.assertEqual(mod.embedded_version(image), "4.44.0")
        image.write_bytes(b"\xe9" + b"\0" * 47 + b"V" * 32 + b"rest")
        self.assertEqual(mod.embedded_version(image), "V" * 32)
        image.write_bytes(b"\xe9" * 10)
        self.assertEqual(mod.embedded_version(image), "")
        import hashlib
        data = os.urandom(3 * (1 << 20) + 17)
        image.write_bytes(data)
        self.assertEqual(mod.sha256(image), hashlib.sha256(data).hexdigest())
        self.assertEqual(self.tool("build_device").sha256(image), hashlib.sha256(data).hexdigest())
        self.assertEqual(self.tool("flash_device").sha256(image), hashlib.sha256(data).hexdigest())

    def test_pio_build_root(self):
        """Build-Wurzel folgt PLATFORMIO_BUILD_DIR, dann PLATFORMIO_WORKSPACE_DIR."""
        mod = self.tool("build_release")
        with mock.patch.dict(os.environ):
            os.environ.pop("PLATFORMIO_BUILD_DIR", None)
            os.environ.pop("PLATFORMIO_WORKSPACE_DIR", None)
            self.assertEqual(mod.pio_build_root(), self.fw / ".pio" / "build")
            os.environ["PLATFORMIO_WORKSPACE_DIR"] = "/x/ws"
            self.assertEqual(mod.pio_build_root(), Path("/x/ws/build"))
            os.environ["PLATFORMIO_BUILD_DIR"] = "/y/build"
            self.assertEqual(mod.pio_build_root(), Path("/y/build"))

    def test_update_status(self):
        """Status und Zusatzfelder landen in der Datei, der Rest bleibt."""
        mod = self.tool("build_device")
        mod.update_status("FNT-000001", "provisioned", {"note": "x"})
        db = self.read_db()
        self.assertEqual(db["devices"][0]["manufacturing"],
                         {"batch": "2026-T", "status": "provisioned", "created": "2026-01-02", "note": "x"})
        self.assertEqual(db["defaults"], self.db["defaults"])
        self.assertEqual([p.name for p in self.devices_json.parent.iterdir()], ["devices.json"])

    def test_cert_cn(self):
        """CN eines mit openssl erzeugten Wegwerf-Zertifikats."""
        if shutil.which("openssl") is None:
            self.skipTest("openssl nicht installiert")
        mod = self.tool("build_device")
        cert, key = self.ws / "c.crt", self.ws / "c.key"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                        "-nodes", "-days", "1", "-subj", "/O=Test/CN=esp32-0011223344aa/OU=Unit",
                        "-keyout", str(key), "-out", str(cert)], check=True, capture_output=True)
        self.assertEqual(mod.cert_cn(cert), "esp32-0011223344aa")

    def test_build_device_main(self):
        """Ablauf mit Attrappen: Manifest und Status entstehen; CN-Abweichung,
        fehlendes Release und falscher Status brechen vorher ab."""
        mod = self.tool("build_device")
        nvs = self.tool("gen_factory_nvs")
        manifest = self.write_release()

        def fake_generate(serial, out):
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(b"\xff" * 64)
            return out

        with mock.patch.object(mod, "gen_factory_nvs", nvs), \
             mock.patch.object(nvs, "generate", side_effect=fake_generate), \
             mock.patch.object(mod, "nvs_sanity_keys", return_value=[]), \
             mock.patch.object(mod, "cert_cn", return_value="esp32-anders"):
            code, _ = call_main(mod, ["--serial", "FNT-000001"])
            self.assertIn("Zertifikat-CN", code)
            self.assertEqual(self.status(), "allocated")

        with mock.patch.object(mod, "gen_factory_nvs", nvs), \
             mock.patch.object(nvs, "generate", side_effect=fake_generate), \
             mock.patch.object(mod, "nvs_sanity_keys", return_value=["serial"]), \
             mock.patch.object(mod, "cert_cn", return_value="esp32-0011223344aa"):
            code, _ = call_main(mod, ["--serial", "FNT-000001"])
            self.assertIn("fehlende Keys", code)             # unvollstaendige Partition
            self.assertEqual(self.status(), "allocated")

        with mock.patch.object(mod, "gen_factory_nvs", nvs), \
             mock.patch.object(nvs, "generate", side_effect=fake_generate), \
             mock.patch.object(mod, "nvs_sanity_keys", return_value=[]), \
             mock.patch.object(mod, "cert_cn", return_value="esp32-0011223344aa"):
            code, out = call_main(mod, ["--serial", "FNT-000001"])
            self.assertIsNone(code, out)
            self.assertEqual(self.status(), "provisioned")
            devdir = self.fw / "dist" / self.VERSION / "devices" / "FNT-000001"
            mm = json.loads((devdir / "manufacturing_manifest.json").read_text())
            import hashlib
            self.assertEqual(mm["images"]["factory_sha256"], hashlib.sha256(b"\xff" * 64).hexdigest())
            self.assertEqual(mm["images"]["firmware_sha256"], manifest["firmware"]["sha256"])
            self.assertEqual(mm["firmware"], {"version": self.VERSION, "build": manifest["build_version"],
                                              "git": "abc1234"})
            self.assertEqual(mm["serial_u64"], "0x00464E5400000001")

            code, _ = call_main(mod, ["--serial", "FNT-000001", "--version", "0.0.1"])
            self.assertIn("build_release.py", code)          # Release fehlt
            self.db["devices"][0]["manufacturing"]["status"] = "passed"
            self.save_db()
            code, _ = call_main(mod, ["--serial", "FNT-000001"])
            self.assertIn("erwartet allocated/provisioned", code)


class RegisterServerDevices(Production):
    """Eintrag in die Server-Registry."""

    def setUp(self):
        """Server-Checkout mit einem Bestandsgeraet anlegen."""
        super().setUp()
        self.mod = self.tool("register_server_devices")
        self.server = self.ws / "server"
        self.server.mkdir()
        self.existing = {"esp32-bestand": {"serial": "0000000000000001", "bearer_token": "alt",
                                           "auth_keys": {"1": "00" * 32}}}
        (self.server / "devices.json").write_text(json.dumps(self.existing))

    def test_adds_entry_and_never_overwrites(self):
        """Neuer Eintrag kommt hinzu, der Bestand bleibt; ein zweiter Versuch
        und ein unbekanntes Geraet brechen ab."""
        code, out = call_main(self.mod, ["--serial", "FNT-000001", "--server-repo", self.server])
        self.assertIsNone(code, out)
        registry = json.loads((self.server / "devices.json").read_text())
        self.assertEqual(registry["esp32-bestand"], self.existing["esp32-bestand"])
        self.assertEqual(registry["esp32-0011223344aa"],
                         {"serial": "00464E5400000001", "bearer_token": "token-000001",
                          "auth_keys": {"1": "ab" * 32}})
        self.assertEqual(sorted(p.name for p in self.server.iterdir()), ["devices.json"])

        before = (self.server / "devices.json").read_text()
        code, _ = call_main(self.mod, ["--serial", "FNT-000001", "--server-repo", self.server])
        self.assertIn("bereits", code)
        code, _ = call_main(self.mod, ["--serial", "FNT-000042", "--server-repo", self.server])
        self.assertIn("FNT-000042", code)
        self.assertEqual((self.server / "devices.json").read_text(), before)

    def test_rejects_short_hmac_key(self):
        """Ein HMAC-Schluessel falscher Laenge wird nicht registriert."""
        (self.secrets / "FNT-000001" / "hmac.key").write_text("abcd\n")
        code, _ = call_main(self.mod, ["--serial", "FNT-000001", "--server-repo", self.server])
        self.assertIn("32-Byte", code)
        self.assertEqual(json.loads((self.server / "devices.json").read_text()), self.existing)


class FlashDevice(Production):
    """Pruefungen vor dem Flashen und der esptool-Aufruf (Attrappe)."""

    def setUp(self):
        """Release und Geraeteverzeichnis anlegen, Status provisioned."""
        super().setUp()
        self.mod = self.tool("flash_device")
        self.manifest = self.write_release()
        self.devdir = self.write_device_dir(self.manifest)
        self.db["devices"][0]["manufacturing"]["status"] = "provisioned"
        self.save_db()

    def flash(self, *extra):
        """main() mit ersetztem subprocess.run; liefert (Code, Ausgabe, Aufrufe)."""
        with mock.patch.object(self.mod.subprocess, "run") as run:
            code, out = call_main(self.mod, ["--serial", "FNT-000001", "--port", "/dev/null-test", *extra])
        return code, out, [c.args[0] for c in run.call_args_list]

    def test_flashes_verified_artifacts(self):
        """Ein Aufruf write_flash mit Offsets, Flash-Parametern aus dem
        Manifest und factory.bin; Status und Versionen werden vermerkt."""
        code, out, calls = self.flash()
        self.assertIsNone(code, out)
        self.assertEqual(len(calls), 1)
        cmd = calls[0]
        release = self.fw / "dist" / self.VERSION / "release"
        self.assertEqual(cmd[cmd.index("--port") + 1], "/dev/null-test")
        tail = cmd[cmd.index("write_flash") + 1:]
        self.assertEqual(tail, ["--flash_mode", "qio", "--flash_freq", "40m", "--flash_size", "8MB",
                                "0x0", str(release / "bootloader.bin"),
                                "0x8000", str(release / "partitions.bin"),
                                "0xf000", str(release / "ota_data_initial.bin"),
                                "0x20000", str(release / "firmware.bin"),
                                "0xf40000", str(self.devdir / "factory.bin")])
        rec = self.read_db()["devices"][0]["manufacturing"]
        self.assertEqual(rec["status"], "flashed")
        self.assertEqual(rec["firmware_version"], self.VERSION)
        self.assertEqual(rec["build_version"], self.manifest["build_version"])

    def test_erase_all_runs_first(self):
        """--erase-all loescht vor dem Schreiben."""
        code, out, calls = self.flash("--erase-all")
        self.assertIsNone(code, out)
        self.assertEqual(len(calls), 2)
        self.assertEqual(calls[0][-1], "erase_flash")
        self.assertIn("write_flash", calls[1])

    def test_nothing_is_flashed_when_a_check_fails(self):
        """Veraendertes Artefakt, veraenderte factory.bin, Manifest eines
        anderen Builds, falscher Status, unbekanntes Geraet: kein esptool-Aufruf."""
        release = self.fw / "dist" / self.VERSION / "release"

        def expect_abort(fragment, serial="FNT-000001"):
            with mock.patch.object(self.mod.subprocess, "run") as run:
                code, _ = call_main(self.mod, ["--serial", serial, "--port", "/dev/null-test"])
            self.assertIsInstance(code, str)
            self.assertIn(fragment, code)
            self.assertEqual(run.call_count, 0)

        good = (release / "partitions.bin").read_bytes()
        (release / "partitions.bin").write_bytes(good + b"x")
        expect_abort("SHA256-Mismatch partitions.bin")
        (release / "partitions.bin").write_bytes(good)

        factory = (self.devdir / "factory.bin").read_bytes()
        (self.devdir / "factory.bin").write_bytes(factory[:-1] + b"\0")
        expect_abort("SHA256-Mismatch factory.bin")
        (self.devdir / "factory.bin").write_bytes(factory)

        mm_path = self.devdir / "manufacturing_manifest.json"
        mm = json.loads(mm_path.read_text())
        mm["firmware"]["build"] += 1
        mm_path.write_text(json.dumps(mm))
        expect_abort("anderem Release-Build")
        mm["firmware"]["build"] -= 1
        mm_path.write_text(json.dumps(mm))

        self.db["devices"][0]["manufacturing"]["status"] = "allocated"
        self.save_db()
        expect_abort("erwartet provisioned/flashed/failed")
        expect_abort("FNT-000777", serial="FNT-000777")
        self.assertEqual(self.status(), "allocated")


class FakeSerial:
    """Serielle Schnittstelle, die vorbereitete Zeilen liefert."""

    def __init__(self, lines):
        self.lines = [l if isinstance(l, bytes) else l.encode() + b"\r\n" for l in lines]
        self.dtr = self.rts = None
        self.opened_with = None

    def __call__(self, *args, **kwargs):
        """Steht fuer serial.Serial(...): liefert sich selbst."""
        self.opened_with = (args, kwargs)
        return self

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def reset_input_buffer(self):
        """Nichts zu verwerfen."""

    def readline(self):
        """Naechste Zeile; danach wie ein Lese-Timeout b''."""
        if self.lines:
            return self.lines.pop(0)
        time.sleep(0.01)
        return b""


def load_serial_tool(case, name):
    """Werkzeug laden, das pyserial importiert; fehlt pyserial, genuegt eine
    Attrappe des Moduls."""
    try:
        import serial  # noqa: F401
    except ImportError:
        import types
        stub = types.ModuleType("serial")
        stub.Serial = object
        stub.SerialException = OSError
        patcher = mock.patch.dict(sys.modules, {"serial": stub})
        patcher.start()
        case.addCleanup(patcher.stop)
    return case.tool(name) if hasattr(case, "tool") else load_tool(name)


class VerifyDevice(Production):
    """Auswertung des Boot-Logs."""

    BOOT = ["ESP-ROM:esp32s3-20210327", "rst:0x15 (USB_UART_CHIP_RESET),boot:0x8 (SPI_FAST_FLASH_BOOT)"]

    def setUp(self):
        """Geraeteverzeichnis mit Manifest anlegen, Status flashed."""
        super().setUp()
        self.mod = load_serial_tool(self, "verify_device")
        self.manifest = self.write_release()
        self.devdir = self.write_device_dir(self.manifest)
        self.db["devices"][0]["manufacturing"]["status"] = "flashed"
        self.save_db()

    def factory_line(self, **override):
        """FACTORY-ID-Zeile, wie die Firmware sie beim Boot ausgibt."""
        f = {"serial": "00464E5400000001", "device_id": "esp32-0011223344aa", "hw": "HW1.0",
             "fw": self.VERSION, "build": str(self.manifest["build_version"]), "src": "factory"}
        f.update(override)
        return ("I (512) factory: FACTORY-ID serial={serial} device_id={device_id} hw={hw} "
                "fw={fw} build={build} src={src}").format(**f)

    def verify(self, lines, *extra):
        """main() gegen die vorbereiteten Zeilen; liefert (Exit-Code, Ausgabe, Bericht)."""
        port = FakeSerial(lines)
        with mock.patch.object(self.mod.serial, "Serial", port):
            code, out = call_main(self.mod, ["--serial", "FNT-000001", "--port", "/dev/null-test",
                                             "--timeout", "1", *extra])
        report = json.loads((self.devdir / "verify_report.json").read_text())
        self.assertEqual(port.opened_with[0][0], "/dev/null-test")
        self.assertIs(port.rts, False)               # Reset-Sequenz endet mit RTS inaktiv
        return code, out, report

    def test_factory_regex(self):
        """Das Muster trifft die Zeile und liefert die sechs Felder."""
        m = self.mod.FACTORY_RE.search(self.factory_line())
        self.assertEqual(m.groups(), ("00464E5400000001", "esp32-0011223344aa", "HW1.0", self.VERSION,
                                      str(self.manifest["build_version"]), "factory"))
        self.assertIsNone(self.mod.FACTORY_RE.search("FACTORY-ID serial=xyz device_id=a hw=b fw=c build=1 src=d"))

    def test_pass(self):
        """Passende Zeile: Exit 0, Status passed, Bericht und Logzeile."""
        code, out, report = self.verify(self.BOOT + ["I (100) boot: ok", self.factory_line()])
        self.assertEqual(code, 0, out)
        self.assertEqual(self.status(), "passed")
        self.assertEqual(report["verdict"], "PASS")
        self.assertTrue(all(v == "OK" for v in report["checks"].values()))
        self.assertEqual(set(report["checks"]), {"serial", "device_id", "hw", "fw", "build", "src", "boot_loop"})
        log = (self.fw / "production" / "production.log").read_text()
        self.assertRegex(log, rf"FNT-000001 PASS fw={re.escape(self.VERSION)} build=\d+ checks=7/7\n$")

    def test_mismatch_fails(self):
        """Identitaet aus dem Fallback statt aus der Factory-Partition und eine
        falsche Firmware-Version fallen durch."""
        code, out, report = self.verify(self.BOOT + [self.factory_line(src="fallback", fw="0.0.1")])
        self.assertEqual(code, 1, out)
        self.assertEqual(self.status(), "failed")
        self.assertTrue(report["checks"]["src"].startswith("FAIL"))
        self.assertTrue(report["checks"]["fw"].startswith("FAIL"))
        self.assertEqual(report["checks"]["serial"], "OK")

    def test_timeout_without_factory_line(self):
        """Keine FACTORY-ID-Zeile im Zeitfenster: FAIL."""
        code, out, report = self.verify(self.BOOT + ["I (100) boot: ok"])
        self.assertEqual(code, 1, out)
        self.assertEqual(self.status(), "failed")
        self.assertIn("factory_id", report["checks"])
        self.assertEqual(report["log_tail"][-1], "I (100) boot: ok")

    def test_boot_loop(self):
        """Mehr als drei Resets vor der FACTORY-ID-Zeile: FAIL ohne Warten."""
        start = time.monotonic()
        code, out, report = self.verify(["rst:0xc (RTC_SW_CPU_RST),boot:0x8"] * 4 + [self.factory_line()])
        self.assertEqual(code, 1, out)
        self.assertLess(time.monotonic() - start, 0.9)
        self.assertTrue(report["checks"]["boot_loop"].startswith("FAIL"))

    def test_expect_connect(self):
        """--expect-connect wartet zusaetzlich auf die Server-Session."""
        code, out, report = self.verify(self.BOOT + [self.factory_line(), "I (9000) com: " + self.mod.READY_MARKER],
                                        "--expect-connect")
        self.assertEqual(code, 0, out)
        self.assertEqual(report["checks"]["session"], "OK")
        code, out, report = self.verify(self.BOOT + [self.factory_line()], "--expect-connect")
        self.assertEqual(code, 1, out)
        self.assertTrue(report["checks"]["session"].startswith("FAIL"))
        self.assertEqual(report["checks"]["serial"], "OK")

    def test_unknown_device(self):
        """Geraet ohne Manifest bzw. Datensatz wird nicht geprueft."""
        self.db["devices"] = []
        self.save_db()
        with mock.patch.object(self.mod.serial, "Serial", FakeSerial([])) as port:
            code, _ = call_main(self.mod, ["--serial", "FNT-000001", "--port", "/dev/null-test"])
        self.assertIn("FNT-000001", code)
        self.assertIsNone(port.opened_with)


class SelftestMonitor(unittest.TestCase):
    """Exit-Codes der Selbsttest-Auswertung."""

    def setUp(self):
        """Werkzeug laden."""
        self.mod = load_serial_tool(self, "selftest_monitor")

    def monitor(self, lines, *extra):
        """main() gegen die vorbereiteten Zeilen; liefert (Code, Ausgabe, Port)."""
        port = FakeSerial(lines)
        with mock.patch.object(self.mod.serial, "Serial", port), mock.patch.object(self.mod.time, "sleep"):
            code, out = call_main(self.mod, ["--port", "/dev/null-test", "--timeout", "0.3", *extra])
        return code, out, port

    def test_pass_and_fail(self):
        """PASS -> 0, FAIL -> 1; nur SELFTEST-Zeilen werden ausgegeben."""
        code, out, port = self.monitor(["ESP-ROM:esp32s3", "I (1) boot: x", "SELFTEST 3/12 ok", "SELFTEST PASS"])
        self.assertEqual(code, 0)
        self.assertEqual(out.splitlines(), ["SELFTEST 3/12 ok", "SELFTEST PASS"])
        self.assertIs(port.rts, False)
        code, out, _ = self.monitor(["SELFTEST FAIL 2 of 12", "SELFTEST PASS"])
        self.assertEqual(code, 1)
        self.assertNotIn("SELFTEST PASS", out)

    def test_all_and_no_reset(self):
        """--all gibt jede Zeile aus, --no-reset laesst DTR/RTS in Ruhe;
        ungueltiges UTF-8 stoert nicht."""
        code, out, port = self.monitor([b"\xff\xfe boot\r\n", "SELFTEST PASS"], "--all", "--no-reset")
        self.assertEqual(code, 0)
        self.assertEqual(len(out.splitlines()), 2)
        self.assertIsNone(port.rts)

    def test_timeout(self):
        """Kein Ergebnis im Zeitfenster -> 2, mit Hinweis, wenn kein Boot-Log kam."""
        code, out, _ = self.monitor(["I (1) irgendwas"])
        self.assertEqual(code, 2)
        self.assertIn("Timeout", out)
        self.assertIn("kein Boot-Log", out)
        code, out, _ = self.monitor(["rst:0x1 (POWERON),boot:0x8"])
        self.assertEqual(code, 2)
        self.assertNotIn("kein Boot-Log", out)

    def test_port_not_available(self):
        """Laesst sich der Port nicht oeffnen -> 2."""
        error = self.mod.serial.SerialException
        with mock.patch.object(self.mod.serial, "Serial", side_effect=error("weg")):
            code, out = call_main(self.mod, ["--port", "/dev/null-test"])
        self.assertEqual(code, 2)
        self.assertIn("nicht offen", out)


class NoStrayFiles(unittest.TestCase):
    """Die Tests arbeiten nur in Temp-Verzeichnissen."""

    def test_tools_import_does_not_touch_the_repository(self):
        """Laden der importierbaren Werkzeuge erzeugt keine Dateien in tools/."""
        before = sorted(p.name for p in TOOLS.iterdir())
        for name in ("build_release", "create_devices", "flash_device", "gen_factory_nvs",
                     "register_server_devices", "build_device"):
            load_tool(name)
        self.assertEqual(sorted(p.name for p in TOOLS.iterdir()), before)


if __name__ == "__main__":
    unittest.main()
