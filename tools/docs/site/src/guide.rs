use super::*;
use pulldown_cmark::{html, CodeBlockKind, Event, HeadingLevel, Options, Parser, Tag, TagEnd};
use std::collections::HashSet;
use std::io::Write as _;
use std::process::{Command, Stdio};
use syntect::html::{ClassStyle, ClassedHTMLGenerator};
use syntect::parsing::SyntaxSet;
use syntect::util::LinesWithEndings;

/// Resolve links from the source document before changing its extension.
fn destination(file: &str, href: &str) -> Result<String> {
    if href.starts_with(['#', '/']) || href.contains(':') {
        return Ok(href.into());
    }
    let (path, hash) = href.split_once('#').unwrap_or((href, ""));
    let mut base = Path::new(file).parent().unwrap().to_owned();
    for part in path.split('/') {
        match part {
            "." | "" => {}
            ".." if !base.pop() => return Err(format!("{href} escapes the repository").into()),
            ".." => {}
            _ => base.push(part),
        }
    }
    let path = base.to_str().unwrap();
    let mut url = if path.starts_with("docs/") && path.ends_with(".md") {
        seo::local(&format!("{}.html", path.trim_end_matches(".md")))
    } else if path.starts_with("docs/screenshots/") {
        if base.parent() != Some(Path::new("docs/screenshots"))
            || base.extension().is_none_or(|ext| ext != "webp")
        {
            return Err(format!("Expected a full-resolution WebP at {path}").into());
        }
        assets::stage(&base, &Path::new(SITE).join(&base))?;
        seo::local(path)
    } else if hash.is_empty()
        && matches!(
            base.extension().and_then(|ext| ext.to_str()),
            Some("h" | "hpp" | "cuh" | "cppm" | "rs")
        )
    {
        let reference = api::reference_path(path);
        if Path::new(SITE).join(&reference).is_file() {
            seo::local(&reference)
        } else {
            source_url(path)
        }
    } else {
        source_url(path)
    };
    if !hash.is_empty() {
        write!(url, "#{hash}")?;
    }
    Ok(url)
}

/// Translate the handbook's simple Mermaid edge lists into static, accessible SVG.
fn diagram(input: &str) -> Result<String> {
    let mut lines = input.trim().lines();
    let Some(direction @ ("LR" | "TB")) = lines.next().and_then(|l| l.strip_prefix("flowchart "))
    else {
        return Err("Expected a flowchart LR or TB diagram".into());
    };
    let mut dot = format!("digraph {{ rankdir={direction}; node [shape=box,fontname=Sans];");
    for line in lines {
        let (from, to) = line.trim().split_once(" --> ").ok_or("Expected A --> B")?;
        for id in [from, to] {
            if id.is_empty() || !id.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_') {
                return Err(format!("Invalid diagram node {id}").into());
            }
        }
        writeln!(dot, "{from} -> {to};")?;
    }
    dot.push('}');
    Ok(format!(
        r#"<figure role="img" aria-label="{}">{}</figure>"#,
        escape(input),
        graph(&dot)?
    ))
}

/// Render a static SVG shared by handbook diagrams and API workflow maps.
pub(super) fn graph(dot: &str) -> Result<String> {
    let mut child = Command::new("dot")
        .arg("-Tsvg")
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .spawn()?;
    child.stdin.take().unwrap().write_all(dot.as_bytes())?;
    let output = child.wait_with_output()?;
    if !output.status.success() {
        return Err(format!("dot exited with {}", output.status).into());
    }
    let svg = String::from_utf8(output.stdout)?;
    let start = svg.find("<svg ").ok_or("dot produced no SVG")?;
    Ok(svg[start..].to_owned())
}

/// Generate token classes once so syntax colors can follow the reader's theme.
fn highlight(set: &SyntaxSet, lang: &str, code: &str) -> Result<String> {
    if lang == "mermaid" {
        return diagram(code);
    }
    let syntax = set
        .find_syntax_by_token(match lang {
            "bash" => "sh",
            "scss" => "css",
            other => other,
        })
        .unwrap_or_else(|| set.find_syntax_plain_text());
    let mut parser = ClassedHTMLGenerator::new_with_class_style(syntax, set, ClassStyle::Spaced);
    for line in LinesWithEndings::from(code) {
        parser.parse_html_for_line_which_includes_newline(line)?;
    }
    Ok(format!("<pre><code>{}</code></pre>", parser.finalize()))
}

/// Use GitHub-style fragments, numbering duplicate headings in document order.
fn heading_id(text: &str, ids: &mut HashSet<String>) -> String {
    let slug: String = text
        .to_lowercase()
        .chars()
        .filter(|c| c.is_alphanumeric() || matches!(c, ' ' | '-' | '_'))
        .map(|c| if c == ' ' { '-' } else { c })
        .collect();
    let mut id = slug.clone();
    for index in 1.. {
        if ids.insert(id.clone()) {
            break;
        }
        id = format!("{slug}-{index}");
    }
    id
}

/// Keep native GFM rendering while adding local links, section targets and code blocks.
fn page(
    site: &Site,
    set: &SyntaxSet,
    group: &str,
    key: &str,
    caption: &str,
    summary: &str,
) -> Result<String> {
    let path = if key == "index" {
        "website/index.md".into()
    } else {
        format!("docs/{key}.md")
    };
    let source = fs::read_to_string(&path)?;
    let mut parser = Parser::new_ext(
        &source,
        Options::ENABLE_TABLES
            | Options::ENABLE_TASKLISTS
            | Options::ENABLE_STRIKETHROUGH
            | Options::ENABLE_FOOTNOTES
            | Options::ENABLE_GFM,
    );
    let mut events = Vec::new();
    let mut toc = String::new();
    let mut title = String::new();
    let mut ids = HashSet::new();
    while let Some(mut event) = parser.next() {
        match &mut event {
            Event::Start(Tag::Link { dest_url, .. } | Tag::Image { dest_url, .. }) => {
                *dest_url = destination(&path, dest_url)?.into();
            }
            Event::Start(Tag::Heading { level, id, .. }) => {
                let start = events.len();
                let mut text = String::new();
                for mut part in parser.by_ref() {
                    match &mut part {
                        Event::Text(s) | Event::Code(s) => text.push_str(s),
                        Event::Start(Tag::Link { dest_url, .. }) => {
                            *dest_url = destination(&path, dest_url)?.into();
                        }
                        Event::End(TagEnd::Heading(_)) => {
                            events.push(part);
                            break;
                        }
                        _ => {}
                    }
                    events.push(part);
                }
                let anchor = heading_id(&text, &mut ids);
                match level {
                    HeadingLevel::H1 => title = text,
                    HeadingLevel::H2 => toc.push_str(&contents(&anchor, &text)),
                    HeadingLevel::H3 => write!(toc, "<small>{}</small>", contents(&anchor, &text))?,
                    _ => {}
                }
                *id = Some(anchor.into());
                events.insert(start, event);
                continue;
            }
            Event::Start(Tag::CodeBlock(kind)) => {
                let lang = match kind {
                    CodeBlockKind::Fenced(s) => s.split_whitespace().next().unwrap_or_default(),
                    _ => "",
                };
                let mut code = String::new();
                for part in parser.by_ref() {
                    match part {
                        Event::Text(text) => code.push_str(&text),
                        Event::End(TagEnd::CodeBlock) => break,
                        _ => {}
                    }
                }
                events.push(Event::Html(highlight(set, lang, &code)?.into()));
                continue;
            }
            _ => {}
        }
        events.push(event);
    }
    let mut body = String::new();
    html::push_html(&mut body, events.into_iter());
    site.map.references(key, &mut body)?;
    site.page(
        seo::Page {
            title: &title,
            summary,
            content: seo::Content::Guide(group),
            trail: &[(&guide_path(key), caption)],
        },
        &toc,
        &body,
        &link(&source_url(&path), "View Markdown on GitHub"),
    )
}

/// Require exactly one navigation entry per guide and share one syntax set.
pub fn render(site: &Site) -> Result<Vec<String>> {
    let mut missing = HashSet::from([String::from("index")]);
    for entry in fs::read_dir("docs")? {
        let file = entry?.path();
        if file.extension().is_some_and(|ext| ext == "md") {
            missing.insert(file.file_stem().unwrap().to_str().unwrap().into());
        }
    }
    let set = SyntaxSet::load_defaults_newlines();
    let mut urls = Vec::with_capacity(missing.len());
    for Group(group, pages) in &site.groups {
        for (key, caption, summary) in pages {
            if !missing.remove(key) {
                return Err(format!("Duplicate or unknown guide {key}").into());
            }
            urls.push(page(site, &set, group, key, caption, summary)?);
        }
    }
    if !missing.is_empty() {
        return Err(format!("Missing guides in website/navigation.json: {missing:?}").into());
    }
    Ok(urls)
}
