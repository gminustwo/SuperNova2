"""Run with the settings test executable. No game files needed."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import patches

identity = patches._AUDIO_ID
patches.select(identity, patches.MAIN)
addresses = {patches.MAIN + entry[0] for entry in patches._AUDIO}
assert len(addresses) == len(patches._AUDIO) and addresses <= patches.PATCHES.keys()
for other in (identity[:-1] + "f", "unknown", "c3225b609ad4f3baeaa5372850716a28adc1ceb7", identity[:16]):
    patches.select(other, patches.MAIN)
    assert not addresses.intersection(patches.PATCHES)

class Mismatch:
    def word(self, address):
        return 0


for off, word, kind in patches._AUDIO:
    try:
        patches.audio_hook(word, kind)(Mismatch(), patches.MAIN + off)
    except ValueError as exc:
        assert 'Unexpected SMG2 audio instruction' in str(exc)
    else:
        raise AssertionError(kind)

with tempfile.TemporaryDirectory() as tmp:
    ini = Path(tmp) / "nova.ini"
    def check(text, expected):
        if text is not None:
            ini.write_text(text)
        for _ in range(2):
            out = subprocess.check_output([sys.argv[1]], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)))
            assert tuple(map(int, out.split())) == expected, (text, out)
            saved = ini.read_text()
            for key in ("audio_quality", "low_latency_audio", "speakers"):
                assert saved.count(key+" = ") == 1
    check(None, (1, 1, 0))
    check("speakers = 5.1", (1, 1, 2))
    check("speakers = ?\naudio_quality = ?\nlow_latency_audio = 27", (1, 0, 0))
    for q, quality in enumerate(("stock", "jdsp48_hq", "wii_hq", "wii_clarity")):
        for low in (0, 1):
            for i, speakers in enumerate(("auto", "stereo", "5.1")):
                check(f"audio_quality = {quality}\nlow_latency_audio = {low}\nspeakers = {speakers}", (q, low, i))
print("PASS: audio patch selection, INI defaults, legacy, invalid and 24 round trips")
