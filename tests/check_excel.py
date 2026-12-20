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
    styles = ET.fromstring(book.read("xl/styles.xml"))
    relationships = ET.fromstring(book.read("xl/_rels/workbook.xml.rels"))
    assert any(item.attrib["Type"].endswith("/styles") and item.attrib["Target"] == "styles.xml"
               for item in relationships)

ns = {"s": "http://schemas.openxmlformats.org/spreadsheetml/2006/main"}
rows = sheet.findall(".//s:row", ns)
assert [len(row) for row in rows] == [4, 4, 4, 4, 4]
formats = styles.find("s:cellXfs", ns)
assert formats[1].attrib["numFmtId"] == "2"
assert [cell.text for cell in rows[0].findall("s:c/s:is/s:t", ns)] == [
    "Плагин", "Производитель", "Категория", "Задержка, мс (88,2 кГц)",
]
assert [cell.text for cell in rows[1].findall("s:c/s:is/s:t", ns)] == [
    "Test & XML", "Example", "Delay",
]
for row, expected in zip(rows[1:4], ["4.00", "1.98", "2.00"]):
    cell = row.findall("s:c", ns)[3]
    assert cell.attrib["s"] == "1" and cell.find("s:v", ns).text == expected
assert rows[4].find("s:c/s:v", ns) is None
