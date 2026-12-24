//! A data-only presentation language. Both launch validation and Iced use
//! this reader. Slot indices and class predicates are resolved at installation.
#[path = "layout/exports.rs"]
pub mod exports;
#[path = "layout/rules.rs"]
mod rules;
#[path = "layout/sheet.rs"]
pub mod sheet;
#[path = "layout/syntax.rs"]
pub mod syntax;
#[path = "layout/target.rs"]
mod target;
#[path = "layout/values.rs"]
pub mod values;

pub use rules::RuleSet;
use rules::Rules;
use sheet::{Sheet, class_name, length, percentage, rgba};
use std::collections::{BTreeMap, BTreeSet};
use syntax::{Cursor, Markup, Result, Span};
pub use target::Target;
use values::Change;

pub const INDEX: &str = "layouts/index.studio.html";
pub const MAX_FILES: usize = 128;
pub const MAX_BYTES: usize = 1 << 20;
const MAX_NODES: usize = 16384;
const MAX_CHOICES: usize = 64;
pub const MAX_CLASSES: usize = 48;

type Html = Markup<String>;
pub type Files<'a> = BTreeMap<&'a str, &'a str>;

pub struct Bindings<'a> {
    pub regions: &'a [(&'a str, &'a [&'a str])],
    pub targets: &'a [(Target<'a>, &'a [&'a str])],
    pub assets: &'a [&'a str],
}

#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum Unit {
    Number,
    Pixels,
    Fraction,
    Color,
}

enum Value {
    Number(Unit, f32),
    Color([[u8; 4]; 2]),
}

#[derive(Default)]
pub struct Tokens(BTreeMap<String, (Span, Value)>);

impl Tokens {
    fn required(&self, at: &Span, name: &str) -> Result<&(Span, Value)> {
        self.0
            .get(name)
            .ok_or_else(|| at.error(format!("missing required layout export '${name}'")))
    }
    pub fn number(&self, at: &Span, name: &str, unit: Unit) -> Result<f32> {
        match self.required(at, name)? {
            (_, Value::Number(actual, value)) if *actual == unit => Ok(*value),
            (source, _) => Err(source.error(format!("layout export '${name}' must use {unit:?}"))),
        }
    }
    pub fn color(&self, at: &Span, name: &str) -> Result<[[u8; 4]; 2]> {
        match self.required(at, name)? {
            (_, Value::Color(value)) => Ok(*value),
            (source, _) => Err(source.error(format!("layout export '${name}' must use Color"))),
        }
    }
}

pub struct Catalog<T> {
    pub choices: Vec<Choice<T>>,
    pub exports: BTreeMap<String, Unit>,
}

pub struct Choice<T> {
    pub key: String,
    pub label: String,
    pub values: T,
    pub templates: Vec<Node>,
    pub inherited: Vec<Vec<Vec<Change>>>,
    pub styles: Vec<RuleSet>,
}

pub struct Node {
    pub kind: Kind,
    pub changes: Vec<Change>,
    pub space: bool,
}

pub enum Kind {
    Slot(usize),
    Group(Vec<Node>),
    Image(usize),
    Text(Caption, String),
}

#[derive(Clone, Copy)]
pub enum Caption {
    H2,
    H3,
    Span,
    Text,
}

fn only(node: &Html, keys: &[&str]) -> Result<()> {
    for (key, _) in &node.attrs {
        if !keys.contains(&key.as_str()) {
            return Err(node.at.error(format!(
                "unknown layout attribute '{key}' on <{}>",
                node.tag
            )));
        }
    }
    Ok(())
}

pub fn markup(mut cursor: Cursor<'_>, index: bool) -> Result<Vec<Html>> {
    let mut blocks = Vec::new();
    let mut names = BTreeSet::new();
    loop {
        cursor.space();
        if cursor.rest().is_empty() {
            break;
        }
        if cursor.html_comment()? {
            continue;
        }
        let (mut node, empty) = cursor.opening::<String>()?;
        let name = if index {
            if node.tag != "layout" || !empty {
                return Err(node.at.error("expected a self-closing <layout>"));
            }
            only(&node, &["key", "label", "templates", "styles"])?;
            let label = node.need("label")?;
            if label.trim().is_empty() || label.len() > 128 || label.chars().any(char::is_control) {
                return Err(node.at.error("invalid layout label"));
            }
            node.need("key")?
        } else {
            if node.tag != "template" || empty {
                return Err(node.at.error("expected <template name=\"…\">"));
            }
            only(&node, &["name"])?;
            node.children = cursor.children(&node.tag, 0)?;
            node.end = cursor.at.clone();
            if !matches!(node.children.as_slice(),[root] if root.tag=="div") {
                return Err(node.at.error("a layout template requires one div root"));
            }
            node.need("name")?
        };
        if !class_name(name) || name.len() > 64 || !names.insert(name.clone()) {
            return Err(node
                .at
                .error(format!("duplicate or invalid layout name '{name}'")));
        }
        blocks.push(node);
        if blocks.len() > if index { MAX_CHOICES } else { MAX_NODES } {
            return Err(cursor.at.error("too many layout entries"));
        }
    }
    if blocks.is_empty() {
        return Err(cursor.at.error("empty layout document"));
    }
    Ok(blocks)
}

fn sources<'a, T>(node: &Html, key: &str, sources: &'a BTreeMap<&str, T>) -> Result<Vec<&'a T>> {
    let mut seen = BTreeSet::new();
    let mut result = Vec::new();
    for path in node.need(key)?.split_whitespace() {
        if !seen.insert(path) {
            return Err(node.at.error(format!("repeated {key} file '{path}'")));
        }
        let source = sources.get(path).ok_or_else(|| {
            node.at
                .error(format!("missing or unsafe {key} file '{path}'"))
        })?;
        result.push(source);
    }
    if result.is_empty() {
        return Err(node.at.error(format!("empty {key} list")));
    }
    Ok(result)
}

fn tokens(sheet: &Sheet) -> Result<Tokens> {
    let mut exports = Tokens::default();
    for ((name, _), (at, _)) in &sheet.tokens {
        let light = sheet.token(sheet, name, "light", at)?;
        let dark = sheet.token(sheet, name, "dark", at)?;
        if light != dark {
            rgba(light, at)?;
            rgba(dark, at)?;
        }
    }
    for (at, name) in &sheet.exports {
        let light = sheet.token(sheet, name, "light", at)?;
        let dark = sheet.token(sheet, name, "dark", at)?;
        let key = &name[1..];
        let value = if light.starts_with('#') {
            Value::Color([rgba(light, at)?, rgba(dark, at)?])
        } else {
            if light != dark {
                return Err(at.error("only paint may vary between themes"));
            }
            let (kind, value) = if light.ends_with('%') {
                (Unit::Fraction, percentage(light, at)?)
            } else if light.ends_with("px") {
                (Unit::Pixels, length(light, at)?)
            } else {
                let scalar = light
                    .parse::<f32>()
                    .ok()
                    .filter(|v| (0.0..=1_000_000.0).contains(v))
                    .ok_or_else(|| at.error(format!("invalid layout export '{key}'")))?;
                (Unit::Number, scalar)
            };
            Value::Number(kind, value)
        };
        if exports.0.insert(key.into(), (at.clone(), value)).is_some() {
            return Err(at.error(format!("duplicate layout export '{key}'")));
        }
    }
    Ok(exports)
}

pub fn parse<T>(
    files: &Files<'_>,
    bindings: &Bindings<'_>,
    bind: impl Fn(&Span, &Tokens) -> Result<T>,
) -> Result<Catalog<T>> {
    let at = Span::start(INDEX);
    if files.len() > MAX_FILES
        || files.iter().map(|(k, v)| k.len() + v.len()).sum::<usize>() > MAX_BYTES
    {
        return Err(at.error("layout source limit exceeded"));
    }
    let index = files
        .get(INDEX)
        .ok_or_else(|| at.error("missing layout index"))?;
    let layouts = markup(Cursor::new(at, index), true)?;
    let mut sheets = BTreeMap::new();
    let mut expanded = 0;
    let mut templates = BTreeMap::new();
    for (&name, &source) in files {
        if name == INDEX {
            continue;
        }
        let at = Span::start(name);
        let Some(path) = name.strip_prefix("layouts/") else {
            return Err(at.error("invalid layout path"));
        };
        if path.len() > 128
            || !path.split('/').all(|part| {
                !matches!(part, "" | "." | "..")
                    && part
                        .bytes()
                        .all(|c| c.is_ascii_alphanumeric() || b"._-".contains(&c))
            })
        {
            return Err(at.error("unsafe layout path"));
        }
        if path.ends_with(".studio.html") {
            templates.insert(path, markup(Cursor::new(at, source), false)?);
        } else if path.ends_with(".scss") {
            let sheet = Sheet::parse(at.clone(), source, false)?;
            if !sheet.imports.is_empty() || !sheet.frames.is_empty() {
                return Err(at.error(
                    "list stylesheets in the layout index and keep animation declarations compiled",
                ));
            }
            expanded += sheet.rules.len() + sheet.tokens.len() + sheet.exports.len();
            if expanded > 2 * sheet::MAX_RULES {
                return Err(at.error("combined layout rule limit exceeded"));
            }
            sheets.insert(path, sheet);
        } else {
            return Err(at.error("invalid layout source type"));
        }
    }
    let mut catalog = Catalog {
        choices: Vec::new(),
        exports: BTreeMap::new(),
    };
    let mut used = BTreeSet::new();
    let mut budget = rules::Budget::default();
    for entry in &layouts {
        let mut sheet = Sheet::default();
        for layer in sources(entry, "styles", &sheets)? {
            if sheet.rules.len() + layer.rules.len() > sheet::MAX_RULES {
                return Err(entry.at.error("combined layout rule limit exceeded"));
            }
            sheet.tokens.extend(layer.tokens.clone());
            sheet.exports.extend(layer.exports.iter().cloned());
            sheet.rules.extend(layer.rules.iter().cloned());
        }
        let tokens = tokens(&sheet)?;
        let mut choice = Choice {
            key: entry.need("key")?.clone(),
            label: entry.need("label")?.clone(),
            values: bind(&entry.at, &tokens)?,
            templates: Vec::new(),
            styles: Vec::new(),
            inherited: Vec::new(),
        };
        let exports = tokens
            .0
            .into_iter()
            .map(|(name, (_, value))| {
                (
                    name,
                    match value {
                        Value::Color(_) => Unit::Color,
                        Value::Number(unit, _) => unit,
                    },
                )
            })
            .collect();
        if catalog.choices.is_empty() {
            catalog.exports = exports;
        } else if catalog.exports != exports {
            return Err(entry
                .at
                .error("all layouts must export the same token names and units"));
        }
        let rules = Rules::new(&mut sheet, &mut budget)?;
        for &(target, classes) in bindings.targets {
            choice
                .styles
                .push(rules.matching(target, classes, &mut budget, true)?);
        }
        let mut regions = BTreeMap::new();
        for layer in sources(entry, "templates", &templates)? {
            for template in layer {
                let name = template.need("name")?;
                let Some((_, slots)) = bindings.regions.iter().find(|(key, _)| *key == name) else {
                    return Err(template.at.error(format!("unknown layout region '{name}'")));
                };
                let mut state = Template {
                    slots,
                    seen: BTreeSet::new(),
                    assets: bindings.assets,
                    inherited: vec![Vec::new(); slots.len()],
                    path: Vec::new(),
                };
                let root = state.node(
                    &template.children[0],
                    &rules,
                    &mut budget,
                    false,
                    [false; 2],
                )?;
                for slot in *slots {
                    if !state.seen.contains(slot) {
                        return Err(template
                            .at
                            .error(format!("missing slot '{slot}' in '{name}'")));
                    }
                }
                regions.insert(name.as_str(), (root, state.inherited));
            }
        }
        for &(name, _) in bindings.regions {
            let (root, inherited) = regions
                .remove(name)
                .ok_or_else(|| entry.at.error(format!("missing template '{name}'")))?;
            choice.templates.push(root);
            choice.inherited.push(inherited);
        }
        for key in ["styles", "templates"] {
            used.extend(entry.need(key)?.split_whitespace());
        }
        catalog.choices.push(choice);
    }
    for path in sheets.keys().chain(templates.keys()) {
        if !used.contains(path) {
            return Err(Span::start(&format!("layouts/{path}")).error("orphan layout source"));
        }
    }
    Ok(catalog)
}

struct Template<'a> {
    slots: &'a [&'a str],
    seen: BTreeSet<&'a str>,
    assets: &'a [&'a str],
    inherited: Vec<Vec<Change>>,
    path: Vec<Change>,
}

impl Template<'_> {
    fn node(
        &mut self,
        node: &Html,
        rules: &Rules<'_>,
        budget: &mut rules::Budget,
        absolute: bool,
        outer: [bool; 2],
    ) -> Result<Node> {
        budget.node(&node.at)?;
        let tag = node.tag.as_str();
        let mut changes = Vec::new();
        let kind = if tag == "slot" {
            only(node, &["name"])?;
            if absolute || !node.children.is_empty() {
                return Err(node.at.error("a slot must be an empty in-flow item"));
            }
            let name = node.need("name")?;
            let index = self
                .slots
                .iter()
                .position(|&key| key == name)
                .ok_or_else(|| node.at.error(format!("unknown slot '{name}'")))?;
            if !self.seen.insert(self.slots[index]) {
                return Err(node.at.error(format!("duplicate slot '{name}'")));
            }
            self.inherited[index].clone_from(&self.path);
            Kind::Slot(index)
        } else {
            only(
                node,
                match tag {
                    "img" => &["class", "src", "alt"],
                    "#text" => &["value"],
                    "div" | "h2" | "h3" | "span" => &["class"],
                    _ => return Err(node.at.error(format!("unsupported layout element <{tag}>"))),
                },
            )?;
            let classes = node
                .get("class")
                .map_or("", String::as_str)
                .split_whitespace()
                .collect::<Vec<_>>();
            if classes.len() > MAX_CLASSES {
                return Err(node.at.error("layout class limit exceeded"));
            }
            for class in &classes {
                if !rules.contains(class) {
                    return Err(node.at.error(format!("unknown layout class '{class}'")));
                }
            }
            let target = Target {
                tag,
                input: "",
                titled: false,
                interaction: false,
                constrained: false,
                decorative: false,
            };
            let style = rules.matching(target, &classes, budget, false)?;
            let (stack, unbounded) = style.check(&node.at, absolute, outer)?;
            changes = style.into_changes();
            match tag {
                "img" => {
                    if !node.children.is_empty() || !node.need("alt")?.is_empty() {
                        return Err(node.at.error("layout images must be empty and decorative"));
                    }
                    let asset = node.need("src")?;
                    Kind::Image(
                        self.assets
                            .iter()
                            .position(|&key| key == asset)
                            .ok_or_else(|| {
                                node.at.error(format!("unknown compiled image '{asset}'"))
                            })?,
                    )
                }
                "div" => {
                    if stack && node.children.is_empty() {
                        return Err(node.at.error("a stack requires a base"));
                    }
                    // Compiled children are built before composition. Cache the
                    // inherited style chain to apply at their original call site.
                    let prefix = self.path.len();
                    for &change in &changes {
                        if matches!(
                            change,
                            Change::Font(_)
                                | Change::FontSize(_)
                                | Change::LineHeight(_)
                                | Change::Weight(_)
                                | Change::TextAlign(..)
                                | Change::NoWrap(_)
                        ) {
                            self.path.push(change);
                        }
                    }
                    if self.path.len() > 512 {
                        return Err(node.at.error("too many inherited declarations"));
                    }
                    let mut children = Vec::with_capacity(node.children.len());
                    for (i, child) in node.children.iter().enumerate() {
                        children.push(self.node(
                            child,
                            rules,
                            budget,
                            stack && i > 0,
                            unbounded,
                        )?);
                    }
                    self.path.truncate(prefix);
                    Kind::Group(children)
                }
                "#text" => Kind::Text(Caption::Text, node.need("value")?.clone()),
                _ => {
                    let mut text = String::new();
                    for child in &node.children {
                        if child.tag != "#text" {
                            return Err(child.at.error("only literal captions are allowed"));
                        }
                        text.push_str(child.need("value")?);
                    }
                    Kind::Text(
                        match tag {
                            "h2" => Caption::H2,
                            "h3" => Caption::H3,
                            _ => Caption::Span,
                        },
                        text,
                    )
                }
            }
        };
        Ok(Node {
            kind,
            changes,
            space: node.preceded_by_space,
        })
    }
}
