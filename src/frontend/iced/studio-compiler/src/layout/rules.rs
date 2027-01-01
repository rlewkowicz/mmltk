use super::sheet::{Rule, Sheet};
use super::syntax::{Result, Span};
use super::values::{Axis, Change, Display};
use super::{MAX_NODES, Target};
use std::collections::BTreeSet;

/// Bound aggregate layout expansion, including work repeated across shared documents and compiled
/// control sites.
#[derive(Default)]
pub(super) struct Budget {
    /// Total template nodes charged to this installation.
    nodes: usize,
    /// Count of style rules prepared across the installation.
    rules: usize,
    /// Selector comparisons performed across all candidate targets.
    comparisons: usize,
    /// Total style changes admitted by successful matches.
    writes: usize,
}
impl Budget {
    /// Charge one node and report a source-local error when the aggregate limit is exceeded.
    pub(super) fn node(&mut self, at: &Span) -> Result<()> {
        self.nodes += 1;
        if self.nodes > MAX_NODES {
            return Err(at.error("layout node limit exceeded"));
        }
        Ok(())
    }
}

/// Retain a parsed rule with its resolved value and expanded style changes.
struct Declaration<'a> {
    /// Borrow the selector and property declaration for matching and diagnostics.
    rule: &'a Rule,
    /// Resolved property text used for target compatibility checks.
    value: &'a str,
    /// Validated assignments produced by expanding this declaration.
    changes: Vec<Change>,
}

/// Store a sheet's resolved declarations in cascade order with its known class names.
pub(super) struct Rules<'a> {
    /// Rules ordered by selector weight for sequential application.
    declarations: Vec<Declaration<'a>>,
    /// Distinct class names referenced by the prepared selectors.
    classes: BTreeSet<&'a str>,
}

impl<'a> Rules<'a> {
    /// Sort the sheet by selector weight, resolve declarations and charge the shared rule budget.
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
            rule.check_container()?;
            let resolved = sheet.resolve_rule(sheet, rule)?;
            let changes = sheet.changes(sheet, resolved)?;
            for change in &changes {
                rule.check_draw(!matches!(change, Change::Paint(_)))?;
                if matches!(change,Change::Grow(n)|Change::Shrink(n) if *n>1_000_000.) {
                    return Err(at.error("layout flex factor out of range"));
                }
            }
            declarations.push(Declaration {
                rule,
                value: resolved.light,
                changes,
            });
        }
        Ok(Self {
            declarations,
            classes,
        })
    }

    /// Test whether any selector references the given class name.
    pub(super) fn contains(&self, name: &str) -> bool {
        self.classes.contains(name)
    }

    /// Build class and state masks within shared comparison and write limits. Reserve positioning
    /// for wrappers and display suppression for passive decorations.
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

/// Store ordered style changes with the class and state predicates required at runtime.
#[derive(Default)]
pub struct RuleSet {
    /// Pairs of required mask bits and the style update enabled by those bits.
    pub writes: Vec<(u64, Change)>,
}

impl RuleSet {
    /// Consume the rule set and preserve assignment order while discarding predicates.
    pub(super) fn into_changes(self) -> Vec<Change> {
        self.writes.into_iter().map(|(_, change)| change).collect()
    }
    /// Check layer, track and sizing constraints and return stack status and unbounded axes for the
    /// children.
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
        let mut axes = [Axis::default(); 2];
        let mut bar = false;
        let mut max = [false; 2];
        let mut minimum = false;
        for &(_, change) in &self.writes {
            Axis::record(&mut axes, change);
            match change {
                Change::Stack {
                    relative,
                    absolute: layer,
                } => (stack, absolute) = (relative, layer),
                Change::Inset => inset = true,
                Change::Display(value) => display = value,
                Change::Columns { .. } | Change::EqualRows(_) => tracks = true,
                Change::Gap { .. } | Change::RowGap(_) | Change::ColumnGap(_) => gaps = true,
                Change::ScrollWidth(_) | Change::ScrollSpacing(_) => bar = true,
                Change::MaxWidth(_) => max[0] = true,
                Change::MaxHeight(_) => max[1] = true,
                Change::MinWidth(_) | Change::MinHeight(_) => minimum = true,
                _ => {}
            }
        }
        if absolute != layer || absolute != inset {
            return Err(at.error("a relative stack requires one base followed by position: absolute layers with inset: 0"));
        }
        if absolute
            && (minimum || max.contains(&true) || axes.iter().any(|axis| axis.size.is_some()))
        {
            return Err(at.error("inset already determines both dimensions"));
        }
        if stack && (display != Display::Block || gaps) {
            return Err(at.error("put layout and gaps on the stack base"));
        }
        if tracks && display != Display::Grid {
            return Err(at.error("grid tracks require display: grid"));
        }
        if bar && !axes.into_iter().any(Axis::scrolling) {
            return Err(at.error("scrollbar controls require a scroll viewport"));
        }
        let mut unbounded = [false; 2];
        for i in 0..2 {
            unbounded[i] = axes[i]
                .unbounded(outer[i], max[i] || absolute)
                .ok_or_else(|| at.error("cannot fill unbounded scrolling content"))?;
        }
        Ok((stack, unbounded))
    }
}
