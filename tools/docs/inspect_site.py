"""Exercise the installed handbook and Pagefind over HTTP without an outside network."""

from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
from threading import Thread

from playwright.sync_api import expect, sync_playwright


## Captures stay out of the output tree and the deployment.
EVIDENCE = Path("build/validation/docs")


class Handler(SimpleHTTPRequestHandler):
    """Suppress the server's per-request transcript. Browser failures are reported together."""

    def log_message(self, *_):
        """Leave stdout for the terminal inspection summary."""


def fit(page):
    """Long declarations and code examples must scroll inside the article."""
    page.evaluate("document.fonts.ready")
    if page.evaluate("document.documentElement.scrollWidth > innerWidth"):
        raise ValueError(f"{page.url} overflows the {page.viewport_size['width']}px viewport")


def startup(page, device):
    """Measure a cold first view, including the document, before opening the search dialog."""
    page.locator("main img").first.evaluate("image => image.decode()")
    report = page.evaluate("""() => {
        const entries = [...performance.getEntriesByType('navigation'),
                         ...performance.getEntriesByType('resource')];
        const requests = entries.map(e => ({path: new URL(e.name).pathname, bytes: e.encodedBodySize}));
        const hero = document.querySelector('main img');
        const eager = [...document.images].filter(img => img.loading !== 'lazy');
        return { requests, hero: new URL(hero.currentSrc).pathname,
                 eager: eager.map(img => new URL(img.currentSrc).pathname),
                 sources: [...document.images].every(img => img.hasAttribute('width')
                         && img.hasAttribute('height') && img.hasAttribute('alt')),
                 font: document.fonts.check('16px Inter'),
                 structured: document.querySelectorAll('script[type="application/ld+json"]').length };
    }""")
    requests = report["requests"]
    report["bytes"] = sum(item["bytes"] for item in requests)
    (EVIDENCE / f"{device}-requests.json").write_text(json.dumps(report, indent=2) + "\n")
    if not report["sources"] or not report["font"] or not report["structured"]:
        raise ValueError(f"missing image dimensions, font or structured data on {device}")
    if len(report["eager"]) != 2 or not report["hero"].endswith(".webp"):
        raise ValueError("only the logo and first screenshot should load eagerly")
    if any(r["path"].startswith("/pagefind/") for r in requests):
        raise ValueError("search data requested before interaction")
    if report["bytes"] > 1_000_000:
        raise ValueError(f"initial page exceeds the one megabyte budget on {device}")
    print(f"docs: {device} first view {report['bytes']:,} bytes including {report['hero']}")


def originals(page):
    """Check full-size click targets after measuring the initial page load."""
    images = page.locator('main img[srcset]').evaluate_all("""nodes => Promise.all(nodes.map(async img => {
        const original = new Image();
        original.src = img.closest("a").href;
        await original.decode();
        return {path: new URL(original.src).pathname.slice(1),
                width: original.naturalWidth, height: original.naturalHeight,
                declared: [Number(img.getAttribute("width")), Number(img.getAttribute("height"))]};
    }))""")
    if not images:
        raise ValueError("missing responsive screenshots")
    for image in images:
        source = Path(image["path"])
        if source.parent != Path("docs/screenshots") or source.suffix != ".webp":
            raise ValueError(f"unexpected screenshot target {source}")
        if image.pop("declared") != [image["width"], image["height"]]:
            raise ValueError(f"incorrect full-size dimensions for {source}")
        if (Path("build/docs/site") / source).read_bytes() != source.read_bytes():
            raise ValueError(f"full-size screenshot changed during rendering: {source}")
        image["bytes"] = source.stat().st_size
    (EVIDENCE / "screenshots.json").write_text(json.dumps(images, indent=2) + "\n")


def inspect(browser, url, mobile):
    """Check navigation, color persistence, keyboard search and the API at one width."""
    device, width, height = ("mobile", 390, 844) if mobile else ("desktop", 1440, 980)
    page = browser.new_page(viewport={"width": width, "height": height}, color_scheme="light")
    failures = []
    page.on("pageerror", lambda error: failures.append(str(error)))
    page.on("response", lambda reply: failures.append(reply.url) if reply.status >= 400 else None)
    # Exercise the inline bootstrap without sending browser tests to the live container.
    page.route("https://www.googletagmanager.com/**",
               lambda route: route.fulfill(content_type="application/javascript", body=""))
    page.goto(url)
    preview = "noindex" in page.locator('meta[name="robots"]').get_attribute("content")
    bootstrapped = page.evaluate("""() => window.dataLayer?.length === 1
        && dataLayer[0][0] === 'js' && dataLayer[0][1] instanceof Date""")
    if bootstrapped == preview:
        raise ValueError(f"{device}: unexpected Tag Manager bootstrap for preview={preview}")
    sidebar = page.locator("#sidebar")
    for theme in ("light", "dark"):
        if theme == "dark":
            page.locator("#theme").click()
            page.reload()
            expect(page.locator("html")).to_have_attribute("data-theme", "dark")
        fit(page)
        if theme == "light":
            startup(page, device)
            if not mobile:
                originals(page)
        page.screenshot(path=EVIDENCE / f"{device}-{theme}.png")
    page.keyboard.press("/")
    query = page.locator("#lookup input")
    expect(query).to_be_focused()
    query.fill("training")
    expect(page.locator("#lookup ol a").first).to_be_visible(timeout=15000)
    page.keyboard.press("Escape")
    expect(page.locator("#lookup")).to_be_hidden()
    if mobile:
        expect(sidebar).to_be_hidden()
        page.locator(".menu").click()
        expect(sidebar).to_be_visible()
        page.keyboard.press("Escape")
        expect(sidebar).to_be_hidden()
        page.locator(".menu").click()
    else:
        expect(sidebar).to_be_visible()
        page.evaluate("window.scrollTo(0, document.body.scrollHeight)")
        expect(sidebar).to_be_in_viewport()
    sidebar.locator('a[href="/api/"]').first.click()
    page.wait_for_url("**/api/")
    fit(page)
    page.screenshot(path=EVIDENCE / f"{device}-api.png")
    full = Path("build/docs/extraction.json").exists()
    if not mobile:
        page.locator("#theme").click()
    if full or Path("build/docs/site/api/datasets/datasetloader.html").exists():
        expect(page.locator('#usage-examples + ul a')).to_have_count(4)
        page.locator('.flow a[href="/api/datasets/"]').click()
        fit(page)
        page.screenshot(path=EVIDENCE / f"{device}-datasets.png")
        page.locator('main a[href="/api/datasets/loading/"]').click()
        page.locator('main a[href="/api/datasets/datasetloader.html"]').click()
        expect(page.locator("main h1")).to_have_text("DatasetLoader")
        fit(page)
        page.screenshot(path=EVIDENCE / f"{device}-type.png")
        method = "/api/datasets/datasetloader/next_batch.html"
        page.locator(f'main table a[href="{method}"]').click()
        expect(page.locator("article")).to_have_count(2)
        expect(page.locator('article a[href*="dataset_loader.cpp#L"]')).to_have_count(2)
        expect(page.locator("#example")).to_be_visible()
        if full:
            expect(page.locator('article dt[data-argument="out"]')).to_have_count(2)
            expect(page.locator("article .result")).to_have_text(["bool", "bool"])
            expect(page.locator('article .description a[href$="/handoff_batch.html"]')).to_be_visible()
        expect(page.locator('article .signature a[href="/api/datasets/batch.html"]')).to_have_count(2)
        page.locator(".overloads a").last.click()
        expect(page.locator("article").last).to_be_in_viewport()
        page.evaluate("window.scrollTo(0, 0)")
        fit(page)
        page.screenshot(path=EVIDENCE / f"{device}-method.png")
        page.keyboard.press("/")
        query.fill("DatasetLoader::next_batch")
        expect(page.locator("#lookup ol a").first).to_have_attribute("href", method, timeout=15000)
        page.keyboard.press("Escape")
        page.goto(url + "api/types/frontend/")
        local_filter = page.locator(".api-filter input")
        local_filter.fill("Message")
        expect(page.locator(".symbols li:visible").first).to_be_visible()
        expect(page.locator(".symbols li:visible small").first).to_be_visible()
        fit(page)
        page.screenshot(path=EVIDENCE / f"{device}-index.png")
        local_filter.fill("missing-declaration-zz")
        expect(page.locator(".symbols li:visible")).to_have_count(0)
        local_filter.clear()
        expect(page.locator(".symbols li:visible").first).to_be_visible()
    # Exercise the largest generated file, including collapsed implementation articles.
    files = Path("build/docs/site/api").rglob("*.html")
    largest = max(files, key=lambda path: path.stat().st_size)
    page.goto(url + str(largest.relative_to("build/docs/site")))
    page.locator("details").evaluate_all("nodes => nodes.forEach(node => node.open = true)")
    fit(page)
    page.close()
    if failures:
        raise ValueError(f"{device}: {failures[:5]}")
    print(f"docs: {device} navigation, search, themes and layout passed")


def main():
    """Bind the disposable HTTP server to a free loopback port inside the container."""
    handler = partial(Handler, directory="build/docs/site")
    with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server, sync_playwright() as driver:
        Thread(target=server.serve_forever, daemon=True).start()
        try:
            browser = driver.chromium.launch()
            for mobile in (False, True):
                inspect(browser, f"http://127.0.0.1:{server.server_port}/", mobile)
            browser.close()
        finally:
            server.shutdown()


if __name__ == "__main__":
    main()
