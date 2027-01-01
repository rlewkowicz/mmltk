use super::*;

/// Local filtering is optional. Every row remains accessible without JavaScript.
const FILTER: &str = r#"<div hidden class="api-filter" data-pagefind-ignore><input type="search" aria-label="Filter this list" placeholder="Filter this list by name or scope"><small role="status"></small></div>"#;

/// Secondary ways to find declarations when their workflow is unknown.
const INDEXES: [(&str, &str); 5] = [
    ("types", "Types"),
    ("functions", "Functions and methods"),
    ("namespaces", "Namespaces"),
    ("internals", "Implementation details"),
    ("files", "Source files"),
];

impl Map {
    /// Expand only the current capability. Keep the sidebar size independent of the corpus.
    pub fn rail(&self, page: &seo::Page<'_>) -> Result<String> {
        let path = page.path();
        let mut html = String::from(r#"<a class="mobile" href="/">Handbook</a>"#);
        for area in &self.areas {
            if let Some(title) = &area.section {
                write!(html, "<h2>{}</h2>", escape(title))?;
            }
            let active = path.starts_with(&format!("api/{}/", area.key));
            let current = if path == area.path() {
                r#" aria-current="location""#
            } else {
                ""
            };
            write!(
                html,
                r#"<a href="{}"{current}>{}</a>"#,
                seo::local(&area.path()),
                escape(&area.title)
            )?;
            if active {
                html.push_str(r#"<div class="topics">"#);
                for (i, topic) in area.topics.iter().enumerate() {
                    let target = area.topic(i);
                    let current = if page.trail.iter().any(|(address, _)| *address == target) {
                        r#" aria-current="location""#
                    } else {
                        ""
                    };
                    write!(
                        html,
                        r#"<a href="{}"{current}>{}</a>"#,
                        seo::local(&target),
                        escape(&topic[0])
                    )?;
                }
                html.push_str("</div>");
            }
        }
        html.push_str("<h2>Browse by</h2>");
        for (key, label) in INDEXES {
            let current = if page
                .trail
                .iter()
                .any(|(address, _)| *address == format!("api/{key}/index.html"))
            {
                r#" aria-current="location""#
            } else {
                ""
            };
            write!(html, r#"<a href="/api/{key}/"{current}>{label}</a>"#)?;
        }
        Ok(html)
    }

    /// Connect workflow guides to their interfaces in the same navigation order.
    pub fn references(&self, key: &str, body: &mut String) -> Result<()> {
        let mut related = self
            .areas
            .iter()
            .filter(|area| area.guide == key)
            .peekable();
        if related.peek().is_some() {
            body.push_str("<h2>API reference</h2><ul>");
            for area in related {
                write!(
                    body,
                    "<li>{}</li>",
                    link(&seo::local(&area.path()), &area.title)
                )?;
            }
            body.push_str("</ul>");
        }
        Ok(())
    }
}

/// Section navigation must point to the same anchors as the visible headings.
pub(super) fn section(body: &mut String, toc: &mut String, title: &str) -> Result<()> {
    let id = slug(title);
    toc.push_str(&contents(&id, title));
    write!(body, r#"<h2 id="{id}">{}</h2>"#, escape(title))?;
    Ok(())
}

impl Catalog<'_> {
    /// Link a diagram node only to an unambiguous declaration, preferring the current capability.
    fn flow(&self, paths: &[Vec<String>], area: Option<usize>) -> Result<(String, Vec<usize>)> {
        let mut dot = String::from(
            r#"strict digraph {
          graph [ranksep=".29",nodesep=".2",pad="0.05",bgcolor="transparent"];
          node [shape=box,style="rounded,filled",fontname="DejaVu Sans",fontsize=13,margin=".16,.09",height=".43"];
          edge [arrowsize=".62",penwidth="1.3"];"#,
        );
        let mut nodes = HashMap::new();
        let mut interfaces = vec![];
        for path in paths {
            let mut previous = None;
            for key in path {
                let id = nodes.len();
                let node = *nodes.entry(key).or_insert(id);
                if node == id {
                    let (label, href) = if let Some(area_key) = key.strip_prefix('@') {
                        let target = self
                            .site
                            .map
                            .areas
                            .iter()
                            .find(|a| a.key == area_key)
                            .ok_or_else(|| format!("Unknown capability {area_key}"))?;
                        (target.title.as_str(), Some(seo::local(&target.path())))
                    } else if let Some(name) = key.strip_prefix('#') {
                        let short = name.rsplit("::").next().unwrap();
                        let candidates = self
                            .names
                            .get(short)
                            .into_iter()
                            .flatten()
                            .copied()
                            .filter(|&j| {
                                self.exposed[j]
                                    && (name == short || self.symbols[j].qualified == name)
                            });
                        let target = catalog::unique(
                            candidates
                                .clone()
                                .filter(|&j| Some(self.topics[j].0) == area),
                        )
                        .or_else(|| catalog::unique(candidates));
                        if let Some(j) = target {
                            interfaces.push(j);
                        }
                        (short, target.map(|j| self.href(j)))
                    } else {
                        (key.as_str(), None)
                    };
                    let caption = if label.len() > 17 {
                        label.replacen(" and ", "\nand ", 1)
                    } else {
                        label.to_owned()
                    };
                    write!(dot, "n{node} [label={}", serde_json::to_string(&caption)?)?;
                    if let Some(url) = href {
                        write!(
                            dot,
                            " URL={} tooltip={}",
                            serde_json::to_string(&url)?,
                            serde_json::to_string(label)?
                        )?;
                    }
                    dot.push_str("];");
                }
                if let Some(prev) = previous {
                    write!(dot, "n{prev} -> n{node};")?;
                }
                previous = Some(node);
            }
        }
        dot.push('}');
        let svg = guide::graph(&dot)?
            .replace("xlink:href", "href")
            .replace("xlink:title", "aria-label");
        Ok((
            format!(
                r#"<figure class="flow" aria-label="Workflow" data-pagefind-ignore>{svg}</figure>"#
            ),
            interfaces,
        ))
    }

    /// Keep short names readable and show the declaring scope when names repeat.
    fn entry(&self, i: usize, names: &HashMap<&str, usize>, qualify: bool) -> String {
        let s = &self.symbols[i];
        let label = if qualify {
            self.label(i)
        } else {
            s.name.clone()
        };
        let mut entry = link(&self.href(i), &label);
        if names[s.name.as_str()] > 1 {
            let owner = s.qualified.rsplit_once("::").map_or("", |pair| pair.0);
            let scope = if owner.is_empty() || owner.contains("anonymous") {
                s.file.as_str()
            } else {
                owner
            };
            let scope = scope
                .strip_prefix("src/frontend/iced/src/")
                .unwrap_or(scope)
                .trim_start_matches("mmltk::")
                .replace(".rs::", "::")
                .trim_end_matches(".rs")
                .replace('/', "::");
            write!(entry, " <small>{}</small>", escape(&scope)).unwrap();
        }
        entry
    }

    /// Count short-name conflicts within a single table or index.
    fn counts(&self, items: &[usize]) -> HashMap<&str, usize> {
        let mut counts = HashMap::new();
        for &i in items {
            *counts.entry(self.symbols[i].name.as_str()).or_default() += 1;
        }
        counts
    }

    /// Render a concise contract table with a single row per overload family.
    pub(super) fn table(&self, body: &mut String, items: &[usize], caption: &str) -> Result<()> {
        write!(
            body,
            r#"<table class="catalog"><thead><tr><th>{}</th><th>Description</th></tr></thead><tbody>"#,
            escape(caption)
        )?;
        let names = self.counts(items);
        for &i in items {
            let s = &self.symbols[i];
            let count = self.families.get(&i).map_or(1, Vec::len);
            write!(body, "<tr><td>{}", self.entry(i, &names, false))?;
            if count > 1 {
                write!(body, " <small>{count} overloads</small>")?;
            }
            write!(body, "</td><td>{}</td></tr>", escape(&s.summary()))?;
        }
        body.push_str("</tbody></table>");
        Ok(())
    }

    /// Build the capability overview, task directories and alternate indexes.
    pub fn directories(&self, pages: &mut Vec<String>) -> Result<()> {
        let map = &self.site.map;
        let overview="MMLTK brings image capture, dataset preparation, model training and inference into one application. Follow a workflow or look up a type or function.";
        let mut body = format!(r#"<h1>API reference</h1><p class="lead">{overview}</p>"#);
        let mut toc = String::new();
        write!(
            body,
            r#"<p class="shortcuts">{} · {} · {}</p>"#,
            link(&seo::local(&guide_path("architecture")), "Architecture"),
            link("/api/types/", "Types"),
            link("/api/functions/", "Functions and methods")
        )?;
        section(&mut body, &mut toc, "Workflow")?;
        body.push_str(&self.flow(&map.overview, None)?.0);
        if !self.examples.is_empty() {
            section(&mut body, &mut toc, "Usage examples")?;
            body.push_str("<ul>");
            for &i in self.examples.keys() {
                let s = &self.symbols[i];
                write!(
                    body,
                    "<li>{} · {}</li>",
                    link(&format!("{}#example", self.href(i)), &self.label(i)),
                    escape(&s.summary())
                )?;
            }
            body.push_str("</ul>");
        }
        for (a, area) in map.areas.iter().enumerate() {
            if let Some(group) = &area.section {
                if a > 0 {
                    body.push_str("</tbody></table>");
                }
                section(&mut body, &mut toc, group)?;
                body.push_str(r#"<table class="catalog"><thead><tr><th>Capability</th><th>What you can do</th></tr></thead><tbody>"#);
            }
            write!(
                body,
                "<tr><td>{}</td><td>{}</td></tr>",
                link(&seo::local(&area.path()), &area.title),
                escape(&area.summary)
            )?;
            self.capability(a, pages)?;
        }
        body.push_str("</tbody></table>");
        section(&mut body, &mut toc, "Indexes")?;
        body.push_str("<ul>");
        for (key, label) in INDEXES {
            write!(body, "<li>{}</li>", link(&format!("/api/{key}/"), label))?;
            if key != "files" {
                self.index(key, label, pages)?;
            }
        }
        body.push_str("</ul>");
        pages.push(self.site.page(
            seo::Page {
                title: seo::API.1,
                summary: overview,
                content: seo::Content::Directory,
                trail: &[seo::API],
            },
            &toc,
            &body,
            "",
        )?);
        Ok(())
    }

    /// Show a workflow's entry points and its narrower capability topics.
    fn capability(&self, a: usize, pages: &mut Vec<String>) -> Result<()> {
        let area = &self.site.map.areas[a];
        let path = area.path();
        let parent = (path.as_str(), area.title.as_str());
        let mut body = format!(
            r#"<h1>{}</h1><p class="lead">{}</p>"#,
            escape(&area.title),
            escape(&area.summary)
        );
        let mut toc = String::new();
        section(&mut body, &mut toc, "Workflow")?;
        let (graph, entries) = self.flow(&area.flow, Some(a))?;
        body.push_str(&graph);
        if !entries.is_empty() {
            section(&mut body, &mut toc, "Entry points")?;
            self.table(&mut body, &entries, "Type")?;
        }
        section(&mut body, &mut toc, "Topics")?;
        body.push_str("<ul>");
        for (t, topic) in area.topics.iter().enumerate() {
            let target = area.topic(t);
            let label = &topic[0];
            let mut items: Vec<_> = self.area_items[a]
                .iter()
                .copied()
                .filter(|&i| self.topics[i] == (a, t) && self.parent[i].is_none())
                .collect();
            items.sort_by_key(|&i| &self.symbols[i].name);
            let mut listing = format!("<h1>{}</h1>", escape(label));
            let mut contents = String::new();
            let total = items.iter().filter(|&&i| self.exposed[i]).count();
            if items.len() > 40 {
                listing.push_str(FILTER);
            }
            write!(body, "<li>{}", link(&seo::local(&target), label))?;
            if total > 0 {
                write!(body, " <small>({total})</small>")?;
            }
            body.push_str("</li>");
            for heading in [
                "Types",
                "Functions",
                "Other declarations",
                "Implementation details",
            ] {
                let group: Vec<_> = items
                    .iter()
                    .copied()
                    .filter(|&i| match heading {
                        "Types" => self.exposed[i] && self.symbols[i].is_type(),
                        "Functions" => self.exposed[i] && self.symbols[i].kind == "function",
                        "Other declarations" => {
                            self.exposed[i]
                                && !self.symbols[i].is_type()
                                && self.symbols[i].kind != "function"
                        }
                        _ => !self.exposed[i],
                    })
                    .collect();
                if group.is_empty() {
                    continue;
                }
                if heading == "Implementation details" {
                    if total > 0 {
                        listing.push_str("<details><summary>Implementation details</summary>");
                    } else {
                        section(&mut listing, &mut contents, heading)?;
                    }
                    self.list(&mut listing, &group)?;
                    if total > 0 {
                        listing.push_str("</details>");
                    }
                } else {
                    section(&mut listing, &mut contents, heading)?;
                    self.table(&mut listing, &group, "Name")?;
                }
            }
            if items.is_empty() {
                listing.push_str("<ul>");
                for (&file, indices) in &self.files {
                    if self.topics[indices[0]] == (a, t) {
                        write!(
                            listing,
                            "<li>{}</li>",
                            link(&seo::local(&reference_path(file)), file)
                        )?;
                    }
                }
                listing.push_str("</ul>");
            }
            let summary = format!("{} interfaces for {}. {}", label, area.title, area.summary);
            pages.push(self.site.page(
                seo::Page {
                    title: &format!("{label} · {}", area.title),
                    summary: &summary,
                    content: seo::Content::Directory,
                    trail: &[seo::API, parent, (&target, label)],
                },
                &contents,
                &listing,
                &self.guide(a),
            )?);
        }
        body.push_str("</ul>");
        pages.push(self.site.page(
            seo::Page {
                title: &area.title,
                summary: &area.summary,
                content: seo::Content::Directory,
                trail: &[seo::API, parent],
            },
            &toc,
            &body,
            &self.guide(a),
        )?);
        Ok(())
    }

    /// Return to the handbook for the surrounding workflow.
    pub(super) fn guide(&self, a: usize) -> String {
        let key = &self.site.map.areas[a].guide;
        let caption = self
            .site
            .groups
            .iter()
            .flat_map(|group| &group.1)
            .find(|item| item.0 == *key)
            .expect("API guide absent from navigation");
        link(
            &seo::local(&guide_path(key)),
            &format!("Handbook · {}", caption.1),
        )
    }

    /// A compact alphabetical list for broad secondary indexes.
    fn list(&self, body: &mut String, items: &[usize]) -> Result<()> {
        body.push_str(r#"<ul class="symbols" data-pagefind-ignore>"#);
        let names = self.counts(items);
        for &i in items {
            write!(body, "<li>{}</li>", self.entry(i, &names, true))?;
        }
        body.push_str("</ul>");
        Ok(())
    }

    /// Split large indexes by capability and keep names grouped by namespace where requested.
    fn index(&self, key: &str, title: &str, pages: &mut Vec<String>) -> Result<()> {
        let path = format!("api/{key}/index.html");
        let mut body = format!("<h1>{title}</h1><ul>");
        for (a, area) in self.site.map.areas.iter().enumerate() {
            let mut groups = BTreeMap::<&str, Vec<usize>>::new();
            for &i in &self.area_items[a] {
                let s = &self.symbols[i];
                let group = match key {
                    "types" if self.exposed[i] && s.is_type() => "",
                    "functions" if self.exposed[i] && s.kind == "function" => "",
                    "internals" if !self.exposed[i] => "",
                    "namespaces"
                        if self.exposed[i]
                            && self.parent[i].is_none()
                            && matches!(s.language.as_str(), "C++" | "CUDA") =>
                    {
                        s.qualified.rsplit_once("::").map_or("Global", |p| p.0)
                    }
                    _ => continue,
                };
                groups.entry(group).or_default().push(i);
            }
            if groups.is_empty() {
                continue;
            }
            let target = format!("api/{key}/{}/index.html", area.key);
            let caption = format!("{title} · {}", area.title);
            write!(body, "<li>{}</li>", link(&seo::local(&target), &area.title))?;
            let mut listing = format!("<h1>{}</h1>", escape(&caption));
            if groups.values().map(Vec::len).sum::<usize>() > 40 {
                listing.push_str(FILTER);
            }
            for (group, mut items) in groups {
                if !group.is_empty() {
                    write!(listing, "<h2>{}</h2>", escape(group))?;
                }
                items.sort_by_cached_key(|&i| self.label(i).to_lowercase());
                self.list(&mut listing, &items)?;
            }
            pages.push(self.site.page(
                seo::Page {
                    title: &caption,
                    summary: &area.summary,
                    content: seo::Content::Directory,
                    trail: &[seo::API, (&path, title), (&target, &area.title)],
                },
                "",
                &listing,
                &self.guide(a),
            )?);
        }
        body.push_str("</ul>");
        pages.push(self.site.page(
            seo::Page {
                title,
                summary: &format!("Browse MMLTK {} by capability.", title.to_lowercase()),
                content: seo::Content::Directory,
                trail: &[seo::API, (&path, title)],
            },
            "",
            &body,
            "",
        )?);
        Ok(())
    }
}
