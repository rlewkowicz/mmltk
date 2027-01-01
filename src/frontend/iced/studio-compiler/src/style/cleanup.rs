//! Source groups use the expanded selectors from the actual SCSS parser. Keep
//! each component's rules together, before the shared cascade is applied.
use super::{Rule, Sheet};
use crate::cleanup::{Index, Location};
use crate::diagnostic::{Result, Span, json};
use crate::parser::Cursor;
use std::collections::BTreeMap;

/// Related selector variants grouped for duplicate style detection.
struct Family<'a> {
    /// Normalized variants in scope and selector order, preserving the order of declarations within
    /// each variant.
    variants: Vec<String>,
    /// Start of the first rule contributing to this family.
    first: &'a Span,
    /// End of the last contributing rule for the reported range.
    last: &'a Span,
}

/// Return comment-stripped source and metadata. Index expanded Studio selectors for duplicate
/// detection and keep recognized external Sass for source comparison.
pub(crate) fn inspect(
    index: &mut Index,
    at: &Span,
    source: &str,
    embedded: bool,
) -> Result<(String, String)> {
    let cleaned = Sheet::without_comments(at.clone(), source)?;
    let mut cursor = Cursor::new(at.clone(), source);
    cursor.advance(source.len());
    let span = Location::new(at, &cursor.at).json();

    // The repository inventory also contains browser SCSS. Keep its full
    // source for CSS CPD and Duplo, without claiming Studio component data.
    // Site modules and embedded styles always go through the Studio parser.
    if !embedded
        && !at.file.split('/').any(|part| part == "site")
        && cleaned.lines().any(|line| {
            matches!(
                line.split_whitespace().next(),
                Some("@mixin" | "@include" | "@use" | "@forward" | "@function")
            )
        })
    {
        let details = format!(r#"{{"span":{span},"embedded":false,"language":"sass"}}"#);
        return Ok((cleaned, details));
    }
    let sheet = Sheet::parse_clean(at.clone(), &cleaned, false)?;
    if embedded && let Some((at, _)) = sheet.exports.first() {
        return Err(at.error("a component-local token cannot be exported"));
    }

    let mut scopes = BTreeMap::<_, Vec<&Rule>>::new();
    for rule in &sheet.rules {
        let mut classes = rule.selector.classes.clone();
        let mut states: Vec<_> = rule
            .selector
            .states
            .iter()
            .map(|state| state.name())
            .collect();
        classes.sort();
        states.sort();
        scopes
            .entry((rule.scope, classes, states))
            .or_default()
            .push(rule);
    }

    let mut inventory = Vec::new();
    let mut families = BTreeMap::<_, Family>::new();
    for ((_, classes, states), rules) in scopes {
        let first = rules[0];
        let end = &rules.last().unwrap().end;
        let location = Location::new(&first.at, end);
        let bound = first
            .min_width
            .map_or_else(|| "null".to_owned(), |px| px.to_string());
        let selectors = classes
            .iter()
            .map(|c| format!(".{c}"))
            .chain(states.iter().map(|s| format!(":{s}")))
            .collect::<String>();
        inventory.push(format!(
            r#"{{"selector":{},"min_width":{bound},"declarations":{},"span":{}}}"#,
            json(&selectors),
            rules.len(),
            location.json(),
        ));

        // Retain order: a shorthand may intentionally override previous longhands.
        let properties = rules
            .iter()
            .map(|rule| {
                let value = if rule.value.contains('"') {
                    rule.value.clone()
                } else {
                    rule.value.split_whitespace().collect::<Vec<_>>().join(" ")
                };
                (&rule.property, value)
            })
            .collect::<Vec<_>>();
        let key = format!("{} {states:?} {bound} {properties:?}", classes.len());
        if first.min_width.is_some() {
            index.record("breakpoint", key.clone(), location);
        } else if rules.len() >= 2 {
            index.record("declarations", key.clone(), location);
        }
        let name = classes[0].split("__").next().unwrap();
        let base = name.split("--").next().unwrap();
        let parts = classes
            .iter()
            .map(|class| class.strip_prefix(base).unwrap_or(class))
            .collect::<Vec<_>>();
        let family = families.entry(base.to_owned()).or_insert_with(|| Family {
            variants: Vec::new(),
            first: &first.at,
            last: end,
        });
        family.variants.push(format!("{parts:?} {key}"));
        family.last = end;
    }
    for family in families.into_values().filter(|f| f.variants.len() > 1) {
        index.record(
            "style-family",
            format!("{:?}", family.variants),
            Location::new(family.first, family.last),
        );
    }

    let details = format!(
        r#"{{"span":{span},"embedded":{embedded},"tokens":{},"animations":{},"rules":[{}]}}"#,
        sheet.tokens.len(),
        sheet.frames.len(),
        inventory.join(","),
    );
    Ok((cleaned, details))
}
