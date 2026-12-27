#!/usr/bin/env python3
"""Check local manual links and the two static GitHub Pages entry points."""
import json
import re
import xml.etree.ElementTree as ET
from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import unquote, urljoin, urlsplit

ROOT = Path(__file__).resolve().parents[1]
WEB = ROOT / "docs"
BASE = "https://onefeifan.github.io/flatpak-on-android/"
REPO = "https://github.com/OneFeiFan/flatpak-on-android/"
LOCALES = {"en": BASE, "zh-CN": BASE + "zh/", "x-default": BASE}


def require(condition, context):
    if not condition:
        raise ValueError(context)


def check_link(source, href):
    if href.startswith(REPO + "blob/main/"):
        href = href[len(REPO + "blob/main/"):]
        source = ROOT / "README.md"
    url = urlsplit(href)
    if url.scheme or not url.path:
        return
    target = (source.parent / unquote(url.path)).resolve()
    require(target.is_relative_to(ROOT) and target.exists(), f"{source}: broken link {href}")
    if url.fragment and target.suffix == ".md":
        headings = re.findall(r"^#+ (.+)$", target.read_text(), re.M)
        anchors = [re.sub(r"[^\w -]", "", h.lower()).replace(" ", "-") for h in headings]
        require(unquote(url.fragment) in anchors, f"{source}: missing heading {href}")


class Page(HTMLParser):
    def __init__(self, path, lang):
        super().__init__()
        self.path = path
        self.lang = lang
        self.canonical = []
        self.alternates = {}
        self.ids = set()
        self.fragments = set()
        self.counts = {}

    def handle_starttag(self, tag, attrs):
        a = dict(attrs)
        self.counts[tag] = self.counts.get(tag, 0) + 1
        if tag == "html":
            require(a["lang"] == self.lang, self.path)
        if "id" in a:
            self.ids.add(a["id"])
        if tag == "link" and a.get("rel") == "alternate":
            self.alternates[a["hreflang"]] = a["href"]
        if tag == "link" and a.get("rel") == "canonical":
            self.canonical.append(a["href"])
        if tag == "meta" and a.get("name") == "robots":
            require("noindex" not in a["content"].lower(), self.path)
        for key in ("href", "src"):
            if key not in a:
                continue
            dest = a[key]
            if dest.startswith("#"):
                self.fragments.add(dest[1:])
            absolute = urljoin(LOCALES[self.lang], dest)
            if absolute.startswith(BASE):
                target = WEB / urlsplit(absolute[len(BASE):]).path
                if target.is_dir():
                    target /= "index.html"
                require(target.is_file(), f"{self.path}: {dest}")
            else:
                check_link(self.path, dest)


def main():
    for doc in [*ROOT.glob("*.md"), *(ROOT / "guide").glob("*.md")]:
        for link in re.findall(r"\]\(([^)\s]+)\)", doc.read_text()):
            check_link(doc, link)
    urls = {node.text for node in ET.parse(WEB / "sitemap.xml").findall(".//{*}loc")}
    require(urls == set(LOCALES.values()), "sitemap mismatch")
    for lang, filename in [("en", "index.html"), ("zh-CN", "zh/index.html")]:
        page = Page(WEB / filename, lang)
        html = page.path.read_text()
        page.feed(html)
        page.close()
        require(page.fragments <= page.ids, page.path)
        require(page.canonical == [LOCALES[lang]], page.path)
        require(page.alternates == LOCALES, page.path)
        require(page.counts.get("h1") == page.counts.get("title") == 1, page.path)
        meta = json.loads(re.search(r'<script type="application/ld\+json">(.*?)</script>', html, re.S)[1])
        require(meta["url"] == LOCALES[lang], page.path)
    for icon in ["check.svg", "x.svg"]:
        require((WEB / "icons" / icon).is_file(), icon)
    for asset in WEB.rglob("*.svg"):
        ET.parse(asset)
    print("Manual links, site resources, headings, metadata and sitemap checked")


if __name__ == "__main__":
    main()
