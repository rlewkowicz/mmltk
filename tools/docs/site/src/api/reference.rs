use super::*;
use directory::section;

/// Browser line breaks should follow the scope operator on narrow screens.
fn scoped(name: &str) -> String {
    escape(name).replace("::", "::<wbr>")
}

/// Locate real call sites by unique source lines so edits cannot silently shift an example.
pub(super) fn example(qualified: &str) -> Result<Option<(String, String)>> {
    let (file, first, last) = match qualified {
        "mmltk::backend::data::DatasetLoader::next_batch" => (
            "src/backend/data/tests/roundtrip.test.cpp",
            "Batch training_batch{};",
            "CHECK(training_images == source.header().num_images);",
        ),
        "mmltk::controller::ModelSystem::Select" => (
            "src/controller/subsystems/system/tests/application_data_test_support.h",
            "const auto admitted = model_.Select({.workflow = workflow});",
            "CHECK(accepted.selection.artifact == expected->artifact);",
        ),
        "mmltk::controller::TrainingSystem::Start" => (
            "src/controller/subsystems/system/tests/application_data_compute_systems.test.cpp",
            "static_cast<void>(training.Start({}));",
            "const auto snapshot = settled.get_future().get();",
        ),
        "mmltk::controller::LiveSystem::Start" => (
            "src/controller/subsystems/live/tests/live_system.test.cpp",
            "REQUIRE(live.Start({.source = LiveSource::VideoDevice, .extent = extent}).running);",
            "REQUIRE(live.Start({.source = LiveSource::VideoDevice, .extent = extent}).running);",
        ),
        _ => return Ok(None),
    };
    let source = fs::read_to_string(file)?;
    let lines: Vec<_> = source.lines().collect();
    let find = |needle: &str| {
        catalog::unique((0..lines.len()).filter(|&i| lines[i].trim() == needle))
            .ok_or_else(|| format!("Cannot identify {qualified} example in {file}"))
    };
    let start = find(first)?;
    let end = find(last)?;
    let snippet = lines.get(start..=end).ok_or("Reversed example markers")?;
    let indent = &lines[start][..lines[start].len() - first.len()];
    let code = snippet
        .iter()
        .map(|line| line.strip_prefix(indent).unwrap_or(line))
        .collect::<Vec<_>>()
        .join("\n");
    Ok(Some((
        code,
        format!("{}#L{}-L{}", source_url(file), start + 1, end + 1),
    )))
}

impl Catalog<'_> {
    /// Include the enclosing type to distinguish similarly named methods and nested types.
    pub(super) fn label(&self, i: usize) -> String {
        let s = &self.symbols[i];
        self.parent[i].map_or_else(
            || s.name.clone(),
            |p| format!("{}::{}", self.symbols[p].name, s.name),
        )
    }

    /// Match explicitly named sibling operations without linking ordinary prose words.
    fn operation(&self, i: usize, word: &str) -> Option<usize> {
        if !word.contains('_') && !word.chars().skip(1).any(char::is_uppercase) {
            return None;
        }
        let parent = self.parent[i]?;
        catalog::unique(self.members[parent].iter().copied().filter(|&j| {
            self.symbols[j].name == word
                && self.symbols[j].kind == "function"
                && self.paths[j] != self.paths[i]
                && self.families.contains_key(&j)
        }))
    }

    /// Preserve source spelling and only link names that resolve unambiguously.
    fn tokens(&self, i: usize, text: &str, code: bool) -> String {
        let mut html = String::new();
        let mut rest = text;
        while !rest.is_empty() {
            let end = rest
                .find(|c: char| !(c.is_alphanumeric() || c == '_' || c == ':'))
                .unwrap_or(rest.len());
            if end == 0 {
                let c = rest.chars().next().unwrap();
                match c {
                    '<' => html.push_str("&lt;"),
                    '>' => html.push_str("&gt;"),
                    '&' => html.push_str("&amp;"),
                    _ => html.push(c),
                }
                rest = &rest[c.len_utf8()..];
                continue;
            }
            let token = &rest[..end];
            let word = token.trim_matches(':');
            if code
                && matches!(
                    word,
                    "const"
                        | "static"
                        | "void"
                        | "int"
                        | "bool"
                        | "class"
                        | "struct"
                        | "enum"
                        | "auto"
                        | "pub"
                        | "fn"
                        | "mut"
                        | "impl"
                        | "async"
                        | "virtual"
                        | "explicit"
                        | "noexcept"
                        | "override"
                        | "final"
                        | "template"
                        | "typename"
                )
            {
                write!(html, r#"<span class="keyword">{token}</span>"#).unwrap();
            } else if let Some(j) = self.operation(i, word).or_else(|| {
                if code {
                    self.resolve(i, word).filter(|&j| j != i)
                } else {
                    None
                }
            }) {
                html.push_str(&link(&self.href(j), token));
            } else {
                html.push_str(token);
            }
            rest = &rest[end..];
        }
        html
    }

    /// Emit one independently verifiable article per declaration, even inside a collapsed group.
    fn article(&self, body: &mut String, i: usize) -> Result<()> {
        let s = &self.symbols[i];
        let id = self.urls[s.id.as_str()].split_once('#').unwrap().1;
        write!(
            body,
            r##"<article id="{id}" data-symbol-id="{}"><h2><a href="#{id}">{}</a></h2>"##,
            escape(&s.id),
            scoped(&s.qualified)
        )?;
        if !s.brief.is_empty() {
            write!(
                body,
                r#"<p class="brief">{}</p>"#,
                self.tokens(i, &s.brief, false)
            )?;
        }
        write!(
            body,
            r#"<pre class="signature"><code>{}</code></pre>"#,
            self.tokens(i, &s.signature, true)
        )?;
        if !s.description.is_empty() && s.description != s.brief {
            write!(
                body,
                r#"<p class="description">{}</p>"#,
                self.tokens(i, &s.description, false)
            )?;
        }
        if !s.bases.is_empty() {
            body.push_str("<h3>Base types</h3><ul>");
            for base in &s.bases {
                write!(body, "<li><code>{}</code></li>", self.tokens(i, base, true))?;
            }
            body.push_str("</ul>");
        }
        if !s.formals.is_empty() || !s.params.is_empty() {
            body.push_str("<h3>Parameters</h3><dl>");
            for arg in &s.formals {
                write!(
                    body,
                    r#"<dt data-argument="{}"><code>{}</code></dt>"#,
                    escape(&arg.name),
                    self.tokens(i, &arg.syntax, true)
                )?;
                if let Some(param) = s.params.iter().find(|param| param.name == arg.name) {
                    write!(body, "<dd>{}</dd>", escape(&param.description))?;
                }
            }
            for param in s
                .params
                .iter()
                .filter(|param| !s.formals.iter().any(|a| a.name == param.name))
            {
                write!(
                    body,
                    "<dt><code>{}</code></dt><dd>{}</dd>",
                    escape(&param.name),
                    escape(&param.description)
                )?;
            }
            body.push_str("</dl>");
        }
        if !s.returns.is_empty() || !matches!(s.result_type.as_str(), "" | "void" | "()") {
            body.push_str("<h3>Returns</h3>");
            if !s.result_type.is_empty() {
                write!(
                    body,
                    r#"<code class="result">{}</code>"#,
                    self.tokens(i, &s.result_type, true)
                )?;
            }
            if !s.returns.is_empty() {
                write!(body, "<p>{}</p>", escape(&s.returns))?;
            }
        }
        if !s.links.is_empty() {
            let heading = if s.language == "Rust" && s.kind == "use" {
                "Original declaration"
            } else if s.id.starts_with("native-") && s.kind == "function" {
                "Registered type and macro"
            } else {
                "See also"
            };
            write!(body, "<h3>{heading}</h3><ul>")?;
            for key in &s.links {
                let &j = self
                    .ids
                    .get(key.as_str())
                    .ok_or_else(|| format!("Unknown symbol {key}"))?;
                write!(
                    body,
                    "<li>{}</li>",
                    link(&seo::local(&self.urls[key.as_str()]), &self.symbols[j].name)
                )?;
            }
            body.push_str("</ul>");
        }
        let location = format!("{}:{}", s.file, s.line);
        write!(
            body,
            r#"<p class="meta" data-pagefind-ignore>{} · {} · {} · {}</p>"#,
            escape(&s.language),
            escape(&s.kind),
            if s.access == "internal" && s.interface == Some(true) {
                "shared interface".into()
            } else {
                escape(&s.access)
            },
            link(&format!("{}#L{}", source_url(&s.file), s.line), &location)
        )?;
        if let Some(origin) = s.origins.iter().find(|o| o.definition && o.file != s.file) {
            write!(
                body,
                "<small>Implementation · {}</small>",
                link(
                    &format!("{}#L{}", source_url(&origin.file), origin.line),
                    &format!("{}:{}", origin.file, origin.line)
                )
            )?;
        }
        body.push_str("</article>");
        Ok(())
    }

    /// Group accessible members by role and put private state in its own disclosure.
    fn member_sections(&self, i: usize, body: &mut String, toc: &mut String) -> Result<()> {
        let mut groups = BTreeMap::new();
        let owner = &self.symbols[i];
        for &j in &self.members[i] {
            let s = &self.symbols[j];
            if self.paths[j] != self.paths[i] && !self.families.contains_key(&j) {
                continue;
            }
            let group = if self.exposed[i] && !self.exposed[j]
                || matches!(s.access.as_str(), "private" | "protected")
            {
                (6, "Implementation details")
            } else if s.is_type() {
                (0, "Nested types")
            } else if s.kind == "function" && (s.name == owner.name || s.name.starts_with('~')) {
                (1, "Construction and destruction")
            } else if s.kind == "function" {
                (2, "Methods")
            } else if s.category() == "value" {
                (3, "Values")
            } else if s.category() == "field" {
                (4, "Fields")
            } else {
                (5, "Other members")
            };
            groups.entry(group).or_insert_with(Vec::new).push(j);
        }
        for ((rank, heading), mut items) in groups {
            items.sort_by_key(|&j| self.symbols[j].line);
            section(body, toc, heading)?;
            if rank == 6 {
                write!(
                    body,
                    "<details><summary>Show {} members</summary>",
                    items.len()
                )?;
            }
            let (pages, inline): (Vec<_>, Vec<_>) = items
                .into_iter()
                .partition(|&j| self.paths[j] != self.paths[i]);
            if !pages.is_empty() {
                self.table(body, &pages, "Name")?;
            }
            for j in inline {
                self.inline(body, j)?;
            }
            if rank == 6 {
                body.push_str("</details>");
            }
        }
        Ok(())
    }

    /// Keep a compact, readable member list with the full source contract one click away.
    fn inline(&self, body: &mut String, j: usize) -> Result<()> {
        let s = &self.symbols[j];
        write!(
            body,
            r#"<details class="member"><summary><code>{}</code> {}</summary>"#,
            escape(&s.name),
            escape(&s.summary())
        )?;
        self.article(body, j)?;
        if s.kind == "variant" && !self.members[j].is_empty() {
            body.push_str("<h3>Payload</h3>");
            for &field in &self.members[j] {
                self.inline(body, field)?;
            }
        }
        body.push_str("</details>");
        Ok(())
    }

    /// Render a type or callable family with its topic and receiver in the breadcrumb trail.
    pub fn references(&self, pages: &mut Vec<String>) -> Result<()> {
        let mut titles = HashSet::new();
        for (&i, family) in &self.families {
            let s = &self.symbols[i];
            let (a, t) = self.topics[i];
            let area = &self.site.map.areas[a];
            let topic = area.topic(t);
            let path = area.path();
            let mut trail = vec![seo::API, (&path, &area.title), (&topic, &area.topics[t][0])];
            if let Some(p) = self.parent[i] {
                trail.push((&self.paths[p], &self.symbols[p].name));
            }
            trail.push((&self.paths[i], &s.name));
            let label = self.label(i);
            let mut title = format!("{} · {} · {}", label, s.category(), area.title);
            if !titles.insert(title.clone()) {
                title = format!("{} · {} · {}", s.qualified, s.category(), s.file);
                if !titles.insert(title.clone()) {
                    write!(title, " · {}", s.line)?;
                }
            }
            let mut body = format!(
                r#"<h1 data-pagefind-meta="title" data-pagefind-weight="10">{}</h1><div class="kind" data-pagefind-meta="kind">{} · {} · {}{}</div>"#,
                scoped(&label),
                escape(&s.language),
                if s.kind == "function" && self.parent[i].is_some() {
                    "method"
                } else {
                    s.category()
                },
                escape(&area.title),
                if self.exposed[i] {
                    ""
                } else {
                    " · Implementation detail"
                }
            );
            let mut toc = String::new();
            if family.len() > 1 {
                section(&mut body, &mut toc, "Overloads")?;
                body.push_str(r#"<ol class="overloads">"#);
                for &j in family {
                    let peer = &self.symbols[j];
                    let id = self.urls[peer.id.as_str()].split_once('#').unwrap().1;
                    write!(
                        body,
                        "<li><code>{}</code></li>",
                        contents(id, &peer.signature)
                    )?;
                }
                body.push_str("</ol>");
            }
            for (pos, &j) in family.iter().enumerate() {
                let id = self.urls[self.symbols[j].id.as_str()]
                    .split_once('#')
                    .unwrap()
                    .1;
                if family.len() > 1 {
                    toc.push_str(&format!(
                        "<small>{}</small>",
                        contents(id, &format!("Overload {}", pos + 1))
                    ));
                } else {
                    toc.push_str(&contents(id, "Declaration"));
                }
                self.article(&mut body, j)?;
            }
            self.member_sections(i, &mut body, &mut toc)?;
            if let Some((code, url)) = self.examples.get(&i) {
                section(&mut body, &mut toc, "Example")?;
                write!(
                    body,
                    "<pre><code>{}</code></pre>{}",
                    self.tokens(i, code, true),
                    link(url, "View test on GitHub")
                )?;
            }
            section(&mut body, &mut toc, "See also")?;
            body.push_str("<ul>");
            if let Some(p) = self.parent[i] {
                write!(
                    body,
                    "<li>{}</li>",
                    link(&self.href(p), &self.symbols[p].name)
                )?;
            }
            write!(
                body,
                "<li>{}</li><li>{}</li></ul>",
                self.guide(a),
                link(&seo::local(&reference_path(&s.file)), &s.file)
            )?;
            pages.push(self.site.page(
                seo::Page {
                    title: &title,
                    summary: &s.summary(),
                    content: seo::Content::Reference,
                    trail: &trail,
                },
                &toc,
                &body,
                "",
            )?);
        }
        self.source_pages(pages)
    }

    /// Keep old file and fragment addresses reachable without repeating canonical articles.
    fn source_pages(&self, pages: &mut Vec<String>) -> Result<()> {
        let files = ("api/files/index.html", "Source files");
        let mut groups = BTreeMap::<String, Vec<&str>>::new();
        for &file in self.files.keys() {
            groups.entry(subsystem(file)).or_default().push(file);
        }
        let mut index = String::from("<h1>Source files</h1><ul>");
        for (group, paths) in groups {
            let (path, label) = if group.is_empty() {
                ("api/groups/index.html".to_owned(), "Repository")
            } else {
                (format!("api/groups/{group}/index.html"), group.as_str())
            };
            let directory = (path.as_str(), label);
            write!(index, "<li>{}</li>", link(&seo::local(&path), label))?;
            let mut listing = format!("<h1>{}</h1><ul>", escape(label));
            for file in paths {
                let page = reference_path(file);
                write!(listing, "<li>{}</li>", link(&seo::local(&page), file))?;
                let name = file.rsplit('/').next().unwrap();
                let mut body = format!("<h1>{}</h1>", escape(name));
                let mut entries = self.files[file].clone();
                entries.sort_by_key(|&i| self.symbols[i].line);
                let mut legacy = HashSet::new();
                for i in entries {
                    let s = &self.symbols[i];
                    let id = anchor(&s.id);
                    if !legacy.insert(id.clone()) {
                        return Err(format!("Duplicate fragment in {file}").into());
                    }
                    if self.paths[i] == page {
                        write!(body, r#"<span id="{id}"></span>"#)?;
                        self.inline(&mut body, i)?;
                    } else {
                        write!(
                            body,
                            r#"<div class="source-entry" id="{id}" data-pagefind-ignore>{} <small>· {} · line {}</small></div>"#,
                            link(&seo::local(&self.urls[s.id.as_str()]), &s.qualified),
                            s.category(),
                            s.line
                        )?;
                    }
                }
                pages.push(self.site.page(
                    seo::Page {
                        title: file,
                        summary: &format!("Declarations and implementations in {file}."),
                        content: seo::Content::Reference,
                        trail: &[seo::API, files, directory, (&page, name)],
                    },
                    "",
                    &body,
                    &link(&source_url(file), "View file on GitHub"),
                )?);
            }
            listing.push_str("</ul>");
            pages.push(self.site.page(
                seo::Page {
                    title: label,
                    summary: &format!("MMLTK files in {label}."),
                    content: seo::Content::Directory,
                    trail: &[seo::API, files, directory],
                },
                "",
                &listing,
                "",
            )?);
        }
        index.push_str("</ul>");
        pages.push(self.site.page(
            seo::Page {
                title: files.1,
                summary: "Source files grouped by component.",
                content: seo::Content::Directory,
                trail: &[seo::API, files],
            },
            "",
            &index,
            "",
        )?);
        Ok(())
    }
}
