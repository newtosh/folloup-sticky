#!/usr/bin/env python3
"""Build-time portal asset packer.

Inlines index.css and index.js into index.html (one request instead of three) and writes
gzip -9 copies with a zeroed mtime so the output is byte-for-byte reproducible.
"""
import gzip
import pathlib
import sys

SCRIPT_TAG = '<script type="module" crossorigin src="./index.js"></script>'
STYLE_TAG = '<link rel="stylesheet" crossorigin href="./index.css">'


def gz(data: bytes) -> bytes:
    return gzip.compress(data, compresslevel=9, mtime=0)


def main() -> int:
    src = pathlib.Path(sys.argv[1])
    out = pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    html = (src / "index.html").read_text(encoding="utf-8")
    js = (src / "index.js").read_text(encoding="utf-8")
    css = (src / "index.css").read_text(encoding="utf-8")

    for needle, text in (("</script", js), ("<!--", js), ("<script", js), ("</style", css)):
        if needle in text.lower():
            sys.exit(f"build_assets.py: cannot inline, asset contains {needle!r}")
    if html.count(SCRIPT_TAG) != 1 or html.count(STYLE_TAG) != 1:
        sys.exit("build_assets.py: index.html no longer has the expected script/style tags")

    page = html.replace(STYLE_TAG, "<style>" + css + "</style>")
    page = page.replace(SCRIPT_TAG, '<script type="module">' + js + "</script>")
    page_bytes = page.encode("utf-8")

    outputs = {
        "portal_page.html": page_bytes,
        "portal_page.html.gz": gz(page_bytes),
        "index.js.gz": gz(js.encode("utf-8")),
        "index.css.gz": gz(css.encode("utf-8")),
    }
    for name, data in outputs.items():
        path = out / name
        if not path.exists() or path.read_bytes() != data:
            path.write_bytes(data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
