#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The sound pack VIBE's AISLING has built in, as C: vibe/aisling/pack_ss.h from packs/saints-sinners.json, made by
make_pack.py's own build(), so the bytes are the ones the FM-1 is sent.

    python3 -I tools/vibe_pack_h.py           writes it
    python3 -I tools/vibe_pack_h.py --check   fails if it is not what the pack makes now
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import make_pack  # noqa: E402

ROOT = os.path.dirname(HERE)
SRC = os.path.join(ROOT, "packs", "saints-sinners.json")
OUT = os.path.join(ROOT, "vibe", "aisling", "pack_ss.h")


def header():
    blob, _, need = make_pack.build(json.load(open(SRC)))
    rows = [", ".join("0x%02x" % b for b in blob[i:i + 16]) for i in range(0, len(blob), 16)]
    return ("/* SPDX-License-Identifier: GPL-3.0-only */\n"
            "/* Saints & Sinners, the sound pack VIBE's AISLING has built in (pieces 9-16): the .aispack make_pack.py makes of\n"
            " * packs/saints-sinners.json, byte for byte (level %d, %d bytes). Written by tools/vibe_pack_h.py: not by hand. */\n"
            "#define AI_PACK_SS_N %d\n"
            "static const uint8_t AI_PACK_SS[AI_PACK_SS_N] = {\n    %s,\n};\n"
            % (need, len(blob), len(blob), ",\n    ".join(rows)))


def main():
    h = header()
    if sys.argv[1:] == ["--check"]:
        if not os.path.exists(OUT) or open(OUT).read() != h:
            sys.exit("vibe/aisling/pack_ss.h is not what packs/saints-sinners.json makes now: python3 -I tools/vibe_pack_h.py")
        print("pack_ss.h: as the pack makes it")
    elif not sys.argv[1:]:
        open(OUT, "w").write(h)
        print("wrote vibe/aisling/pack_ss.h")
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
