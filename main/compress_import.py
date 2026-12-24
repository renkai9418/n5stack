"""Generate a gzip template with the session in an uncompressed first block."""
import gzip
from pathlib import Path
import struct
import sys
import zlib


def generate(html):
    prefix, suffix = html.split(b"__MAGEAI_IMPORT_SESSION__")
    block = prefix + b"00000000"
    # Flush a level-zero block so the firmware can replace the token in place.
    stored = zlib.compressobj(0, wbits=31)
    head = stored.compress(block) + stored.flush(zlib.Z_FULL_FLUSH)
    offset = head.rindex(block) + len(prefix)
    compressed = zlib.compressobj(9, wbits=-15)
    body = compressed.compress(suffix) + compressed.flush()
    trailer = struct.pack("<II", zlib.crc32(block + suffix), len(block + suffix))
    template = head + body + trailer
    assert gzip.decompress(template) == block + suffix
    rows = [", ".join(map(str, template[i:i+24])) for i in range(0, len(template), 24)]
    return (f"#define IMPORT_TOKEN_OFFSET {offset}\n"
            "static const unsigned char import_gzip[] = {\n" + ",\n".join(rows) + "\n};\n")


if __name__ == "__main__":
    Path(sys.argv[2]).write_text(generate(Path(sys.argv[1]).read_bytes()))
