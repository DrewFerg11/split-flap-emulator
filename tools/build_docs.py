"""Build the documentation site and check its links.

The site is a set of static HTML pages rendered from Markdown files that
already live in the repository (the user guide in docs/guide plus the
READMEs and docs the guide points at). Every relative link and anchor in
every page is checked:

- a link to another page of the site becomes a link to that page, and its
  anchor must exist there;
- a link to any other file in the repository becomes a link to that file on
  GitHub, and the file must exist;
- anything else is an error, and the build exits non-zero.

External (http, https, mailto) links are not fetched, so the build needs no
network.

    python tools/build_docs.py [--out build/site]
"""

from __future__ import annotations

import argparse
import html
import posixpath
import re
import sys
from pathlib import Path
from urllib.parse import unquote, urlsplit

import markdown

REPOSITORY_URL = "https://github.com/DrewFerg11/split-flap-emulator/blob/main/"

# (output page, source file relative to the repository root, navigation title)
PAGES: list[tuple[str, str, str]] = [
    ("index.html", "docs/guide/index.md", "Overview"),
    ("install.html", "docs/guide/install.md", "Install"),
    ("hardware.html", "hardware/README.md", "Hardware files"),
    ("scenarios.html", "scenarios/README.md", "Scenarios"),
    ("cli.html", "docs/cli.md", "Command line and outputs"),
    ("modes.html", "docs/guide/modes.md", "Modes"),
    ("limits.html", "docs/guide/limits.md", "Known limits"),
    ("reusable-workflow.html", "docs/reusable-workflow.md", "Firmware pull requests"),
    ("performance.html", "docs/performance.md", "Performance"),
    ("container.html", "docs/container.md", "Container image"),
    ("baselines.html", "docs/scenario-baselines.md", "Regression baselines"),
    ("module-model.html", "docs/module-model.md", "Module model"),
    ("qemu.html", "qemu/README.md", "QEMU build"),
    ("development.html", "docs/development.md", "Development container"),
]

STYLE = """
:root{--bg:#fafaf8;--ink:#1c1c1a;--muted:#62625c;--line:#dcdcd6;--accent:#2a5bd7;--code:#efefea}
@media (prefers-color-scheme:dark){:root{--bg:#161615;--ink:#ecece8;--muted:#9a9a92;--line:#33332f;
--accent:#7aa2ff;--code:#222220}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--ink);font:16px/1.6 system-ui,sans-serif;
display:grid;grid-template-columns:230px minmax(0,1fr)}
nav{padding:20px 16px;border-right:1px solid var(--line);position:sticky;top:0;height:100vh;
overflow:auto}
nav a{display:block;padding:3px 0;color:var(--muted);text-decoration:none}
nav a[aria-current]{color:var(--ink);font-weight:600}
main{max-width:820px;padding:20px 24px 60px;min-width:0}
a{color:var(--accent)}
code,pre{background:var(--code);border-radius:4px;font:13px ui-monospace,Menlo,Consolas,monospace}
code{padding:1px 4px}pre{padding:10px;overflow:auto}pre code{padding:0}
table{border-collapse:collapse;display:block;overflow:auto}
th,td{border:1px solid var(--line);padding:4px 8px;text-align:left;vertical-align:top}
@media (max-width:760px){body{display:block}nav{position:static;height:auto;border:0}}
"""

TEMPLATE = """<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{title} - split-flap emulator</title><style>{style}</style></head>
<body><nav aria-label="Pages"><strong>Split-flap emulator</strong>{nav}</nav>
<main>{body}</main></body></html>
"""

LINK = re.compile(r'(<a\b[^>]*?\bhref=")([^"]*)(")')
ANCHOR = re.compile(r'\bid="([^"]+)"')


def _render(text: str) -> str:
    return markdown.markdown(text, extensions=["tables", "fenced_code", "toc"])


def _resolve(source: str, target: str) -> str:
    return posixpath.normpath(posixpath.join(posixpath.dirname(source), target))


def build(root: Path, out: Path, pages: list[tuple[str, str, str]] | None = None) -> list[str]:
    """Write the site under `out` and return the problems found (empty when clean)."""
    pages = PAGES if pages is None else pages
    errors: list[str] = []
    by_source = {source: name for name, source, _ in pages}
    rendered: dict[str, str] = {}
    anchors: dict[str, set[str]] = {}
    for name, source, _ in pages:
        path = root / source
        if not path.is_file():
            errors.append(f"{source}: page source is missing")
            continue
        rendered[name] = _render(path.read_text(encoding="utf-8"))
        anchors[name] = set(ANCHOR.findall(rendered[name]))

    out.mkdir(parents=True, exist_ok=True)
    for name, source, title in pages:
        if name not in rendered:
            continue

        def rewrite(match: re.Match, source: str = source) -> str:
            href = match.group(2)
            parts = urlsplit(html.unescape(href))
            if parts.scheme in {"http", "https", "mailto"}:
                return match.group(0)
            if parts.scheme or parts.netloc:
                errors.append(f"{source}: unsupported link {href!r}")
                return match.group(0)
            fragment = unquote(parts.fragment)
            if not parts.path:
                target, own = source, True
            else:
                target, own = _resolve(source, unquote(parts.path)), False
            if target in by_source and by_source[target] in rendered:
                page = by_source[target]
                if fragment and fragment not in anchors[page]:
                    errors.append(f"{source}: no anchor #{fragment} in {target}")
                new = "" if own else page
                return f"{match.group(1)}{new}{'#' + fragment if fragment else ''}{match.group(3)}"
            if own:
                errors.append(f"{source}: no anchor #{fragment}")
            elif (root / target).exists() and not target.startswith(".."):
                return f"{match.group(1)}{REPOSITORY_URL}{target}{match.group(3)}"
            else:
                errors.append(f"{source}: link to {parts.path!r} does not resolve")
            return match.group(0)

        body = LINK.sub(rewrite, rendered[name])
        nav = "".join(
            f'<a href="{other}"{" aria-current=page" if other == name else ""}>{html.escape(t)}</a>'
            for other, _, t in pages
        )
        (out / name).write_text(
            TEMPLATE.format(title=html.escape(title), style=STYLE, nav=nav, body=body),
            encoding="utf-8",
        )
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--out", type=Path, default=Path("build/site"))
    args = parser.parse_args(argv)
    root = Path(__file__).resolve().parents[1]
    errors = build(root, args.out)
    for error in errors:
        print(f"build_docs: {error}", file=sys.stderr)
    if not errors:
        print(f"build_docs: wrote {len(PAGES)} pages to {args.out}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
