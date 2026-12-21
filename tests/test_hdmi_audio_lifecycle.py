"""Host check of the HDMI audio driver's IOKit object lifecycle (malum-kext/hdmi_audio_engine.cpp).

The first Pi 5 boot of the clean-room driver panicked with a NULL + 8 load in
IORegistryEntry::attachToParent, called from IOService::attach under
IOAudioDevice::activateAudioEngine: the IOAudioEngine had been constructed (base constructor,
vtable pointer, instanceConstructed) but never passed through IOAudioEngine::init(OSDictionary*).
IORegistryEntry::init is what allocates the registry table at IORegistryEntry + 0x10 that attach
dereferences, and the C2 constructors leave it NULL.

The driver builds its objects by hand (no OSDefineMetaClassAndStructors), so nothing but the
call order in the source enforces this. This test reads that order:
  * every kpi_IOAudio{Device,Engine}_ctor(obj, ...) is followed by the matching
    kpi_IOAudio{Device,Engine}_init(obj, ...) before obj reaches any other IOKit call
    (attach, start, activateAudioEngine, registry setters, registerService), and the init
    result is checked;
  * outside the D0 destructor slots, a constructed object is never freed with kpi_IOFreeData
    (it has to go through kpi_OSObject_release so free() undoes what init/start created).
"""

import re
import unittest
from pathlib import Path

ENGINE = Path(__file__).resolve().parent.parent / "malum-kext" / "hdmi_audio_engine.cpp"

CAST = r"(?:reinterpret_cast<[^>]*>\(\s*|static_cast<[^>]*>\(\s*)?"


def _code() -> str:
    """Source with comments and string literals blanked (positions kept)."""
    src = ENGINE.read_text(encoding="utf-8")
    pattern = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"', re.S)
    return pattern.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), src)


def _function_spans(code: str) -> list[tuple[str, int, int]]:
    """(name, start, end) of each top-level-style function body (clang-format puts the closing brace
    of a function in column 0)."""
    spans = []
    for m in re.finditer(r"^[A-Za-z_][^\n;{}]*?\b(\w+)\s*\([^;{}]*\)\s*(?:const\s*)?noexcept\s*\{", code, re.M):
        end = code.find("\n}\n", m.end())
        spans.append((m.group(1), m.end(), len(code) if end < 0 else end))
    return spans


class TestHdmiAudioLifecycle(unittest.TestCase):
    def setUp(self) -> None:
        if not ENGINE.exists():
            self.skipTest("hdmi_audio_engine.cpp not present")
        self.code = _code()
        self.spans = _function_spans(self.code)

    def _span_of(self, pos: int) -> tuple[str, int, int]:
        for span in self.spans:
            if span[1] <= pos < span[2]:
                return span
        self.fail(f"no enclosing function for offset {pos}")

    def _constructions(self) -> list[tuple[str, str, int]]:
        found = [(m.group(1), m.group(2), m.start())
                 for m in re.finditer(r"kpi_IOAudio(Device|Engine)_ctor\(\s*" + CAST + r"(\w+)", self.code)]
        self.assertEqual({cls for cls, _, _ in found}, {"Device", "Engine"},
                         "expected the driver to construct both an IOAudioDevice and an IOAudioEngine")
        return found

    def test_init_runs_before_first_iokit_use(self) -> None:
        for cls, obj, pos in self._constructions():
            name, _, end = self._span_of(pos)
            body = self.code[pos:end]
            init = re.search(rf"kpi_IOAudio{cls}_init\(\s*{CAST}{obj}\b", body)
            self.assertIsNotNone(init, f"{name}: IOAudio{cls} '{obj}' is constructed but never init()ed")
            uses = [
                rf"kpi_IOService_attach\(\s*{CAST}{obj}\b",
                rf"kpi_IOService_registerService\(\s*{CAST}{obj}\b",
                rf"kpi_IORegistryEntry_\w+\(\s*{CAST}{obj}\b",
                rf"kpi_IOAudio{cls}_start\(\s*{CAST}{obj}\b",
                rf"activateAudioEngine\([^;]*\b{obj}\b",
            ]
            first_use = min((m.start() for u in uses for m in [re.search(u, body)] if m), default=None)
            self.assertIsNotNone(first_use, f"{name}: no IOKit use of '{obj}' found; update this test")
            self.assertLess(init.start(), first_use,
                            f"{name}: IOAudio{cls} '{obj}' reaches IOKit before its init()")
            stmt_start = max(body.rfind(";", 0, init.start()), body.rfind("{", 0, init.start()),
                             body.rfind("}", 0, init.start()))
            prefix = body[stmt_start + 1:init.start()]
            self.assertRegex(prefix, r"(\bif\s*\(|=|\breturn\b|&&|\|\|)",
                             f"{name}: the result of IOAudio{cls} init() is not checked")

    def test_constructed_objects_are_released_not_freed(self) -> None:
        for _cls, obj, pos in self._constructions():
            name, _, end = self._span_of(pos)
            if "dtor" in name:
                continue
            body = self.code[pos:end]
            self.assertIsNone(re.search(rf"kpi_IOFreeData\(\s*{CAST}{obj}\b", body),
                              f"{name}: '{obj}' is freed with kpi_IOFreeData after construction; "
                              "dispose of it with kpi_OSObject_release")

    def test_link_faults_do_not_stop_the_engine(self) -> None:
        """A lost link or a transport fault falls back to the software clock. Only a dead watchdog timer
        may stop the engine: stopping it is what makes a playing app fail."""
        callers = [self._span_of(m.start())[0] for m in re.finditer(r"\bfault_stop\(es,", self.code)]
        self.assertEqual(callers, ["watchdog_tick"])
        stops = [self._span_of(m.start())[0]
                 for m in re.finditer(r"kpi_IOAudioEngine_stopAudioEngine\(", self.code)]
        self.assertEqual(stops, ["fault_stop"])

    def test_timer_is_not_released_from_its_own_action(self) -> None:
        releases = {self._span_of(m.start())[0]
                    for m in re.finditer(r"\brelease_watchdog\(es\)", self.code)}
        self.assertEqual(releases, {"eng_stop", "eng_free"})


class TestHdmiAudioHardwareRules(unittest.TestCase):
    """Rules of the hardware side that only show on a Pi when broken."""

    def setUp(self) -> None:
        path = ENGINE.with_name("hdmi_audio_hw.cpp")
        if not path.exists():
            self.skipTest("hdmi_audio_hw.cpp not present")
        src = path.read_text(encoding="utf-8")
        self.code = re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"', lambda m: re.sub(r"[^\n]", " ", m.group(0)),
                           src, flags=re.S)

    def _body(self, name: str) -> str:
        m = re.search(rf"^[\w:]+[ *]+{name}\([^;{{}}]*\)\s*noexcept\s*\{{", self.code, re.M)
        self.assertIsNotNone(m, name)
        return self.code[m.end():self.code.index("\n}\n", m.end())]

    def test_every_dma_cs_write_sets_prot(self) -> None:
        """CS reads back PROT as 0, so read-modify-write would drop it."""
        writes = re.findall(r"dma_wr\(kDmaCs,([^;]*)\);", self.code)
        self.assertEqual(len(writes), 2)
        for value in writes:
            self.assertIn("kDmaCsProt", value)
            self.assertNotIn("dma_rd", value)

    def test_every_failed_start_undoes_what_it_did(self) -> None:
        body = self._body("hw_start_stream")
        gate = body.index("kDvpMiscConfigOffset")
        for m in re.finditer(r"return kOfflineReturn;", body[gate:]):
            block = body[gate:gate + m.start()]
            self.assertIn("release_port();", block[block.rindex("if ("):] if "if (" in block else block)

    def test_sink_is_checked_before_any_port_register(self) -> None:
        body = self._body("hw_start_stream")
        self.assertLess(body.index("pick_port("), body.index("rd32("))

    def test_halt_path_does_not_sleep(self) -> None:
        for name in ("quiesce", "dma_halt"):
            self.assertNotIn("IOSleep", self._body(name))
        self.assertNotIn("infoframe_restore", self._body("quiesce"))


if __name__ == "__main__":
    unittest.main()
