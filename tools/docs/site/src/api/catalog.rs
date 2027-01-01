use super::*;

impl Symbol {
    /// Declarations that can own members or appear as named types in signatures.
    pub(super) fn is_type(&self) -> bool {
        matches!(
            self.kind.as_str(),
            "record"
                | "struct"
                | "class"
                | "enum"
                | "union"
                | "trait"
                | "concept"
                | "typedef"
                | "type_alias"
                | "type"
        )
    }

    /// Prefer exported headers and reachable Rust items over translation-unit helpers.
    fn exposed(&self, member: bool) -> bool {
        if matches!(self.access.as_str(), "private" | "protected") {
            return false;
        }
        match self.language.as_str() {
            "C++" | "CUDA" => {
                let hidden = self.qualified.split("::").any(|part| {
                    matches!(
                        part,
                        "detail" | "details" | "internal" | "{anonymous}" | "(anonymous namespace)"
                    ) || part.ends_with("_internal")
                        || part.ends_with("_detail")
                        || (part.ends_with("()") && part != "operator()")
                });
                !hidden
                    && !self.signature.starts_with("MMLTK_REFLECT_")
                    && self
                        .interface
                        .unwrap_or_else(|| self.file.ends_with(".h") || self.file.ends_with(".hpp"))
                    && (!member || self.access == "public")
            }
            "Rust" => {
                self.access == "public"
                    || self.signature.starts_with("pub ")
                    || self.signature.starts_with("pub(crate)")
                    || self.kind == "variant"
            }
            _ => self.access == "public",
        }
    }

    /// Read through source line wraps and end index descriptions at a sentence boundary.
    pub(super) fn summary(&self) -> String {
        let mut text = self.brief.split_whitespace().collect::<Vec<_>>().join(" ");
        if text.is_empty() {
            return self.signature.clone();
        }
        if let Some(end) = text.find(". ") {
            text.truncate(end + 1);
        }
        text
    }

    /// Display a recognizable type category instead of compiler terminology.
    pub(super) fn category(&self) -> &str {
        match self.kind.as_str() {
            "record" if self.signature.contains("class ") => "class",
            "record" => "struct",
            "typedef" | "type_alias" => "type alias",
            "enum-constant" | "variant" => "value",
            "struct_field" => "field",
            _ => &self.kind,
        }
    }
}

/// Indices refer to positions in a single immutable declaration stream.
pub(super) struct Catalog<'a> {
    /// Common shell and workflow definitions.
    pub site: &'a Site,
    /// Compiler and script declarations in input order.
    pub symbols: &'a [Symbol],
    /// Source aliases preserved for inbound links.
    pub files: BTreeMap<&'a str, Vec<usize>>,
    /// Type pages and callable families, keyed by first declaration.
    pub families: BTreeMap<usize, Vec<usize>>,
    /// One entry per type, callable family or standalone declaration in each capability.
    pub area_items: Vec<Vec<usize>>,
    /// Test excerpts and their source links, shared by the overview and method pages.
    pub examples: BTreeMap<usize, (String, String)>,
    /// Canonical document paths, including those of embedded members.
    pub paths: Vec<String>,
    /// Article addresses shared with the independent coverage traversal.
    pub urls: BTreeMap<&'a str, String>,
    /// Index for explicit compiler relationships.
    pub ids: HashMap<&'a str, usize>,
    /// Owning class, enum or trait for each member.
    pub parent: Vec<Option<usize>>,
    /// Direct members, including declarations in other files.
    pub members: Vec<Vec<usize>>,
    /// Whether each declaration belongs in the primary reference.
    pub exposed: Vec<bool>,
    /// Capability and topic for each entry.
    pub topics: Vec<(usize, usize)>,
    /// Types with the same unqualified spelling.
    pub names: HashMap<&'a str, Vec<usize>>,
    /// Qualified type spellings scoped by language.
    types: HashMap<(&'a str, &'a str), Vec<usize>>,
}

/// Resolve only unique candidates, preferring the local scope when available.
pub(super) fn unique(mut items: impl Iterator<Item = usize>) -> Option<usize> {
    let first = items.next()?;
    items.next().is_none().then_some(first)
}

/// Assign each source file to the most specific configured owner.
fn classify(map: &Map, file: &str) -> Result<(usize, usize)> {
    let path = file.strip_prefix("src/").unwrap_or(file);
    let mut best = None;
    for (a, area) in map.areas.iter().enumerate() {
        for (t, topic) in area.topics.iter().enumerate() {
            for prefix in &topic[1..] {
                if path.starts_with(prefix) && best.is_none_or(|(length, _)| prefix.len() > length)
                {
                    best = Some((prefix.len(), (a, t)));
                }
            }
        }
    }
    best.map(|(_, topic)| topic)
        .ok_or_else(|| format!("No API topic for {file}").into())
}

impl<'a> Catalog<'a> {
    /// Resolve owners before grouping overloads. A member has the same topic as its owner.
    pub fn new(site: &'a Site, symbols: &'a [Symbol]) -> Result<Self> {
        let n = symbols.len();
        let mut catalog = Self {
            site,
            symbols,
            files: BTreeMap::new(),
            families: BTreeMap::new(),
            area_items: vec![vec![]; site.map.areas.len()],
            examples: BTreeMap::new(),
            paths: vec![String::new(); n],
            urls: BTreeMap::new(),
            ids: HashMap::new(),
            parent: vec![None; n],
            members: vec![vec![]; n],
            exposed: vec![false; n],
            topics: vec![(0, 0); n],
            names: HashMap::new(),
            types: HashMap::new(),
        };
        for (i, s) in symbols.iter().enumerate() {
            if catalog.ids.insert(&s.id, i).is_some() {
                return Err(format!("Duplicate symbol {}", s.id).into());
            }
            catalog.files.entry(&s.file).or_default().push(i);
            if s.is_type() {
                catalog.names.entry(&s.name).or_default().push(i);
                catalog
                    .types
                    .entry((&s.language, &s.qualified))
                    .or_default()
                    .push(i);
            }
        }
        for (&file, items) in &catalog.files {
            let topic = classify(&site.map, file)?;
            for &i in items {
                catalog.topics[i] = topic;
            }
        }
        for (i, s) in symbols.iter().enumerate() {
            let parent = if let Some(id) = &s.parent_id {
                let &owner = catalog
                    .ids
                    .get(id.as_str())
                    .ok_or_else(|| format!("Missing receiver {id}"))?;
                (symbols[owner].is_type() || symbols[owner].kind == "variant").then_some(owner)
            } else {
                s.qualified
                    .rsplit_once("::")
                    .and_then(|(prefix, _)| catalog.qualified(s, prefix))
            };
            if let Some(p) = parent {
                catalog.parent[i] = Some(p);
                catalog.members[p].push(i);
            }
            catalog.exposed[i] = s.exposed(parent.is_some());
        }
        for i in 0..n {
            let mut owner = i;
            let mut depth = 0;
            while let Some(p) = catalog.parent[owner] {
                depth += 1;
                if depth > n {
                    return Err("Cyclic symbol ownership".into());
                }
                catalog.exposed[i] &= catalog.exposed[p];
                owner = p;
            }
            catalog.topics[i] = catalog.topics[owner];
        }
        catalog.destinations()?;
        Ok(catalog)
    }

    /// Anonymous and file-local types cannot resolve to a different translation unit.
    fn qualified(&self, s: &Symbol, name: &str) -> Option<usize> {
        let matches = self.types.get(&(s.language.as_str(), name))?;
        let local = unique(
            matches
                .iter()
                .copied()
                .filter(|&j| self.symbols[j].file == s.file),
        );
        if name.contains("anonymous") {
            local
        } else {
            local.or_else(|| unique(matches.iter().copied()))
        }
    }

    /// Walk outwards through lexical scopes before trying a unique exported name.
    pub fn resolve(&self, i: usize, name: &str) -> Option<usize> {
        let s = &self.symbols[i];
        let short = name.rsplit("::").next()?;
        let candidates = self.names.get(short)?;
        let mut scope = self.parent[i]
            .map_or(&s.qualified, |j| &self.symbols[j].qualified)
            .as_str();
        loop {
            if let Some(target) = self.qualified(s, &format!("{scope}::{name}")) {
                return Some(target);
            }
            let Some((outer, _)) = scope.rsplit_once("::") else {
                break;
            };
            scope = outer;
        }
        if name.contains("::") {
            return self.qualified(s, name);
        }
        unique(
            candidates
                .iter()
                .copied()
                .filter(|&j| self.exposed[j] && self.symbols[j].language == s.language),
        )
    }

    /// Name public pages without source line numbers. Keep overload fragments signature-specific.
    fn destinations(&mut self) -> Result<()> {
        let mut families: HashMap<_, usize> = HashMap::new();
        let mut paths = HashSet::new();
        let mut anchors = HashSet::new();
        let mut order: Vec<_> = (0..self.symbols.len()).collect();
        order.sort_by_key(|&i| {
            let s = &self.symbols[i];
            (
                !self.exposed[i],
                self.parent[i].is_some(),
                !s.is_type(),
                &s.file,
                s.line,
            )
        });
        for i in order {
            let s = &self.symbols[i];
            if !s.is_type() && !(s.kind == "function" && self.exposed[i]) {
                continue;
            }
            if s.kind == "function" {
                let key = (&s.language, &s.qualified, self.parent[i], self.topics[i].0);
                if let Some(&root) = families.get(&key) {
                    self.families.get_mut(&root).unwrap().push(i);
                    self.paths[i] = self.paths[root].clone();
                    continue;
                }
                families.insert(key, i);
            }
            let area = &self.site.map.areas[self.topics[i].0];
            let mut route = format!("api/{}/", area.key);
            if !self.exposed[i] {
                route.push_str("internal/");
            }
            if let Some(p) = self.parent[i] {
                write!(route, "{}/", slug(&self.symbols[p].name))?;
            }
            if s.name.starts_with('~') {
                route.push_str("destroy-");
            }
            route.push_str(&slug(&s.name));
            if route.ends_with("/index") {
                route.push_str("-symbol");
            }
            let mut path = format!("{route}.html");
            if !paths.insert(path.clone()) {
                let key = format!("{} {} {} {}", s.language, s.kind, s.qualified, s.file);
                path = format!("{route}-{}.html", anchor(&key));
                if !paths.insert(path.clone()) {
                    path = format!("{route}-{}.html", anchor(&s.id));
                    if !paths.insert(path.clone()) {
                        return Err(format!("Duplicate path {path}").into());
                    }
                }
            }
            self.paths[i] = path;
            self.families.insert(i, vec![i]);
            if let Some(example) = reference::example(&s.qualified)? {
                self.examples.insert(i, example);
            }
        }
        for (i, s) in self.symbols.iter().enumerate() {
            if self.paths[i].is_empty() {
                // A Rust variant and its payload fields share the enclosing enum page.
                let mut owner = self.parent[i];
                while let Some(j) = owner {
                    if self.families.contains_key(&j) {
                        break;
                    }
                    owner = self.parent[j];
                }
                self.paths[i] =
                    owner.map_or_else(|| reference_path(&s.file), |j| self.paths[j].clone());
            }
            if self.families.contains_key(&i)
                || (self.parent[i].is_none()
                    && self.paths[i] == reference_path(&s.file)
                    && !matches!(s.kind.as_str(), "using" | "namespace" | "namespace-alias"))
            {
                self.area_items[self.topics[i].0].push(i);
            }
            let key = format!("{} {} {} {}", s.language, s.kind, s.qualified, s.signature);
            let mut url = format!("{}#{}", self.paths[i], anchor(&key));
            if !anchors.insert(url.clone()) {
                url = format!("{}#decl-{}", self.paths[i], anchor(&s.id));
                if !anchors.insert(url.clone()) {
                    return Err(format!("Duplicate address {url}").into());
                }
            }
            self.urls.insert(&s.id, url);
        }
        Ok(())
    }

    /// Link to a page for a family or directly to an embedded declaration.
    pub fn href(&self, i: usize) -> String {
        if self.families.contains_key(&i) {
            seo::local(&self.paths[i])
        } else {
            seo::local(&self.urls[self.symbols[i].id.as_str()])
        }
    }
}
