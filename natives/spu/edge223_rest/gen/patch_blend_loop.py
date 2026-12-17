"""Reapply the optional native blend hook after regenerating the Edge lift."""

import hashlib
from pathlib import Path
import sys


LIFTED_BLEND_SHA256 = "be7ce8b7f3060810af62a5b3010cd4fbd00822d4d87e7f3ab332cf737500e806"


def main(path: Path):
    source = path.read_text()
    signature = "void jobmod_d0d15ec83992_ea2a0_spu_func_000041F8(spu_context* ctx) {"
    begin = source.index(signature)
    end = source.index("\nvoid ", begin)
    body = source[begin:end]
    head = "loc_00004280:\n"
    hook = "    if (spu_native_entry(ctx, 0x4280u)) goto loc_00004238;\n"
    original = body.replace(hook + head, head)
    if hashlib.sha256(original.encode()).hexdigest() != LIFTED_BLEND_SHA256:
        raise SystemExit("Edge blend lift changed. Recheck the register and local-store contract before applying the hook.")
    if original.count(head) != 1 or body.count(hook) > 1:
        raise SystemExit("Expected a single Edge blend loop head.")
    marker = "void hz_edge_blend_4280_linked(void) {}"
    result = source[:begin] + original.replace(head, hook + head) + source[end:]
    if marker not in result:
        result = result.rstrip("\n") + "\n\n" + marker + "\n"
    if result.count(hook + head) != 1 or result.count("hz_edge_blend_4280_linked") != 1:
        raise SystemExit("Inconsistent Edge blend hook or link marker.")
    if source != result:
        path.write_text(result)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
