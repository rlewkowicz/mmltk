//! The static compiler lowers checked declarations to direct writes. The
//! same typed declarations from runtime sheets are applied here before the
//! element constructs its measurement, input and paint closures.
use super::{Attrs, Node, Style, Tag, active, reader};
use crate::studio::style::{Paint, Palette};
use iced::Length;
use reader::sheet::State;
use reader::{
    RuleSet,
    values::{Change, Overflow, PaintChange, Size},
};

fn overflow(value: Overflow) -> taffy::Overflow {
    match value {
        Overflow::Scroll => taffy::Overflow::Scroll,
        Overflow::Visible => taffy::Overflow::Visible,
        Overflow::Hidden => taffy::Overflow::Hidden,
        Overflow::Clip => taffy::Overflow::Clip,
    }
}

fn axis(size: Size) -> (Length, f32) {
    match size {
        Size::Fill => (Length::Fill, 0.),
        Size::Shrink => (Length::Shrink, 0.),
        Size::Fixed(n) => (Length::Fixed(n), 0.),
        Size::Portion(n) => (Length::FillPortion(n), 0.),
        Size::Ratio(n) => (
            if n == 0. {
                Length::Fixed(0.)
            } else {
                Length::Fill
            },
            n,
        ),
    }
}

fn paint(p: &mut Palette, change: PaintChange) {
    match change {
        PaintChange::Color(v) if !matches!(p.color, Paint::Color(_)) => p.color = v,
        PaintChange::Background(v) if !matches!(p.background, Paint::Color(_)) => p.background = v,
        PaintChange::Color(_) | PaintChange::Background(_) => {}
        PaintChange::BorderColor(v) => p.border_color = v,
        PaintChange::Opacity(v) => p.opacity = v,
    }
}

fn set(s: &mut Style, change: Change) {
    use Change::*;
    match change {
        Display(v) => s.display = v,
        BorderBox(v) => s.border_box = v,
        Horizontal(v) => s.horizontal = v,
        Wrap(v) => s.wrap = v,
        Grow(v) => s.grow = v,
        Shrink(v) => s.shrink = v,
        Basis(v) => s.basis = v.map_or(Length::Fit, Length::Fixed),
        Align(center, end, stretch, baseline) => {
            s.align_center = center;
            s.align_end = end;
            s.stretch = stretch;
            s.baseline = baseline;
        }
        Justify(center, end, between) => {
            s.justify_center = center;
            s.justify_end = end;
            s.space_between = between;
        }
        TextAlign(center, end) => {
            s.text_center = center;
            s.text_end = end;
        }
        Width(size) => (s.width, s.width_fraction) = axis(size),
        Height(size) => (s.height, s.height_fraction) = axis(size),
        MinWidth(v) => s.min_width = v,
        MinHeight(v) => s.min_height = v,
        MaxWidth(v) => s.max_width = v,
        MaxHeight(v) => s.max_height = v,
        Margin(i, v) => s.margin[i] = v,
        Padding(i, v) => s.padding[i] = v,
        Gap(row, column) => {
            s.gap = row;
            s.row_gap = None;
            s.column_gap = (row != column).then_some(column);
        }
        RowGap(v) => s.row_gap = Some(v),
        ColumnGap(v) => s.column_gap = Some(v),
        ScrollWidth(v) => s.scrollbar_width = Some(v),
        ScrollSpacing(v) => s.scrollbar_spacing = Some(v),
        OverflowX(v) => s.overflow_x = overflow(v),
        OverflowY(v) => s.overflow_y = overflow(v),
        Columns(count, minimum, breakpoint) => {
            s.columns = count;
            s.auto_fill = minimum;
            s.breakpoint = breakpoint;
        }
        EqualRows(v) => s.equal_rows = v,
        Stack(relative) => {
            s.stack = relative;
            s.absolute = !relative;
        }
        Inset => {}
        Paint(value) => paint(&mut s.paint, value),
        BorderWidth(v) => s.decoration.border_width = v,
        Radius(v) => s.decoration.radius = v,
        Shadow(v) => s.decoration.shadow = v,
        Font(v) => s.font = v,
        FontSize(v) => s.font_size = v,
        Weight(v) => s.font_weight = v,
        LineHeight(v) => s.line_height = v,
        NoWrap(v) => s.nowrap = v,
        Ellipsis(v) => s.ellipsis = v,
    }
}

pub(in crate::studio) fn inherited(mut parent: Style, region: usize, slot: usize) -> Style {
    for &change in &active().inherited[region][slot] {
        set(&mut parent, change);
    }
    parent
}

pub(super) fn style(node: &Node, parent: Style, tag: Tag) -> Style {
    let mut style = Style::initial(tag, &parent, false);
    for &change in &node.changes {
        set(&mut style, change)
    }
    style
}

#[derive(Clone, Copy)]
pub(in crate::studio) struct Pointer {
    rules: &'static RuleSet,
    mask: u64,
    pub(in crate::studio) focus_visible: bool,
    pub(in crate::studio) navigation: bool,
    resting: Paint,
}

impl Pointer {
    pub(in crate::studio) fn apply(
        self,
        palette: &mut Palette,
        hover: bool,
        pressed: bool,
        focus: bool,
    ) {
        let mut flags = self.mask;
        if hover && self.resting == palette.background && matches!(self.resting, Paint::Rgba(..)) {
            // Keep the built-in hover and pressed cues unless an explicit
            // pointer rule overrides the theme's interactive background.
            palette.background = Paint::Inherit;
        }
        if hover {
            flags |= State::Hover.bit();
        }
        if pressed {
            flags |= State::Active.bit();
        }
        if focus {
            flags |= State::FocusVisible.bit();
        }
        for &(condition, change) in &self.rules.writes {
            if condition & State::DRAW != 0
                && condition & flags == condition
                && let Change::Paint(value) = change
                && applicable(flags, condition)
            {
                paint(palette, value);
            }
        }
    }
}

// Generic styles must not erase disabled, selected, invalid or busy cues.
// A matching state selector may customize them. Focus remains independent.
fn applicable(mask: u64, condition: u64) -> bool {
    if condition & State::FocusVisible.bit() != 0 {
        return true;
    }
    let protected = if mask & State::Disabled.bit() != 0 {
        State::Disabled.bit()
    } else {
        mask & (State::Selected.bit() | State::Busy.bit() | State::Invalid.bit())
    };
    protected == 0 || condition & protected != 0
}

pub(in crate::studio) fn apply<M>(a: &mut Attrs<'_, M>, index: usize, mask: u64) {
    apply_rules(a, &active().styles[index], mask)
}

fn apply_rules<M>(a: &mut Attrs<'_, M>, rules: &'static RuleSet, mut mask: u64) {
    if rules.writes.is_empty() {
        return;
    }
    if a.selected {
        mask |= State::Selected.bit();
    }
    if a.disabled {
        mask |= State::Disabled.bit();
    }
    if a.busy {
        mask |= State::Busy.bit();
    }
    if a.invalid {
        mask |= State::Invalid.bit();
    }
    let mut paint_states = 0;
    let base = a.style.paint.background;
    let transient = a.style.motion && matches!(base, Paint::Danger | Paint::Warning);
    for &(condition, change) in &rules.writes {
        let base_mask = condition & !State::DRAW;
        if base_mask & mask != base_mask {
            continue;
        }
        if matches!(change, Change::Paint(_)) && (transient || !applicable(mask, condition)) {
            continue;
        }
        if condition & State::DRAW != 0 {
            paint_states |= condition & State::DRAW;
        } else {
            set(&mut a.style, change);
        }
    }
    if a.style.tag == Tag::Img
        && a.style.width == Length::Fixed(0.)
        && a.style.height == Length::Fixed(0.)
    {
        a.style.display = reader::values::Display::None;
    }
    let custom_background = a.style.tag == Tag::Button && a.style.paint.background != base;
    if paint_states != 0 || custom_background {
        a.pointer = Some(Pointer {
            rules,
            mask,
            focus_visible: paint_states & State::FocusVisible.bit() != 0,
            navigation: base == Paint::Navigation,
            resting: if custom_background {
                a.style.paint.background
            } else {
                Paint::Inherit
            },
        });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::OnceLock;

    fn button_rules() -> &'static RuleSet {
        static CATALOG: OnceLock<reader::Catalog<()>> = OnceLock::new();
        let catalog = CATALOG.get_or_init(|| {
            let button = reader::Target {
                tag: "button",
                input: "",
                titled: false,
                interaction: false,
                constrained: false,
                decorative: false,
            };
            let bindings = reader::Bindings {
                regions: &[("row", &["control"])],
                targets: &[(button, &["action", "extra"])],
                assets: &[],
            };
            let files = reader::Files::from([
                (reader::INDEX, r#"<layout key="test" label="Test" templates="row.studio.html" styles="test.scss"/>"#),
                ("layouts/row.studio.html", r#"<template name="row"><div><slot name="control"/></div></template>"#),
                ("layouts/test.scss", r#"
                    .action {
                        background: surface;
                        &:hover:hover { opacity: 0.25; }
                        &:hover { background: primary; opacity: 0.5; }
                        &:active { background: success; color: secondary; }
                        &:selected { background: navigation; }
                        &:focus-visible { border-color: primary; }
                        &.extra {
                            &:busy { background: warning; }
                            &:invalid { color: danger; }
                            &:disabled { background: secondary; }
                            &:hover:focus-visible:active { border-color: warning; }
                            &:active:hover:focus-visible { border-color: success; }
                        }
                    }
                "#),
            ]);
            reader::parse(&files, &bindings, |_, _| Ok(())).unwrap()
        });
        &catalog.choices[0].styles[0]
    }

    #[test]
    fn layout_pointer_rules_respect_data_and_status_paint() {
        let rules = button_rules();
        let mut a = Attrs::<()> {
            style: Style::root(Tag::Button, true),
            ..Default::default()
        };
        apply_rules(&mut a, rules, 1);
        let mut palette = a.style.paint;
        assert_eq!(palette.background, Paint::Surface);
        let pointer = a.pointer.unwrap();
        pointer.apply(&mut palette, true, false, false);
        assert_eq!(palette.background, Paint::Primary);
        assert_eq!(palette.opacity, 0.25);
        pointer.apply(&mut palette, true, true, false);
        assert_eq!(palette.background, Paint::Success);
        assert_eq!(palette.color, Paint::Secondary);
        palette.background = Paint::dynamic(iced::Color::BLACK);
        palette.color = Paint::dynamic(iced::Color::WHITE);
        pointer.apply(&mut palette, true, true, true);
        assert_eq!(palette.background, Paint::dynamic(iced::Color::BLACK));
        assert_eq!(palette.color, Paint::dynamic(iced::Color::WHITE));
        assert_eq!(palette.border_color, Paint::Primary);
        for (selected, disabled, motion, base, expected) in [
            (true, false, false, Paint::Primary, Paint::Navigation),
            (true, true, false, Paint::Primary, Paint::Primary),
            (false, false, true, Paint::Danger, Paint::Danger),
            (false, false, true, Paint::Warning, Paint::Warning),
        ] {
            let mut button = Attrs::<()> {
                style: Style::root(Tag::Button, true),
                selected,
                disabled,
                ..Default::default()
            };
            button.style.paint.background = base;
            button.style.motion = motion;
            apply_rules(&mut button, rules, 1);
            if let Some(pointer) = button.pointer {
                pointer.apply(&mut button.style.paint, true, true, false);
            }
            assert_eq!(button.style.paint.background, expected);
        }
    }

    #[test]
    fn compound_control_states_keep_focus_independent_of_press_and_selection() {
        let mut button = Attrs::<()> {
            style: Style::root(Tag::Button, true),
            selected: true,
            busy: true,
            invalid: true,
            ..Default::default()
        };
        apply_rules(&mut button, button_rules(), 3);
        let pointer = button.pointer.unwrap();
        assert!(pointer.focus_visible);
        for (pressed, focus, outline) in [
            (true, false, Paint::Inherit),
            (false, true, Paint::Primary),
            (true, true, Paint::Success),
        ] {
            let mut palette = button.style.paint;
            pointer.apply(&mut palette, true, pressed, focus);
            assert_eq!(palette.background, Paint::Warning);
            assert_eq!(palette.color, Paint::Danger);
            assert_eq!(palette.opacity, 1.0);
            assert_eq!(palette.border_color, outline);
        }
        button.disabled = true;
        button.style = Style::root(Tag::Button, true);
        apply_rules(&mut button, button_rules(), 3);
        assert_eq!(button.style.paint.background, Paint::Secondary);
        assert_eq!(button.style.paint.color, Paint::Inherit);
    }
}
