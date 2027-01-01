//! The compiled capability boundary for runtime documents. Source spans map
//! static nodes to small indices. The installed application sees only reusable
//! slot signatures, target types, class names, and already decoded images.
use crate::diagnostic::{Result, SourceMap, Span};
use crate::parser::Node;
use crate::reader::{self, Bindings, Target};
use crate::resolve::{Project, descendants};
use std::collections::{BTreeMap, BTreeSet};

/// Collect the layout capabilities a document may address, borrowing static node names from the
/// resolved project.
#[derive(Default)]
pub struct Layouts<'p> {
    /// Region names paired with their exact ordered slot signatures.
    regions: Vec<(&'p str, Vec<&'p str>)>,
    /// Style targets and the classes available at each deduplicated target index.
    targets: Vec<(Target<'p>, Vec<&'p str>)>,
    /// Map each imported image path to its compiled asset index, excluding font imports.
    assets: BTreeMap<&'p str, usize>,
    /// Translate a static node's source span to its target index.
    pub sites: BTreeMap<&'p Span, usize>,
    /// Locate a slot by source span as a pair of region and child indices.
    pub slots: BTreeMap<&'p Span, (usize, usize)>,
    /// Record the parsed export structure for comparing document bindings.
    pub signature: String,
}

/// Traverse descendants of both the ordinary component body and its route branches.
fn nodes(project: &Project) -> impl Iterator<Item = &Node> {
    project.components.values().flat_map(|component| {
        descendants(&component.template.children)
            .into_iter()
            .chain(descendants(&component.template.routes))
    })
}

impl<'p> Layouts<'p> {
    /// Register a valid layout with one to 64 distinct direct div slots. Reused names must have
    /// identical slot order.
    fn region(&mut self, node: &'p Node) -> Result<()> {
        let name = node.literal("layout")?;
        if !reader::sheet::class_name(name) || node.children.is_empty() || node.children.len() > 64
        {
            return Err(node
                .at
                .error("a layout needs a valid name and 1–64 slot divs"));
        }
        let mut slots = Vec::new();
        for child in &node.children {
            if child.tag != "div" {
                return Err(child
                    .at
                    .error("expected a direct div with a layout slot name"));
            }
            let key = child.literal("slot")?;
            if !reader::sheet::class_name(key) || slots.contains(&key) {
                return Err(child
                    .at
                    .error(format!("duplicate or invalid layout slot '{key}'")));
            }
            slots.push(key);
        }
        let index = if let Some(index) = self.index(name) {
            if self.regions[index].1 != slots {
                return Err(node
                    .at
                    .error(format!("ambiguous slot signature for layout '{name}'")));
            }
            index
        } else {
            self.regions.push((name, slots));
            self.regions.len() - 1
        };
        for (i, child) in node.children.iter().enumerate() {
            self.slots.insert(&child.at, (index, i));
        }
        Ok(())
    }

    /// Find the first registered region with this name or return no index.
    pub fn index(&self, name: &str) -> Option<usize> {
        self.regions.iter().position(|(key, _)| *key == name)
    }

    /// Borrow the class list for a known target index. An out-of-range index panics.
    pub fn classes(&self, index: usize) -> &[&str] {
        &self.targets[index].1
    }

    /// Validate layout declarations and target bindings against the project, then parse the
    /// documents to check their exports.
    pub fn collect(project: &'p Project) -> Result<Self> {
        let mut result = Self::default();
        for node in nodes(project).filter(|n| n.tag == "div") {
            if node.get("layout").is_some() {
                result.region(node)?
            }
            if let Some(slot) = node.get("slot")
                && !result.slots.contains_key(&node.at)
            {
                return Err(slot.at.error("slot requires a direct layout parent"));
            }
        }
        // PaneLayout is the compiled consumer. Its presence is pinned by the
        // ordinary binding proof and cannot be changed by a layout document.
        let application = project.components.values().any(|component| {
            component.template.declarations.iter().any(|decl|
            matches!(&decl.binding,crate::parser::Binding::Prop(ty,_) if ty=="PaneLayout")
        )
        });
        if !application && result.regions.is_empty() && project.layouts.is_empty() {
            return Ok(result);
        }
        let mut parts = BTreeMap::<_, BTreeSet<&str>>::new();
        for component in project.components.values() {
            for import in &component.template.imports {
                if import.get("asset").is_some() {
                    let path = import.literal("from")?;
                    if !path.ends_with(".ttf") && !path.ends_with(".otf") {
                        let index = component
                            .assets
                            .get(import.literal("asset")?)
                            .copied()
                            .unwrap_or_default();
                        if let Some(old) = result.assets.insert(path, index)
                            && old != index
                        {
                            return Err(import
                                .at
                                .error(format!("ambiguous layout asset '{path}'")));
                        }
                    }
                }
            }
            for node in descendants(&component.template.children)
                .into_iter()
                .chain(descendants(&component.template.routes))
            {
                let Some(name) = component.names.get(&node.tag) else {
                    continue;
                };
                for (key, value) in &node.attrs {
                    if let Some(part) = key.strip_prefix("part-class:") {
                        parts
                            .entry((name.as_str(), part))
                            .or_default()
                            .extend(value.literal()?.split_whitespace());
                    }
                }
            }
        }
        let mut unique = BTreeMap::new();
        for node in nodes(project) {
            let mut classes = BTreeSet::new();
            for (key, value) in &node.attrs {
                if key == "class" {
                    classes.extend(value.literal()?.split_whitespace())
                } else if let Some(name) = key.strip_prefix("class:") {
                    classes.insert(name);
                } else if key == "part"
                    && let Some(names) = parts.get(&(node.at.file.as_ref(), value.literal()?))
                {
                    classes.extend(names.iter().copied());
                }
            }
            if classes.is_empty() || node.tag.starts_with(char::is_uppercase) {
                continue;
            }
            if classes.len() > reader::MAX_CLASSES {
                return Err(node.at.error("layout class limit exceeded"));
            }
            let target = node.style_target(node.input()?);
            let key = (target, classes.into_iter().collect::<Vec<_>>());
            let index = *unique.entry(key).or_insert_with_key(|key| {
                result.targets.push(key.clone());
                result.targets.len() - 1
            });
            result.sites.insert(&node.at, index);
        }
        let regions = result
            .regions
            .iter()
            .map(|(name, slots)| (*name, slots.as_slice()))
            .collect::<Vec<_>>();
        let targets = result
            .targets
            .iter()
            .map(|(target, classes)| (*target, classes.as_slice()))
            .collect::<Vec<_>>();
        let assets = result.assets.keys().copied().collect::<Vec<_>>();
        let bindings = Bindings {
            regions: &regions,
            targets: &targets,
            assets: &assets,
        };
        let files = project
            .layouts
            .iter()
            .map(|(name, source)| (name.as_str(), source.as_str()))
            .collect();
        let catalog = reader::parse(&files, &bindings, |at, tokens| {
            if application {
                reader::exports::Application::bind(at, tokens)?;
            }
            Ok(())
        })?;
        result.signature = format!("{:?}", catalog.exports);
        Ok(result)
    }

    /// Append static layout bindings to the generated module, skipping projects with no layout
    /// documents.
    pub fn emit(&self, project: &Project, map: &mut SourceMap) {
        if project.layouts.is_empty() {
            return;
        }
        map.line("mod layout_data { use super::{reader::{self,Bindings,Target},element};");
        map.line("pub(super) const BINDINGS: Bindings<'static> = Bindings { regions: &[");
        for (name, slots) in &self.regions {
            map.line(format!("({name:?}, &{slots:?}),"));
        }
        map.line("],targets:&[");
        for (target, classes) in &self.targets {
            let Target {
                tag,
                input,
                titled,
                interaction,
                constrained,
                decorative,
            } = *target;
            let input = input.map_or_else(
                || "None".to_owned(),
                |kind| {
                    format!(
                        "Some(reader::InputKind::{})",
                        crate::style::pascal(kind.name())
                    )
                },
            );
            map.line(format!(
                "(Target {{ tag: {tag:?}, input: {input}, titled: {titled}, interaction: {interaction}, constrained: {constrained}, decorative: {decorative} }}, &{classes:?}),"
            ));
        }
        let names = self.assets.keys().collect::<Vec<_>>();
        let images = self
            .assets
            .values()
            .map(|i| format!("super::ASSET_{i}"))
            .collect::<Vec<_>>()
            .join(",");
        map.line(format!("],assets:&{names:?} }};"));
        map.line(format!(
            "pub(super) const IMAGES:&[element::ImageAsset]=&[{images}];"
        ));
        map.line(format!(
            "pub(super) const EXPORTS:&str={:?};",
            self.signature
        ));
        map.line("pub(super) const FILES:&[(&str,&str)]=&[");
        for (name, source) in &project.layouts {
            map.line(format!("({name:?},{source:?}),"));
        }
        map.line("]; }");
    }
}
