use super::*;
use std::collections::{BTreeMap, HashMap, HashSet};
use std::io::{BufRead, BufReader};
use std::path::Component;

/// Resolve language-specific ownership, visibility and canonical addresses.
mod catalog;
/// Linked subsystem diagrams and capability directories.
mod directory;
/// Type and callable pages and their declaration contracts.
mod reference;

use catalog::Catalog;

/// Display spelling for a formal parameter, including defaults and attributes.
#[derive(Deserialize)]
struct Formal {
    /// Empty for unnamed arguments.
    name: String,
    /// Verbatim declaration text.
    syntax: String,
}

/// Compiler location of a declaration or its implementation.
#[derive(Deserialize)]
struct Origin {
    /// Repository-relative path.
    file: String,
    /// First line of the declaration.
    line: u64,
    /// Distinguishes definitions from forward declarations.
    #[serde(default)]
    definition: bool,
}

/// Documentation for a named formal argument in declaration order.
#[derive(Deserialize)]
struct Parameter {
    /// Source spelling of the argument.
    name: String,
    /// Meaning, units and constraints provided by the author.
    description: String,
}

/// A single declaration in the shared compiler and script stream.
#[derive(Deserialize)]
pub struct Symbol {
    /// Opaque key used to resolve cross-references and verify coverage.
    id: String,
    /// Short name for the file contents and related declaration links.
    name: String,
    /// Scoped name used for the heading and file index.
    qualified: String,
    /// Declaration category supplied by the extractor.
    kind: String,
    /// Source language for mixed-language subsystems.
    language: String,
    /// Repository path to the primary declaration.
    file: String,
    /// One-based source line on the application branch.
    line: u64,
    /// Original declaration text, including whitespace.
    signature: String,
    /// Short contract shown before the signature.
    brief: String,
    /// Details supplied by the declaration owner.
    description: String,
    /// Visibility controls initial disclosure of the documentation.
    access: String,
    /// Ordered argument documentation when available.
    #[serde(default)]
    params: Vec<Parameter>,
    /// Result semantics for declarations that return a value.
    #[serde(default)]
    returns: String,
    /// Related declaration identities in the same corpus.
    #[serde(default)]
    links: Vec<String>,
    /// Ordered source parameters, including those without prose.
    #[serde(default)]
    formals: Vec<Formal>,
    /// Declared return type, when present.
    #[serde(default)]
    result_type: String,
    /// C++ base types in inheritance order.
    #[serde(default)]
    bases: Vec<String>,
    /// Native declarations and definitions coalesced into this entry.
    #[serde(default)]
    origins: Vec<Origin>,
    /// Whether an origin belongs to a public CMake file set.
    interface: Option<bool>,
    /// Compiler-resolved Rust receiver, even for implementations in other files.
    parent_id: Option<String>,
}

/// Read each line independently. Never allow an input file to escape the API tree.
pub fn read() -> Result<Vec<Symbol>> {
    let file = fs::File::open("build/docs/symbols.jsonl")?;
    let mut records = Vec::new();
    for (i, line) in BufReader::new(file).lines().enumerate() {
        let s: Symbol =
            serde_json::from_str(&line?).map_err(|e| format!("symbols.jsonl:{}: {e}", i + 1))?;
        if s.file.is_empty()
            || s.file.contains(['#', '?', '%', '\\'])
            || Path::new(&s.file)
                .components()
                .any(|c| !matches!(c, Component::Normal(_)))
        {
            return Err(format!("Invalid source path {}", s.file).into());
        }
        records.push(s);
    }
    Ok(records)
}

/// Group by the source owner, separating workflow systems from shared controllers.
fn subsystem(file: &str) -> String {
    let parts: Vec<_> = file.split('/').collect();
    let depth = match parts.as_slice() {
        ["src", "controller", "subsystems", ..] => 4,
        ["src", ..] => 3,
        ["tools" | "platform", ..] => 2,
        _ => 1,
    };
    parts[..depth.min(parts.len().saturating_sub(1))].join("/")
}

/// Stable HTML fragments without imposing a URL grammar on opaque symbol keys.
/// The caller rejects collisions within a page before writing any declaration.
fn anchor(id: &str) -> String {
    let hash = id.bytes().fold(0xcbf29ce484222325u64, |h, c| {
        (h ^ u64::from(c)).wrapping_mul(0x100000001b3)
    });
    format!("s-{hash:016x}")
}

/// Retain source-page addresses used in the handbook and existing bookmarks.
pub fn reference_path(file: &str) -> String {
    format!("api/{file}.html")
}

/// Stable path segment independent of declaration order or source line.
fn slug(text: &str) -> String {
    let result = text
        .split(|c: char| !c.is_ascii_alphanumeric() && c != '_')
        .filter(|part| !part.is_empty())
        .collect::<Vec<_>>()
        .join("-")
        .to_ascii_lowercase();
    if result.is_empty() || result.len() > 96 {
        anchor(text)
    } else {
        result
    }
}

/// Authored workflow paths and routing rules. Declarations come from the extractors.
#[derive(Deserialize)]
pub struct Map {
    /// End-to-end paths from acquisition to inference.
    overview: Vec<Vec<String>>,
    /// Ordered application capabilities.
    areas: Vec<Area>,
}

/// A capability groups source responsibilities under one reader-facing name.
#[derive(Deserialize)]
struct Area {
    /// Start a named group of related capabilities in the landing page and sidebar.
    section: Option<String>,
    /// URL component and cross-diagram target.
    key: String,
    /// Sidebar caption.
    title: String,
    /// Matching architecture or operations guide.
    guide: String,
    /// Task and outputs.
    summary: String,
    /// Ordered paths through interfaces and artifacts.
    flow: Vec<Vec<String>>,
    /// Topic label followed by one or more source path prefixes.
    topics: Vec<Vec<String>>,
}

/// Return the canonical directory under a capability for one topic.
impl Area {
    /// Give each topic a readable and stable path.
    fn topic(&self, topic: usize) -> String {
        format!(
            "api/{}/{}/index.html",
            self.key,
            slug(&self.topics[topic][0])
        )
    }
    /// Root of this capability.
    fn path(&self) -> String {
        format!("api/{}/index.html", self.key)
    }
}

/// Emit connected indexes and articles from one resolved corpus.
pub fn render(site: &Site, records: &[Symbol]) -> Result<Vec<String>> {
    let catalog = Catalog::new(site, records)?;
    let mut pages = Vec::new();
    catalog.directories(&mut pages)?;
    catalog.references(&mut pages)?;
    serde_json::to_writer(fs::File::create("build/docs/rendered.json")?, &catalog.urls)?;
    Ok(pages)
}
