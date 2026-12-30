import sys
import re
active=False
for line in sys.stdin:
    match=re.match(r"^[0-9a-fA-F]+ <(.*)>:$",line.rstrip())
    if match:
        active=any(s in match.group(1) for s in ("fsus::image::decode_png","fsus::zip::zlib_decompress"))
    if active:
        print(line,end="")
