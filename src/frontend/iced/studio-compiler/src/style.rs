//! Compile the shared Studio stylesheet grammar into typed element assignments.
pub(crate) mod cleanup;

use crate::diagnostic::{Result, Span};
use crate::parser::{Expr, Node};
use crate::reader::sheet::*;
pub use crate::reader::sheet::{Sheet, class_name};
use crate::reader::values::{Change, Ink, PaintChange, Size, ink};
use std::collections::{BTreeMap, BTreeSet};
use std::rc::Rc;

pub fn reference() -> String {
    PROPERTIES.join(", ")
}

impl Sheet {
    pub fn merge(&mut self, sheet: Sheet) -> Result<()> {
        for (key, pair) in sheet.tokens {
            if self.tokens.contains_key(&key) {
                return Err(pair.0.error(format!("ambiguous public token '{}'", key.0)));
            }
            self.tokens.insert(key, pair);
        }
        for (name, frames) in sheet.frames {
            if self.frames.contains_key(&name) {
                return Err(frames
                    .0
                    .error(format!("ambiguous public animation '{name}'")));
            }
            self.frames.insert(name, frames);
        }
        if self.rules.len() + sheet.rules.len() > MAX_RULES {
            return Err("combined stylesheet rule limit exceeded".into());
        }
        self.ranges.extend(sheet.ranges);
        self.exports.extend(sheet.exports);
        self.rules.extend(sheet.rules);
        Ok(())
    }

    /// Only fixed, theme-independent measurements may cross into a native
    /// layout algorithm. Keep names local to the generated studio module.
    pub fn dimensions(&self) -> Result<BTreeMap<String, (&Span, f32)>> {
        let mut result = BTreeMap::new();
        for (at, name) in &self.exports {
            let light = self.token(self, name, "light", at)?;
            let dark = self.token(self, name, "dark", at)?;
            if light != dark {
                return Err(at.error("exported dimensions must be theme-independent"));
            }
            let symbol = name[1..].replace('-', "_").to_ascii_uppercase();
            if result
                .insert(
                    symbol.clone(),
                    (
                        at,
                        if light.ends_with('%') {
                            percentage(light, at)?
                        } else {
                            length(light, at)?
                        },
                    ),
                )
                .is_some()
            {
                return Err(at.error(format!("ambiguous exported dimension '{symbol}'")));
            }
        }
        Ok(result)
    }

    fn stops(&self, shared: &Self, frames: &[Keyframe]) -> Result<String> {
        let mut stops = Vec::with_capacity(frames.len());
        for Keyframe {
            at,
            offset,
            property,
            value,
        } in frames
        {
            let value = match property.as_str() {
                "phase" | "opacity" => format!("{:?}", fraction(value, at)?),
                "color" | "background" => {
                    let concrete = |theme| {
                        let color = self.token(shared, value, theme, at)?;
                        if color == "inherit" {
                            return Err(at.error(format!(
                                "keyframe {property} requires a concrete color, found 'inherit' in {theme} theme"
                            )));
                        }
                        Ok(color)
                    };
                    let light = concrete("light")?;
                    let dark = concrete("dark")?;
                    if !value.starts_with(['$', '#']) {
                        return Err(at.error(format!("invalid color '{value}'")));
                    }
                    paint(ink(light, dark, at)?, None)
                }
                _ => return Err(at.error("property is not animatable")),
            };
            stops.push(format!(
                "({offset:?}, Keyframe::{}({value}))",
                pascal(property)
            ));
        }
        Ok(stops.join(", "))
    }

    pub fn resolve(
        &self,
        shared: &Self,
        mut preview: Option<&mut crate::preview::Draft>,
    ) -> Result<Vec<Style>> {
        // Check every declaration, including unused animations. Resolve a shared
        // animation again in each consuming scope so local aliases are checked too.
        let mut animations = BTreeMap::new();
        for (name, (_, frames)) in &self.frames {
            animations.insert(name.as_str(), self.stops(shared, frames)?);
        }
        let mut styles = Vec::new();
        for rule in &self.rules {
            let at = &rule.at;
            let light = self.token(shared, &rule.value, "light", at)?;
            let dark = self.token(shared, &rule.value, "dark", at)?;
            let property = &rule.property;
            let mut fields = Vec::new();
            let mut relative = false;
            let mut paint_only = false;
            if light != dark
                && !matches!(property.as_str(), "color" | "background" | "border-color")
            {
                return Err(at.error("only paint may vary between themes"));
            }
            let invalid = || at.error(format!("unsupported {property}: {light}"));
            let mut put = |name: &str, value: String| fields.push((name.to_owned(), value));
            let mut px = |value: f32| {
                preview
                    .as_deref_mut()
                    .map_or_else(|| format!("{value:?}"), |draft| draft.number(value))
            };
            match property.as_str() {
                "appearance" if matches!(light, "auto" | "studio") => {}
                "box-size" | "tooltip-font-size" | "tooltip-width" | "tooltip-max-width" => {
                    let value = length(light, at)?;
                    if value == 0.0 {
                        return Err(invalid());
                    }
                    if let Some(field) = property.strip_prefix("tooltip-") {
                        put(&format!("tooltip.{}", field.replace('-', "_")), px(value));
                    } else {
                        put("box_size", format!("Some({})", px(value)));
                    }
                }
                "column-rule" if matches!(light, "separator" | "none") => {
                    put("separator", (light == "separator").to_string());
                }
                "visibility" if matches!(light, "visible" | "hidden") => {
                    put("hidden", (light == "hidden").to_string());
                }
                "tooltip-overflow-wrap" if matches!(light, "normal" | "anywhere") => {
                    put("tooltip.wrap_anywhere", (light == "anywhere").to_string())
                }
                "user-select" if matches!(light, "none" | "text") => {
                    put("selectable", (light == "text").to_string())
                }
                "effect" => {
                    let values = light.split_whitespace().collect::<Vec<_>>();
                    match values.as_slice() {
                        ["none"] => put("progress_border", "false".into()),
                        ["progress-border"] => put("progress_border", "true".into()),
                        ["progress-border", width] => {
                            let width = length(self.token(shared, width, "light", at)?, at)?;
                            if width == 0.0 {
                                return Err(invalid());
                            }
                            put("progress_border", "true".into());
                            put("effect_width", format!("{width:?}"));
                        }
                        _ => return Err(invalid()),
                    }
                }
                "animation" => {
                    let tokens: Vec<_> = light.split_whitespace().collect();
                    let [name, duration, easing, repeat] = &tokens[..] else {
                        return Err(invalid());
                    };
                    let ms = self
                        .token(shared, duration, "light", at)?
                        .strip_suffix("ms")
                        .and_then(|s| s.parse::<u32>().ok())
                        .filter(|n| *n != 0)
                        .ok_or_else(invalid)?;
                    if !matches!(*easing, "linear" | "ease" | "ease-in-out")
                        || !matches!(*repeat, "1" | "infinite")
                    {
                        return Err(invalid());
                    }
                    let stops = match animations.entry(*name) {
                        std::collections::btree_map::Entry::Occupied(entry) => entry.into_mut(),
                        std::collections::btree_map::Entry::Vacant(entry) => {
                            let (_, frames) = shared
                                .frames
                                .get(*name)
                                .ok_or_else(|| at.error("unknown animation"))?;
                            entry.insert(self.stops(shared, frames)?)
                        }
                    };
                    put(
                        "animation",
                        format!(
                            "Some(Animation {{ duration_ms: {ms}, easing: Easing::{}, repeat: {}, frames: &[{stops}] }})",
                            pascal(easing),
                            *repeat == "infinite",
                        ),
                    );
                }
                "display" if light == "none" => return Err(invalid()),
                _ => {
                    paint_only = true;
                    for change in self.changes(shared, rule)? {
                        relative |= matches!(
                            change,
                            Change::Width(Size::Ratio(_)) | Change::Height(Size::Ratio(_))
                        );
                        paint_only &= matches!(change, Change::Paint(_));
                        code(change, &mut put, preview.as_deref_mut());
                    }
                }
            }
            if rule.min_width.is_some() && property != "grid-template-columns" {
                return Err(at.error("@container currently requires equal grid columns"));
            }
            if rule.selector.draw_mask() != 0 && !paint_only && !fields.is_empty() {
                return Err(at.error("pointer and focus states cannot change layout"));
            }
            // A numeric token may also feed a fixed assignment such as an
            // animation or native constant. Its lowered shape must agree too.
            if let Some(draft) = preview.as_deref_mut() {
                draft.pin(at, &format!("{fields:?}"));
            }
            styles.push(Style {
                at: at.clone(),
                selector: Rc::clone(&rule.selector),
                property: property.clone(),
                value: light.to_owned(),
                relative,
                fields,
            });
        }
        for ((name, _), (at, _)) in &self.tokens {
            let light = self.token(shared, name, "light", at)?;
            let dark = self.token(shared, name, "dark", at)?;
            if light != dark {
                ink(light, dark, at)?;
            }
        }
        styles.sort_by_key(|s| s.selector.weight());
        Ok(styles)
    }
}

fn code(
    update: Change,
    put: &mut impl FnMut(&str, String),
    mut preview: Option<&mut crate::preview::Draft>,
) {
    use Change::*;
    let mut px = |value| {
        preview
            .as_deref_mut()
            .map_or_else(|| format!("{value:?}"), |draft| draft.number(value))
    };
    match update {
        Display(v) => put("display", format!("style::Display::{v:?}")),
        BorderBox(v) => put("border_box", v.to_string()),
        Horizontal(v) => put("horizontal", v.to_string()),
        Wrap(v) => put("wrap", v.to_string()),
        Grow(v) => put("grow", format!("{v:?}")),
        Shrink(v) => put("shrink", format!("{v:?}")),
        Basis(base) => put(
            "basis",
            base.map_or_else(
                || "iced::Length::Fit".into(),
                |v| format!("iced::Length::Fixed({v:?})"),
            ),
        ),
        Align(center, end, stretch, baseline) => {
            put("align_center", center.to_string());
            put("align_end", end.to_string());
            put("stretch", stretch.to_string());
            put("baseline", baseline.to_string());
        }
        Justify(center, end, between) => {
            put("justify_center", center.to_string());
            put("justify_end", end.to_string());
            put("space_between", between.to_string());
        }
        TextAlign(center, end) => {
            put("text_center", center.to_string());
            put("text_end", end.to_string());
        }
        Width(size) | Height(size) => {
            let axis = if matches!(update, Width(_)) {
                "width"
            } else {
                "height"
            };
            let mut fraction = 0.;
            put(
                axis,
                match size {
                    Size::Fill => "iced::Length::Fill".into(),
                    Size::Shrink => "iced::Length::Shrink".into(),
                    Size::Fixed(v) => format!("iced::Length::Fixed({})", px(v)),
                    Size::Portion(n) => format!("iced::Length::FillPortion({n})"),
                    Size::Ratio(v) => {
                        fraction = v;
                        format!("iced::Length::Fixed(inner_{axis} * {v:?})")
                    }
                },
            );
            put(&format!("{axis}_fraction"), format!("{fraction:?}"));
        }
        MinWidth(v) => put("min_width", px(v)),
        MinHeight(v) => put("min_height", px(v)),
        MaxWidth(v) => put("max_width", px(v)),
        MaxHeight(v) => put("max_height", px(v)),
        Margin(i, v) => put(&format!("margin[{i}]"), px(v)),
        Padding(i, v) => put(&format!("padding[{i}]"), px(v)),
        Gap(row, column) => {
            put("gap", px(row));
            put("row_gap", "None".into());
            put(
                "column_gap",
                if row == column {
                    "None".into()
                } else {
                    format!("Some({})", px(column))
                },
            );
        }
        RowGap(v) => put("row_gap", format!("Some({})", px(v))),
        ColumnGap(v) => put("column_gap", format!("Some({})", px(v))),
        ScrollWidth(v) => put("scrollbar_width", format!("Some({})", px(v))),
        ScrollSpacing(v) => put("scrollbar_spacing", format!("Some({})", px(v))),
        OverflowX(v) => put("overflow_x", format!("taffy::Overflow::{v:?}")),
        OverflowY(v) => put("overflow_y", format!("taffy::Overflow::{v:?}")),
        Columns(count, minimum, breakpoint) => {
            put("columns", count.to_string());
            put("auto_fill", format!("{minimum:?}"));
            put("breakpoint", format!("{breakpoint:?}"));
        }
        EqualRows(v) => put("equal_rows", format!("{v:?}")),
        Stack(relative) => {
            put("absolute", (!relative).to_string());
            put("stack", relative.to_string());
        }
        Inset => {}
        Paint(change) => match change {
            PaintChange::Color(v) => put("paint.color", paint(v, preview)),
            PaintChange::Background(v) => put("paint.background", paint(v, preview)),
            PaintChange::BorderColor(v) => put("paint.border_color", paint(v, preview)),
            PaintChange::Opacity(v) => put("paint.opacity", format!("{v:?}")),
        },
        BorderWidth(v) => put("decoration.border_width", px(v)),
        Radius(v) => put("decoration.radius", px(v)),
        Shadow(v) => put("decoration.shadow", format!("style::Shadow::{v:?}")),
        Font(v) => put("font", format!("FontRole::{v:?}")),
        FontSize(v) => put("font_size", px(v)),
        Weight(v) => put("font_weight", v.to_string()),
        LineHeight(0.) => put("line_height", "0.0".to_owned()),
        LineHeight(v) => put("line_height", px(v)),
        NoWrap(v) => put("nowrap", v.to_string()),
        Ellipsis(v) => put("ellipsis", v.to_string()),
    }
}

fn paint(value: Ink, preview: Option<&mut crate::preview::Draft>) -> String {
    if let Ink::Rgba(light, dark) = value
        && let Some(draft) = preview
    {
        draft.paint(light, dark)
    } else {
        format!("Paint::{value:?}")
    }
}

pub fn pascal(name: &str) -> String {
    let mut upper = true;
    let mut result = String::new();
    for c in name.chars() {
        if matches!(c, '-' | '_') {
            upper = true;
        } else if upper {
            result.push(c.to_ascii_uppercase());
            upper = false;
        } else {
            result.push(c);
        }
    }
    result
}

pub struct Style {
    pub at: Span,
    selector: Rc<Selector>,
    property: String,
    value: String,
    relative: bool,
    fields: Vec<(String, String)>,
}

pub type Classes = BTreeMap<String, Option<String>>;

/// Visibility affects retained input as well as painting. Keep the
/// predicates in cascade order so a later visible rule can undo hiding.
pub struct Visibility<'a> {
    pub tests: Vec<&'a Expr>,
    pub hidden: bool,
}

pub struct Cascade<'a> {
    pub visibility: Vec<Visibility<'a>>,
    pub lines: Vec<(&'a Span, String)>,
    pub button_paint: bool,
    pub motion: bool,
    pub studio_control: bool,
    pub reads_disabled: bool,
    pub parent: [Option<&'a Span>; 2],
    pub layout: Layout,
}

impl Node {
    pub fn style_target(&self) -> Result<crate::reader::Target<'_>> {
        fn decoration(node: &Node) -> bool {
            node.attrs.iter().all(|(key, _)| {
                matches!(
                    key.as_str(),
                    "class" | "part" | "src" | "alt" | "value" | "selected" | "font-size"
                ) || key.starts_with("class:")
            }) && match node.tag.as_str() {
                "span" | "div" => node.children.iter().all(decoration),
                "#text" => node.literal("value").is_ok(),
                "img" => node.literal("alt").is_ok_and(|alt| alt.is_empty()),
                _ => false,
            }
        }
        Ok(crate::reader::Target {
            tag: &self.tag,
            input: if self.tag == "input" {
                self.literal("type")?
            } else {
                ""
            },
            interaction: self.get("interaction").is_some(),
            titled: self.get("title").is_some(),
            constrained: self.get("bind").is_some() || self.get("constraint").is_some(),
            decorative: decoration(self),
        })
    }
}

#[derive(Clone, Copy, Default)]
pub struct Layout {
    pub stack: bool,
    pub absolute: bool,
    pub unbounded: [bool; 2],
    definite: [bool; 2],
}

/// Work in the author's units before passing sizes to Iced. A scrollable's
/// child has no available extent in its scrolling direction. An explicit
/// finite inner box, or a measured stack base, establishes a new extent.
fn layout(static_values: &BTreeMap<&str, &str>, outer: [bool; 2], node: &Node) -> Result<Layout> {
    let at = &node.at;
    let supplied =
        |property: &str| static_values.contains_key(property) || node.get(property).is_some();
    let value = |name: &str| static_values.get(name).copied().unwrap_or_default();
    let stack = value("position") == "relative";
    let absolute = value("position") == "absolute";
    if absolute != (value("inset") == "0") {
        return Err(at.error("position: absolute and inset: 0 must be specified together"));
    }
    if absolute
        && [
            "width",
            "height",
            "min-width",
            "min-height",
            "max-width",
            "max-height",
        ]
        .iter()
        .any(|key| supplied(key))
    {
        return Err(at.error("inset already determines both dimensions"));
    }
    let grid = value("display") == "grid";
    if let Some(columns) = node.get("columns")
        && !grid
    {
        return Err(columns.at.error("columns requires display: grid"));
    }
    if node.get("detail-after").is_some() {
        if !grid
            || value("column-rule") == "separator"
            || !matches!(node.children.first().map(|n| n.tag.as_str()), Some("div"))
            || node.children.len() < 2
        {
            return Err(
                at.error("detail-after requires a grid with a fixed first div and summary cells")
            );
        }
    }
    let row = value("flex-direction") == "row"
        || (value("display") == "flex" && value("flex-direction").is_empty());
    if ["scrollbar-spacing", "scrollbar-width", "remember"]
        .into_iter()
        .any(supplied)
        && value("overflow-y") != "auto"
        && value("overflow-x") != "auto"
    {
        return Err(at.error(
            "scrollbar styling and remember need a horizontal or vertical scroll viewport",
        ));
    }
    if let [slot] = node.children.as_slice()
        && slot.tag == "slot"
        && slot.get("keyed").is_some()
        && (row
            || stack
            || grid
            || supplied("align-items")
            || supplied("flex-wrap")
            || value("justify-content") == "space-between")
    {
        return Err(at.error("a keyed slot needs a single column"));
    }
    if stack && (grid || row || supplied("gap")) {
        return Err(at.error("a stack cannot also lay out rows, grids or gaps"));
    }
    if value("column-rule") == "separator"
        && (!grid || value("grid-template-columns").split_whitespace().count() != 2)
    {
        return Err(at.error("column-rule: separator requires two grid columns"));
    }
    if value("grid-template-columns").starts_with("repeat(")
        && (node.get("detail-after").is_some() || value("column-rule") == "separator")
    {
        return Err(at.error("auto-fill needs a regular grid"));
    }
    if static_values.contains_key("grid-auto-rows")
        && (!grid || node.get("detail-after").is_some() || value("column-rule") == "separator")
    {
        return Err(at.error("grid-auto-rows needs a regular grid"));
    }
    if !grid && static_values.contains_key("grid-template-columns") {
        return Err(at.error("grid-template-columns needs display: grid"));
    }
    let mut unbounded = [false; 2];
    let mut definite = [false; 2];
    for (index, axis, limit, overflow) in [
        (0, "width", "max-width", "overflow-x"),
        (1, "height", "max-height", "overflow-y"),
    ] {
        let length = value(axis);
        let fixed = length.ends_with("px")
            || length == "0"
            || length
                .strip_suffix('%')
                .is_some_and(|p| p.parse::<f32>().is_ok_and(|p| p < 100.0))
            || node.get(axis).is_some();
        definite[index] = fixed && !grid && value(overflow) != "auto";
        let finite = absolute || fixed || supplied(limit);
        let free = outer[index] && !finite;
        if free && (length.ends_with('%') || length.ends_with("fr") || length == "fill") {
            return Err(at.error(format!(
                "cannot fill an unbounded {axis} in scrolling content"
            )));
        }
        unbounded[index] = free || value(overflow) == "auto";
    }
    Ok(Layout {
        stack,
        absolute,
        unbounded,
        definite,
    })
}

struct Assignment<'a> {
    at: &'a Span,
    value: &'a str,
    condition: String,
    draw_mask: u64,
}

// Resolve ordinary assignments while building the view. For each property with
// pointer or focus selectors, emit one ordered sequence of draw-time writes.
// A higher-priority conditional base rule restores that property's resolved
// base. The closure captures only booleans, never a model, frame or selector.
fn assignments<'a>(
    fields: BTreeMap<&str, Vec<Assignment<'a>>>,
    node: &Node,
) -> Result<(Vec<(&'a Span, String)>, bool)> {
    let mut lines = Vec::new();
    let mut draw = Vec::new();
    let mut focus_visible = false;
    let mut guards = BTreeMap::new();
    for (field, entries) in fields {
        if matches!(field, "width_fraction" | "height_fraction")
            && entries.iter().all(|entry| entry.value == "0.0")
        {
            continue;
        }
        let mut interactive = false;
        for Assignment {
            at,
            value,
            condition,
            draw_mask,
        } in entries
        {
            interactive |= draw_mask != 0;
            let mut condition = condition;
            if interactive {
                let property = field.strip_prefix("paint.").unwrap();
                let mut tests = Vec::new();
                if !condition.is_empty() {
                    let next = guards.len();
                    condition = guards
                        .entry(condition)
                        .or_insert_with_key(|test| {
                            let guard = format!("_paint_when{next}");
                            lines.push((at, format!("let {guard} = {test};")));
                            guard
                        })
                        .clone();
                    tests.push(condition.as_str());
                }
                if draw_mask & State::Hover.bit() != 0 {
                    tests.push("_hover");
                }
                if draw_mask & State::Active.bit() != 0 {
                    tests.push("_active");
                }
                if draw_mask & State::FocusVisible.bit() != 0 {
                    focus_visible = true;
                    tests.push("_focus_visible");
                }
                if property == "color" && node.get("paint:color").is_some() {
                    tests.push("!_has_data_color");
                }
                if property == "background" && node.get("paint:background").is_some() {
                    tests.push("!_has_data_background");
                }
                let source = if draw_mask != 0 {
                    value.to_owned()
                } else {
                    format!("_base.{property}")
                };
                draw.push((
                    at,
                    format!(
                        "if {} {{ paint.{property} = {source}; }}",
                        tests.join(" && ")
                    ),
                ));
                if draw_mask != 0 {
                    continue;
                }
            }
            let line = format!("a.style.{field} = {value};");
            lines.push((
                at,
                if condition.is_empty() {
                    line
                } else {
                    format!("if {condition} {{ {line} }}")
                },
            ));
        }
    }
    let button_paint = !draw.is_empty();
    if let Some(&(at, _)) = draw.first() {
        lines.push((at, format!(
            "let button_paint = style::ButtonPaint {{ focus_visible: {focus_visible}, update: move |paint: &mut style::Palette, _hover: bool, _active: bool, _focus_visible: bool| {{ let _base = *paint;"
        )));
        lines.extend(draw);
        lines.push((at, "} };".into()));
    }
    Ok((lines, button_paint))
}

/// Cascade by property, after shorthand expansion. A compile-time assignment
/// erases lower-priority alternatives. No classes reach the widget tree.
pub fn cascade<'a>(
    layers: impl Iterator<Item = &'a Style>,
    classes: &Classes,
    node: &'a Node,
    outer: Layout,
) -> Result<Cascade<'a>> {
    let mut visibility = Vec::new();
    let mut fields = BTreeMap::<&str, Vec<Assignment>>::new();
    let mut static_values = BTreeMap::new();
    let mut states = 0;
    let target = node.style_target()?;
    let mut motion = false;
    let mut parent = [None; 2];
    let mut ambiguous = [false; 2];
    let mut conditional_grid = false;
    let mut missing: BTreeSet<&str> = classes.keys().map(String::as_str).collect();
    // An imported declaration with higher specificity still wins over a local
    // declaration. Source order breaks ties within a specificity.
    let mut rules: Vec<_> = layers.collect();
    rules.sort_by_key(|rule| rule.selector.weight());
    for rule in rules {
        if !missing.is_empty() {
            for class in &rule.selector.classes {
                missing.remove(class.as_str());
            }
        }
        if !rule
            .selector
            .classes
            .iter()
            .all(|class| classes.contains_key(class))
        {
            continue;
        }
        target.compatible(&rule.property, &rule.value, &rule.selector, &rule.at)?;
        let attribute = if rule.property == "grid-template-columns" {
            "columns"
        } else {
            &rule.property
        };
        if let Some(attribute) = node.get(attribute) {
            return Err(attribute.at.error(format!(
                "'{}' also supplied by CSS at {}",
                rule.property, rule.at
            )));
        }
        states |= rule.selector.state_mask;
        let draw_mask = rule.selector.draw_mask();
        let construction = rule
            .selector
            .states
            .iter()
            .filter(|state| state.bit() & State::DRAW == 0);
        let mut tests: Vec<_> = rule
            .selector
            .classes
            .iter()
            .filter_map(|name| classes[name].clone())
            .collect();
        tests.extend(
            construction
                .clone()
                .map(|state| format!("a.{}", state.name())),
        );
        // A conditional class may itself contain an OR or a branch. Keep each
        // predicate intact when a compound selector also tests another fact.
        let condition = if tests.len() > 1 {
            format!("({})", tests.join(") && ("))
        } else {
            tests.pop().unwrap_or_default()
        };
        if rule.property == "visibility" {
            if condition.is_empty() {
                visibility.clear();
            }
            let conditions = rule
                .selector
                .classes
                .iter()
                .filter(|name| classes[*name].is_some())
                .filter_map(|name| node.get(&format!("class:{name}")))
                .chain(
                    construction
                        .clone()
                        .filter_map(|state| node.get(state.name())),
                );
            if construction
                .into_iter()
                .all(|state| node.get(state.name()).is_some())
            {
                visibility.push(Visibility {
                    tests: conditions.collect(),
                    hidden: rule.value == "hidden",
                });
            }
        }
        let property = match rule.property.as_str() {
            "overflow" => {
                if condition.is_empty() {
                    static_values.insert(
                        "overflow-x",
                        if rule.value == "auto" {
                            "visible"
                        } else {
                            &rule.value
                        },
                    );
                }
                "overflow-y"
            }
            name => name,
        };
        if matches!(property, "width" | "height") {
            let index = usize::from(property == "height");
            if condition.is_empty() {
                parent[index] = None;
                ambiguous[index] = false;
            } else if !rule.relative && !rule.value.ends_with("px") && rule.value != "0" {
                ambiguous[index] = true;
            }
            if rule.relative {
                parent[index] = Some(&rule.at);
            }
        }
        if property == "display" {
            if condition.is_empty() {
                conditional_grid = false;
            } else {
                conditional_grid |= rule.value == "grid";
            }
        }
        if condition.is_empty() {
            static_values.insert(property, rule.value.as_str());
        } else if matches!(
            property,
            "column-rule" | "row-gap" | "scrollbar-spacing" | "scrollbar-width"
        ) {
            return Err(rule
                .at
                .error("layout spacing and column rules must be unconditional"));
        } else if property == "appearance" {
            return Err(rule.at.error("appearance must be unconditional"));
        } else if matches!(property, "position" | "inset") {
            return Err(rule.at.error("stack positioning must be unconditional"));
        }
        for (field, value) in &rule.fields {
            if matches!(field.as_str(), "animation" | "progress_border") {
                // Keep one widget instance across activation and deactivation.
                motion = true;
                fields.entry("motion").or_insert_with(|| {
                    vec![Assignment {
                        at: &rule.at,
                        value: "true",
                        condition: String::new(),
                        draw_mask: 0,
                    }]
                });
            }
            let assignments = fields.entry(field).or_default();
            if condition.is_empty() {
                // A new unconditional rule covers any stricter draw condition.
                assignments.retain(|prior| prior.draw_mask & draw_mask != draw_mask);
            }
            assignments.push(Assignment {
                at: &rule.at,
                value,
                condition: condition.clone(),
                draw_mask,
            });
        }
    }
    if let Some(class) = missing.first() {
        let at = node
            .get(&format!("class:{class}"))
            .or_else(|| node.get("class"))
            .map_or(&node.at, |expr| &expr.at);
        return Err(at.error(format!("unknown style class '{class}'")));
    }
    let studio_control = static_values.get("appearance") == Some(&"studio");
    for state in [State::Busy, State::Invalid] {
        let name = state.name();
        if let Some(value) = node.get(name)
            && states & state.bit() == 0
        {
            return Err(value
                .at
                .error(format!("'{name}' requires a matching :{name} style")));
        }
    }
    if let Some(target) = node.get("hint-for")
        && (node.get("title").is_some() || static_values.get("user-select") != Some(&"text"))
    {
        return Err(target
            .at
            .error("hint-for requires selectable text without a separate title"));
    }
    let mut layout = layout(&static_values, outer.unbounded, node)?;
    for (index, axis) in ["width", "height"].into_iter().enumerate() {
        layout.definite[index] &= !ambiguous[index] && !conditional_grid;
        if let Some(at) = parent[index]
            && !outer.definite[index]
        {
            return Err(at.error(format!("percentage needs a definite parent {axis}")));
        }
    }
    let (lines, button_paint) = assignments(fields, node)?;
    Ok(Cascade {
        visibility,
        lines,
        button_paint,
        motion,
        studio_control,
        reads_disabled: states & State::Disabled.bit() != 0,
        parent,
        layout,
    })
}
