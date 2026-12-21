"""Exercise the Mac scanner's metadata-only compatibility guard without loading a plug-in."""
import plistlib
import subprocess
import sys
from pathlib import Path
from xml.etree import ElementTree as ET

exe, scratch = map(Path, sys.argv[1:])
bundle = scratch / "Cr8ive Audio - The Compressor Code.vst3"
contents = bundle / "Contents"
contents.mkdir(parents=True)
info = contents / "Info.plist"
result = scratch / "cr8ive-result.xml"

def scan(version, identifier="com.Cr8iveAudio.TheCompressorCode", fmt=plistlib.FMT_BINARY):
    info.write_bytes(plistlib.dumps({
        "CFBundleIdentifier": identifier, "CFBundleShortVersionString": version,
        "CFBundleVersion": "1.0.0",
    }, fmt=fmt))
    if result.exists():
        result.unlink()
    subprocess.run([str(exe), "--scan-bundle", str(bundle), str(result)], check=True, timeout=15)
    return ET.parse(result).getroot()

for fmt in (plistlib.FMT_BINARY, plistlib.FMT_XML):
    skipped = scan("1.0.0", fmt=fmt)
    assert skipped.attrib["phase"] == "compatibility-skip"
    assert len(skipped) == 1 and skipped[0].attrib["name"] == "The Compressor Code"
    assert not any(key.startswith("hz") for key in skipped[0].attrib)
assert scan("1.0.14").attrib["phase"] == "empty"
assert scan("1.0.0", "test.compatibility.unrelated").attrib["phase"] == "empty"
