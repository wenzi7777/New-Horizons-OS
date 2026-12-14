"""The USB link compares times taken in one pass only.

v2.10.0 measured `nowMs - lastPingMs_` with nowMs taken when the task began
and lastPingMs_ set from millis() while handling a ping in the same pass: the
unsigned difference wrapped and every link closed ~0.1 s after it opened.
"""
import re
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "firmware" / "newhorizons_os" / "UsbLink.cpp"


HEADER = SOURCE.with_suffix(".h")


class UsbLinkTimeoutTests(unittest.TestCase):
    def test_a_pass_uses_one_time(self):
        text = SOURCE.read_text(encoding="utf-8")
        # Frames are stamped with the pass's nowMs, never a fresh millis().
        self.assertIn("handleLink(String(reinterpret_cast<const char*>(body), len), nowMs);", text)
        self.assertRegex(text, r"handleFrame\(reader_\.type\(\), reader_\.body\(\), reader_\.bodyLen\(\), nowMs,")
        self.assertRegex(text, r"nowMs\s*-\s*lastPingMs_\s*>\s*kUsbLinkTimeoutMs")
        service = text[text.index("void UsbLink::service("):text.index("void UsbLink::serviceUnplug(")]
        self.assertNotIn("millis()", service.split("//")[0])
        for line in service.splitlines():
            if not line.strip().startswith("//"):
                self.assertNotIn("millis()", line)

    def test_linking_survives_an_older_now(self):
        text = HEADER.read_text(encoding="utf-8")
        self.assertIn("static_cast<int32_t>(nowMs - openedAtMs_)", text)


if __name__ == "__main__":
    unittest.main()
