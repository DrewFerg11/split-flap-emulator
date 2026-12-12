import importlib.util
import sys
from pathlib import Path

import pytest

pytest.importorskip("markdown")

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("build_docs", ROOT / "tools" / "build_docs.py")
build_docs = importlib.util.module_from_spec(spec)
sys.modules["build_docs"] = build_docs
spec.loader.exec_module(build_docs)


def test_the_repository_docs_build_with_every_link_resolving(tmp_path):
    assert build_docs.build(ROOT, tmp_path) == []
    for name, _, _ in build_docs.PAGES:
        assert (tmp_path / name).is_file()
    index = (tmp_path / "index.html").read_text(encoding="utf-8")
    assert 'href="install.html"' in index and "<h1" in index
    # A link to a repository file that is not a page goes to GitHub.
    scenarios = (tmp_path / "scenarios.html").read_text(encoding="utf-8")
    assert build_docs.REPOSITORY_URL + "scenarios/three-modules.yaml" in scenarios


def site(tmp_path, **files):
    for name, text in files.items():
        path = tmp_path / name.replace("__", "/")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    return [("a.html", "a.md", "A"), ("b.html", "sub/b.md", "B")]


def test_broken_links_and_anchors_are_reported(tmp_path):
    pages = site(
        tmp_path,
        **{
            "a.md": "# A\n\n[ok](sub/b.md#there) [bad anchor](sub/b.md#nowhere) "
            "[missing](nothing.md) [self](#a) [bad self](#zzz) [out](../outside.md)\n",
            "sub__b.md": "# B\n\n## There\n\n[back](../a.md) [ext](https://example.com/x)\n",
        },
    )
    errors = build_docs.build(tmp_path, tmp_path / "out", pages)
    assert sorted(errors) == [
        "a.md: link to '../outside.md' does not resolve",
        "a.md: link to 'nothing.md' does not resolve",
        "a.md: no anchor #nowhere in sub/b.md",
        "a.md: no anchor #zzz in a.md",
    ]


def test_same_page_anchor_links_keep_their_fragment(tmp_path):
    pages = site(
        tmp_path,
        **{
            "a.md": "# A\n\n## There\n\n[self](#there) [other](sub/b.md#here)\n",
            "sub__b.md": "# B\n\n## Here\n\n[back](../a.md#there)\n",
        },
    )
    out = tmp_path / "out"
    assert build_docs.build(tmp_path, out, pages) == []
    first = (out / "a.html").read_text(encoding="utf-8")
    assert '<a href="#there">self</a>' in first
    assert '<a href="b.html#here">other</a>' in first
    assert '<a href="a.html#there">back</a>' in (out / "b.html").read_text(encoding="utf-8")


def test_a_missing_page_source_is_reported(tmp_path):
    pages = site(tmp_path, **{"a.md": "# A\n"})
    assert build_docs.build(tmp_path, tmp_path / "out", pages) == [
        "sub/b.md: page source is missing"
    ]


def test_main_exits_nonzero_on_problems(tmp_path, monkeypatch, capsys):
    monkeypatch.setattr(build_docs, "PAGES", [("a.html", "nothing.md", "A")])
    assert build_docs.main(["--out", str(tmp_path)]) == 1
    assert "page source is missing" in capsys.readouterr().err
