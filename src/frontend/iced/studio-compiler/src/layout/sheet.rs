//! Studio SCSS grammar and token resolver, shared by the compiler and Iced.
use super::syntax::{Cursor, MAX_DEPTH, Result, Span, identifier};
use std::collections::{BTreeMap, BTreeSet};
use std::rc::Rc;

/// Maximum expanded rule count accepted by a single sheet.
pub const MAX_RULES: usize = 8192;
/// Bound the selector alternatives produced by a nested or comma-separated list.
const MAX_SELECTORS: usize = 256;
// Bound work and retained storage after nesting and comma-list expansion.
/// Byte limit on one expanded selector spelling.
const MAX_SELECTOR_BYTES: usize = 512;
/// Maximum combined class and state tests on a selector.
const MAX_SELECTOR_TESTS: usize = 32;

/// Property names recognized by the shared Studio stylesheet grammar.
pub const PROPERTIES: &[&str] = &[
    "display",
    "appearance",
    "box-sizing",
    "margin",
    "margin-top",
    "margin-right",
    "margin-bottom",
    "margin-left",
    "flex",
    "flex-basis",
    "flex-grow",
    "flex-shrink",
    "column-gap",
    "flex-direction",
    "flex-wrap",
    "justify-content",
    "align-items",
    "padding",
    "padding-top",
    "padding-right",
    "padding-bottom",
    "padding-left",
    "gap",
    "row-gap",
    "scrollbar-spacing",
    "scrollbar-width",
    "position",
    "visibility",
    "inset",
    "overflow",
    "overflow-y",
    "overflow-x",
    "grid-template-columns",
    "grid-auto-rows",
    "column-rule",
    "width",
    "height",
    "max-width",
    "max-height",
    "min-width",
    "min-height",
    "text-align",
    "font-size",
    "tooltip-font-size",
    "tooltip-width",
    "tooltip-max-width",
    "tooltip-overflow-wrap",
    "box-size",
    "line-height",
    "font-weight",
    "font-family",
    "text-overflow",
    "white-space",
    "user-select",
    "color",
    "background",
    "opacity",
    "border",
    "border-color",
    "border-radius",
    "box-shadow",
    "effect",
    "animation",
];

/// Accept identifiers with hyphens in positions that could otherwise hold underscores.
pub fn class_name(name: &str) -> bool {
    identifier(&name.replace('-', "_"))
}

/// Generate both parsing and serialization of pseudo-classes from one set of spellings.
macro_rules! pseudo_classes {
    ($($state:ident => $name:literal),+ $(,)?) => {
        #[derive(Clone, Copy, Debug, PartialEq, Eq)]
        #[repr(u8)]
        //// Represent a supported control predicate independently of its site-specific class bits.
        pub enum State { $($state),+ }

        impl State {
            //// Map a state name to its predicate or report an unknown pseudo-class at the supplied
            //// span.
            fn parse(name: &str, at: &Span) -> Result<Self> {
                match name {
                    $($name => Ok(Self::$state),)+
                    _ => Err(at.error(format!("unknown state ':{name}'"))),
                }
            }

            //// Return the exact stylesheet spelling without the colon.
            pub const fn name(self) -> &'static str {
                match self { $(Self::$state => $name),+ }
            }
        }
    };
}

pseudo_classes! {
    //// Match a control representing the current choice.
    Selected => "selected",
    //// Match controls whose interaction is disabled.
    Disabled => "disabled",
    //// Match a control while its associated operation is in progress.
    Busy => "busy",
    //// Match input carrying a validation failure.
    Invalid => "invalid",
    //// Apply pointer-over paint without altering layout.
    Hover => "hover",
    //// Apply paint for the active interaction.
    Active => "active",
    //// Apply focus indication when visible focus is requested.
    FocusVisible => "focus-visible",
}

impl State {
    /// Return the state bit above the positions reserved for compiled classes.
    pub const fn bit(self) -> u64 {
        1 << (super::MAX_CLASSES + self as usize)
    }

    /// Mask of hover, active and visible-focus predicates restricted to painting.
    pub const DRAW: u64 = Self::Hover.bit() | Self::Active.bit() | Self::FocusVisible.bit();
}

/// Conjunction of class and state tests on a single target.
#[derive(Debug)]
pub struct Selector {
    /// Expanded selector text used for further nested expansion.
    source: String,
    /// Class names to resolve against each target's compiled positions.
    pub classes: Vec<String>,
    /// Control predicates in selector order, including repeated occurrences that increase
    /// specificity.
    pub states: Vec<State>,
    /// Combined state bits independent of local class indices.
    pub state_mask: u64,
}

impl Selector {
    /// Require at least one class and at most 32 class and state tests within 512 bytes. Reject
    /// unsupported states and invalid identifiers.
    fn parse(source: String, at: &Span) -> Result<Self> {
        if source.len() > MAX_SELECTOR_BYTES {
            return Err(at.error("selector length limit exceeded"));
        }
        let mut classes = Vec::new();
        let mut states = Vec::new();
        let mut state_mask = 0;
        let mut rest = source.as_str();
        while !rest.is_empty() {
            let (prefix, name) = if let Some(name) = rest.strip_prefix('.') {
                ('.', name)
            } else if let Some(name) = rest.strip_prefix(':') {
                (':', name)
            } else {
                return Err(at.error(format!("unsupported selector '{source}'")));
            };
            let n = name.find(['.', ':']).unwrap_or(name.len());
            let value = &name[..n];
            if !class_name(value) {
                return Err(at.error(format!("invalid class or state in '{source}'")));
            }
            if prefix == '.' {
                classes.push(value.to_owned());
            } else {
                let state = State::parse(value, at)?;
                state_mask |= state.bit();
                states.push(state);
            }
            if classes.len() + states.len() > MAX_SELECTOR_TESTS {
                return Err(at.error("selector predicate limit exceeded"));
            }
            rest = &name[n..];
        }
        if classes.is_empty() {
            return Err(at.error("a selector needs a class"));
        }
        Ok(Self {
            source,
            classes,
            states,
            state_mask,
        })
    }

    /// Count class and state tests to order declarations by specificity.
    pub fn weight(&self) -> usize {
        self.classes.len() + self.states.len()
    }

    /// Return only state bits whose changes may affect paint during drawing.
    pub fn draw_mask(&self) -> u64 {
        self.state_mask & State::DRAW
    }
}

/// One property assignment after expanding the containing selector list.
#[derive(Clone, Debug)]
pub struct Rule {
    /// Source location used for declaration diagnostics.
    pub at: Span,
    #[allow(dead_code)] // Cleanup source locations.
    /// End of the declaration used to report cleanup ranges.
    pub end: Span,
    #[allow(dead_code)] // Cleanup source locations.
    /// Source coordinates identifying the enclosing rule scope for structural comparison.
    pub scope: (usize, usize),
    /// Share the expanded condition among declarations under the same selector.
    pub selector: Rc<Selector>,
    /// Optional minimum container width in pixels used for conditional grid tracks.
    pub min_width: Option<f32>,
    /// Validated declaration name used to select a typed style conversion.
    pub property: String,
    /// Source text awaiting token and theme resolution.
    pub value: String,
}

#[allow(dead_code)] // Retained only by the static animation compiler.
/// Store one step of a statically compiled property animation.
#[derive(Clone)]
pub struct Keyframe {
    /// Point to the frame declaration when reporting incompatible steps.
    pub at: Span,
    /// Normalized progress from zero at the beginning to one at the end.
    pub offset: f32,
    /// Property shared by all steps of the animation.
    pub property: String,
    /// Declared step value before typed conversion.
    pub value: String,
}

/// Collect token definitions, style assignments and animation declarations from one stylesheet.
#[derive(Default, Clone)]
pub struct Sheet {
    /// Map the start of each captured value made entirely of literal colors and lengths to its
    /// exclusive end.
    pub ranges: BTreeMap<Span, Span>,
    /// Enable source range collection for consumers that need original locations.
    capture: bool,
    /// Referenced stylesheet names with the sites that imported them.
    pub imports: Vec<(Span, String)>,
    /// Exported token names paired with their declaration sites.
    pub exports: Vec<(Span, String)>,
    /// Index a definition and its source by token name and optional theme.
    pub tokens: BTreeMap<(String, String), (Span, String)>,
    /// Expanded declarations supplied to target matching and validation.
    pub rules: Vec<Rule>,
    /// Map each animation name to its source and ordered keyframes.
    pub frames: BTreeMap<String, (Span, Vec<Keyframe>)>,
}

/// Parse a percentage from zero through 100 and return its normalized fraction.
pub fn percentage(value: &str, at: &Span) -> Result<f32> {
    value
        .strip_suffix('%')
        .and_then(|x| x.parse::<f32>().ok())
        .filter(|n| (0.0..=100.0).contains(n))
        .map(|n| n / 100.0)
        .ok_or_else(|| {
            at.error(format!(
                "expected a percentage from 0 to 100, found '{value}'"
            ))
        })
}

/// Read a length from zero through one million pixels, allowing bare zero.
pub fn length(value: &str, at: &Span) -> Result<f32> {
    if value == "0" {
        return Ok(0.0);
    }
    value
        .strip_suffix("px")
        .and_then(|s| s.parse::<f32>().ok())
        .filter(|x| (0.0..=1_000_000.0).contains(x))
        .ok_or_else(|| at.error(format!("expected a nonnegative px length, found '{value}'")))
}

/// Require a unitless number in the inclusive range from zero to one.
pub fn fraction(value: &str, at: &Span) -> Result<f32> {
    value
        .parse::<f32>()
        .ok()
        .filter(|x| (0.0..=1.0).contains(x))
        .ok_or_else(|| at.error("expected a number between 0 and 1"))
}

/// Consume a declaration up to an unquoted separator and return its trimmed value and terminator.
fn source_value<'a>(cursor: &mut Cursor<'a>) -> Result<(&'a str, char)> {
    let mut last = cursor.rest().chars();
    let mut quoted = false;
    while let Some(c) = last.next() {
        if c == '"' {
            quoted = !quoted;
        }
        if !quoted && matches!(c, ';' | '{' | '}') {
            let value = cursor
                .advance(cursor.rest().len() - last.as_str().len() - 1)
                .trim();
            cursor.advance(1);
            return Ok((value, c));
        }
    }
    Err(cursor.at.error("unterminated style declaration"))
}

/// Expand comma-separated alternatives against each parent. Nested selectors append a part,
/// modifier, class or state after the leading ampersand.
fn nested(parent: &[Rc<Selector>], selector: &str, at: &Span) -> Result<Vec<Rc<Selector>>> {
    let mut result = Vec::new();
    for part in selector.split(',').map(str::trim) {
        if part.len() > MAX_SELECTOR_BYTES {
            return Err(at.error("selector length limit exceeded"));
        }
        if parent.is_empty() {
            result.push(part.into());
        } else if let Some(suffix) = part.strip_prefix('&') {
            if !(suffix.starts_with("__")
                || suffix.starts_with("--")
                || suffix.starts_with([':', '.']))
            {
                return Err(at.error("nested selector requires &__part, &--modifier or &:state"));
            }
            result.extend(
                parent
                    .iter()
                    .map(|prefix| format!("{}{suffix}", prefix.source)),
            );
        } else {
            return Err(at.error("nested selector must start with '&'"));
        }
        if result.len() > MAX_SELECTORS {
            return Err(at.error("selector expansion limit exceeded"));
        }
    }
    result
        .into_iter()
        .map(|source| Selector::parse(source, at).map(Rc::new))
        .collect()
}

impl Sheet {
    /// Strip comments without shifting source locations and parse a sheet with optional range
    /// capture.
    pub fn parse(at: Span, source: &str, capture: bool) -> Result<Self> {
        let cleaned = Self::without_comments(at.clone(), source)?;
        Self::parse_clean(at, &cleaned, capture)
    }

    /// Replace block comments with whitespace while preserving newlines and character columns.
    pub fn without_comments(at: Span, source: &str) -> Result<String> {
        // A comment occupies whitespace. Preserve line and column locations.
        let mut cleaned = String::new();
        let mut cursor = Cursor::new(at, source);
        while let Some(n) = cursor.rest().find("/*") {
            cleaned.push_str(cursor.advance(n));
            let parts = cursor.until("*/")?;
            cleaned.extend(parts.chars().map(|c| if c == '\n' { c } else { ' ' }));
            cleaned.push_str("  ");
        }
        cleaned.push_str(cursor.rest());
        Ok(cleaned)
    }

    /// Parse already cleaned stylesheet text from the supplied starting span.
    pub fn parse_clean(at: Span, source: &str, capture: bool) -> Result<Self> {
        let mut result = Self {
            capture,
            ..Default::default()
        };
        result.block(&mut Cursor::new(at, source), &[], "", None, 0)?;
        Ok(result)
    }

    /// Read a block recursively under its parent selectors, theme and optional width condition.
    fn block(
        &mut self,
        cursor: &mut Cursor<'_>,
        parents: &[Rc<Selector>],
        theme: &str,
        min_width: Option<f32>,
        depth: usize,
    ) -> Result<()> {
        if depth > MAX_DEPTH {
            return Err(cursor.at.error("stylesheet nesting limit exceeded"));
        }
        let scope = (cursor.at.line, cursor.at.column);
        loop {
            cursor.space();
            if cursor.rest().is_empty() {
                return if depth == 0 {
                    Ok(())
                } else {
                    Err(cursor.at.error("missing '}'"))
                };
            }
            let at = cursor.at.clone();
            let (head, end) = source_value(cursor)?;
            if end == '{' {
                if let Some(name) = head.strip_prefix("@theme ") {
                    let name = name.trim();
                    if depth != 0 || !matches!(name, "light" | "dark") {
                        return Err(at.error("expected top-level @theme light or dark"));
                    }
                    self.block(cursor, &[], name, min_width, depth + 1)?;
                } else if let Some(name) = head.strip_prefix("@keyframes ") {
                    if depth != 0 || !class_name(name.trim()) {
                        return Err(at.error("invalid keyframes name or scope"));
                    }
                    self.keyframes(cursor, name.trim(), at.clone())?;
                } else if let Some(bound) = head.strip_prefix("@container") {
                    let width = bound
                        .trim()
                        .strip_prefix("(min-width:")
                        .and_then(|b| b.strip_suffix(')'))
                        .ok_or_else(|| at.error("expected @container (min-width: …)"))?;
                    if min_width.is_some() || !theme.is_empty() {
                        return Err(at.error("invalid nested @container"));
                    }
                    self.block(
                        cursor,
                        parents,
                        "",
                        Some(length(width.trim(), &at)?),
                        depth + 1,
                    )?;
                } else {
                    if !theme.is_empty() {
                        return Err(at.error("only tokens are allowed in a theme"));
                    }
                    let selectors = nested(parents, head, &at)?;
                    self.block(cursor, &selectors, "", min_width, depth + 1)?;
                }
            } else if let Some(path) = head.strip_prefix("@use ") {
                if depth != 0 || !parents.is_empty() {
                    return Err(at.error("style imports must be top-level"));
                }
                let path = path
                    .trim()
                    .strip_prefix('"')
                    .and_then(|path| path.strip_suffix('"'))
                    .ok_or_else(|| at.error("expected a quoted stylesheet path"))?;
                self.imports.push((at.clone(), path.into()));
            } else if let Some(name) = head.strip_prefix("@export ") {
                let name = name.trim();
                if depth != 0 || !name.strip_prefix('$').is_some_and(class_name) {
                    return Err(at.error("expected @export $token at stylesheet scope"));
                }
                self.exports.push((at.clone(), name.to_owned()));
            } else if !head.is_empty() {
                let (name, value) = head
                    .split_once(':')
                    .ok_or_else(|| at.error("expected property: value"))?;
                let (name, value) = (name.trim(), value.trim());
                if value.is_empty() || value.contains('!') {
                    return Err(at.error("empty style value or unsupported !important"));
                }
                if self.capture
                    && value
                        .split_whitespace()
                        .all(|part| match part.as_bytes().first() {
                            Some(b'#') => rgba(part, &at).is_ok(),
                            _ => (part == "0" || part.ends_with("px")) && length(part, &at).is_ok(),
                        })
                {
                    let mut location = Cursor::new(at.clone(), head);
                    location.advance(head.len() - value.len());
                    let start = location.at.clone();
                    location.advance(value.len());
                    self.ranges.insert(start, location.at);
                }
                if let Some(token) = name.strip_prefix('$') {
                    if !parents.is_empty() || min_width.is_some() || !class_name(token) {
                        return Err(at.error("invalid token declaration or scope"));
                    }
                    let key = (name.to_owned(), theme.to_owned());
                    if self
                        .tokens
                        .insert(key, (at.clone(), value.into()))
                        .is_some()
                    {
                        return Err(at.error(format!("duplicate token '{name}'")));
                    }
                } else {
                    if !PROPERTIES.contains(&name) || parents.is_empty() {
                        return Err(
                            at.error(format!("unknown or misplaced style property '{name}'"))
                        );
                    }
                    if value.len() > 1024 {
                        return Err(at.error("style value length limit exceeded"));
                    }
                    for parent in parents {
                        if self.rules.len() >= MAX_RULES {
                            return Err(at.error("stylesheet rule limit exceeded"));
                        }
                        self.rules.push(Rule {
                            at: at.clone(),
                            end: cursor.at.clone(),
                            scope,
                            selector: Rc::clone(parent),
                            min_width,
                            property: name.into(),
                            value: value.into(),
                        });
                    }
                }
            } else if end == ';' {
                return Err(at.error("empty style declaration"));
            }
            if end == '}' {
                if depth == 0 {
                    return Err(at.error("unexpected '}'"));
                }
                return Ok(());
            }
        }
    }

    /// Require two to 64 strictly ordered steps for a single property from zero to 100 percent.
    /// Reject repeated animation names.
    fn keyframes(&mut self, cursor: &mut Cursor<'_>, name: &str, at: Span) -> Result<()> {
        let mut frames: Vec<Keyframe> = Vec::new();
        loop {
            cursor.space();
            if cursor.take("}") {
                break;
            }
            let (offset, end) = source_value(cursor)?;
            if end != '{' {
                return Err(at.error("expected a keyframe block"));
            }
            let offset = match offset {
                "from" => 0.0,
                "to" => 1.0,
                _ => {
                    offset
                        .strip_suffix('%')
                        .and_then(|s| s.parse::<f32>().ok())
                        .filter(|f| (0.0..=100.0).contains(f))
                        .ok_or_else(|| at.error("invalid keyframe offset"))?
                        / 100.0
                }
            };
            cursor.space();
            let frame_at = cursor.at.clone();
            let (value, end) = source_value(cursor)?;
            if end == ';' {
                cursor.space();
            }
            if end == '{' || (end == ';' && !cursor.take("}")) {
                return Err(frame_at.error("a keyframe must set one property"));
            }
            let (property, value) = value
                .split_once(':')
                .ok_or_else(|| frame_at.error("invalid keyframe"))?;
            let (property, value) = (property.trim(), value.trim());
            if frames
                .last()
                .is_some_and(|last| offset <= last.offset || last.property != property)
                || frames.len() >= MAX_DEPTH
            {
                return Err(frame_at.error("expected ordered compatible keyframes"));
            }
            frames.push(Keyframe {
                at: frame_at,
                offset,
                property: property.to_owned(),
                value: value.to_owned(),
            });
        }
        if frames.first().is_none_or(|x| x.offset != 0.0)
            || frames.last().is_none_or(|x| x.offset != 1.0)
        {
            return Err(at.error("animation requires from and to keyframes"));
        }
        if self
            .frames
            .insert(name.into(), (at.clone(), frames))
            .is_some()
        {
            return Err(at.error(format!("duplicate keyframes '{name}'")));
        }
        Ok(())
    }

    /// Resolve the same declaration separately for light and dark themes.
    pub fn themes<'a>(
        &'a self,
        shared: &'a Self,
        value: &'a str,
        at: &Span,
    ) -> Result<(&'a str, &'a str)> {
        Ok((
            self.token(shared, value, "light", at)?,
            self.token(shared, value, "dark", at)?,
        ))
    }

    /// Resolve each local token and require color values when themes differ.
    pub fn validate_tokens(&self, shared: &Self) -> Result<()> {
        for ((name, _), (at, _)) in &self.tokens {
            let (light, dark) = self.themes(shared, name, at)?;
            if light != dark {
                rgba(light, at)?;
                rgba(dark, at)?;
            }
        }
        Ok(())
    }

    /// Follow theme-specific and default definitions locally then in shared tokens. Reject missing,
    /// cyclic or overly deep references.
    pub fn token<'a>(
        &'a self,
        shared: &'a Self,
        mut value: &'a str,
        theme: &str,
        at: &Span,
    ) -> Result<&'a str> {
        let mut seen = BTreeSet::new();
        while value.starts_with('$') && !value.contains(char::is_whitespace) {
            if !seen.insert(value) || seen.len() > MAX_DEPTH {
                return Err(at.error(format!("cyclic or over-deep token '{value}'")));
            }
            let lookup = |sheet: &'a Self| {
                sheet
                    .tokens
                    .get(&(value.into(), theme.into()))
                    .or_else(|| sheet.tokens.get(&(value.into(), String::new())))
            };
            value = lookup(self)
                .or_else(|| lookup(shared))
                .ok_or_else(|| at.error(format!("missing token '{value}' in {theme} theme")))?
                .1
                .as_str();
        }
        Ok(value)
    }
}
/// Decode a hash-prefixed six- or eight-digit hexadecimal color. Omitted alpha defaults to fully
/// opaque.
pub fn rgba(value: &str, at: &Span) -> Result<[u8; 4]> {
    let fail = || at.error(format!("invalid color '{value}'"));
    let digits = value.strip_prefix('#').ok_or_else(fail)?;
    if !digits.is_ascii() || !matches!(digits.len(), 6 | 8) {
        return Err(fail());
    }
    let mut color = [255; 4];
    for (n, part) in digits.as_bytes().chunks_exact(2).enumerate() {
        color[n] =
            u8::from_str_radix(std::str::from_utf8(part).unwrap(), 16).map_err(|_| fail())?;
    }
    Ok(color)
}
