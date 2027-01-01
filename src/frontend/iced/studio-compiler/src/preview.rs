//! Optional preparation and launch resolution. The installed graph is compared
//! byte-for-byte outside literal holes. A separate record carries changes to
//! runtime documents after both sets of capabilities have been verified.
use crate::diagnostic::{Result, SourceMap, Span};
use crate::expression::Value;
use crate::parser::{Binding, Cursor, Expr, Template, Term};
use crate::resolve::{descendants, digest};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write;
use std::fs::File;
use std::io::Read;
use std::path::Path;

/// Prefix identifying the installed preview capability format.
const VERSION: &[u8] = b"STUDIO-VALUES-2";
/// Largest binary authoring update in bytes before hexadecimal encoding.
const LIMIT: usize = 32768;

/// Compile-time proof of fixed site structure and ordered slots open to preview edits.
#[derive(Default)]
pub struct Draft {
    /// Optional pinned source handles keyed by site-relative path during launch resolution.
    pub files: Option<BTreeMap<String, File>>,
    /// Asset digests in encounter order included in the installed identity.
    pub assets: Vec<u128>,
    /// Length-framed static fragments around editable literals.
    proof: Vec<u8>,
    /// Proof offsets paired with source spans and a flag identifying raw source chunks.
    records: Vec<(usize, Span, bool)>,
    /// Components known to forward a text label solely for display.
    labels: BTreeSet<String>,
    /// Source positions mapped to their text slot indices.
    origins: BTreeMap<Span, usize>,
    /// Default strings ordered by occurrence in editable ranges.
    text: Vec<String>,
    /// Scalar defaults addressed by emitted numeric slot indices.
    numbers: Vec<f32>,
    /// Light and dark RGBA bytes per emitted paint slot.
    colors: Vec<[[u8; 4]; 2]>,
}

/// An editable range with enough information to advance past its source spelling.
enum Literal {
    /// Leave style value registration to the style emitter.
    Style(
        /// End of the excluded style range.
        Span,
    ),
    /// Display copy whose source range covers a complete caption.
    Caption(
        /// First position after the caption.
        Span,
        /// Literal markup text stored as the caption default.
        String,
    ),
    /// A potential label slot subject to a direct quotation check.
    Label(
        /// Label text after decoding source escapes.
        String,
    ),
}

impl Draft {
    /// Preserve a fixed fragment with length framing to distinguish adjacent or removed values.
    pub fn pin(&mut self, at: &Span, fixed: &str) {
        self.chunk(at, fixed, false)
    }
    /// Append a little-endian byte count and fragment while recording its diagnostic origin.
    fn chunk(&mut self, at: &Span, fixed: &str, source: bool) {
        self.records.push((self.proof.len(), at.clone(), source));
        self.proof
            .extend_from_slice(&(fixed.len() as u32).to_le_bytes());
        self.proof.extend_from_slice(fixed.as_bytes());
    }

    /// Freeze source outside style and display ranges and index editable text by source span.
    pub fn source(
        &mut self,
        name: &str,
        source: &str,
        ranges: BTreeMap<Span, Span>,
        template: Option<(&Template, &BTreeMap<String, String>)>,
    ) -> Result<()> {
        let mut ranges: BTreeMap<_, _> = ranges
            .into_iter()
            .map(|(at, end)| (at, Literal::Style(end)))
            .collect();
        let mut cursor = Cursor::new(Span::start(name), source);
        self.pin(&cursor.at, name);
        if let Some((t, imports)) = template {
            let is_label = |tag: &str| {
                tag == "input" || imports.get(tag).is_some_and(|p| self.labels.contains(p))
            };
            // A component can forward its Text label through plain display
            // aliases only. Any logic, non-display use or other binding freezes it.
            let mut forward = t.actions.is_empty()
                && t.routes.is_empty()
                && matches!(t.binding("label"), Some(Binding::Prop(ty,None)) if ty=="Text")
                && t.declarations.iter().all(|d| {
                    matches!(
                        &d.binding,
                        Binding::Prop(_, None)
                            | Binding::Slot { .. }
                            | Binding::Prop(
                                _,
                                Some(Expr {
                                    term: Term::Bool(_) | Term::Number(_) | Term::Text(_),
                                    ..
                                })
                            )
                    )
                });
            let mut used = false;
            for node in descendants(&t.children) {
                for (key, expr) in &node.attrs {
                    let caption = node.tag == "#text" && key == "value";
                    let display = caption || (key == "label" && is_label(&node.tag));
                    match &expr.term {
                        Term::Path(path) if path[0] == "label" => {
                            used = true;
                            forward &= display && path.len() == 1;
                        }
                        Term::Bool(_)
                        | Term::Text(_)
                        | Term::Number(_)
                        | Term::Path(_)
                        | Term::None => {}
                        _ => forward = false,
                    }
                    if display
                        && let Term::Text(text) = &expr.term
                        && !text.trim().is_empty()
                        && (!caption || expr.at == node.at)
                    {
                        let literal = if caption {
                            Literal::Caption(node.end.clone(), text.clone())
                        } else {
                            Literal::Label(text.clone())
                        };
                        ranges.insert(expr.at.clone(), literal);
                    }
                }
            }
            if used && forward {
                self.labels.insert(name.to_owned());
            }
        }
        for (at, literal) in ranges {
            let here = cursor.at.clone();
            let fixed = advance_to(&mut cursor, &at)?;
            self.chunk(&here, fixed, true);
            let text = match literal {
                Literal::Style(end) => {
                    advance_to(&mut cursor, &end)?;
                    continue;
                }
                Literal::Caption(end, text) => {
                    advance_to(&mut cursor, &end)?;
                    text
                }
                Literal::Label(text) if cursor.rest().starts_with('"') => {
                    cursor.string()?;
                    text
                }
                // Parentheses lower to the same literal term. Preserve the
                // complete expression as fixed source, including delimiters.
                Literal::Label(_) => continue,
            };
            self.origins.insert(at, self.text.len());
            self.text.push(text);
        }
        self.chunk(&cursor.at, cursor.rest(), true);
        Ok(())
    }
    /// Redirect a value to its site slot only when its origin denotes editable text.
    pub fn text(&self, expr: &Expr, v: &mut Value) {
        if let Some(index) = self.origins.get(&expr.at) {
            v.code = format!("&*_site.text[{index}]");
        }
    }
    /// Append a scalar default and return the Rust expression reading its slot.
    pub fn number(&mut self, value: f32) -> String {
        self.numbers.push(value);
        format!("_site.numbers[{}]", self.numbers.len() - 1)
    }
    /// Store paired theme colors and emit a paint expression reading both from the site.
    pub fn paint(&mut self, light: [u8; 4], dark: [u8; 4]) -> String {
        self.colors.push([light, dark]);
        let i = self.colors.len() - 1;
        format!("Paint::Rgba(_site.colors[{i}][0], _site.colors[{i}][1])")
    }
    /// Visit scalar, color and UTF-8 defaults in wire order, propagating the first callback error.
    fn values(&self, mut apply: impl FnMut(&[u8]) -> Result<()>) -> Result<()> {
        for n in &self.numbers {
            apply(&n.to_le_bytes())?;
        }
        for colors in &self.colors {
            apply(colors.as_flattened())?;
        }
        for text in &self.text {
            apply(text.as_bytes())?;
        }
        Ok(())
    }
    /// Record the slot counts and reject more than 65535 scalar, paint and text slots combined.
    pub fn finish(&mut self, at: &Span) -> Result<()> {
        self.pin(
            at,
            &format!(
                "{}/{}/{}",
                self.numbers.len(),
                self.colors.len(),
                self.text.len()
            ),
        );
        if self.numbers.len() + self.colors.len() + self.text.len() > u16::MAX as usize {
            return Err(at.error("too many authoring slots"));
        }
        Ok(())
    }
    /// Emit compiled defaults and return the bounded capability record with its revision digest.
    pub fn prepare(
        &self,
        map: &mut SourceMap,
        files: &BTreeMap<String, String>,
        signature: &str,
    ) -> Result<Vec<u8>> {
        let mut cap = Vec::from(VERSION);
        cap.extend(digest(format!("{:?}", self.assets).as_bytes()).to_le_bytes());
        cap.extend(&self.proof);
        let mut push = |value: &[u8]| {
            cap.extend((value.len() as u32).to_le_bytes());
            cap.extend(value);
            Ok(())
        };
        self.values(&mut push)?;
        push(signature.as_bytes())?;
        for (path, content) in files {
            push(path.as_bytes())?;
            push(content.as_bytes())?;
        }
        let identity = digest(&cap);
        cap.extend(identity.to_le_bytes());
        let (n, c, t) = (self.numbers.len(), self.colors.len(), self.text.len());
        let text = self
            .text
            .iter()
            .map(|s| format!("Cow::Borrowed({s:?})"))
            .collect::<Vec<_>>()
            .join(",");
        map.line(format!(
            r#"pub(crate) mod preview {{
            const REVISION:u128 = {identity};
            const NUMBERS:usize={n};
            const COLORS:usize={c};
            const TEXT:usize={t};
            static DEFAULTS: Values = Values {{ numbers: {:?}, colors: {:?}, text:[{text}] }};
            include!(concat!(env!("CARGO_MANIFEST_DIR"), "/src/studio/preview.rs"));
        }}"#,
            self.numbers, self.colors
        ));
        if cap.len() > crate::resolve::MAX_GRAPH {
            return Err(invalid());
        }
        Ok(cap)
    }
    /// Require unchanged fixed fragments and layout export signatures. Encode value and document
    /// changes as lowercase hex within a 32768-byte binary budget.
    fn resolve(
        &self,
        mut expected: &[u8],
        identity: &[u8],
        files: &BTreeMap<String, String>,
        signature: &str,
    ) -> Result<String> {
        let mut payload = identity.to_vec();
        payload.extend([0u8; 2]);
        for (offset, at, source) in &self.records {
            let mut candidate = &self.proof[*offset..];
            let actual = record(&mut candidate).ok_or_else(invalid)?;
            let reference = record(&mut expected).ok_or_else(invalid)?;
            if actual != reference {
                let prefix = if *source {
                    actual
                        .iter()
                        .zip(reference)
                        .take_while(|(a, b)| a == b)
                        .count()
                } else {
                    0
                };
                let text = std::str::from_utf8(actual).unwrap();
                let mut cursor = Cursor::new(at.clone(), text);
                cursor.advance(text.floor_char_boundary(prefix));
                return Err(cursor
                    .at
                    .error("edit changes compiled structure or a fixed value"));
            }
        }
        let mut slot = 0usize;
        self.values(|value| {
            let index = slot;
            slot += 1;
            if value == record(&mut expected).ok_or_else(invalid)? {
                return Ok(());
            }
            if payload.len() + 4 + value.len() > LIMIT {
                let at = self.origins.iter().find_map(|(at, i)| {
                    (*i + self.numbers.len() + self.colors.len() == index).then_some(at)
                });
                return Err(at
                    .cloned()
                    .unwrap_or_else(|| Span::start("App.studio.html"))
                    .error("authoring data exceeds 32768 bytes"));
            }
            payload.extend((index as u16).to_le_bytes());
            payload.extend((value.len() as u16).to_le_bytes());
            payload.extend(value);
            Ok(())
        })?;
        if record(&mut expected).ok_or_else(invalid)? != signature.as_bytes() {
            return Err(Span::start(crate::reader::INDEX)
                .error("layout edit changes installed exports or their units"));
        }
        let mut original = BTreeMap::new();
        while !expected.is_empty() {
            let path = std::str::from_utf8(record(&mut expected).ok_or_else(invalid)?)
                .map_err(|_| invalid())?;
            let content = record(&mut expected).ok_or_else(invalid)?;
            if original.len() >= crate::reader::MAX_FILES
                || original.insert(path, content).is_some()
            {
                return Err(invalid());
            }
        }
        let paths = original
            .keys()
            .copied()
            .chain(files.keys().map(String::as_str))
            .collect::<BTreeSet<_>>();
        let mut updates = Vec::new();
        for path in paths {
            let old = original.get(path).copied();
            let new = files.get(path).map(String::as_bytes);
            if old == new {
                continue;
            }
            let content = new.unwrap_or_default();
            if payload.len() + 4 + updates.len() + 5 + path.len() + content.len() > LIMIT {
                return Err(Span::start(path).error("authoring data exceeds 32768 bytes"));
            }
            updates.extend((path.len() as u16).to_le_bytes());
            updates.extend(path.as_bytes());
            updates.push(u8::from(new.is_some()));
            updates.extend((content.len() as u16).to_le_bytes());
            updates.extend(content);
        }
        if !updates.is_empty() {
            payload.extend((slot as u16).to_le_bytes());
            payload.extend((updates.len() as u16).to_le_bytes());
            payload.extend(updates);
        }
        let len = payload.len() as u16;
        payload[16..18].copy_from_slice(&len.to_le_bytes());
        let mut hex = String::with_capacity(payload.len() * 2);
        for byte in payload {
            write!(hex, "{byte:02x}").unwrap();
        }
        Ok(hex)
    }
}
/// Build the entry-point diagnostic for malformed or incompatible installed capabilities.
fn invalid() -> String {
    "App.studio.html:1:1: incomplete or incompatible installed site".to_owned()
}
/// Pin and validate the installed record, load the authoring tree and return a compatible preview
/// update.
pub fn resolve(root: &Path, path: &Path) -> Result<String> {
    let mut bytes = Vec::new();
    use rustix::fs::{Mode, OFlags, open};
    use std::os::fd::AsRawFd;
    let pin = File::from(
        open(path, OFlags::PATH | OFlags::CLOEXEC, Mode::empty())
            .map_err(|e| format!("{}:1:1: {e}", path.display()))?,
    );
    if !pin.metadata().map_err(|_| invalid())?.is_file() {
        return Err(invalid());
    }
    File::open(format!("/proc/self/fd/{}", pin.as_raw_fd()))
        .and_then(|file| {
            file.take(crate::resolve::MAX_GRAPH as u64 + 1)
                .read_to_end(&mut bytes)
        })
        .map_err(|e| format!("{}: {e}", path.display()))?;
    if bytes.len() > crate::resolve::MAX_GRAPH {
        return Err(invalid());
    }
    let (cap, identity) = bytes.split_last_chunk::<16>().ok_or_else(invalid)?;
    if digest(cap).to_le_bytes() != *identity {
        return Err(invalid());
    }
    let proof = cap
        .strip_prefix(VERSION)
        .and_then(|rest| rest.get(16..))
        .ok_or_else(invalid)?;
    let mut data = proof;
    let names = record(&mut data).ok_or_else(invalid)?;
    let mounts = std::str::from_utf8(names)
        .map_err(|_| invalid())?
        .lines()
        .map(str::to_owned)
        .collect::<Vec<_>>();
    let files = Some(site_files(root)?);
    let project = crate::resolve::Project::load(
        &root.join("App.studio.html"),
        None,
        &mounts,
        Some(Draft {
            files,
            ..Default::default()
        }),
    )?;
    let layouts = crate::bindings::Layouts::collect(&project)?;
    project
        .preview
        .as_ref()
        .unwrap()
        .resolve(proof, identity, &project.layouts, &layouts.signature)
}
/// Consume a little-endian 32-bit length and borrow the indicated bytes. Truncated data returns no
/// record and may advance the input.
fn record<'a>(bytes: &mut &'a [u8]) -> Option<&'a [u8]> {
    let len = u32::from_le_bytes(bytes.split_off(..4)?.try_into().ok()?) as usize;
    bytes.split_off(..len)
}
/// Borrow source up to the requested character position, rejecting overlaps and unreachable spans.
fn advance_to<'a>(cursor: &mut Cursor<'a>, target: &Span) -> Result<&'a str> {
    let start = cursor.rest();
    while cursor.at.line < target.line {
        cursor.until("\n")?;
    }
    let count = target
        .column
        .checked_sub(cursor.at.column)
        .ok_or_else(|| target.error("overlapping authoring spans"))?;
    let bytes = cursor
        .rest()
        .char_indices()
        .nth(count)
        .map_or(cursor.rest().len(), |(offset, _)| offset);
    cursor.advance(bytes);
    if cursor.at != *target {
        return Err(target.error("invalid authoring span"));
    }
    Ok(&start[..start.len() - cursor.rest().len()])
}
/// Require an absolute site directory without parent traversal or symlinks. Pin regular layout,
/// template and stylesheet files for later reads through procfs. Check types with O_PATH to avoid
/// opening devices or blocking on a FIFO.
fn site_files(root: &Path) -> Result<BTreeMap<String, File>> {
    use rustix::fs::{CWD, Dir, Mode, OFlags, ResolveFlags, openat, openat2};
    /// Walk pinned directories within depth and entry budgets, rejecting special files and
    /// non-UTF-8 names.
    fn scan(
        mut dir: Dir,
        prefix: &str,
        depth: usize,
        remaining: &mut usize,
        files: &mut BTreeMap<String, File>,
    ) -> Result<()> {
        let error = |e| format!("{prefix}:1:1: {e}");
        if depth > crate::resolve::MAX_IMPORT_DEPTH {
            return Err(format!("{prefix}:1:1: directory nesting limit exceeded"));
        }
        while let Some(entry) = dir.read() {
            let entry = entry.map_err(error)?;
            let leaf = entry
                .file_name()
                .to_str()
                .map_err(|_| format!("{prefix}:1:1: non-UTF-8 file name"))?;
            if matches!(leaf, "." | "..") {
                continue;
            }
            let name = format!("{prefix}{leaf}");
            let at = Span::start(&name);
            *remaining = remaining
                .checked_sub(1)
                .ok_or_else(|| at.error("site entry limit exceeded"))?;
            let fd = openat(
                dir.fd().map_err(error)?,
                entry.file_name(),
                OFlags::PATH | OFlags::NOFOLLOW | OFlags::CLOEXEC,
                Mode::empty(),
            )
            .map_err(|e| at.error(e))?;
            let file = File::from(fd);
            let kind = file.metadata().map_err(|e| at.error(e))?.file_type();
            if kind.is_dir() {
                let fd = openat(
                    &file,
                    ".",
                    OFlags::DIRECTORY | OFlags::RDONLY | OFlags::CLOEXEC,
                    Mode::empty(),
                )
                .map_err(|e| at.error(e))?;
                scan(
                    Dir::new(fd).map_err(error)?,
                    &format!("{name}/"),
                    depth + 1,
                    remaining,
                    files,
                )?;
            } else if !kind.is_file() {
                return Err(at.error("only regular files and directories are allowed"));
            } else if name.starts_with("layouts/")
                || name.ends_with(".studio.html")
                || name.ends_with(".scss")
            {
                files.insert(name, file);
            }
        }
        Ok(())
    }
    let at = Span::start("App.studio.html");
    if !root.is_absolute()
        || root
            .components()
            .any(|c| c == std::path::Component::ParentDir)
    {
        return Err(at.error("expected an absolute site directory without parent traversal"));
    }
    let fd = openat2(
        CWD,
        root,
        OFlags::DIRECTORY | OFlags::RDONLY | OFlags::CLOEXEC,
        Mode::empty(),
        ResolveFlags::NO_SYMLINKS,
    )
    .map_err(|e| at.error(format!("cannot open local site directory: {e}")))?;
    let mut files = BTreeMap::new();
    let mut remaining = crate::resolve::MAX_FILES;
    scan(
        Dir::new(fd).map_err(|e| at.error(e))?,
        "",
        0,
        &mut remaining,
        &mut files,
    )?;
    Ok(files)
}
