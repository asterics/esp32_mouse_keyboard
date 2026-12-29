#!/usr/bin/env python3
"""
Updates the web GUI which is part of this firmware: main/webgui.html.gz

usage: update_webgui.py <folder of the FabiWare repository>

The web GUI is developed at https://github.com/asterics/FabiWare. This script has to be used if it was changed there. API keys (secrets.txt)
are never included.
"""
import gzip
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
target = os.path.join(os.path.dirname(os.path.abspath(__file__)), "main", "webgui.html.gz")

with tempfile.TemporaryDirectory() as folder:
    subprocess.run([sys.executable, os.path.join(sys.argv[1], "scripts", "pack_webgui.py"), folder], check=True)
    with open(os.path.join(folder, "webgui_files.h"), encoding="utf-8") as f:
        header = f.read()
data = bytes(map(int, re.search(r"webPage\[\] = \{([\d,]+)\}", header).group(1).split(",")))
if b"</html>" not in gzip.decompress(data):
    sys.exit("error: the web GUI is incomplete")
with open(target, "wb") as f:
    f.write(data)
print(f"{target}: {len(data)} bytes")
