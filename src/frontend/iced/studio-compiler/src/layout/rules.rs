use super::sheet::{Rule, Sheet};
use super::syntax::{Result, Span};
use super::values::{Change, Display, Overflow, Size};
use super::{MAX_NODES, Target};
use std::collections::BTreeSet;

// Limit expansion across the entire install, including shared files, nested
// selectors and matches at many compiled control sites.
#[derive(Default)]
pub(super) struct Budget {
    nodes: usize,
    rules: usize,
    comparisons: usize,
    writes: usize,
}
impl Budget {
    pub(super) fn node(&mut self, at: &Span) -> Result<()> {
        self.nodes += 1;
        if self.nodes > MAX_NODES {
            return Err(at.error("layout node limit exceeded"));
        }
        Ok(())
    }
}

struct Declaration<'a> {
    rule: &'a Rule,
    value: &'a str,
    changes: Vec<Change>,
}

pub(super) struct Rules<'a> {
    declarations: Vec<Declaration<'a>>,
    classes: BTreeSet<&'a str>,
}

impl<'a> Rules<'a> {
    pub(super) fn new(sheet: &'a mut Sheet, budget: &mut Budget) -> Result<Self> {
        sheet.rules.sort_by_key(|r| r.selector.weight());
        let mut declarations = Vec::new();
        let mut classes = BTreeSet::new();
        for rule in &sheet.rules {
            let at = &rule.at;
            budget.rules += 1;
            if budget.rules > 32768 {
                return Err(at.error("layout rule limit exceeded"));
            }
            classes.extend(rule.selector.classes.iter().map(String::as_str));
            if rule.min_width.is_some() && rule.property != "grid-template-columns" {
                return Err(at.error("@container currently requires equal grid columns"));
            }
            let changes = sheet.changes(sheet, rule)?;
            for change in &changes {
                if rule.selector.draw_mask() != 0 && !matches!(change, Change::Paint(_)) {
                    return Err(at.error("pointer and focus states cannot change layout"));
                }
                if matches!(change,Change::Grow(n)|Change::Shrink(n) if *n>1_000_000.) {
                    return Err(at.error("layout flex factor out of range"));
                }
            }
            let value = sheet.token(sheet, &rule.value, "light", at)?;
            declarations.push(Declaration {
                rule,
                value,
                changes,
            });
        }
        Ok(Self {
            declarations,
            classes,
        })
    }

    pub(super) fn contains(&self, name: &str) -> bool {
        self.classes.contains(name)
    }

    pub(super) fn matching(
        &self,
        target: Target<'_>,
        classes: &[&str],
        budget: &mut Budget,
        compiled: bool,
    ) -> Result<RuleSet> {
        let mut result = RuleSet::default();
        for declaration in &self.declarations {
            let Declaration {
                rule,
                value,
                changes,
            } = declaration;
            budget.comparisons += 1;
            if budget.comparisons > 16_777_216 {
                return Err(rule.at.error("layout selector work limit exceeded"));
            }
            let mask =
                rule.selector
                    .classes
                    .iter()
                    .try_fold(rule.selector.state_mask, |mask, class| {
                        let index = classes.iter().position(|&candidate| candidate == class)?;
                        Some(mask | (1 << index))
                    });
            let Some(mask) = mask else { continue };
            if compiled && matches!(rule.property.as_str(), "position" | "inset") {
                return Err(rule.at.error("positioning belongs to layout wrappers"));
            }
            if *value == "none" && rule.property == "display" {
                if !target.decorative {
                    return Err(rule.at.error("display: none requires a passive decoration"));
                }
            } else {
                target.compatible(&rule.property, value, &rule.selector, &rule.at)?;
            }
            if !compiled && !rule.selector.states.is_empty() {
                return Err(rule.at.error("layout wrappers have no control state"));
            }
            budget.writes += changes.len();
            if budget.writes > 131072 {
                return Err(rule.at.error("layout assignment limit exceeded"));
            }
            for &change in changes {
                result.writes.push((mask, change));
            }
        }
        Ok(result)
    }
}

#[derive(Default)]
pub struct RuleSet {
    pub writes: Vec<(u64, Change)>,
}

impl RuleSet {
    pub(super) fn into_changes(self) -> Vec<Change> {
        self.writes.into_iter().map(|(_, change)| change).collect()
    }
    pub(super) fn check(
        &self,
        at: &Span,
        layer: bool,
        outer: [bool; 2],
    ) -> Result<(bool, [bool; 2])> {
        let mut stack = false;
        let mut absolute = false;
        let mut inset = false;
        let mut display = Display::Block;
        let mut tracks = false;
        let mut gaps = false;
        let mut scroll = [false; 2];
        let mut bar = false;
        let mut size = [None; 2];
        let mut max = [false; 2];
        let mut minimum = false;
        for &(_, change) in &self.writes {
            match change {
                Change::Stack(relative) => {
                    stack = relative;
                    absolute = !relative
                }
                Change::Inset => inset = true,
                Change::Display(value) => display = value,
                Change::Columns(..) | Change::EqualRows(_) => tracks = true,
                Change::Gap(..) | Change::RowGap(_) | Change::ColumnGap(_) => gaps = true,
                Change::OverflowX(mode) => scroll[0] = matches!(mode, Overflow::Scroll),
                Change::OverflowY(mode) => scroll[1] = matches!(mode, Overflow::Scroll),
                Change::ScrollWidth(_) | Change::ScrollSpacing(_) => bar = true,
                Change::Width(v) => size[0] = Some(v),
                Change::Height(v) => size[1] = Some(v),
                Change::MaxWidth(_) => max[0] = true,
                Change::MaxHeight(_) => max[1] = true,
                Change::MinWidth(_) | Change::MinHeight(_) => minimum = true,
                _ => {}
            }
        }
        if absolute != layer || absolute != inset {
            return Err(at.error("a relative stack requires one base followed by position: absolute layers with inset: 0"));
        }
        if absolute && (minimum || max.contains(&true) || size.iter().any(Option::is_some)) {
            return Err(at.error("inset already determines both dimensions"));
        }
        if stack && (display != Display::Block || gaps) {
            return Err(at.error("put layout and gaps on the stack base"));
        }
        if tracks && display != Display::Grid {
            return Err(at.error("grid tracks require display: grid"));
        }
        if bar && !scroll.contains(&true) {
            return Err(at.error("scrollbar controls require a scroll viewport"));
        }
        let mut unbounded = scroll;
        for i in 0..2 {
            if outer[i] && !max[i] && !absolute && !matches!(size[i], Some(Size::Fixed(_))) {
                if matches!(
                    size[i],
                    Some(Size::Fill | Size::Portion(_) | Size::Ratio(_))
                ) {
                    return Err(at.error("cannot fill unbounded scrolling content"));
                }
                unbounded[i] = true;
            }
        }
        Ok((stack, unbounded))
    }
}
