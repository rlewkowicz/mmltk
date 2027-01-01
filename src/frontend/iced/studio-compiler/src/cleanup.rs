//! Compare authored modules once, before imports or slots expand into multiple views.
//! The native cleanup owner supplies immutable snapshots and owns both external detectors.
use crate::diagnostic::{Result, Span, json};
use crate::parser::{Binding, Cursor, Expr, Node, Template, Term};
use crate::{resolve, style};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::io::{self, BufRead};
use std::path::{Component, Path, PathBuf};
use std::rc::Rc;

#[cfg(test)]
mod tests;

/// Identify a source range for reporting repeated Studio structures.
#[derive(Clone, Eq, Ord, PartialEq, PartialOrd)]
pub(crate) struct Location {
    /// Shared path of the source containing this occurrence.
    file: Rc<str>,
    /// Line and column at the opening span.
    start: (usize, usize),
    /// Line and column taken from the closing span.
    end: (usize, usize),
}

impl Location {
    /// Combine the opening file and coordinates with the final span's coordinates.
    pub(crate) fn new(at: &Span, end: &Span) -> Self {
        Self {
            file: at.file.clone(),
            start: (at.line, at.column),
            end: (end.line, end.column),
        }
    }

    /// Encode the range as a cleanup report object with both columns.
    pub(crate) fn json(&self) -> String {
        format!(
            r#"{{"path":{},"start":{},"column":{},"end":{},"endColumn":{}}}"#,
            json(&self.file),
            self.start.0,
            self.start.1,
            self.end.0,
            self.end.1,
        )
    }
}

/// Collect structural repetition across a set of Studio inputs.
#[derive(Default)]
pub(crate) struct Index {
    /// Assign reusable indices to complete structural keys so parents can compare their children
    /// exactly.
    symbols: HashMap<String, usize>,
    /// Ordered siblings or declarations grouped by category for adjacent-sequence analysis.
    lists: BTreeMap<&'static str, Vec<Vec<(usize, Location)>>>,
    /// Distinct source ranges grouped by match category and normalized structure.
    groups: BTreeMap<(&'static str, String), BTreeSet<Location>>,
}

impl Index {
    /// Add one occurrence, collapsing repeated observations at the same range.
    pub(crate) fn record(&mut self, kind: &'static str, key: String, location: Location) {
        self.groups.entry((kind, key)).or_default().insert(location);
    }

    /// Reuse an exact structural key's identifier or assign the next available index.
    fn intern(&mut self, key: String) -> usize {
        let next = self.symbols.len();
        *self.symbols.entry(key).or_insert(next)
    }

    /// Intern nested nodes in child-first order, normalizing class sets and recording candidate
    /// subtrees and sibling lists.
    fn siblings(&mut self, scope: &Scope<'_>, nodes: &[Node]) -> Vec<usize> {
        let mut list = Vec::with_capacity(nodes.len());
        for node in nodes {
            let children = self.siblings(scope, &node.children);
            let mut attrs = BTreeMap::new();
            for (name, value) in &node.attrs {
                let key = if name == "class"
                    && let Term::Text(classes) = &value.term
                {
                    format!("{:?}", classes.split_whitespace().collect::<BTreeSet<_>>())
                } else {
                    scope.expr(value)
                };
                attrs.insert(name, key);
            }
            let tag = scope
                .components
                .get(node.tag.as_str())
                .map_or(node.tag.as_str(), String::as_str);
            let id = self.intern(format!("node {tag:?} {attrs:?} {children:?}"));
            let location = Location::new(&node.at, &node.end);
            if node.children.iter().any(|child| child.tag != "#text") {
                self.record("subtree", id.to_string(), location.clone());
            }
            list.push((id, location));
        }
        let ids = list.iter().map(|row| row.0).collect();
        if list.len() >= 2 {
            self.lists.entry("siblings").or_default().push(list);
        }
        ids
    }

    /// Index the component body, routes and declarations and return the input capability records.
    fn template(&mut self, template: &Template) -> Result<Vec<String>> {
        let scope = Scope::new(template)?;
        self.siblings(&scope, &template.children);
        self.siblings(&scope, &template.routes);
        let mut capabilities = Vec::new();
        let mut declarations = Vec::new();
        let mut inputs = Vec::new();
        for decl in &template.declarations {
            let location = Location::new(&decl.at, &decl.end);
            let binding = match &decl.binding {
                Binding::Input { ty, authority } => {
                    capabilities.push(format!(
                        r#"{{"name":{},"authority":"{authority:?}","type":{},"span":{}}}"#,
                        json(&decl.name),
                        json(ty),
                        location.json(),
                    ));
                    let role = format!("input {authority:?} {ty}");
                    inputs.push((self.intern(role.clone()), location.clone()));
                    role
                }
                Binding::Prop(ty, value) => {
                    format!("prop {ty} {:?}", value.as_ref().map(|v| scope.expr(v)))
                }
                Binding::State {
                    retained,
                    ty,
                    value,
                } => format!("state {retained} {ty} {}", scope.expr(value)),
                Binding::Derive(value) => format!("derive {}", scope.expr(value)),
                Binding::Slot { optional } => format!("slot {optional}"),
                Binding::Event { optional, params } => format!("event {optional} {params:?}"),
            };
            declarations.push((
                self.intern(format!("binding {} {binding}", decl.name)),
                location,
            ));
        }
        for (kind, list) in [("bindings", declarations), ("capabilities", inputs)] {
            if list.len() >= 2 {
                self.lists.entry(kind).or_default().push(list);
            }
        }
        Ok(capabilities)
    }

    /// Extend adjacent pairs into maximal sequences when all occurrences advance together within
    /// their respective lists.
    fn sequences(&mut self) {
        for (kind, lists) in std::mem::take(&mut self.lists) {
            let mut pairs = BTreeMap::<_, Vec<_>>::new();
            for (list, items) in lists.iter().enumerate() {
                for (start, pair) in items.windows(2).enumerate() {
                    pairs
                        .entry((pair[0].0, pair[1].0))
                        .or_default()
                        .push((list, start));
                }
            }
            for positions in pairs.values().filter(|v| v.len() > 1) {
                let (list, start) = positions[0];
                let items = &lists[list];
                let extends = |offset: isize| {
                    let Some(index) = start.checked_add_signed(offset) else {
                        return false;
                    };
                    let Some(pair) = items.get(index..index + 2) else {
                        return false;
                    };
                    let expected = &pairs[&(pair[0].0, pair[1].0)];
                    expected.len() == positions.len()
                        && positions.iter().zip(expected).all(|(&(a, i), &(b, j))| {
                            a == b && i.checked_add_signed(offset) == Some(j)
                        })
                };
                if extends(-1) {
                    continue;
                }
                let mut length = 2;
                while extends(length as isize - 1) {
                    length += 1;
                }
                let key = format!(
                    "{:?}",
                    items[start..start + length]
                        .iter()
                        .map(|item| item.0)
                        .collect::<Vec<_>>()
                );
                let group = self.groups.entry((kind, key)).or_default();
                for &(list, start) in positions {
                    let items = &lists[list];
                    let mut location = items[start].1.clone();
                    location.end = items[start + length - 1].1.end;
                    group.insert(location);
                }
            }
        }
    }

    /// Serialize only groups containing at least two distinct source ranges.
    fn hits(&self) -> Vec<String> {
        self.groups
            .iter()
            .filter(|(_, sites)| sites.len() > 1)
            .map(|((kind, _), sites)| {
                let occurrences = sites
                    .iter()
                    .map(Location::json)
                    .collect::<Vec<_>>()
                    .join(",");
                format!(r#"{{"kind":"{kind}","occurrences":[{occurrences}]}}"#)
            })
            .collect()
    }
}

/// Resolve local names during comparison while preserving import identity and input roles.
#[derive(Default)]
struct Scope<'a> {
    /// Associate component aliases with source paths resolved against their importing file.
    components: BTreeMap<&'a str, String>,
    /// Identify input aliases by authority, type and ordinal among equivalent inputs.
    inputs: BTreeMap<&'a str, String>,
}

impl<'a> Scope<'a> {
    /// Normalize inputs and component imports, rejecting parent traversal beyond the source
    /// inventory.
    fn new(template: &'a Template) -> Result<Self> {
        let mut scope = Self::default();
        let mut counts = BTreeMap::new();
        for decl in &template.declarations {
            if let Binding::Input { ty, authority } = &decl.binding {
                let role = format!("{authority:?}:{ty}");
                let count = counts.entry(role.clone()).or_insert(0);
                scope.inputs.insert(&decl.name, format!("{role}:{count}"));
                *count += 1;
            }
        }
        for node in &template.imports {
            if let Some(alias) = node.get("component") {
                let directory = Path::new(&*node.at.file).parent().unwrap_or(Path::new(""));
                let mut target = PathBuf::new();
                for part in directory.join(node.literal("from")?).components() {
                    if part == Component::ParentDir {
                        if !target.pop() {
                            return Err(node.at.error("import escapes the source inventory"));
                        }
                    } else {
                        target.push(part);
                    }
                }
                scope
                    .components
                    .insert(alias.literal()?, target.to_string_lossy().into_owned());
            }
        }
        Ok(scope)
    }

    /// Replace a recognized input alias at the head of a path while retaining its exact member
    /// suffix.
    fn path(&self, parts: &[String]) -> String {
        let head = self.inputs.get(parts[0].as_str()).unwrap_or(&parts[0]);
        format!("{head:?}{:?}", &parts[1..])
    }

    /// Describe an expression structurally so values, operator choice, calls and repeated
    /// references remain distinguishable.
    fn expr(&self, value: &Expr) -> String {
        match &value.term {
            Term::Path(name) => self.path(name),
            Term::Call(name, args) => format!(
                "{}({})",
                self.path(name),
                args.iter()
                    .map(|arg| self.expr(arg))
                    .collect::<Vec<_>>()
                    .join(",")
            ),
            Term::Unary(op, arg) => format!("({op}{})", self.expr(arg)),
            Term::Binary(op, a, b) => format!("({}{op}{})", self.expr(a), self.expr(b)),
            Term::If(cond, a, b) => {
                format!("({}?{}:{})", self.expr(cond), self.expr(a), self.expr(b))
            }
            Term::Match(arg, arms) => {
                let arms = arms
                    .iter()
                    .map(|(key, value)| format!("{key:?}=>{}", self.expr(value)))
                    .collect::<Vec<_>>()
                    .join(",");
                format!("match {} {{{arms}}}", self.expr(arg))
            }
            literal @ (Term::Text(_) | Term::Bool(_) | Term::Number(_) | Term::None) => {
                format!("{literal:?}")
            }
        }
    }
}

/// Count lines containing letters or digits, excluding standalone closing tags and the template,
/// bindings, style, controller and routes openers.
fn meaningful(line: &str) -> bool {
    let line = line.trim();
    !matches!(
        line,
        "<template>" | "<bindings>" | "<style>" | "<controller>" | "<routes>"
    ) && !(line.starts_with("</") && line.find('>') == Some(line.len() - 1))
        && line.chars().any(char::is_alphanumeric)
}

/// Parse one source for inventory metadata and contribute its structures to the shared repetition
/// index.
fn inspect(index: &mut Index, file: &str, source: &str) -> Result<String> {
    let at = Span::start(file);
    let mut comments = Vec::new();
    let mut template = Template::default();
    let embedded = file.ends_with(".studio.html");
    if embedded && (file.starts_with("layouts/") || file.contains("/layouts/")) {
        let index_file = file.ends_with("/index.studio.html");
        let blocks = crate::reader::markup(
            Cursor::new(at.clone(), source).track_comments(&mut comments),
            index_file,
        )?;
        /// Convert layout markup to template nodes with text-valued attributes for structural
        /// comparison.
        fn literal(node: crate::reader::syntax::Markup<String>) -> Node {
            let attrs = node
                .attrs
                .into_iter()
                .map(|(key, value)| {
                    (
                        key,
                        Expr {
                            at: node.at.clone(),
                            term: Term::Text(value),
                        },
                    )
                })
                .collect();
            Node {
                at: node.at,
                end: node.end,
                tag: node.tag,
                preceded_by_space: node.preceded_by_space,
                attrs,
                children: node.children.into_iter().map(literal).collect(),
            }
        }
        template.children = blocks.into_iter().map(literal).collect();
    } else if embedded {
        template = Cursor::new(at, source)
            .track_comments(&mut comments)
            .template()?;
        // The inventory includes independent, unmounted components. Apply local
        // checks without loading assets or imposing the product's entry graph.
        resolve::validate(&template, true)?;
        for node in resolve::descendants(&template.children)
            .into_iter()
            .chain(resolve::descendants(&template.routes))
        {
            if node.tag == "input" {
                resolve::primitive(node)?;
            }
        }
    } else if file.ends_with(".scss") {
        template.styles.push((at, source.to_owned()));
    } else {
        return Err(at.error("expected a Studio module or stylesheet"));
    }
    let capabilities = index.template(&template)?;
    let mut code = source.as_bytes().to_vec();
    for range in comments {
        for byte in &mut code[range] {
            if *byte != b'\n' {
                *byte = b' ';
            }
        }
    }
    let mut sheets = Vec::new();
    let mut css = String::new();
    for (at, text) in &template.styles {
        let (cleaned, details) = style::cleanup::inspect(index, at, text, embedded)?;
        let line: usize = source
            .split_inclusive('\n')
            .take(at.line - 1)
            .map(str::len)
            .sum();
        let column: usize = source[line..]
            .chars()
            .take(at.column - 1)
            .map(char::len_utf8)
            .sum();
        let start = line + column;
        // PMD columns count UTF-16 code units. Preserve source positions, even
        // after a supplementary code point in an inline comment or prefix.
        css.push_str(&"\n".repeat(at.line - 1));
        css.push_str(&" ".repeat(source[line..start].encode_utf16().count()));
        for (original, ch) in text.chars().zip(cleaned.chars()) {
            css.push(ch);
            if original.len_utf16() > ch.len_utf16() {
                css.push(' ');
            }
        }
        code.splice(start..start + text.len(), cleaned.bytes());
        sheets.push(details);
    }

    let code = std::str::from_utf8(&code).map_err(|e| e.to_string())?;
    let lines: Vec<_> = code
        .lines()
        .enumerate()
        .filter_map(|(i, text)| meaningful(text).then_some(i + 1))
        .collect();
    Ok(format!(
        r#"{{"path":{},"bytes":{},"template":{embedded},"bindings":{},"actions":{},"capabilities":[{}],"styles":[{}],"meaningful_lines":{lines:?},"css":{}}}"#,
        json(file),
        source.len(),
        template.declarations.len(),
        template.actions.len(),
        capabilities.join(","),
        sheets.join(","),
        json(&css),
    ))
}

/// Read byte-count and path headers followed by exact UTF-8 snapshots. Reject missing or duplicate
/// paths, over 1024 files, inputs over 1 MiB or totals over 64 MiB.
fn analyze(mut input: impl BufRead) -> Result<String> {
    let mut index = Index::default();
    let mut inventory = Vec::new();
    let mut paths = BTreeSet::new();
    let mut total = 0;
    let mut header = String::new();
    let mut bytes = Vec::new();
    // Each snapshot is "<byte count> <path>\n" followed by exactly that many
    // bytes. The native inventory rejects LF in paths, but source can contain NUL.
    loop {
        header.clear();
        if input.read_line(&mut header).map_err(|e| e.to_string())? == 0 {
            break;
        }
        let (size, file) = header
            .strip_suffix('\n')
            .and_then(|h| h.split_once(' '))
            .ok_or("invalid cleanup snapshot header")?;
        let size = size.parse::<usize>().map_err(|e| format!("{file}: {e}"))?;
        if file.is_empty() || !paths.insert(file.to_owned()) {
            return Err(format!("missing or duplicate cleanup path '{file}'"));
        }
        if size > resolve::MAX_INPUT
            || total + size > resolve::MAX_GRAPH
            || paths.len() > resolve::MAX_FILES
        {
            return Err(format!(
                "{file}:1:1: input size or file count limit exceeded"
            ));
        }
        total += size;
        bytes.resize(size, 0);
        input
            .read_exact(&mut bytes)
            .map_err(|e| format!("{file}: {e}"))?;
        let source = std::str::from_utf8(&bytes).map_err(|e| format!("{file}: {e}"))?;
        inventory.push(inspect(&mut index, file, source)?);
    }
    index.sequences();
    Ok(format!(
        r#"{{"inventory":[{}],"component_hits":[{}]}}"#,
        inventory.join(","),
        index.hits().join(",")
    ))
}

/// Analyze snapshots from standard input and print the complete cleanup report, propagating input
/// and parse errors.
pub(crate) fn run() -> Result<i32> {
    println!("{}", analyze(io::stdin().lock())?);
    Ok(0)
}
