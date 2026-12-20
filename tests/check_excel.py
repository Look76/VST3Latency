"""Check the real application's selected-frequency Excel export."""
import sys
import zipfile
from pathlib import Path
from xml.etree import ElementTree as ET

path = Path(sys.argv[1])
assert not path.with_name("results.txt").exists()
with zipfile.ZipFile(path) as book:
    assert book.testzip() is None
    for name in book.namelist():
        ET.fromstring(book.read(name))
    sheet = ET.fromstring(book.read("xl/worksheets/sheet1.xml"))

ns = {"s": "http://schemas.openxmlformats.org/spreadsheetml/2006/main"}
rows = sheet.findall(".//s:row", ns)
assert [len(row) for row in rows] == [4, 4, 4]
assert [cell.text for cell in rows[0].findall("s:c/s:is/s:t", ns)] == [
    "Плагин", "Производитель", "Категория", "Задержка, мс (96 кГц)",
]
assert [cell.text for cell in rows[1].findall("s:c/s:is/s:t", ns)] == [
    "Test & XML", "Example", "Delay",
]
value = rows[1].find("s:c/s:v", ns)
assert value is not None and float(value.text) == 4.0
assert rows[2].find("s:c/s:v", ns) is None
