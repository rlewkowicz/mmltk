/// Declaration ingestion, resolution and rendering for the API reference.
mod api;
/// Produce responsive images and the web font from the original assets.
mod assets;
/// Markdown, syntax and diagram rendering for the handbook.
mod guide;
/// Canonical addresses, page semantics and crawler discovery files.
mod seo;

use serde::Deserialize;
use std::fmt::Write;
use std::fs;
use std::path::Path;

/// Propagate file, parser and rendering failures through the build command.
type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;
/// Disposable site tree, separate from any published checkout.
const SITE: &str = "build/docs/site";
/// Application repository for declaration and Markdown source links.
const SOURCE: &str = "https://github.com/rlewkowicz/mmltk";
/// Public web container shared by the release loader and homepage verification fallback.
const TAG_MANAGER: &str = "GTM-NSSFT7WQ";

/// Escape text for HTML element bodies and quoted attributes.
fn escape(text: &str) -> String {
    text.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
}

/// Link to the main branch, distinguishing files and directories.
fn source_url(path: &str) -> String {
    let repo_path = path.split('#').next().unwrap();
    let view = if Path::new(repo_path).is_dir() {
        "tree"
    } else {
        "blob"
    };
    format!("{SOURCE}/{view}/main/{path}")
}

/// Navigation group and its ordered guide keys, captions and search summaries.
#[derive(Deserialize)]
struct Group(
    /// Section title shown above the corresponding sidebar links.
    String,
    /// Ordered triples of guide key, link label and page description.
    Vec<(String, String, String)>,
);

/// Shared rendering configuration for guides and API reference pages.
struct Site {
    /// All handbook sections in reading order.
    groups: Vec<Group>,
    /// Workflow navigation shared with links from the handbook.
    map: api::Map,
    /// Label empty or deliberately partial reference builds on every page.
    preview: bool,
}

/// The introduction owns the root while other guides retain their source stems.
fn guide_path(key: &str) -> String {
    if key == "index" {
        seo::HOME.0.into()
    } else {
        format!("docs/{key}.html")
    }
}

/// Keep link text separate from its destination, including source paths.
fn link(url: &str, title: &str) -> String {
    format!(r#"<a href="{}">{}</a>"#, escape(url), escape(title))
}

/// Local jump to an indexed heading or API declaration.
fn contents(id: &str, name: &str) -> String {
    link(&format!("#{id}"), name)
}

/// Render a common shell around each independent document.
impl Site {
    /// Mark the current navigation entry and return the canonical URL only
    /// after the complete page is available for discovery.
    fn page(&self, page: seo::Page<'_>, toc: &str, body: &str, footer: &str) -> Result<String> {
        let path = page.path();
        if page.title.trim().is_empty() || page.summary.trim().is_empty() {
            return Err(format!("{path} needs a title and summary").into());
        }
        let api = path.starts_with("api/");
        let mut rail = String::new();
        if api {
            rail = self.map.rail(&page)?;
        } else {
            for Group(group, links) in &self.groups {
                write!(rail, "<h2>{}</h2>", escape(group))?;
                for (key, label, _) in links {
                    let guide = guide_path(key);
                    let current = if path == guide {
                        r#" aria-current="page""#
                    } else {
                        ""
                    };
                    write!(
                        rail,
                        r#"<a href="{}"{current}>{}</a>"#,
                        seo::local(&guide),
                        escape(label)
                    )?;
                }
            }
        }
        let active = r#" aria-current="location""#;
        let home = path == seo::HOME.0;
        let canonical = seo::canonical(path);
        let image = seo::canonical(if home {
            "docs/screenshots/live.webp"
        } else {
            "assets/mmltk.png"
        });
        let title = page.browser_title(self.preview);
        let tag_loader = if self.preview {
            String::new()
        } else {
            format!(
                r#"<script async src="https://www.googletagmanager.com/gtm.js?id={TAG_MANAGER}"></script>
<script>
  window.dataLayer = window.dataLayer || [];
  function gtag(){{dataLayer.push(arguments);}}
  gtag('js', new Date());
</script>"#
            )
        };
        // Search Console looks for this iframe immediately after the opening body tag.
        let tag_fallback = if home && !self.preview {
            format!(
                r#"<noscript><iframe src="https://www.googletagmanager.com/ns.html?id={TAG_MANAGER}" height="0" width="0" style="display:none;visibility:hidden"></iframe></noscript>"#
            )
        } else {
            String::new()
        };
        // Expand the template once. Source text can contain literal template
        // delimiters and must never be interpreted as additional fields.
        let html = format!(
            include_str!("../../../../website/templates/page.html"),
            search_verification = if home && !self.preview {
                r#"
<meta name="google-site-verification" content="dq-aeL7j2UMYZ1Te4sO16pzMjV1SllKJnIJsO0zP87M" />"#
            } else {
                ""
            },
            tag_loader = tag_loader,
            tag_fallback = tag_fallback,
            title = escape(&title),
            description = escape(page.summary),
            canonical = canonical,
            robots = if self.preview {
                "noindex, nofollow"
            } else {
                "index, follow, max-image-preview:large"
            },
            og_type = if home || matches!(page.content, seo::Content::Directory) {
                "website"
            } else {
                "article"
            },
            image = image,
            image_alt = if home {
                "MMLTK Live highlighting people and bags in a group photo"
            } else {
                "MMLTK logo"
            },
            card = if home {
                "summary_large_image"
            } else {
                "summary"
            },
            structured = page.structured_data(&canonical, &title, &image)?,
            source = SOURCE,
            home_url = seo::local(seo::HOME.0),
            api_url = seo::local(seo::API.0),
            guides = if api { "" } else { active },
            api = if api { active } else { "" },
            api_home = if path == seo::API.0 { active } else { "" },
            preview = if self.preview { " · Preview" } else { "" },
            rail = rail,
            section = if api { "API reference" } else { "Handbook" },
            breadcrumbs = page.breadcrumbs(),
            contents = toc,
            footer = footer,
            body = body,
        );
        let dest = Path::new(SITE).join(path);
        fs::create_dir_all(dest.parent().unwrap())?;
        fs::write(dest, html)?;
        Ok(canonical)
    }
}

/// Rasterize the navigation mark once per size for GitHub and the legacy browser icon.
fn icons(root: &Path) -> Result<()> {
    let svg = fs::read(root.join("assets/mark.svg"))?;
    let tree = resvg::usvg::Tree::from_data(&svg, &Default::default())?;
    let render = |size: u32| -> Result<Vec<u8>> {
        let mut pixels = resvg::tiny_skia::Pixmap::new(size, size).ok_or("invalid icon size")?;
        let scale = size as f32 / tree.size().width();
        let transform = resvg::tiny_skia::Transform::from_scale(scale, scale);
        resvg::render(&tree, transform, &mut pixels.as_mut());
        Ok(pixels.encode_png()?)
    };
    fs::write(root.join("assets/mmltk.png"), render(512)?)?;
    let sizes = [16u8, 32, 48, 64];
    // ICONDIR followed by one 16-byte directory entry for each embedded PNG.
    let mut directory = vec![0, 0, 1, 0, sizes.len() as u8, 0];
    let mut images = Vec::new();
    for size in sizes {
        let image = render(size.into())?;
        let offset = 6 + sizes.len() * 16 + images.len();
        directory.extend([size, size, 0, 0, 1, 0, 32, 0]);
        directory.extend(u32::try_from(image.len())?.to_le_bytes());
        directory.extend(u32::try_from(offset)?.to_le_bytes());
        images.extend(image);
    }
    directory.extend(images);
    fs::write(root.join("favicon.ico"), directory)?;
    Ok(())
}

/// Rebuild from the checkout and normalized stream without touching publication.
fn main() -> Result<()> {
    let groups = serde_json::from_str(&fs::read_to_string("website/navigation.json")?)?;
    let symbols = api::read()?;
    let site = Site {
        groups,
        map: serde_json::from_str(&fs::read_to_string("website/api.json")?)?,
        preview: symbols.is_empty() || std::env::var_os("MMLTK_DOCS_PREVIEW").is_some(),
    };
    let root = Path::new(SITE);
    if root.exists() {
        fs::remove_dir_all(root)?;
    }
    for dir in ["assets", "docs/screenshots"] {
        fs::create_dir_all(root.join(dir))?;
    }
    for name in ["site.css", "site.js", "mark.svg"] {
        assets::stage(
            &Path::new("website/assets").join(name),
            &root.join("assets").join(name),
        )?;
    }
    let fonts = Path::new("third_party/iced-fluent-theme/assets/font");
    for (file, dest) in [
        ("Inter-VariableFont_opsz,wght.ttf", "inter.ttf"),
        ("LICENSE.txt", "inter-license.txt"),
    ] {
        assets::stage(&fonts.join(file), &root.join("assets").join(dest))?;
    }
    icons(root)?;
    fs::write(root.join(".nojekyll"), "")?;
    // Resolve handbook links only against reference pages written in this build.
    let mut pages = api::render(&site, &symbols)?;
    pages.extend(guide::render(&site)?);
    assets::optimize(root)?;
    seo::discovery(root, site.preview, pages)
}
