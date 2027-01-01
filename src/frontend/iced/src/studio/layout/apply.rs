//! The static compiler lowers checked declarations to direct writes. The
//! same typed declarations from runtime sheets are applied here before the
//! element constructs its measurement, input and paint closures.
use super::{Attrs, Node, Style, Tag, active, reader};
use crate::studio::style::{Paint, Palette};
use iced::Length;
use reader::sheet::State;
use reader::{
    RuleSet,
    values::{Change, FlexBasis, Overflow, PaintChange, Size},
};

/// Translate Studio overflow choices into their corresponding layout engine policies.
fn overflow(value: Overflow) -> taffy::Overflow {
    match value {
        Overflow::Scroll => taffy::Overflow::Scroll,
        Overflow::Visible => taffy::Overflow::Visible,
        Overflow::Hidden => taffy::Overflow::Hidden,
        Overflow::Clip => taffy::Overflow::Clip,
    }
}

/// Resolve a size to an Iced length and a separate parent-relative fraction.
fn axis(size: Size) -> (Length, f32) {
    let length = match size {
        Size::Fill => Length::Fill,
        Size::Shrink => Length::Shrink,
        Size::Fixed(n) => Length::Fixed(n),
        Size::Portion(n) => Length::FillPortion(n),
        Size::Ratio(0.) => Length::Fixed(0.),
        Size::Ratio(_) => Length::Fill,
    };
    (length, size.fraction())
}

/// Apply paint changes while preserving explicit data-driven foreground and background colors.
fn paint(p: &mut Palette, change: PaintChange) {
    match change {
        PaintChange::Color(v) if !matches!(p.color, Paint::Color(_)) => p.color = v,
        PaintChange::Background(v) if !matches!(p.background, Paint::Color(_)) => p.background = v,
        PaintChange::Color(_) | PaintChange::Background(_) => {}
        PaintChange::BorderColor(v) => p.border_color = v,
        PaintChange::Opacity(v) => p.opacity = v,
    }
}

/// Apply a typed style change to its corresponding layout or presentation fields.
fn set(s: &mut Style, change: Change) {
    use Change::*;
    match change {
        Display(v) => s.display = v,
        BorderBox(v) => s.border_box = v,
        Horizontal(v) => s.horizontal = v,
        Wrap(v) => s.wrap = v,
        Grow(v) => s.grow = v,
        Shrink(v) => s.shrink = v,
        Basis(FlexBasis::Fit) => s.basis = Length::Fit,
        Basis(FlexBasis::Fixed(v)) => s.basis = Length::Fixed(v),
        Align {
            center,
            end,
            stretch,
            baseline,
        } => {
            s.align_center = center;
            s.align_end = end;
            s.stretch = stretch;
            s.baseline = baseline;
        }
        Justify {
            center,
            end,
            between,
        } => {
            s.justify_center = center;
            s.justify_end = end;
            s.space_between = between;
        }
        TextAlign { center, end } => {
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
        Gap {
            gap,
            row_gap,
            column_gap,
        } => {
            (s.gap, s.row_gap, s.column_gap) = (gap, row_gap, column_gap);
        }
        RowGap(v) => s.row_gap = Some(v),
        ColumnGap(v) => s.column_gap = Some(v),
        ScrollWidth(v) => s.scrollbar_width = Some(v),
        ScrollSpacing(v) => s.scrollbar_spacing = Some(v),
        OverflowX(v) => s.overflow_x = overflow(v),
        OverflowY(v) => s.overflow_y = overflow(v),
        Columns {
            count,
            minimum,
            breakpoint,
        } => {
            s.columns = count;
            s.auto_fill = minimum;
            s.breakpoint = breakpoint;
        }
        EqualRows(v) => s.equal_rows = v,
        Stack { relative, absolute } => {
            s.stack = relative;
            s.absolute = absolute;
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

/// Apply inherited changes along the path from the active region to a named slot.
pub(in crate::studio) fn inherited(mut parent: Style, region: usize, slot: usize) -> Style {
    for &change in &active().inherited[region][slot] {
        set(&mut parent, change);
    }
    parent
}

/// Initialize the tag from its parent and apply the node's ordered changes.
pub(super) fn style(node: &Node, parent: Style, tag: Tag) -> Style {
    let mut style = Style::initial(tag, &parent, false);
    for &change in &node.changes {
        set(&mut style, change)
    }
    style
}

/// Draw-time pointer styling with retained state selectors and base paint.
#[derive(Clone, Copy)]
pub(in crate::studio) struct Pointer {
    /// Static conditional writes for the matched style.
    rules: &'static RuleSet,
    /// Non-pointer state bits captured during view construction.
    mask: u64,
    /// Whether focus-visible styling needs to be evaluated.
    pub(in crate::studio) focus_visible: bool,
    /// Navigation state retained for interactive styling.
    pub(in crate::studio) navigation: bool,
    /// Resting background used to preserve built-in hover feedback.
    resting: Paint,
}

impl Pointer {
    /// Evaluate applicable draw rules with current hover, press and focus state.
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

/// Protect disabled, selected, invalid and busy cues while allowing independent focus rules.
/// Generic style rules preserve these states even when a matching state selector customizes them.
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

/// Apply the indexed style from the current layout using the supplied state flags.
pub(in crate::studio) fn apply<M>(a: &mut Attrs<'_, M>, index: usize, mask: u64) {
    apply_rules(a, &active().styles[index], mask)
}

/// Merge element flags with the state mask and separate immediate writes from pointer paint.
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

    fn button_layout() -> &'static reader::Choice<()> {
        static CATALOG: OnceLock<reader::Catalog<()>> = OnceLock::new();
        let catalog = CATALOG.get_or_init(|| {
            let button = reader::Target {
                tag: "button",
                input: None,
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
                ("layouts/row.studio.html", r#"<template name="row"><div class="frame"><slot name="control"/></div></template>"#),
                ("layouts/test.scss", r#"
                    .frame {
                        display: flex; align-items: baseline; justify-content: space-between;
                        row-gap: 7px; column-gap: 11px; gap: 3px 3px;
                        width: 37.5%; height: 0%; flex: 1 0 auto;
                        text-align: end; font-size: 13px;
                    }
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
        &catalog.choices[0]
    }

    #[test]
    fn layout_shorthands_reset_overrides_and_slots_inherit_only_text() {
        let layout = button_layout();
        let parent = Style::root(Tag::Div, false);
        let frame = style(&layout.templates[0], parent, Tag::Div);
        assert_eq!(
            (frame.gap, frame.row_gap, frame.column_gap),
            (3., None, None)
        );
        assert!(frame.baseline && frame.space_between);
        assert_eq!(frame.basis, Length::Fit);
        assert_eq!((frame.width, frame.width_fraction), (Length::Fill, 0.375));
        assert_eq!(
            (frame.height, frame.height_fraction),
            (Length::Fixed(0.), 0.)
        );
        let mut slot = parent;
        for &change in &layout.inherited[0][0] {
            set(&mut slot, change);
        }
        assert!(slot.text_end && !slot.text_center);
        assert_eq!(slot.font_size, 13.);
        assert_eq!(slot.gap, parent.gap);
        assert_eq!(slot.width_fraction, parent.width_fraction);
    }

    #[test]
    fn layout_pointer_rules_respect_data_and_status_paint() {
        let rules = &button_layout().styles[0];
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
        apply_rules(&mut button, &button_layout().styles[0], 3);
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
        apply_rules(&mut button, &button_layout().styles[0], 3);
        assert_eq!(button.style.paint.background, Paint::Secondary);
        assert_eq!(button.style.paint.color, Paint::Inherit);
    }
}
