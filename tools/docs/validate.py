"""Audit the deployable tree independently of the templates that created it."""

from collections import defaultdict
from hashlib import file_digest, sha256
from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import quote, unquote, urljoin, urlsplit
from xml.etree import ElementTree
import json
import os
import re
import subprocess
import sys
import tempfile


## The deployment command only accepts files from this directory.
SITE = Path("build/docs/site")
## GitHub Pages limits the entire expanded site to one gigabyte.
LIMIT = 1_000_000_000
## Reject core dumps independently of gitignore rules, even after a forced add.
DUMP = re.compile(r"core\.\d+(?:\..+)?$")
## Extraction and coverage can run at different times. Bind both to the same bytes.
RECEIPT = SITE.parent / "extraction.json"
## Absolute publication origin for canonical URLs and the crawler index.
ORIGIN = "https://mmltk.github.io"
## GitHub source links point at this checkout, even when inspecting a temporary release.
CHECKOUT = Path(__file__).resolve().parents[2]
## The Search Console ownership response is a fixed, plain-text asset with an HTML suffix.
VERIFICATION = "/google96c7e116b50ecb06.html"


class Document(HTMLParser):
    """Collect actual link targets, including the fragments produced by Markdown and MrDocs."""

    def __init__(self):
        """Keep local references separate from external source links."""
        super().__init__()
        self.ids = set()
        self.links = set()
        self.duplicates = set()
        self.meta = {}
        self.title = ""
        self.canonical = []
        self.structured = []
        self.capture = None

    def handle_starttag(self, tag, attrs):
        """Include image resources, scripts and styles in the same audit as anchors."""
        fields = dict(attrs)
        if tag == "title" and not self.title:
            self.capture = tag
        if tag == "script" and fields.get("type") == "application/ld+json":
            self.capture = tag
        if tag == "meta":
            self.meta[fields.get("name", fields.get("property"))] = fields.get("content", "")
        if tag == "link" and fields.get("rel") == "canonical":
            self.canonical.append(fields.get("href"))
        if tag == "img" and "srcset" in fields:
            self.links.update(part.strip().split()[0] for part in fields["srcset"].split(","))
        for key, value in attrs:
            if key == "id" and value:
                if value in self.ids:
                    self.duplicates.add(value)
                self.ids.add(value)
            if key in {"href", "src"} and value:
                self.links.add(value)

    def handle_data(self, data):
        """Read JSON-LD as inert data without running page scripts."""
        if self.capture == "title":
            self.title += data
        elif self.capture == "script":
            self.structured.append(json.loads(data))

    def handle_endtag(self, tag):
        """End title and structured data collection at their closing tag."""
        if self.capture == tag:
            self.capture = None

    def metadata(self, path, preview):
        """Check that machine-readable fields agree with the public page address and text."""
        expected = ORIGIN + quote(path.removesuffix("/index.html") + "/" if path.endswith("/index.html") else path)
        if self.canonical != [expected] or self.meta.get("og:url") != expected:
            yield f"{path}: incorrect canonical URL (expected {expected})"
        for key, value in (("title", self.title), ("description", self.meta.get("description"))):
            if not value or value != self.meta.get("og:" + key):
                yield f"{path}: missing or inconsistent {key}"
        if ("noindex" in self.meta.get("robots", "").lower()) != preview:
            yield f"{path}: incorrect search visibility"
        types = {item.get("@type") for doc in self.structured for item in doc.get("@graph", [])}
        required = {"Organization", "WebSite", "SoftwareSourceCode"}
        if path != "/index.html":
            required.add("BreadcrumbList")
        if bool(self.meta.get("google-site-verification")) != (path == "/index.html" and not preview):
            yield f"{path}: missing or unexpected Search Console tag"
        if path.startswith("/api/"):
            required.add("CollectionPage" if path.endswith("/index.html") else "APIReference")
        else:
            required.add("TechArticle")
        if not required <= types:
            yield f"{path}: missing structured data {sorted(required - types)}"


def inputs():
    """Bind the receipt to staged source bytes without depending on the publisher gitlink."""
    index = subprocess.check_output([
        "git", "ls-files", "-s", "-z", "--", ".", ":!website/published"
    ])
    for entry in index.split(b"\0"):
        if not entry:
            continue
        name = entry.split(b"\t", 1)[1].decode()
        if DUMP.fullmatch(Path(name).name) or name.startswith(("build/", ".cache/", "output/")):
            raise ValueError(f"unexpected tracked output: {name}")
    return sha256(index).hexdigest()


def fingerprint(paths):
    """Bind each content digest to a path, streaming the large compiler JSON files."""
    digest = sha256()
    for path in sorted(set(paths)):
        digest.update(os.fsencode(path) + b"\0")
        with path.open("rb") as stream:
            digest.update(file_digest(stream, "sha256").digest())
    return digest.hexdigest()


def source_digest():
    """Include unstaged comments, extraction recipes, CMake graphs and generated Rust inputs."""
    files = subprocess.check_output([
        "git", "ls-files", "-z", "--", ".", ":!third_party", ":!website/published"
    ])
    paths = [Path(os.fsdecode(name)) for name in files.split(b"\0") if name]
    companion = Path("website/dma.json")
    if companion.exists():
        paths.append(companion)
    graphs = os.environ["MMLTK_DOCS_GRAPHS"].split(":")
    graphs.append(os.environ["MMLTK_DOCS_DEV_GRAPH"])
    for root in map(Path, graphs):
        paths.append(root / "compile_commands.json")
        targets = root / "mmltk-first-party-targets.txt"
        if targets.exists():
            paths.append(targets)
    paths.extend(Path(os.environ[key]) for key in (
        "MMLTK_APPLICATION_BINDINGS_PATH", "MMLTK_STUDIO_PATH"
    ))
    return fingerprint(paths)


def extraction_digest():
    """Require a complete set of matching observations, projections and compiler evidence."""
    paths = list((SITE.parent / "rustdoc/evidence").glob("*.json"))
    if not paths:
        raise ValueError("missing rustdoc evidence")
    paths.extend(SITE.parent / name for name in (
        "native/compile_commands.json", "native/gcc.tsv", "native/corpus.json",
        "native/unresolved.json", "native/accepted.json", "native.jsonl", "collect.json",
        "other.jsonl", "symbols.jsonl"
    ))
    return fingerprint(paths)


def verify_extraction():
    """Reject interrupted runs and any subsequent change to the inputs or compiler output."""
    try:
        receipt = json.loads(RECEIPT.read_text())
        if receipt != {"source": source_digest(), "records": extraction_digest()}:
            raise ValueError("documentation is stale, run ./mmltk --docs build")
    except (OSError, KeyError) as error:
        raise ValueError(f"incomplete extraction: {error}") from error


def entry_links(ids):
    """Check links into the handbook from Markdown entry points that stay on GitHub."""
    for entry in (Path("AGENTS.md"), Path("README.md"), Path(".agents/skills/mmltk-gui-debug/SKILL.md")):
        source = CHECKOUT / entry
        for href in re.findall(r"\]\(([^\s)]+)\)", source.read_text()):
            url = urlsplit(href)
            if url.scheme or url.netloc or not url.path:
                continue
            target = (source.parent / unquote(url.path)).resolve()
            if not target.is_relative_to(CHECKOUT) or not target.exists():
                yield f"{source.relative_to(CHECKOUT)}: missing {href}"
            elif target.parent == CHECKOUT / "docs" and target.suffix == ".md":
                page = f"/docs/{target.stem}.html"
                if page not in ids or url.fragment and unquote(url.fragment) not in ids[page]:
                    yield f"{source.relative_to(CHECKOUT)}: missing handbook destination {href}"


def audit(site, preview):
    """Validate the directory, resolve internal links, and follow navigation from the home page."""
    files, ids, errors = set(), {}, []
    references = defaultdict(set)
    canonicals, titles, sources = set(), set(), set()
    size = 0
    for file in site.rglob("*"):
        path = "/" + file.relative_to(site).as_posix()
        if file.is_symlink() or ".git" in file.parts or DUMP.fullmatch(file.name):
            errors.append(f"forbidden deployment path {path}")
            continue
        if file.is_dir():
            continue
        if not file.is_file():
            errors.append(f"unexpected deployment entry {path}")
            continue
        size += file.stat().st_size
        files.add(path)
        if file.suffix != ".html":
            continue
        if path == VERIFICATION:
            if preview or file.read_bytes() != f"google-site-verification: {file.name}".encode():
                errors.append(f"{path}: unexpected or invalid ownership proof")
            continue
        document = Document()
        document.feed(file.read_text())
        document.close()
        ids[path] = document.ids
        errors.extend(document.metadata(path, preview))
        if document.title in titles:
            errors.append(f"{path}: duplicate title {document.title}")
        titles.add(document.title)
        canonicals.update(document.canonical)
        for value in document.duplicates:
            errors.append(f"{path}: duplicate #{value}")
        for link in document.links:
            url = urlsplit(urljoin(path, link))
            if url.netloc == "github.com":
                source = re.fullmatch(r"/rlewkowicz/mmltk/(?:blob|tree)/main/(.+)", url.path)
                if source:
                    target = unquote(source[1])
                    if target not in sources:
                        sources.add(target)
                        if Path(target).is_absolute() or ".." in Path(target).parts or not (CHECKOUT / target).exists():
                            errors.append(f"{path}: missing source {target}")
            if url.scheme in ("https", "http", "mailto") or url.netloc:
                continue
            if urlsplit(link).path.endswith("/index.html"):
                errors.append(f"{path}: index alias {link}")
            target = unquote(url.path)
            if target.endswith("/"):
                target += "index.html"
            references[path].add((target, unquote(url.fragment)))

    errors.extend(entry_links(ids))
    if size >= LIMIT:
        errors.append(f"site too large ({size} bytes)")
    required = {"/.nojekyll", "/favicon.ico", "/assets/mmltk.png", "/index.html",
                "/api/index.html", "/pagefind/pagefind.js", "/assets/inter.woff2", "/robots.txt"}
    if not preview:
        required.add(VERIFICATION)
    errors.extend(f"missing {item}" for item in required - files)
    if preview:
        if "/sitemap.xml" in files:
            errors.append("preview contains a sitemap")
    else:
        sitemap = site / "sitemap.xml"
        if not sitemap.is_file() or sitemap.stat().st_size > 50_000_000:
            errors.append("missing or oversized sitemap")
        else:
            entries = ElementTree.parse(sitemap).findall(".//{http://www.sitemaps.org/schemas/sitemap/0.9}loc")
            if len(entries) > 50_000 or len(entries) != len(ids) or {e.text for e in entries} != canonicals:
                errors.append("sitemap differs from indexed canonical pages")
        if "/robots.txt" in files and f"Sitemap: {ORIGIN}/sitemap.xml" not in (site / "robots.txt").read_text():
            errors.append("robots.txt does not advertise the sitemap")
    for path, links in references.items():
        for target, fragment in links:
            if target not in files or (fragment and fragment not in ids.get(target, ())):
                errors.append(f"{path}: missing {target}#{fragment}")
    reachable = set()
    todo = ["/index.html"]
    while todo:
        path = todo.pop()
        if path not in reachable:
            reachable.add(path)
            todo.extend(target for target, _ in references[path] if target in ids)
    errors.extend(f"unreachable page {page}" for page in ids.keys() - reachable)
    return {"bytes": size, "pages": len(ids), "files": len(files), "errors": sorted(errors)}


def release_tree(site):
    """Record the exact Git tree checked for publication without touching the user's index."""
    with tempfile.TemporaryDirectory() as database:
        subprocess.run(["git", "init", "--bare", "--quiet", database], check=True)
        git = ["git", "--git-dir", database, "--work-tree", str(site.resolve())]
        subprocess.run([*git, "add", "--force", "--all", "--", "."], cwd=site, check=True)
        return subprocess.check_output([*git, "write-tree"], cwd=site, text=True).strip()


def main():
    """Record the exact audit and refuse any invalid publication."""
    if sys.argv[1:] == ["start"]:
        RECEIPT.write_text(json.dumps({"source": source_digest()}))
        return 0
    if sys.argv[1:] == ["finish"]:
        proof = json.loads(RECEIPT.read_text())
        if proof != {"source": source_digest()}:
            raise ValueError("source changed during documentation extraction")
        proof["records"] = extraction_digest()
        RECEIPT.write_text(json.dumps(proof, indent=2) + "\n")
        return 0
    if sys.argv[1:]:
        raise ValueError("expected start, finish or no argument")
    preview = "MMLTK_DOCS_PREVIEW" in os.environ
    report = audit(SITE, preview)
    if not preview and not report["errors"]:
        report["release_tree"] = release_tree(SITE)
    report["inputs"] = inputs()
    (SITE.parent / "audit.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"docs: {report['pages']} pages, {report['bytes']:,} bytes, {len(report['errors'])} errors")
    if report["errors"]:
        print(*report["errors"][:20], sep="\n", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
