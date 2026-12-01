"""User-facing firmware copy uses the product name in both setup interfaces."""

from pathlib import Path
import re
import unittest


MAIN = Path(__file__).resolve().parents[2] / "firmware" / "main"


class DeviceCopyTest(unittest.TestCase):
    def test_russian_ui_text_does_not_contain_the_hardware_codename(self):
        paths = ["display.c", "usb_preparation.c", "setup/index.html", "setup/setup.js"]
        for name in paths:
            for line_number, line in enumerate((MAIN / name).read_text().splitlines(), 1):
                if re.search(r"[А-Яа-яЁё]", line):
                    with self.subTest(file=name, line=line_number):
                        self.assertNotRegex(line, r"(?<![\w-])BOX(?![\w-])")


if __name__ == "__main__":
    unittest.main()
