use crate::diagnostic::{Result, Span, json};
use crate::parser::{Binding, Cursor, Expr, Node, Statement, Template, Term, identifier};
use crate::reader::InputKind;
use crate::style::{self, Sheet, Style};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};

/// Maximum bytes accepted from one source document.
pub(crate) const MAX_INPUT: usize = 1 << 20;
/// Maximum encoded bytes accepted from one local asset.
const MAX_ASSET: usize = 16 << 20;
/// Separate byte ceiling for aggregate input, packed image pixels and the installed preview
/// capability.
pub(crate) const MAX_GRAPH: usize = 64 << 20;
/// Bound on distinct input files admitted to the project.
pub(crate) const MAX_FILES: usize = 1024;
/// Recursion limit for imports, site traversal and nested action calls.
pub(crate) const MAX_IMPORT_DEPTH: usize = 32;
/// Maximum expanded statements per action or expanded nodes per rendered mount.
pub const MAX_EXPANSION: usize = 32768;

/// One canonical file's contribution to the project dependency graph.
struct Source {
    /// Content fingerprint used to detect changes in the manifest.
    digest: u128,
    /// Resolved paths of this file's direct dependencies.
    imports: Vec<String>,
    /// First recorded import location for this file, absent for sources reached only as roots.
    origin: Option<Span>,
    /// Index into the ordered asset list for a resource file.
    asset: Option<usize>,
}

/// Imported resource shared by every alias of its canonical path.
pub struct Asset {
    /// Canonical resource path used to identify the import.
    pub name: String,
    /// Decoded pixel location and dimensions, absent for fonts.
    pub image: Option<crate::raster::Image>,
}

/// Validated template with import lookups and its local styling scope.
pub struct Component {
    /// Parsed declarations and children owned by this component.
    pub template: Template,
    /// Local component aliases mapped to canonical document paths.
    pub names: BTreeMap<String, String>,
    /// Local asset aliases mapped to project resource indices.
    pub assets: BTreeMap<String, usize>,
    /// Exposed part names that callers may style.
    pub parts: BTreeSet<String>,
    /// Resolved component rules applied during emission.
    pub styles: Vec<Style>,
    /// True when this template or a component used in its content declares local state.
    pub has_state: bool,
    /// Whether a root slot or dynamic child can introduce keys when this fragment is expanded.
    fragment_has_keys: bool,
    /// Component-local stylesheet before resolution against shared rules.
    local: Sheet,
}

/// Role of a template mounted directly by the host.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Host {
    /// Root application template responsible for routing.
    Entry,
    /// Additional mounted view eligible for automatic state handling when it or a nested component
    /// declares state.
    View,
    /// Mount with an explicit owner, bypassing automatic view state management.
    Owner,
}

/// Loaded Studio graph, shared resources and resolved style scopes for emission.
pub struct Project {
    /// Optional collection of editable literals and fixed structure.
    pub preview: Option<crate::preview::Draft>,
    /// Runtime layout sources indexed by relative file name.
    pub layouts: BTreeMap<String, String>,
    /// Base directory containing the entry and its site modules.
    root: PathBuf,
    /// Optional base for separately rooted asset imports.
    asset_root: Option<PathBuf>,
    /// Unique sources indexed by resolved project name.
    files: BTreeMap<String, Source>,
    /// Canonical assets in first-use order to preserve font fallback priority.
    pub assets: Vec<Asset>,
    /// Packed premultiplied RGBA bytes shared by all decoded image assets.
    pub pixels: Vec<u8>,
    /// Active import chain for cycle detection and depth checks.
    stack: Vec<String>,
    /// Bytes read against the shared project input budget.
    total: usize,
    /// Entry first, followed by explicit template paths and their host roles.
    pub mounts: Vec<(String, Host)>,
    /// Completed component definitions keyed by resolved path.
    pub components: BTreeMap<String, Component>,
    /// Resolved rules available across component scopes.
    pub styles: Vec<Style>,
    /// Merged shared tokens, animation definitions and rules.
    pub shared: Sheet,
}

/// Canonicalize a filesystem location and include the requested path in errors.
fn location(path: &Path) -> Result<PathBuf> {
    path.canonicalize()
        .map_err(|err| format!("{}: {err}", path.display()))
}

/// Strip the root prefix and require a nonempty UTF-8 name without control characters, backslashes
/// or double quotes.
fn relative(file: &Path, root: &Path) -> Result<String> {
    let path = file
        .strip_prefix(root)
        .map_err(|_| "import escapes its project root")?;
    let name = path.to_str().ok_or("non-UTF-8 file name")?;
    if name.is_empty() || name.contains(['\\', '"']) || name.chars().any(char::is_control) {
        return Err("invalid file name".into());
    }
    Ok(name.to_owned())
}

/// Compute a 128-bit FNV-1a fingerprint for change detection. The publisher handles package
/// authentication.
pub(crate) fn digest(bytes: &[u8]) -> u128 {
    // Content change detection only. Package authentication remains with the publisher.
    bytes
        .iter()
        .fold(0x6c62272e07bb014262b821756295c58d, |h, b| {
            (h ^ u128::from(*b)).wrapping_mul(0x1000000000000000000013b)
        })
}

impl Project {
    /// Test for branching, repetition, routing or imported fragments that expand keyed content.
    pub fn dynamic(&self, node: &Node, names: &BTreeMap<String, String>) -> bool {
        matches!(node.tag.as_str(), "for" | "if" | "match" | "outlet")
            || names
                .get(&node.tag)
                .is_some_and(|target| self.components[target].fragment_has_keys)
    }

    /// Resolve mounts, validate templates and styles, and collect bounded layout sources for
    /// separate binding. Preview mode also records editable slots.
    pub fn load(
        entry: &Path,
        assets: Option<&Path>,
        mounts: &[String],
        preview: Option<crate::preview::Draft>,
    ) -> Result<Self> {
        let installed = preview.as_ref().is_some_and(|p| p.files.is_some());
        let parent = entry
            .parent()
            .filter(|p| !p.as_os_str().is_empty())
            .unwrap_or_else(|| Path::new("."));
        let root = if installed {
            parent.to_owned()
        } else {
            location(parent)?
        };
        let mut project = Self {
            preview,
            layouts: BTreeMap::new(),
            root,
            asset_root: assets.map(location).transpose()?,
            files: BTreeMap::new(),
            assets: Vec::new(),
            pixels: Vec::new(),
            stack: Vec::new(),
            total: 0,
            mounts: Vec::new(),
            components: BTreeMap::new(),
            styles: Vec::new(),
            shared: Sheet::default(),
        };
        let entry = if installed {
            relative(entry, &project.root)?
        } else {
            relative(&location(entry)?, &project.root)?
        };
        if !entry.ends_with(".studio.html") {
            return Err("entry must be a .studio.html file".into());
        }
        if let Some(draft) = &mut project.preview {
            draft.pin(&Span::start(&entry), &mounts.join("\n"));
        }
        project.mounts.push((entry.clone(), Host::Entry));
        project.load_file(&entry, false)?;
        for name in mounts {
            let (name, host) = name
                .strip_prefix("owner:")
                .map_or((name.as_str(), Host::View), |path| (path, Host::Owner));
            let file = project
                .resolve(name, false, &project.root)
                .map_err(|error| Span::start(name).error(error))?;
            if !file.ends_with(".studio.html")
                || project.mounts.iter().any(|(path, _)| path == &file)
            {
                return Err(format!("duplicate or invalid mount '{name}'"));
            }
            project.mounts.push((file.clone(), host));
            project.load_file(&file, false)?;
        }
        let mut layouts = Vec::new();
        if let Some(files) = project.preview.as_ref().and_then(|p| p.files.as_ref()) {
            for name in files.keys() {
                if !name.starts_with("layouts/") {
                    return Err(format!("{name}:1:1: orphan site module"));
                }
                layouts.push(name.clone());
            }
        } else {
            project.orphans(&project.root, 0, &mut layouts)?;
        }
        if !layouts.is_empty() {
            let index = crate::reader::INDEX;
            let mut bytes = 0;
            for name in &layouts {
                let source = project.read_input(name, false)?;
                bytes += source.len();
                if bytes > crate::reader::MAX_BYTES || layouts.len() > crate::reader::MAX_FILES {
                    return Err(Span::start(name).error("layout source limit exceeded"));
                }
                let imports = if name == index {
                    layouts.iter().filter(|p| *p != index).cloned().collect()
                } else {
                    Vec::new()
                };
                project.files.insert(
                    name.clone(),
                    Source {
                        digest: digest(&source),
                        imports,
                        origin: None,
                        asset: None,
                    },
                );
                project.layouts.insert(
                    name.clone(),
                    String::from_utf8(source)
                        .map_err(|_| Span::start(name).error("expected UTF-8 input"))?,
                );
            }
            project
                .files
                .get_mut(&entry)
                .unwrap()
                .imports
                .push(index.into());
        }
        project.styles = project
            .shared
            .resolve(&project.shared, project.preview.as_mut())?;
        for (name, component) in &mut project.components {
            component.styles = component
                .local
                .resolve(&project.shared, project.preview.as_mut())?;
            if let Some(item) = component.template.menu.first()
                && !project.mounts.iter().any(|(path, _)| path == name)
            {
                return Err(item.at.error("a native menu requires a mounted template"));
            }
            validate(&component.template, name == &entry)?;
        }
        if let Some(draft) = &mut project.preview {
            for (name, (at, value)) in project.shared.dimensions()? {
                draft.pin(at, &format!("{name} {value:?}"));
            }
            draft.finish(&Span::start(&entry))?;
        }
        Ok(project)
    }

    /// Collect bounded layout files in deterministic order and reject unreachable site modules.
    fn orphans(&self, dir: &Path, depth: usize, layouts: &mut Vec<String>) -> Result<()> {
        if depth > MAX_IMPORT_DEPTH {
            return Err("site directory nesting limit exceeded".into());
        }
        let mut files = fs::read_dir(dir)
            .map_err(|err| err.to_string())?
            .collect::<std::io::Result<Vec<_>>>()
            .map_err(|err| err.to_string())?;
        files.sort_by_key(|f| f.file_name());
        for file in files {
            let path = file.path();
            let kind = file.file_type().map_err(|err| err.to_string())?;
            if kind.is_dir() {
                self.orphans(&path, depth + 1, layouts)?;
            } else if path.starts_with(self.root.join("layouts")) {
                let name = relative(&path, &self.root)?;
                if !kind.is_file() || layouts.len() >= crate::reader::MAX_FILES {
                    return Err(
                        Span::start(&name).error("expected a bounded set of regular layout files")
                    );
                }
                layouts.push(name);
            } else if let Some(name) = path.to_str()
                && (name.ends_with(".studio.html") || name.ends_with(".scss"))
            {
                let name = relative(&location(&path)?, &self.root)?;
                if !self.files.contains_key(&name) {
                    return Err(format!("{name}:1:1: orphan site module"));
                }
            }
        }
        Ok(())
    }

    /// Resolve imports relative to their source or the asset root. Reject absolute paths, URLs and
    /// paths escaping the selected root.
    fn resolve(&self, name: &str, asset: bool, base: &Path) -> Result<String> {
        let path = Path::new(name);
        if path.is_absolute() || name.contains("://") || name.is_empty() {
            return Err(format!("expected relative path, found '{name}'"));
        }
        let (base, root) = if asset {
            let assets = self
                .asset_root
                .as_deref()
                .ok_or("asset imports require --assets")?;
            (assets, assets)
        } else {
            (base, self.root.as_path())
        };
        if let Some(files) = self.preview.as_ref().and_then(|p| p.files.as_ref()) {
            let mut candidate = base
                .strip_prefix(root)
                .map_err(|_| "import escapes its project root")?
                .to_owned();
            for part in path.components() {
                match part {
                    std::path::Component::Normal(name) => candidate.push(name),
                    std::path::Component::CurDir => {}
                    std::path::Component::ParentDir if candidate.pop() => {}
                    _ => return Err("import escapes its project root".into()),
                }
            }
            let local = relative(&candidate, Path::new(""))?;
            if !files.contains_key(&local) && !self.files.contains_key(&local) {
                return Err(format!("cannot open '{name}'"));
            }
            return Ok(local);
        }
        let canonical = base
            .join(path)
            .canonicalize()
            .map_err(|err| format!("cannot open '{name}': {err}"))?;
        let normal = relative(&canonical, root)?;
        if asset {
            Ok(format!("@assets/{normal}"))
        } else {
            Ok(normal)
        }
    }

    /// Check the required suffix, exclude layout modules and load the dependency. Record each edge
    /// once and preserve the first import location.
    fn import(&mut self, at: &Span, importer: &str, name: &str, extension: &str) -> Result<String> {
        let asset = extension.is_empty();
        let parent = self.root.join(importer);
        let path = self
            .resolve(name, asset, parent.parent().unwrap())
            .map_err(|e| at.error(e))?;
        if !asset && path.starts_with("layouts/") {
            return Err(at.error("runtime layouts cannot be imported as compiled components"));
        }
        if !path.ends_with(extension) {
            return Err(at.error(format!("expected {extension} import, found '{name}'")));
        }
        self.load_file(&path, asset).map_err(|e| {
            if asset {
                at.error(e)
            } else {
                format!("{e}\n    imported at {at}")
            }
        })?;
        self.files
            .get_mut(&path)
            .unwrap()
            .origin
            .get_or_insert_with(|| at.clone());
        let imports = &mut self.files.get_mut(importer).unwrap().imports;
        if !imports.contains(&path) {
            imports.push(path.clone());
        }
        Ok(path)
    }

    /// Read a regular file or consume its pinned handle. Enforce per-file and project byte limits
    /// and check capacity before registration.
    fn read_input(&mut self, name: &str, asset: bool) -> Result<Vec<u8>> {
        let path = if asset {
            self.asset_root
                .as_ref()
                .unwrap()
                .join(name.strip_prefix("@assets/").unwrap())
        } else {
            self.root.join(name)
        };
        let mut bytes = Vec::new();
        let limit = if asset { MAX_ASSET } else { MAX_INPUT };
        let opened = if let Some(files) = self.preview.as_mut().and_then(|p| p.files.as_mut()) {
            use std::os::fd::AsRawFd;
            let pin = files
                .remove(name)
                .ok_or_else(|| format!("{name}:1:1: missing site module"))?;
            fs::File::open(format!("/proc/self/fd/{}", pin.as_raw_fd()))
        } else {
            if !path.is_file() {
                return Err(format!("{name}: expected an ordinary file"));
            }
            fs::File::open(path)
        };
        opened
            .and_then(|f| f.take(limit as u64 + 1).read_to_end(&mut bytes))
            .map_err(|err| format!("{name}:1:1: {err}"))?;
        self.total += bytes.len();
        if bytes.len() > limit || self.total > MAX_GRAPH || self.files.len() >= MAX_FILES {
            return Err(format!(
                "{name}:1:1: input size or file count limit exceeded"
            ));
        }
        Ok(bytes)
    }

    /// Load a canonical input once, rejecting cycles and excessive import depth. Installed previews
    /// reuse the program’s compiled assets.
    fn load_file(&mut self, name: &str, asset: bool) -> Result<()> {
        if self.stack.iter().any(|path| path == name) {
            return Err(format!("import cycle through '{name}'"));
        }
        if self.stack.len() >= MAX_IMPORT_DEPTH {
            return Err("import depth limit exceeded".into());
        }
        if self.files.contains_key(name) {
            return Ok(());
        }
        if !asset && name.starts_with("layouts/") {
            return Err(Span::start(name).error("layout files cannot be compiled mounts"));
        }
        let bytes = self.read_input(name, asset)?;
        let at = Span::start(name);
        let index = if asset {
            if bytes.is_empty() {
                return Err(at.error("empty asset"));
            }
            let image = match Path::new(name).extension().and_then(|e| e.to_str()) {
                Some("otf" | "ttf") => None,
                extension => Some(
                    crate::raster::decode(extension, &bytes, &mut self.pixels, MAX_GRAPH)
                        .map_err(|e| at.error(e))?,
                ),
            };
            self.assets.push(Asset {
                name: name.to_owned(),
                image,
            });
            Some(self.assets.len() - 1)
        } else {
            None
        };
        self.files.insert(
            name.to_owned(),
            Source {
                digest: digest(&bytes),
                imports: Vec::new(),
                origin: None,
                asset: index,
            },
        );
        if asset {
            if let Some(draft) = &mut self.preview {
                draft.assets.push(self.files[name].digest);
            }
            return Ok(());
        }
        self.stack.push(name.to_owned());
        let source = String::from_utf8(bytes).map_err(|_| at.error("expected UTF-8 input"))?;
        if name.ends_with(".scss") {
            let mut sheet = Sheet::parse(at, &source, self.preview.is_some())?;
            self.style_imports(name, &sheet)?;
            if let Some(draft) = &mut self.preview {
                draft.source(name, &source, std::mem::take(&mut sheet.ranges), None)?;
            }
            self.shared.merge(sheet)?;
        } else {
            let template = Cursor::new(at, &source).template()?;
            let mut names = BTreeMap::new();
            let mut assets = BTreeMap::new();
            for node in &template.imports {
                if let Some(path) = node.get("style") {
                    node.only(&["style"])?;
                    self.import(&path.at, name, path.literal()?, ".scss")?;
                    continue;
                }
                let asset = node.get("asset").is_some();
                let symbol = if asset { "asset" } else { "component" };
                node.only(&[symbol, "from"])?;
                let alias = node.literal(symbol)?;
                if !identifier(alias)
                    || !alias.starts_with(char::is_uppercase)
                    || names.contains_key(alias)
                    || assets.contains_key(alias)
                {
                    return Err(node
                        .at
                        .error(format!("invalid or duplicate import '{alias}'")));
                }
                let path = node.need("from")?;
                // The launch graph pins the exact import, and the installed
                // program already owns the font or decoded image bytes.
                if asset && self.preview.as_ref().is_some_and(|p| p.files.is_some()) {
                    path.literal()?;
                    continue;
                }
                let file = self.import(
                    &path.at,
                    name,
                    path.literal()?,
                    if asset { "" } else { ".studio.html" },
                )?;
                if asset {
                    let index = self.files[&file]
                        .asset
                        .ok_or_else(|| path.at.error("expected a font or local image"))?;
                    assets.insert(alias.into(), index);
                } else {
                    names.insert(alias.into(), file);
                }
            }
            let mut local = Sheet::default();
            for (at, source) in &template.styles {
                let sheet = Sheet::parse(at.clone(), source, self.preview.is_some())?;
                if let Some((at, _)) = sheet.exports.first() {
                    return Err(at.error("a component-local token cannot be exported"));
                }
                self.style_imports(name, &sheet)?;
                local.merge(sheet)?;
            }
            if let Some(draft) = &mut self.preview {
                draft.source(
                    name,
                    &source,
                    std::mem::take(&mut local.ranges),
                    Some((&template, &names)),
                )?;
            }
            let mut parts = BTreeSet::new();
            let mut has_state = template
                .declarations
                .iter()
                .any(|d| matches!(d.binding, Binding::State { .. }));
            for node in descendants(&template.children) {
                has_state |= names
                    .get(&node.tag)
                    .is_some_and(|file| self.components[file].has_state);
                if let Some(part) = node.get("part") {
                    let part = part.literal()?;
                    if !style::class_name(part) || !parts.insert(part.to_owned()) {
                        return Err(node.at.error(format!("duplicate or invalid part '{part}'")));
                    }
                }
            }
            let fragment_has_keys = template
                .children
                .iter()
                .any(|node| node.tag == "slot" || self.dynamic(node, &names));
            self.components.insert(
                name.into(),
                Component {
                    fragment_has_keys,
                    has_state,
                    template,
                    names,
                    assets,
                    parts,
                    styles: Vec::new(),
                    local,
                },
            );
        }
        self.stack.pop();
        Ok(())
    }

    /// Resolve each stylesheet dependency relative to the importing file.
    fn style_imports(&mut self, name: &str, sheet: &Sheet) -> Result<()> {
        for (at, path) in &sheet.imports {
            self.import(at, name, path, ".scss")?;
        }
        Ok(())
    }

    /// Serialize the entry, ordered mounts and dependency fingerprints as a JSON manifest.
    pub fn manifest(&self) -> String {
        let files: Vec<_> = self
            .files
            .iter()
            .map(|(name, file)| {
                let imports = file
                    .imports
                    .iter()
                    .map(|i| json(i))
                    .collect::<Vec<_>>()
                    .join(",");
                format!(
                    r#"{{"path":{},"digest":"fnv1a128:{:032x}","asset":{},"imports":[{}]}}"#,
                    json(name),
                    file.digest,
                    file.asset.is_some(),
                    imports
                )
            })
            .collect();
        let mounts = self
            .mounts
            .iter()
            .map(|(path, host)| match host {
                Host::Owner => json(&format!("owner:{path}")),
                Host::Entry | Host::View => json(path),
            })
            .collect::<Vec<_>>()
            .join(",");
        format!(
            "{{\"entry\":{},\"mounts\":[{mounts}],\"files\":[\n{}\n]}}\n",
            json(&self.mounts[0].0),
            files.join(",\n")
        )
    }

    /// Pair each imported file with its first recorded import location in project name order.
    pub fn origins(&self) -> impl Iterator<Item = (&str, &Span)> {
        self.files
            .iter()
            .filter_map(|(name, source)| source.origin.as_ref().map(|at| (name.as_str(), at)))
    }
}

/// Borrow a node forest in depth-first order with each parent preceding its children.
pub fn descendants(nodes: &[Node]) -> Vec<&Node> {
    /// Append each subtree to the caller's traversal buffer in document order.
    fn collect<'a>(list: &'a [Node], nodes: &mut Vec<&'a Node>) {
        for child in list {
            nodes.push(child);
            collect(&child.children, nodes);
        }
    }
    let mut result = Vec::new();
    collect(nodes, &mut result);
    result
}

/// Preserve the field descriptor through a chain of pure aliases. An ordinary
/// read of a presentation input remains a normal Rust borrow.
pub fn field_aliases<'a>(project: &Project, component: &'a Component) -> BTreeSet<&'a str> {
    let template = &component.template;
    /// Collect unqualified edit targets through both arms of nested conditionals.
    fn edits<'a>(body: &'a [Statement], aliases: &mut BTreeSet<&'a str>) {
        for statement in body {
            match statement {
                Statement::Edit(_, changes) => {
                    for (path, _) in changes {
                        if path.len() == 1 {
                            aliases.insert(&path[0]);
                        }
                    }
                }
                Statement::If(_, yes, no) => {
                    edits(yes, aliases);
                    edits(no, aliases);
                }
                _ => {}
            }
        }
    }
    let mut aliases = BTreeSet::new();
    // Generated <Feature>Draft inputs project fields even when a view only
    // reads their value or presence. The draft's own editable flag stays
    // ordinary, as do members of presentation inputs with the same names.
    let mut drafts = BTreeSet::new();
    for declaration in &template.declarations {
        let name = declaration.name.as_str();
        match &declaration.binding {
            Binding::Input { ty, .. } if ty != "Draft" && ty.ends_with("Draft") => {
                drafts.insert(name);
            }
            Binding::Derive(Expr {
                term: Term::Path(path),
                ..
            }) if drafts.contains(path[0].as_str()) => {
                if path.len() == 1 {
                    drafts.insert(name);
                } else if path[1..] != ["editable"] {
                    aliases.insert(name);
                }
            }
            _ => {}
        }
    }
    for node in descendants(&template.children)
        .into_iter()
        .chain(descendants(&template.routes))
    {
        let callee = component
            .names
            .get(&node.tag)
            .map(|path| &project.components[path].template);
        for (name, expr) in &node.attrs {
            let reference = match &expr.term {
                Term::Call(path, args) if path == &["fieldId"] || path == &["fieldConstraint"] => {
                    args.first()
                }
                _ if name == "bind"
                    || matches!(callee.and_then(|template| template.binding(name)),
                    Some(Binding::Prop(ty, _)) if ty == "Field") =>
                {
                    Some(expr)
                }
                _ => None,
            };
            if let Some(Expr {
                term: Term::Path(path),
                ..
            }) = reference
                && path.len() == 1
            {
                aliases.insert(path[0].as_str());
            }
        }
    }
    for action in &template.actions {
        edits(&action.body, &mut aliases);
    }
    for declaration in template.declarations.iter().rev() {
        if let Binding::Derive(Expr {
            term: Term::Call(path, args),
            ..
        }) = &declaration.binding
            && (path == &["fieldId"] || path == &["fieldConstraint"])
            && let [
                Expr {
                    term: Term::Path(alias),
                    ..
                },
            ] = args.as_slice()
            && alias.len() == 1
        {
            aliases.insert(&alias[0]);
        }
        if aliases.contains(declaration.name.as_str())
            && let Binding::Derive(Expr {
                term: Term::Path(path),
                ..
            }) = &declaration.binding
            && path.len() == 1
        {
            aliases.insert(&path[0]);
        }
    }
    aliases
}

/// Content policy enforced when validating a primitive element.
#[derive(Clone, Copy, PartialEq)]
pub enum Content {
    /// The element cannot contain child content.
    Empty,
    /// The element accepts textual content.
    Text,
    /// The element may contain nested markup.
    Children,
}

/// Attributes shared by primitive tags before tag-specific validation.
const COMMON: &[&str] = &[
    "id",
    "optional-id",
    "class",
    "part",
    "title",
    "title-for",
    "busy",
    "invalid",
];

impl InputKind {
    /// Return the literal spelling accepted by the input type attribute.
    pub fn name(self) -> &'static str {
        match self {
            Self::Checkbox => "checkbox",
            Self::Radio => "radio",
            Self::Text => "text",
            Self::Number => "number",
            Self::Range => "range",
        }
    }
}

/// Attribute sets indexed by control kind and whether a field binding is present.
const INPUTS: &[(InputKind, bool, &[&str])] = &[
    (
        InputKind::Radio,
        false,
        &["type", "disabled", "checked", "label", "on:press"],
    ),
    (
        InputKind::Checkbox,
        false,
        &[
            "type",
            "disabled",
            "checked",
            "label",
            "focusable",
            "on:change",
        ],
    ),
    (
        InputKind::Checkbox,
        true,
        &["type", "disabled", "bind", "cadence", "label", "focusable"],
    ),
    (
        InputKind::Text,
        true,
        &["type", "disabled", "bind", "cadence", "placeholder"],
    ),
    (
        InputKind::Number,
        true,
        &[
            "type",
            "disabled",
            "bind",
            "cadence",
            "typed-only",
            "min",
            "max",
        ],
    ),
    (
        InputKind::Number,
        false,
        &[
            "type",
            "disabled",
            "value",
            "value-type",
            "constraint",
            "min",
            "max",
            "step",
            "typed-only",
            "ignore-scroll",
            "ignore-buttons",
            "on:change",
            "on:submit",
        ],
    ),
    (
        InputKind::Text,
        false,
        &[
            "type",
            "readonly",
            "disabled",
            "value",
            "placeholder",
            "on:change",
            "on:submit",
            "on:focus",
        ],
    ),
    (
        InputKind::Range,
        false,
        &[
            "type",
            "disabled",
            "focusable",
            "value",
            "min",
            "max",
            "step",
            "on:change",
            "on:release",
        ],
    ),
];

/// Names of dimensions that accept typed values.
pub const DIMENSIONS: &[&str] = &["width", "height", "max-width", "gap", "font-size"];

/// Primitive tag vocabulary with each tag's content policy and allowed attributes.
const ELEMENTS: &[(&str, Content, &[&str])] = &[
    (
        "div",
        Content::Children,
        &[
            "key",
            "on:escape",
            "on:dismiss",
            "return-focus",
            "hidden",
            "suspend",
            "inert",
            "opaque",
            "remember",
            "reveal",
            "layout",
            "slot",
            "animate-resize",
            "detail-after",
            "columns",
        ],
    ),
    ("span", Content::Text, &["hint-for"]),
    ("h2", Content::Text, &[]),
    ("h3", Content::Text, &[]),
    ("label", Content::Text, &["for"]),
    (
        "button",
        Content::Children,
        &[
            "key",
            "selected",
            "disabled",
            "focusable",
            "on:press",
            "interaction",
        ],
    ),
    ("hr", Content::Empty, &[]),
    (
        "img",
        Content::Empty,
        &["src", "alt", "disabled", "selected"],
    ),
    ("progress", Content::Empty, &["value"]),
    (
        "select",
        Content::Empty,
        &[
            "items",
            "as",
            "selected",
            "label",
            "option-id",
            "placeholder",
            "disabled",
            "wheel",
            "on:change",
        ],
    ),
    ("input", Content::Empty, &[]),
];

/// Build the language reference from the accepted elements, controls and style properties.
pub fn reference() -> String {
    let mut reference = format!("Common attributes: {}\n", COMMON.join(", "));
    for (tag, _, attrs) in ELEMENTS {
        reference.push_str(&format!("<{tag}> {}\n", attrs.join(", ")));
    }
    for (kind, bound, attrs) in INPUTS {
        let ty = kind.name();
        let form = if *bound { "bind" } else { "callback" };
        reference.push_str(&format!(
            "<input type=\"{ty}\"> ({form}) {}\n",
            attrs.join(", ")
        ));
    }
    reference.push_str(&format!("Typed dimensions: {}\n", DIMENSIONS.join(", ")));
    reference.push_str("<menu><button command=\"Copy\">Copy</button></menu> declares native commands on a mounted template.\n");
    reference.push_str("Use @export $token; for a shared fixed pixel dimension.\n");
    reference.push_str("checked(IntegerType, value) returns an optional exact integer.\n");
    reference.push_str("fieldId(field) and fieldConstraint(field) read a projected Field.\n");
    reference
        .push_str("A required slot may use keyed=\"U64\" for an integer-keyed native column.\n");
    reference.push_str("An unkeyed vector of native children uses many={true} as the only child of a pure div. A grid may bind columns to Usize.\n");
    reference.push_str("A native slot can map its message type with on:message.\n");
    reference.push_str(
        "A select reads a prop list [Type] through items and uses as to bind each label.\n",
    );
    reference.push_str("A grid with detail-after inserts its first div after the selected row.\n");
    reference.push_str("An optional native slot may use absolute={true} after a stack base.\n");
    reference.push_str("Pure layout components may bind on:press or on:escape to a prop of type Action?. An absent message disables the action.\n");
    reference
        .push_str("A button with an Interaction prop accepts one child and authored dimensions.\n");
    reference.push_str("A div with layout=\"region\" supplies unique direct div children with slot=\"name\" to layouts/index.studio.html.\n");
    reference.push_str(&format!("Properties: {}\n", style::reference()));
    reference
}

/// Editing route selected from an input's type and attributes.
#[derive(Clone, Copy)]
pub enum Edit<'a> {
    /// Display an unbound text value with editing disabled. Validation requires literal true.
    ReadOnly(
        /// Borrow the readonly attribute for validation of the literal and conflicting editing
        /// attributes.
        &'a Expr,
    ),
    /// Activate a radio control through its press action.
    Press,
    /// Write directly to a projected field with the specified update timing.
    Bound {
        /// Expression identifying the field receiving edits.
        field: &'a Expr,
        /// Update immediately by default or debounce delivery when requested by the binding.
        cadence: &'a str,
    },
    /// Report changes to a callback with an optional value constraint.
    Change {
        /// Explicit constraint expression borrowed from the control, when supplied.
        constraint: Option<&'a Expr>,
    },
}

/// Resolved control form used by validation, styling and emission.
#[derive(Clone, Copy)]
pub struct Input<'a> {
    /// Widget category selected by the literal type attribute.
    pub kind: InputKind,
    /// Mechanism for delivering or suppressing changes.
    pub edit: Edit<'a>,
    /// Permitted attribute names for this particular form.
    attrs: &'static [&'static str],
}

impl Node {
    /// Resolve an input's form and cadence, returning no descriptor for other tags.
    pub fn input(&self) -> Result<Option<Input<'_>>> {
        if self.tag != "input" {
            return Ok(None);
        }
        let ty = self.literal("type")?;
        let field = self.get("bind");
        let form = INPUTS
            .iter()
            .find(|(kind, bound, _)| kind.name() == ty && *bound == field.is_some());
        if let Some((kind, _, _)) = form
            && ((*kind == InputKind::Number && self.get("placeholder").is_some())
                || (*kind == InputKind::Text && self.get("typed-only").is_some()))
        {
            return Err(self
                .at
                .error("input type conflicts with an editing attribute"));
        }
        let cadence = match self.get("cadence") {
            Some(expr) => match expr.literal()? {
                valid @ ("immediate" | "debounced") => valid,
                _ => return Err(expr.at.error("unsupported input cadence")),
            },
            None => "immediate",
        };
        let &(kind, _, attrs) =
            form.ok_or_else(|| self.at.error("unsupported input type or binding"))?;
        let edit = if let Some(readonly) = self.get("readonly") {
            Edit::ReadOnly(readonly)
        } else if kind == InputKind::Radio {
            Edit::Press
        } else if let Some(field) = field {
            Edit::Bound { field, cadence }
        } else {
            Edit::Change {
                constraint: self.get("constraint"),
            }
        };
        Ok(Some(Input { kind, edit, attrs }))
    }
}

impl Input<'_> {
    /// Test whether a binding or explicit constraint supplies editing limits.
    pub fn constrained(self) -> bool {
        matches!(
            self.edit,
            Edit::Bound { .. }
                | Edit::Change {
                    constraint: Some(_)
                }
        )
    }

    /// Resolve the change payload type, defaulting number inputs to F32. Calling this for a radio
    /// button panics.
    pub fn event_type(self, node: &Node) -> Result<&str> {
        match self.kind {
            InputKind::Checkbox => Ok("Bool"),
            InputKind::Text => Ok("Text"),
            InputKind::Range => Ok("F32"),
            InputKind::Radio => unreachable!("radio uses press"),
            InputKind::Number => match node.get("value-type") {
                Some(expr) => match expr.literal()? {
                    ty @ ("I32" | "U32" | "U64" | "F32" | "F64") => Ok(ty),
                    _ => Err(expr.at.error("unsupported numeric value type")),
                },
                None => Ok("F32"),
            },
        }
    }

    /// Validate required values and callbacks for the editing route. Numeric changes without a
    /// constraint require bounds and any literal step must be positive.
    fn validate(self, node: &Node) -> Result<()> {
        match self.edit {
            Edit::ReadOnly(readonly) => {
                if !matches!(readonly.term, Term::Bool(true))
                    || [
                        "on:change",
                        "on:focus",
                        "on:submit",
                        "placeholder",
                        "disabled",
                    ]
                    .iter()
                    .any(|key| node.get(key).is_some())
                {
                    return Err(readonly.at.error(
                        "readonly={true} requires an unbound text value without editing attributes",
                    ));
                }
                node.need("value")?;
            }
            Edit::Press => {
                for name in ["id", "label", "checked", "on:press"] {
                    node.need(name)?;
                }
            }
            Edit::Bound { .. } | Edit::Change { .. } => {
                if self.kind == InputKind::Checkbox {
                    node.need("label")?;
                }
                if let Edit::Change { constraint } = self.edit {
                    node.need(if self.kind == InputKind::Checkbox {
                        "checked"
                    } else {
                        "value"
                    })?;
                    node.need("on:change")?;
                    self.event_type(node)?;
                    if constraint.is_some() {
                        if ["step", "on:submit", "ignore-scroll", "ignore-buttons"]
                            .iter()
                            .any(|key| node.get(key).is_some())
                        {
                            return Err(node
                                .at
                                .error("reflected number editors own step and submission"));
                        }
                    } else if matches!(self.kind, InputKind::Number | InputKind::Range) {
                        node.need("min")?;
                        node.need("max")?;
                    }
                }
                if let Some(Expr {
                    term: Term::Number(step),
                    at,
                }) = node.get("step")
                    && step.parse::<f64>().is_ok_and(|n| n <= 0.0)
                {
                    return Err(at.error("step must be positive"));
                }
            }
        }
        Ok(())
    }
}

/// Validate a primitive's attributes and content and return its policy and optional input
/// descriptor.
pub fn primitive(node: &Node) -> Result<(Content, Option<Input<'_>>)> {
    let Some((_, content, attrs)) = ELEMENTS.iter().find(|(tag, _, _)| *tag == node.tag) else {
        return Err(node.at.error(format!("unsupported element <{}>", node.tag)));
    };
    if node.get("id").is_some() && node.get("optional-id").is_some() {
        return Err(node.at.error("a control has only one id"));
    }
    let input = node.input()?;
    let attrs = input.map_or(*attrs, |input| input.attrs);
    for (key, expr) in &node.attrs {
        if key == "title-for" && (node.get("title").is_none() || node.tag == "button") {
            return Err(expr
                .at
                .error("title-for requires a passive title outside a button"));
        }
        if node.get("interaction").is_some()
            && !matches!(
                key.as_str(),
                "interaction" | "width" | "height" | "class" | "part" | "font-size" | "key"
            )
            && !key.starts_with("class:")
        {
            return Err(expr
                .at
                .error(format!("a native interaction cannot consume '{key}'")));
        }
        if let Some(class) = key.strip_prefix("class:") {
            if !style::class_name(class) {
                return Err(expr.at.error("invalid conditional class"));
            }
        } else if matches!(key.as_str(), "paint:color" | "paint:background") {
            if !matches!(node.tag.as_str(), "div" | "button")
                && !(key == "paint:color" && *content == Content::Text)
                && !(key == "paint:color"
                    && input.is_some_and(|input| input.kind == InputKind::Checkbox))
            {
                return Err(expr.at.error("invalid data paint target"));
            }
        } else if DIMENSIONS.contains(&key.as_str()) {
            let supported = match node.tag.as_str() {
                "div" | "button" => true,
                "input" if key == "font-size" => input.is_some_and(|input| input.kind.labelled()),
                "hr" | "input" | "select" => matches!(key.as_str(), "width" | "max-width"),
                _ => *content == Content::Text && key != "gap",
            };
            if !supported {
                return Err(expr.at.error(format!("incompatible dimension '{key}'")));
            }
        } else if !COMMON.contains(&key.as_str()) && !attrs.contains(&key.as_str()) {
            return Err(expr
                .at
                .error(format!("unknown attribute '{key}' on <{}>", node.tag)));
        }
    }
    if *content == Content::Empty && !node.children.is_empty() {
        return Err(node
            .at
            .error(format!("<{}> cannot have children", node.tag)));
    }
    if node.tag == "div" {
        if node.get("on:dismiss").is_some()
            && !matches!(node.children.as_slice(), [button, branch]
                if button.tag == "button" && branch.tag == "if"
                    && matches!(branch.children.as_slice(), [panel] if panel.tag == "div"))
        {
            return Err(node
                .at
                .error("on:dismiss requires a button followed by a conditional div"));
        }
        if node.get("return-focus").is_some() {
            node.need("on:escape")?;
        }
        if ["inert", "suspend", "hidden"]
            .iter()
            .filter(|key| node.get(key).is_some())
            .count()
            > 1
        {
            return Err(node.at.error("choose one of inert, suspend or hidden"));
        }
    }
    match node.tag.as_str() {
        "div" if node.get("reveal").is_some() || node.get("animate-resize").is_some() => {
            node.need("reveal")?;
            node.need("id")?;
        }
        "label" => {
            node.need("for")?;
        }
        "img" => {
            node.need("src")?;
            node.need("alt")?;
        }
        "input" => input.unwrap().validate(node)?,
        "progress" => {
            node.need("value")?;
        }
        "select" => {
            for attr in ["items", "as", "selected", "label", "on:change"] {
                node.need(attr)?;
            }
        }
        "button" if node.children.is_empty() => {
            return Err(node.at.error("a button needs content"));
        }
        _ => {}
    }
    Ok((*content, input))
}

/// Literal controls belong to a rendered mount. Record them as the emitter
/// expands imports and fills, so each insertion uses the callee's branch.
#[derive(Default)]
pub struct LiteralIds<'a> {
    /// Currently reachable literal IDs mapped to their first use.
    active: BTreeMap<&'a str, &'a Span>,
    /// Insertion order marking which IDs each branch introduced.
    order: Vec<&'a str>,
}

/// Branch bookkeeping that permits exclusive arms to reuse a literal ID.
pub struct Alternatives<'a> {
    /// Length of the ID sequence shared by every arm.
    start: usize,
    /// IDs introduced by previous reachable alternatives.
    earlier: BTreeMap<&'a str, &'a Span>,
    /// Saved parent scope while checking an unreachable arm in isolation.
    suspended: Option<LiteralIds<'a>>,
}

impl<'a> LiteralIds<'a> {
    /// Register a literal control ID and reject empty or concurrently reachable duplicates.
    pub fn record(&mut self, node: &'a Node) -> Result<()> {
        if let Some(value) = node.get("id")
            && let Term::Text(id) = &value.term
        {
            if id.is_empty() {
                return Err(value.at.error("empty literal id"));
            }
            if let Some(first) = self.active.insert(id, &value.at) {
                return Err(value.at.error(format!(
                    "duplicate literal id '{id}', first used at {first}"
                )));
            }
            self.order.push(id);
        }
        Ok(())
    }

    /// Mark the current ID scope as the common prefix of a branch group.
    pub fn alternatives(&self) -> Alternatives<'a> {
        Alternatives {
            start: self.order.len(),
            earlier: BTreeMap::new(),
            suspended: None,
        }
    }
}

impl<'a> Alternatives<'a> {
    /// Keep ancestor IDs live across reachable arms and isolate statically excluded arms for
    /// internal checks.
    pub fn next(&mut self, ids: &mut LiteralIds<'a>, reachable: bool) {
        if let Some(parent) = self.suspended.take() {
            *ids = parent;
        } else {
            for id in ids.order.drain(self.start..) {
                let at = ids.active.remove(id).unwrap();
                self.earlier.entry(id).or_insert(at);
            }
        }
        if !reachable {
            // A fixed prop can exclude an entire arm at this call site.
            // Still validate that arm's own controls against each other.
            self.suspended = Some(std::mem::take(ids));
        }
    }

    /// Restore the parent scope and merge IDs that can occur after the branch group.
    pub fn finish(self, ids: &mut LiteralIds<'a>) {
        if let Some(parent) = self.suspended {
            *ids = parent;
        }
        for (id, at) in self.earlier {
            if ids.active.insert(id, at).is_none() {
                ids.order.push(id);
            }
        }
    }
}

/// Slot names are lexical. Exclusive branches may consume the same slot.
#[derive(Default)]
struct Slots<'a>(
    /// Slot names mapped to insertion points within a lexical scope.
    BTreeMap<&'a str, &'a Node>,
);

impl<'a> Slots<'a> {
    /// Gather slot uses recursively, permitting reuse in mutually exclusive alternatives.
    fn collect(nodes: &'a [Node]) -> Result<Self> {
        let mut occupied = Self::default();
        for node in nodes {
            if node.tag == "slot" {
                occupied.slot(node.slot_name()?, node, false)?;
                continue;
            }
            let children = if node.tag == "if"
                && let Some((otherwise, yes)) = node.children.split_last()
                && otherwise.tag == "else"
            {
                let mut branches = Self::collect(yes)?;
                branches.merge(Self::collect(&otherwise.children)?, true)?;
                branches
            } else if node.tag == "match" {
                let mut branches = Self::default();
                for case in &node.children {
                    branches.merge(Self::collect(&case.children)?, true)?;
                }
                branches
            } else {
                Self::collect(&node.children)?
            };
            occupied.merge(children, false)?;
        }
        Ok(occupied)
    }

    /// Combine slot scopes under the supplied branch exclusivity rule.
    fn merge(&mut self, other: Self, exclusive: bool) -> Result<()> {
        for (name, slot) in other.0 {
            self.slot(name, slot, exclusive)?;
        }
        Ok(())
    }

    /// Reject repeated insertions unless exclusive branches agree on key, message and collection
    /// types.
    fn slot(&mut self, name: &'a str, slot: &'a Node, exclusive: bool) -> Result<()> {
        if let Some(prior) = self.0.insert(name, slot) {
            if !exclusive {
                return Err(slot.at.error(format!("invalid or repeated slot '{name}'")));
            }
            for (attr, label) in [
                ("keyed", "key"),
                ("message", "message"),
                ("many", "collection"),
            ] {
                if prior.get(attr).map(|e| &e.term) != slot.get(attr).map(|e| &e.term) {
                    return Err(slot
                        .at
                        .error(format!("conflicting {label} types for slot '{name}'")));
                }
            }
        }
        Ok(())
    }
}

/// Validate entry-only routing, slot declarations and uses, literal state initializers and action
/// bodies.
pub(crate) fn validate(template: &Template, entry: bool) -> Result<()> {
    let nodes = descendants(&template.children);
    let outlets: Vec<_> = nodes.iter().filter(|n| n.tag == "outlet").collect();
    if template.routes.is_empty() {
        if let Some(node) = outlets.first() {
            return Err(node.at.error("<outlet> requires entry routes"));
        }
    } else {
        let at = &template.routes[0].at;
        if !entry {
            return Err(at.error("routes are entry-only"));
        }
        if outlets.len() != 1 {
            return Err(at.error("routes require one <outlet />"));
        }
        for route in routes(template) {
            route?;
        }
    }
    let mut slots = Slots::collect(&template.children)?;
    for (name, slot) in Slots::collect(&template.routes)?.0 {
        slot.only(&["name"])?;
        if matches!(
            template.binding(name),
            Some(Binding::Slot { optional: true })
        ) {
            return Err(slot.at.error("a native page slot must be required"));
        }
        slots.slot(name, slot, false)?;
    }
    for node in nodes.into_iter().chain(descendants(&template.routes)) {
        if node.tag == "slot" {
            node.only(&["name", "keyed", "absolute", "message", "on:message", "many"])?;
            let name = node.slot_name()?;
            if let Some(many) = node.get("many")
                && (!matches!(
                    template.binding(name),
                    Some(Binding::Slot { optional: false })
                ) || !matches!(many.term, Term::Bool(true))
                    || ["keyed", "absolute", "message", "on:message"]
                        .iter()
                        .any(|name| node.get(name).is_some()))
            {
                return Err(many
                    .at
                    .error("many={true} requires an ordinary required slot"));
            }
            if node.get("message").is_some() || node.get("on:message").is_some() {
                let ty = node.literal("message")?;
                node.need("on:message")?;
                if node.get("keyed").is_some()
                    || node.get("absolute").is_some()
                    || !identifier(ty)
                    || !ty.starts_with(char::is_uppercase)
                {
                    return Err(node
                        .at
                        .error("message requires a named type on an ordinary native slot"));
                }
            }
            if let Some(absolute) = node.get("absolute")
                && (!matches!(
                    template.binding(name),
                    Some(Binding::Slot { optional: true })
                ) || !matches!(absolute.term, Term::Bool(true)))
            {
                return Err(absolute
                    .at
                    .error("absolute={true} requires an optional native slot"));
            }
            if let Some(key) = node.get("keyed")
                && (!matches!(
                    template.binding(name),
                    Some(Binding::Slot { optional: false })
                ) || !matches!(key.literal()?, "U32" | "U64" | "Usize" | "I32" | "I64"))
            {
                return Err(key
                    .at
                    .error("a keyed slot requires an integer key and a required slot"));
            }
            if !matches!(template.binding(name), Some(Binding::Slot { .. }))
                || !node.children.is_empty()
            {
                return Err(node.at.error(format!("invalid or repeated slot '{name}'")));
            }
        }
    }
    for declaration in &template.declarations {
        match &declaration.binding {
            Binding::Slot { .. } if !slots.0.contains_key(declaration.name.as_str()) => {
                return Err(declaration.at.error("slot has no insertion point"));
            }
            Binding::State { value, .. }
                if !matches!(value.term, Term::Text(_) | Term::Number(_) | Term::Bool(_)) =>
            {
                return Err(value.at.error("initial state must be a literal"));
            }
            _ => {}
        }
    }
    for action in &template.actions {
        if action
            .params
            .iter()
            .any(|(name, _)| template.binding(name).is_some())
        {
            return Err(action.at.error("action parameter shadows a binding"));
        }
        validate_body(
            template,
            &action.body,
            &mut vec![action.name.as_str()],
            &mut 0,
        )?;
    }
    Ok(())
}

/// Borrowed route data validated against preceding navigation entries.
#[derive(Clone, Copy)]
pub struct Route<'a> {
    /// Source element containing the route's view content.
    pub node: &'a Node,
    /// Unique member name of the routed FeatureId constant.
    pub feature: &'a str,
    /// Nonempty navigation caption.
    pub label: &'a str,
    /// Identifier binding the feature in the route body.
    pub alias: &'a str,
    /// Unique literal navigation control ID.
    pub id: &'a str,
}

/// Validate routes in order and report malformed entries or repeated features and IDs as
/// encountered.
pub fn routes(template: &Template) -> impl Iterator<Item = Result<Route<'_>>> {
    let mut features = BTreeSet::new();
    let mut ids = BTreeSet::new();
    template.routes.iter().map(move |node| {
        if node.tag != "route" {
            return Err(node.at.error("expected <route>"));
        }
        node.only(&["feature", "label", "id", "as"])?;
        let alias = node.literal("as")?;
        if !identifier(alias) {
            return Err(node.at.error("incomplete route"));
        }
        let label = node.literal("label")?;
        if label.is_empty() || node.children.is_empty() {
            return Err(node.at.error("incomplete route"));
        }
        let id = node.literal("id")?;
        if id.is_empty() || !ids.insert(id) {
            return Err(node.at.error("duplicate navigation id"));
        }
        let value = node.need("feature")?;
        let feature = match &value.term {
            Term::Path(path)
                if path.len() == 2 && path[0] == "FeatureId" && identifier(&path[1]) =>
            {
                path[1].as_str()
            }
            _ => return Err(value.at.error("route requires a FeatureId constant")),
        };
        if !features.insert(feature) {
            return Err(node.at.error("duplicate route"));
        }
        Ok(Route {
            node,
            feature,
            label,
            alias,
            id,
        })
    })
}

/// Effects reachable through an action body and its nested calls.
#[derive(Default)]
struct Flow {
    /// True when a path performs an edit, dispatch or event emission, preventing another owner
    /// operation afterward.
    command: bool,
    /// True when a path emits an event or dispatches without arguments, preventing any subsequent
    /// step.
    terminal: bool,
}

/// Validate targets and arity, restrict each path to one owner operation and reject cycles,
/// excessive expansion or work after a terminal step.
fn validate_body<'a>(
    template: &'a Template,
    body: &'a [Statement],
    active: &mut Vec<&'a str>,
    expanded: &mut usize,
) -> Result<Flow> {
    let mut flow = Flow::default();
    if active.len() > MAX_IMPORT_DEPTH {
        return Err("local action nesting limit exceeded".into());
    }
    for statement in body {
        *expanded += 1;
        if *expanded > MAX_EXPANSION {
            return Err("local action expansion limit exceeded".into());
        }
        let (at, next) = match statement {
            Statement::If(expr, yes, no) => {
                let yes = validate_body(template, yes, active, expanded)?;
                let no = validate_body(template, no, active, expanded)?;
                (
                    &expr.at,
                    Flow {
                        command: yes.command || no.command,
                        terminal: yes.terminal || no.terminal,
                    },
                )
            }
            Statement::Assign(target, expr) => {
                if !matches!(template.binding(target), Some(Binding::State { .. })) {
                    return Err(expr.at.error("an assignment requires local state"));
                }
                (&expr.at, Flow::default())
            }
            Statement::Edit(at, edits) => {
                for (path, _) in edits {
                    if !matches!(
                        template.binding(&path[0]),
                        Some(Binding::Input { .. } | Binding::Derive(_))
                    ) {
                        return Err(at.error("edit requires a field reference"));
                    }
                }
                (
                    at,
                    Flow {
                        command: true,
                        terminal: false,
                    },
                )
            }
            Statement::Dispatch(expr) => {
                let path = match &expr.term {
                    Term::Path(path) | Term::Call(path, _) => path,
                    _ => return Err(expr.at.error("invalid dispatch")),
                };
                if path.len() != 2
                    || !matches!(template.binding(&path[0]), Some(Binding::Input { .. }))
                {
                    return Err(expr.at.error("dispatch requires an input operation"));
                }
                // A synchronous edit returns admission to the controller. A bare
                // owner command transfers control to asynchronous settlement.
                (
                    &expr.at,
                    Flow {
                        command: true,
                        terminal: !matches!(&expr.term, Term::Call(_, args) if !args.is_empty()),
                    },
                )
            }
            Statement::Emit(expr) => {
                if !matches!(&expr.term, Term::Call(path, args) if path.len() == 1 &&
                    matches!(template.binding(&path[0]), Some(Binding::Event { params, .. }) if params.len() == args.len()))
                {
                    return Err(expr.at.error("unknown event or incorrect event arity"));
                }
                (
                    &expr.at,
                    Flow {
                        command: true,
                        terminal: true,
                    },
                )
            }
            Statement::Invoke(expr) => {
                let Term::Call(path, args) = &expr.term else {
                    unreachable!()
                };
                let name = &path[0];
                if name == "restoreFocus" {
                    let nodes = descendants(&template.children);
                    if args.len() != 2
                        || args.iter().any(|arg| {
                            !nodes
                                .iter()
                                .filter_map(|node| node.get("id"))
                                .any(|id| id.term == arg.term)
                        })
                    {
                        return Err(expr
                            .at
                            .error("focus target and scope must be ids in the same template"));
                    }
                    (&expr.at, Flow::default())
                } else {
                    let action = template
                        .action(name)
                        .ok_or_else(|| expr.at.error(format!("unknown action '{name}'")))?;
                    if active.contains(&name.as_str()) {
                        return Err(expr.at.error("recursive action"));
                    }
                    if action.params.len() != args.len() {
                        return Err(expr.at.error("wrong action arity"));
                    }
                    active.push(name);
                    let child = validate_body(template, &action.body, active, expanded)?;
                    active.pop();
                    (&expr.at, child)
                }
            }
        };
        if flow.terminal {
            return Err(at.error("work after asynchronous dispatch"));
        }
        if flow.command && next.command {
            return Err(at.error("two owner operations on the same path"));
        }
        flow.command |= next.command;
        flow.terminal |= next.terminal;
    }
    Ok(flow)
}
