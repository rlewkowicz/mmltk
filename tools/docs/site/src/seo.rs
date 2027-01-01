use super::*;
use serde_json::json;

/// Public origin of both the handbook and the source reference.
const ROOT: &str = "https://mmltk.github.io/";
/// Physical landing page and its label at the root of every breadcrumb.
pub const HOME: (&str, &str) = ("index.html", "Handbook");
/// Shared destination and caption for every API breadcrumb.
pub const API: (&str, &str) = ("api/index.html", "API reference");

/// Distinguish authored articles, the source directory and individual reference pages.
pub enum Content<'a> {
    /// A handbook guide belongs to one navigation section.
    Guide(
        /// Navigation section used as the topic of the article.
        &'a str,
    ),
    /// A directory lists subsystems or source files.
    Directory,
    /// A reference describes a type, a callable family or the declarations in one source file.
    Reference,
}

/// Shared inputs for the browser title, search snippet and structured data.
pub struct Page<'a> {
    /// Document subject, including the full repository path for source files.
    pub title: &'a str,
    /// Human-readable summary of the actual contents of this page.
    pub summary: &'a str,
    /// Select the matching article schema, or a collection for a directory.
    pub content: Content<'a>,
    /// Local paths and captions below the handbook root. The last pair is this page.
    pub trail: &'a [(&'a str, &'a str)],
}

/// Map a physical file to a root-relative public URL. Encode only the file
/// path so a declaration's generated fragment remains a separate target.
pub fn local(target: &str) -> String {
    let mut url = String::with_capacity(target.len() + 1);
    url.push('/');
    let (path, fragment) = target.split_at(target.find('#').unwrap_or(target.len()));
    let path = match path {
        "index.html" => "",
        _ if path.ends_with("/index.html") => &path[..path.len() - "index.html".len()],
        _ => path,
    };
    for byte in path.bytes() {
        if byte.is_ascii_alphanumeric() || b"-._~/".contains(&byte) {
            url.push(char::from(byte));
        } else {
            write!(url, "%{byte:02X}").unwrap();
        }
    }
    url.push_str(fragment);
    url
}

/// Metadata and the sitemap advertise exactly the same paths as navigation.
pub fn canonical(path: &str) -> String {
    format!("{}{}", ROOT.trim_end_matches('/'), local(path))
}

/// Build a single hierarchy for the browser and search crawlers.
impl Page<'_> {
    /// Render the document where its last breadcrumb points.
    pub fn path(&self) -> &str {
        self.trail.last().expect("page without a destination").0
    }

    /// Distinguish API references from handbook articles and label local previews.
    pub fn browser_title(&self, preview: bool) -> String {
        let mut title = match self.path() {
            "index.html" => "MMLTK · Computer vision training and live inference".into(),
            path if path.starts_with("api/") && path != API.0 => {
                format!("{} · MMLTK API", self.title)
            }
            _ => format!("{} · MMLTK", self.title),
        };
        if preview {
            title.push_str(" · Preview");
        }
        title
    }

    /// Use only real pages as breadcrumb parents. Sidebar headings have no URLs.
    pub fn breadcrumbs(&self) -> String {
        let mut html = link(&local(HOME.0), HOME.1);
        for (path, caption) in self.trail {
            html.push_str(" / ");
            if *path == self.path() {
                html.push_str(&escape(caption));
            } else {
                html.push_str(&link(&local(path), caption));
            }
        }
        html
    }

    /// Connect the named project, publisher, source tree and individual page
    /// without inferring authors, release versions or dates from checkout state.
    pub fn structured_data(&self, url: &str, title: &str, image: &str) -> Result<String> {
        let organization = format!("{ROOT}#organization");
        let website = format!("{ROOT}#website");
        let source = format!("{ROOT}#source");
        let mut graph = vec![
            json!({
                "@type": "Organization", "@id": organization,
                "name": "MMLTK", "url": ROOT, "logo": format!("{ROOT}assets/mmltk.png")
            }),
            json!({
                "@type": "WebSite", "@id": website, "url": ROOT,
                "name": "MMLTK", "alternateName": "Multi Model Loader Toolkit",
                "publisher": {"@id": organization}, "inLanguage": "en"
            }),
            json!({
                "@type": "SoftwareSourceCode", "@id": source,
                "name": "Multi Model Loader Toolkit", "alternateName": "MMLTK",
                "codeRepository": SOURCE, "programmingLanguage": ["C++", "CUDA", "Rust"],
                "runtimePlatform": "Linux", "license": source_url("LICENSE")
            }),
        ];
        let directory = matches!(self.content, Content::Directory);
        let mut page = json!({
            "@type": if directory { "CollectionPage" } else { "WebPage" },
            "@id": url, "url": url, "name": title, "description": self.summary,
            "inLanguage": "en", "isPartOf": {"@id": website}, "about": {"@id": source}
        });
        let article = format!("{url}#article");
        let trail = format!("{url}#breadcrumbs");
        if !directory {
            page["mainEntity"] = json!({"@id": article});
        }
        if url != ROOT {
            page["breadcrumb"] = json!({"@id": trail});
        }
        graph.push(page);
        if !directory {
            let mut document = json!({
                "@id": article, "url": url, "headline": self.title,
                "description": self.summary, "inLanguage": "en",
                "mainEntityOfPage": {"@id": url}, "publisher": {"@id": organization},
                "about": {"@id": source}
            });
            if let Content::Guide(section) = self.content {
                document["@type"] = json!("TechArticle");
                document["articleSection"] = json!(section);
            } else {
                document["@type"] = json!("APIReference");
            }
            if url == ROOT {
                document["image"] = json!(image);
            }
            graph.push(document);
        }
        if url != ROOT {
            let items: Vec<_> = std::iter::once(HOME)
                .chain(self.trail.iter().copied())
                .enumerate()
                .map(|(i, (path, label))| json!({
                    "@type": "ListItem", "position": i + 1, "name": label, "item": canonical(path)
                }))
                .collect();
            graph.push(json!({
                "@type": "BreadcrumbList", "@id": trail, "itemListElement": items
            }));
        }
        let data = json!({"@context": "https://schema.org", "@graph": graph});
        // HTML's script tokenizer sees closing tags even inside JSON strings.
        Ok(serde_json::to_string(&data)?.replace('<', "\\u003c"))
    }
}

/// Only publish URLs of successfully written documents. Crawlers must be able
/// to fetch a preview document to see its noindex directive.
pub fn discovery(root: &Path, preview: bool, mut urls: Vec<String>) -> Result<()> {
    let mut robots = String::from("User-agent: *\nAllow: /\n");
    if !preview {
        // Google fetches the original ownership proof by name outside the page hierarchy.
        let verification = "google96c7e116b50ecb06.html";
        assets::stage(
            &Path::new("website").join(verification),
            &root.join(verification),
        )?;
        urls.sort_unstable();
        if urls.windows(2).any(|pair| pair[0] == pair[1]) {
            return Err("Duplicate canonical URL".into());
        }
        let mut xml = String::from(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<urlset xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\">\n",
        );
        for url in urls {
            writeln!(xml, "  <url><loc>{}</loc></url>", escape(&url))?;
        }
        xml.push_str("</urlset>\n");
        fs::write(root.join("sitemap.xml"), xml)?;
        writeln!(robots, "Sitemap: {ROOT}sitemap.xml")?;
    }
    fs::write(root.join("robots.txt"), robots)?;
    Ok(())
}
