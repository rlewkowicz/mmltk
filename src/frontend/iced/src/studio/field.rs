//! Bound input leaves. Labels, placement and cadence are authored by the site.
//! Widgets keep only an owned edit constructor, never a snapshot of the draft.
use super::{Attrs, control, typography};
use crate::fluent_theme::{Element, Theme};
use crate::generated::SettingsLeafConstraint;
use crate::generated::settings_access::{BoundField, FieldEdit};
use crate::integration_control::{DatasetTextKind, observe_dataset_text};
use crate::view::settings::EditCadence;
use iced::{Length, Pixels};
use std::borrow::Borrow;
use std::ops::RangeInclusive;

const NUMBER_WIDTH: f32 = 112.0;

pub(super) trait Number:
    num_traits::NumAssign
    + num_traits::Bounded
    + PartialOrd
    + std::fmt::Display
    + std::str::FromStr
    + Copy
    + 'static
{
    const STEP: Self;
}

impl Number for i32 {
    const STEP: Self = 1;
}
impl Number for u16 {
    const STEP: Self = 1;
}
impl Number for u32 {
    const STEP: Self = 1;
}
impl Number for u64 {
    const STEP: Self = 1;
}
impl Number for f32 {
    const STEP: Self = 0.01;
}
impl Number for f64 {
    const STEP: Self = 0.0001;
}

fn width<M>(attrs: &Attrs<M>, default: Length) -> Length {
    match attrs.style.width() {
        Length::Fit => default,
        width => width,
    }
}

// A disabled HTML field is visible to inspection but absent from focus and
// input routing. Studio keeps its separate permission to focus a locked draft.
fn editor<'a, M: 'a>(attrs: Attrs<M>, input: impl Into<Element<'a, M>>) -> Element<'a, M> {
    if attrs.disabled && !attrs.style.studio_control {
        crate::view::modal::layer(false, input).into()
    } else {
        input.into()
    }
}

/// Text and number widgets use the same size and typography. Constrained
/// Studio numbers retain the stepper's intrinsic padding and fixed width.
struct EditorStyle {
    width: Length,
    padding: iced::Padding,
    typography: Option<(iced::Font, Pixels)>,
}

impl EditorStyle {
    fn resolve<M>(attrs: &Attrs<M>, constrained: bool) -> Self {
        let style = attrs.style;
        if style.studio_control {
            let (default, padding) = if constrained {
                (
                    Length::Fixed(NUMBER_WIDTH),
                    iced_aw::number_input::DEFAULT_PADDING,
                )
            } else {
                (Length::Fill, style.padding())
            };
            Self {
                width: width(attrs, default),
                padding,
                typography: None,
            }
        } else {
            let field = control::Field::input(style);
            Self {
                width: field.width,
                padding: field.padding,
                typography: Some((field.font, Pixels(field.metrics.line_height))),
            }
        }
    }
}

fn number_widget<'a, T: Number, M: Clone + 'a>(
    attrs: &mut Attrs<M>,
    value: T,
    range: RangeInclusive<T>,
    typed_only: bool,
    constrained: bool,
    change: impl Fn(T) -> M + Clone + 'a,
) -> iced_aw::NumberInput<'a, T, M, Theme> {
    let style = attrs.style;
    let field = EditorStyle::resolve(attrs, constrained);
    let mut input = iced_aw::NumberInput::new(&value, range, change)
        .typed_only(typed_only)
        .width(field.width)
        .padding(field.padding);
    if let Some((font, height)) = field.typography {
        input = input
            .font(font)
            .set_size(style.font_size)
            .line_height(height)
            .align_x(style.alignment())
            .input_style(control::text_style(style, attrs.disabled))
            .style(control::spin_style(attrs.disabled));
    } else {
        input = input.input_style(control::text_style(style, attrs.disabled));
    }
    if let Some(id) = attrs.id.take() {
        input = input.id(id);
    }
    if attrs.disabled {
        input = input.on_input_maybe(None::<fn(T) -> M>);
    }
    input
}

pub(super) fn constrained_input<'a, T: Number, M: Clone + 'a>(
    attrs: Attrs<M>,
    value: T,
    constraint: SettingsLeafConstraint,
    typed_only: bool,
    (min, max): (Option<T>, Option<T>),
    change: impl Fn(T) -> M + Clone + 'a,
) -> Element<'a, M>
where
    f64: num_traits::AsPrimitive<T>,
{
    use num_traits::AsPrimitive;
    let minimum = constraint
        .minimum
        .map_or_else(T::min_value, AsPrimitive::as_);
    let maximum = constraint
        .maximum
        .map_or_else(T::max_value, AsPrimitive::as_);
    // Dynamic sibling bounds narrow the native range in the original type.
    // In particular, never round a large integer through a float.
    let minimum = min.filter(|&n| n > minimum).unwrap_or(minimum);
    let maximum = max.filter(|&n| n < maximum).unwrap_or(maximum);
    let mut attrs = attrs;
    attrs
        .id
        .get_or_insert_with(|| constraint.stable_field_id.to_string());
    let input = number_widget(
        &mut attrs,
        value,
        minimum..=maximum,
        typed_only,
        true,
        change,
    )
    .step(T::STEP)
    .ignore_scroll(true)
    .ignore_buttons(true);
    editor(attrs, input)
}

pub(super) fn number_input<'a, T: Number, M: Clone + 'a>(
    mut attrs: Attrs<M>,
    field: BoundField<'_, T>,
    cadence: EditCadence,
    typed_only: bool,
    bounds: (Option<T>, Option<T>),
    change: fn(EditCadence, Result<FieldEdit, String>) -> M,
) -> Element<'a, M>
where
    f64: num_traits::AsPrimitive<T>,
{
    let edit = field.editor();
    attrs.disabled |= !field.editable;
    constrained_input(
        attrs,
        *field.value(),
        field.constraint,
        typed_only,
        bounds,
        move |value| change(cadence, edit(value)),
    )
}

// The compiled site's input types and label associations select these leaves.
#[cfg_attr(not(test), allow(dead_code))]
pub(super) fn text_input<'a, M: Clone + 'a>(
    mut attrs: Attrs<M>,
    field: BoundField<'_, String>,
    cadence: EditCadence,
    placeholder: &str,
    change: fn(EditCadence, Result<FieldEdit, String>) -> M,
) -> Element<'a, M> {
    let edit = field.editor();
    attrs.id.get_or_insert_with(|| field.id.to_string());
    attrs.disabled |= !field.editable;
    editable_text(
        attrs,
        field.value().as_str(),
        placeholder,
        None,
        None,
        move |value| change(cadence, edit(value)),
    )
}

pub(super) fn editable_text<'a, M: Clone + 'a>(
    mut attrs: Attrs<M>,
    value: &str,
    placeholder: &str,
    submit: Option<M>,
    focus: Option<M>,
    change: impl Fn(String) -> M + 'a,
) -> Element<'a, M> {
    let enabled = !attrs.disabled;
    let mut input = text_widget(&mut attrs, placeholder, value)
        .on_input_maybe(enabled.then_some(change))
        .on_submit_maybe(submit.filter(|_| enabled));
    // An input can take focus even while edits are unavailable.
    if let Some(message) = focus {
        input = input.on_focus(message);
    }
    editor(attrs, input)
}

fn text_widget<'a, M: Clone + 'a>(
    attrs: &mut Attrs<M>,
    placeholder: &str,
    value: &str,
) -> iced::widget::TextInput<'a, M, Theme> {
    let style = attrs.style;
    let field = EditorStyle::resolve(attrs, false);
    let mut input = iced::widget::text_input(placeholder, value)
        .width(field.width)
        .padding(field.padding);
    if let Some((font, height)) = field.typography {
        input = input
            .font(font)
            .size(style.font_size)
            .line_height(height)
            .align_x(style.alignment())
            .style(control::text_style(style, attrs.disabled));
    }
    if style.studio_control {
        input = input.style(control::text_style(style, attrs.disabled));
    }
    if let Some(id) = attrs.id.take() {
        input = input.id(id);
    }
    input
}

/// Calculated facts keep the text input footprint without an editable outline.
pub(super) fn readonly_text<'a, M: Clone + 'a>(mut attrs: Attrs<M>, value: &str) -> Element<'a, M> {
    let studio = attrs.style.studio_control;
    let mut input = text_widget(&mut attrs, "", value);
    if studio {
        input = input.style(|theme, _| {
            let mut style = iced_fluent_theme::text_input::default(
                theme,
                iced::widget::text_input::Status::Active,
            );
            style.border.color = iced::Color::TRANSPARENT;
            style
        });
    }
    input.into()
}

pub(super) fn select<'a, T, L, V, M>(
    attrs: Attrs<M>,
    mut list: iced::widget::PickList<'a, T, L, V, M, Theme>,
    change: impl Fn(T) -> M + 'a,
) -> Element<'a, M>
where
    T: Clone + PartialEq + 'a,
    L: Borrow<[T]> + 'a,
    V: Borrow<T> + 'a,
    M: Clone + 'a,
{
    let style = attrs.style;
    if style.studio_control {
        list = list
            .padding(style.padding())
            .width(width(&attrs, Length::Shrink))
            .style(control::select_style(style, attrs.disabled));
    } else {
        let field = control::Field::new(style, |font, size| {
            let longest = list.max_label_width(|label| typography::advance(label, font, size));
            let allowance = if longest > 0.0 {
                typography::APP_UNIT
            } else {
                0.0
            };
            longest + allowance + control::ARROW
        });
        // nsComboboxControlFrame counts end padding for intrinsic width, then
        // lets the label extend through it to the arrow at the border edge.
        list = list
            .width(field.width)
            .padding(iced::Padding {
                right: style.border(),
                ..field.padding
            })
            .font(field.font)
            .text_size(style.font_size)
            .line_height(Pixels(field.metrics.line_height))
            .shaping(iced::advanced::text::Shaping::Advanced)
            .ellipsis(iced::advanced::text::Ellipsis::None)
            .handle_width(control::ARROW)
            .keyboard_selection(true)
            .style(control::select_style(style, attrs.disabled));
    }
    if let Some(id) = attrs.id {
        list = list.id(id);
    }
    if !attrs.disabled {
        list = list.on_select(change);
    }
    list.into()
}

pub(super) fn checkbox<'a, M: Clone + 'a>(
    attrs: Attrs<M>,
    label: String,
    checked: bool,
    change: impl Fn(bool) -> M + 'a,
) -> Element<'a, M> {
    let style = attrs.style;
    let mut control =
        iced::widget::checkbox(checked).on_toggle_maybe((!attrs.disabled).then_some(change));
    if attrs.focusable {
        control = control.focusable();
    }
    if !style.studio_control {
        if let Some(id) = attrs.id {
            control = control.id(id);
        }
        let marker = control
            .size(style.box_size.unwrap_or(control::INDICATOR))
            .style(control::checkbox_style);
        return control::caption(style, label, marker.into());
    }
    control = control
        .label(label)
        .width(style.width())
        .padding(style.padding())
        .spacing(style.column_gap.unwrap_or(style.gap));
    if let Some(size) = style.box_size {
        control = control.size(size);
    }
    if style.font_size > 0.0 {
        control = control
            .text_size(style.font_size)
            .font(style.font().unwrap_or(iced_fluent_theme::font::REGULAR))
            .line_height(Pixels(super::flow::metrics(style).line_height))
            .shaping(iced::advanced::text::Shaping::Advanced);
    }
    let color = attrs.style.paint.color;
    if color != super::Paint::Inherit {
        control = crate::integration_control::observe_checkbox(
            control,
            attrs.id.as_deref(),
            move |theme, status| {
                let accent = color.color(theme).expect("explicit checkbox color");
                (
                    accent,
                    crate::fluent_theme::checkbox_accent(theme, status, accent),
                )
            },
        );
    }
    let sample = DatasetTextKind::Checkbox.sample(attrs.id.as_deref());
    if let Some(id) = attrs.id {
        control = control.id(id);
    }
    observe_dataset_text(sample, DatasetTextKind::Checkbox, control)
}

pub(super) fn checkbox_input<'a, M: Clone + 'a>(
    mut attrs: Attrs<M>,
    field: BoundField<'_, bool>,
    cadence: EditCadence,
    label: String,
    change: fn(EditCadence, Result<FieldEdit, String>) -> M,
) -> Element<'a, M> {
    let edit = field.editor();
    attrs.id.get_or_insert_with(|| field.id.to_string());
    attrs.disabled |= !field.editable;
    checkbox(attrs, label, *field.value(), move |value| {
        change(cadence, edit(value))
    })
}

pub(super) fn scalar_input<'a, T: Number, M: Clone + 'a>(
    mut attrs: Attrs<M>,
    value: T,
    range: RangeInclusive<T>,
    step: Option<T>,
    typed_only: bool,
    (ignore_scroll, ignore_buttons): (bool, bool),
    submit: Option<M>,
    change: impl Fn(T) -> M + Clone + 'a,
) -> Element<'a, M> {
    let submit = submit.filter(|_| !attrs.disabled);
    let mut input = number_widget(&mut attrs, value, range, typed_only, false, change)
        .ignore_scroll(typed_only || ignore_scroll)
        .ignore_buttons(typed_only || ignore_buttons);
    if let Some(step) = step {
        input = input.step(step);
    }
    if let Some(message) = submit {
        input = input.on_submit(message);
    }
    editor(attrs, input)
}

pub(super) fn range_input<'a, M: Clone + 'a>(
    attrs: Attrs<M>,
    value: f32,
    range: RangeInclusive<f32>,
    step: Option<f32>,
    release: Option<M>,
    change: impl Fn(f32) -> M + 'a,
) -> Element<'a, M> {
    use iced::widget::slider::Keyboard;
    let mut style = attrs.style;
    let keyboard = match (attrs.focusable, style.studio_control) {
        (false, _) => Keyboard::Disabled,
        (true, false) => Keyboard::Focus,
        // The Studio scale pairs the track with a keyboard-editable number
        // field. That field is the pair's one Tab stop.
        (true, true) => Keyboard::Hover,
    };
    let mut slider = iced::widget::slider(range, value, change)
        .keyboard(keyboard)
        .disabled(attrs.disabled);
    if let Some(step) = step {
        slider = slider.step(step);
    }
    if let Some(message) = release {
        slider = slider.on_release(message);
    }
    if style.studio_control {
        slider = slider.width(width(&attrs, Length::Fill));
    }
    if let Some(id) = attrs.id {
        slider = slider.id(id);
    }
    if style.studio_control {
        return slider.into();
    }
    let em = typography::app_px(style.font_size);
    let height = control::THUMB.max(typography::app_px(1.3 * em));
    let padding = style.insets();
    if matches!(style.width, Length::Fit | Length::Shrink) {
        style.width = Length::Fixed(12.0 * em + if style.border_box { padding.x() } else { 0.0 });
    }
    if matches!(style.height, Length::Fit | Length::Shrink) {
        style.height = Length::Fixed(height + if style.border_box { padding.y() } else { 0.0 });
    }
    slider = slider
        .snap_to_step()
        .track_inset(control::THUMB * 0.5)
        .style(control::range_style(attrs.disabled, style.paint.opacity));
    if let Length::Fixed(height) = style.outer_height()
        && padding == iced::Padding::ZERO
        && !style.has_box()
    {
        return slider.height(height).width(style.outer_width()).into();
    }
    iced::widget::container(slider.height(height))
        .width(style.outer_width())
        .center_y(style.outer_height())
        .padding(padding)
        .style(style.container_paint())
        .into()
}

/// Workflow radios retain their press-time acknowledgement for unavailable edits.
pub(crate) fn radio_choice<'a, M: Clone + 'a>(
    id: impl Into<iced::widget::Id>,
    label: &str,
    selected: bool,
    action: Option<M>,
    ignored: M,
) -> iced::widget::Radio<'a, M, crate::fluent_theme::Theme> {
    let enabled = action.is_some();
    iced::widget::radio(label, true, Some(selected), move |_| {
        action.unwrap_or(ignored)
    })
    .id(id)
    .focusable(enabled)
    .style(if enabled {
        iced_fluent_theme::radio::default
    } else {
        iced_fluent_theme::radio::disabled
    })
}

pub(super) fn radio_input<'a, M: Clone + 'a>(
    attrs: Attrs<M>,
    label: &str,
    checked: bool,
    ignored: M,
) -> Element<'a, M> {
    let width = width(&attrs, Length::Shrink);
    let sample = DatasetTextKind::Radio.sample(attrs.id.as_deref());
    let style = attrs.style;
    let disabled = attrs.disabled || attrs.press.is_none();
    let mut radio = radio_choice(
        attrs.id.expect("radio requires an id"),
        if style.studio_control { label } else { "" },
        checked,
        attrs.press.filter(|_| !attrs.disabled),
        ignored,
    );
    if !style.studio_control {
        let size = style.box_size.unwrap_or(control::INDICATOR);
        let marker = radio
            .size(size)
            .spacing(0.0)
            .line_height(Pixels(size))
            .style(control::radio_style(disabled));
        return control::caption(style, label.to_owned(), marker.into());
    }
    radio = radio
        .width(width)
        .spacing(style.column_gap.unwrap_or(style.gap));
    if style.font_size > 0.0 {
        radio = radio
            .text_size(style.font_size)
            .font(style.font().unwrap_or(iced_fluent_theme::font::REGULAR))
            .line_height(Pixels(super::flow::metrics(style).line_height))
            .shaping(iced::advanced::text::Shaping::Advanced);
    }
    observe_dataset_text(sample, DatasetTextKind::Radio, radio)
}

#[cfg(test)]
mod tests {
    use super::super::style::{Style, Tag};
    use super::*;
    use crate::generated::settings_access::{
        TrainDraft, field_workflows::field_train::field_request,
    };
    use iced::keyboard::{
        self,
        key::{Code, Named, Physical},
    };

    #[derive(Clone, Debug)]
    struct Change(EditCadence, Result<FieldEdit, String>);

    fn product<M>(tag: Tag) -> Attrs<'static, M> {
        Attrs {
            style: Style::initial(tag, &Style::default(), true),
            ..Default::default()
        }
    }

    fn key(name: impl Into<keyboard::Key>, code: Code) -> iced::Event {
        let key = name.into();
        iced::Event::Keyboard(keyboard::Event::KeyPressed {
            modified_key: key.clone(),
            key,
            physical_key: Physical::Code(code),
            location: keyboard::Location::Standard,
            modifiers: keyboard::Modifiers::default(),
            text: None,
            repeat: false,
        })
    }

    #[test]
    fn wrapped_label_reports_one_rendered_value_and_copies_original_source() {
        use super::super::{element, flow};
        use crate::gui_inspector::Snapshot;
        use iced::advanced::{Layout, Shell, layout, mouse, widget::Tree};
        use iced::{Event, Point, Rectangle, Size};
        let renderer = crate::view::shared::transition::tests::renderer();
        let source = "\n  Root \t  café\n ";
        let view = || {
            let style = Style::initial(Tag::Span, &Style::default(), false);
            let label = element::span(
                Attrs::<()> {
                    style,
                    ..Default::default()
                },
                source.into(),
            );
            let item = flow::Item::text(style, source.into(), label);
            element::div(Attrs::default(), vec![item])
        };
        let size = Size::new(52.0, 90.0);
        let snapshot = Snapshot::inspect(view(), &renderer, size);
        assert_eq!(snapshot.texts().collect::<Vec<_>>(), ["Root café"]);

        let mut label = view();
        let mut tree = Tree::new(&label);
        tree.diff(&mut label);
        let node = label.as_widget_mut().layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(Size::ZERO, size),
        );
        assert_eq!(node.size().height, 38.0);
        let mut messages = Vec::new();
        let mut shell = Shell::new(
            &iced::window::Headless,
            iced_runtime::core::shell::Waker::new(|| {}),
            &mut messages,
        );
        let command = |name: &str, code| {
            let mut event = key(keyboard::Key::Character(name.into()), code);
            if let Event::Keyboard(keyboard::Event::KeyPressed { modifiers, .. }) = &mut event {
                *modifiers = keyboard::Modifiers::CTRL;
            }
            event
        };
        for event in [
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            command("a", Code::KeyA),
            command("c", Code::KeyC),
        ] {
            label.as_widget_mut().update(
                &mut tree,
                &event,
                Layout::new(&node),
                mouse::Cursor::Available(Point::new(3.0, 8.0)),
                &renderer,
                &mut shell,
                &Rectangle::with_size(size),
            );
        }
        let copied = shell.clipboard_mut().write.take().expect("copy");
        assert_eq!(
            copied.content,
            iced::clipboard::Content::Text(source.into())
        );
    }

    #[test]
    fn ordinary_controls_retain_a_single_tab_stop_and_block_disabled_input() {
        use crate::view::shared::transition::tests::{InputHarness, pointer_event, renderer};
        use iced::advanced::{
            mouse,
            widget::{Operation, operation},
        };
        let renderer = renderer();
        let point = iced::Point::new(7.0, 7.0);
        let cursor = mouse::Cursor::Available(point);
        let attrs = |tag| Attrs {
            disabled: true,
            style: Style::initial(tag, &Style::default(), false),
            ..Default::default()
        };
        let count = |input: &mut InputHarness<'_>| {
            let mut op = operation::focusable::count();
            input.operate(&mut operation::black_box(&mut op));
            let operation::Outcome::Some(result) = op.finish() else {
                panic!("missing focus count")
            };
            result.total
        };
        let options = || {
            iced::widget::pick_list(Some(0), vec![0, 1, 2], |i: &i32| {
                ["One", "Two", "Three"][*i as usize].to_owned()
            })
        };
        let inactive = [
            editable_text(
                attrs(Tag::TextInput),
                "A",
                "",
                Some(true),
                Some(true),
                |_| true,
            ),
            scalar_input(
                attrs(Tag::Number),
                2,
                1..=3,
                None,
                false,
                (false, false),
                Some(true),
                |_| true,
            ),
            select(attrs(Tag::Select), options(), |_| true),
        ];
        for widget in inactive {
            let mut input = InputHarness::new(widget, &renderer);
            assert_eq!(count(&mut input), 0);
            assert!(
                input
                    .send(pointer_event(true, false, point), cursor)
                    .is_empty()
            );
            assert!(
                input
                    .send(key(Named::Enter, Code::Enter), cursor)
                    .is_empty()
            );
            assert!(!input.has_overlay());
        }
        let track = range_input(product(Tag::Range), 0.0, 0.0..=1.0, None, None, |_| true);
        let mut input = InputHarness::new(track, &renderer);
        assert_eq!(count(&mut input), 0);
        assert_eq!(
            input.send(key(Named::ArrowUp, Code::ArrowUp), cursor),
            [true]
        );

        let mut enabled = attrs(Tag::Select);
        enabled.disabled = false;
        let mut input =
            InputHarness::new(select(enabled, options(), |index| index == 1), &renderer);
        assert_eq!(count(&mut input), 1);
        let mut tab = operation::focusable::focus_next();
        input.operate(&mut tab);
        let operation::Outcome::Chain(mut action) = tab.finish() else {
            panic!("missing Tab action")
        };
        input.operate(action.as_mut());
        let outside = mouse::Cursor::Unavailable;
        assert_eq!(
            input.send(key(Named::ArrowDown, Code::ArrowDown), outside),
            [true]
        );
        assert_eq!(input.send(key(Named::End, Code::End), outside), [false]);
        assert_eq!(
            input.send(
                key(keyboard::Key::Character("t".into()), Code::KeyT),
                outside
            ),
            [true]
        );
        assert_eq!(
            input.send(
                key(keyboard::Key::Character("h".into()), Code::KeyH),
                outside
            ),
            [false]
        );
    }

    #[test]
    fn default_and_authored_form_controls_size_their_own_edges() {
        use iced::Size;
        use iced::advanced::{layout::Limits, widget::Tree};
        typography::load_test_fonts();
        let renderer = crate::view::shared::transition::tests::renderer();
        let layout = |mut widget: Element<'_, bool>| {
            let mut tree = Tree::empty();
            tree.diff(&mut widget);
            widget
                .as_widget_mut()
                .layout(&mut tree, &renderer, &Limits::NONE)
        };
        for styled in [false, true] {
            let attrs = |tag| {
                let mut style = Style::initial(tag, &Style::default(), false);
                if styled {
                    style.width = Length::Fixed(176.0);
                    style.padding = [4.0, 6.0, 4.0, 6.0];
                }
                Attrs {
                    style,
                    ..Attrs::default()
                }
            };
            let text = layout(editable_text(
                attrs(Tag::TextInput),
                "",
                "Label",
                None,
                None,
                |_| true,
            ));
            let number = layout(scalar_input(
                attrs(Tag::Number),
                5,
                0..=10,
                None,
                true,
                (false, false),
                None,
                |_| true,
            ));
            let options =
                iced::widget::pick_list(None::<String>, Vec::<String>::new(), Clone::clone)
                    .placeholder("Choose a profile");
            let picker = layout(select(attrs(Tag::Select), options, |_| true));
            let range = layout(range_input(
                attrs(Tag::Range),
                0.0,
                0.0..=100.0,
                None,
                None,
                |_| true,
            ));
            let area = if styled {
                Size::new(176.0, 28.0)
            } else {
                Size::new(160.0, 20.0)
            };
            assert_eq!(range.size(), area);
            let (input_width, picker_width, height, baseline) = if styled {
                (192.0, 176.0, 29.0, 19.0)
            } else {
                (190.66667, 137.95, 23.0, 16.0)
            };
            for (node, tag, expected) in [
                (text, Tag::TextInput, input_width),
                (number, Tag::Number, input_width),
                (picker, Tag::Select, picker_width),
            ] {
                assert!(
                    (node.size().width - expected).abs() < typography::APP_UNIT * 0.5,
                    "{tag:?} {node:?}"
                );
                assert_eq!(node.size().height, height);
                assert_eq!(control::baseline(attrs(tag).style, height), baseline);
            }
        }
        let mut style = Style::initial(Tag::Checkbox, &Style::default(), false);
        let toggle = |style| {
            layout(checkbox(
                Attrs {
                    style,
                    ..Attrs::default()
                },
                "one two".into(),
                false,
                |value| value,
            ))
        };
        let natural = toggle(style);
        assert_eq!(natural.size().height, 20.0);
        let marker = natural.children()[0].bounds();
        assert_eq!(
            (marker.x, marker.y, marker.size()),
            (4.0, 3.0, Size::new(14.0, 14.0))
        );
        let one = typography::advance("one", typography::SERIF, typography::DEFAULT_SIZE);
        style.width = Length::Fixed(21.0 + one);
        let wrapped = toggle(style);
        assert_eq!(wrapped.children()[1].bounds().x, 21.0);
        assert_eq!(wrapped.children()[2].bounds().x, 0.0);
        assert_eq!(wrapped.size().height, 39.0);
    }

    #[test]
    fn focused_range_uses_minimum_based_steps_and_respects_disabled_state() {
        use crate::view::shared::transition::tests::{InputHarness, pointer_event, renderer};
        use iced::advanced::{mouse, widget::operation::focusable};
        use std::{cell::Cell, rc::Rc};

        let renderer = renderer();
        let last = Rc::new(Cell::new(0.0));
        let range = |disabled| {
            let value = Rc::clone(&last);
            range_input(
                Attrs {
                    id: Some("scale".to_owned()),
                    disabled,
                    style: Style::initial(Tag::Range, &Style::default(), false),
                    ..Default::default()
                },
                27.0,
                1.0..=102.0,
                Some(4.0),
                Some(false),
                move |updated| {
                    value.set(updated);
                    true
                },
            )
        };
        let mut input = InputHarness::new(range(false), &renderer);
        let point = iced::Point::new(10.0, 10.0);
        let hover = mouse::Cursor::Available(point);
        assert!(
            input
                .send(key(Named::ArrowUp, Code::ArrowUp), hover)
                .is_empty()
        );
        input.operate(&mut focusable::focus("scale".into()));
        for (name, code, expected) in [
            (Named::ArrowRight, Code::ArrowRight, 33.0),
            (Named::PageUp, Code::PageUp, 45.0),
            (Named::Home, Code::Home, 1.0),
            (Named::End, Code::End, 101.0),
            (Named::ArrowDown, Code::ArrowDown, 97.0),
        ] {
            assert_eq!(
                input.send(key(name, code), mouse::Cursor::Unavailable),
                [true, false]
            );
            assert_eq!(last.get(), expected);
        }
        assert_eq!(input.send(pointer_event(true, false, point), hover), [true]);
        assert_eq!(last.get(), 1.0);
        assert_eq!(
            input.send(pointer_event(false, false, point), hover),
            [false]
        );
        input.replace(range(true));
        input.operate(&mut focusable::focus("scale".into()));
        assert!(input.send(key(Named::End, Code::End), hover).is_empty());
        assert!(
            input
                .send(pointer_event(true, false, point), hover)
                .is_empty()
        );
    }

    #[test]
    fn marker_and_caption_share_native_activation_and_ignore_wrapped_gaps() {
        use crate::view::shared::transition::tests::{InputHarness, pointer_event, renderer};
        use iced::{Point, advanced::mouse};
        typography::load_test_fonts();
        let renderer = renderer();
        let marker = Point::new(8.0, 8.0);
        let caption = Point::new(25.0, 8.0);
        let gap = Point::new(75.0, 8.0);
        for tag in [Tag::Checkbox, Tag::Radio] {
            for disabled in [false, true] {
                let mut style = Style::initial(tag, &Style::default(), false);
                style.width = Length::Fixed(80.0);
                let attrs = Attrs {
                    style,
                    id: Some("choice".into()),
                    press: Some(true),
                    disabled,
                    ..Default::default()
                };
                let widget = if tag == Tag::Checkbox {
                    checkbox(attrs, "one longer".to_owned(), false, |value| value)
                } else {
                    radio_input(attrs, "one longer", false, false)
                };
                let mut input = InputHarness::new(widget, &renderer);
                for point in [marker, caption, gap] {
                    let cursor = mouse::Cursor::Available(point);
                    let pressed = input.send(pointer_event(true, false, point), cursor);
                    let released = input.send(pointer_event(false, false, point), cursor);
                    if point == gap || (disabled && tag == Tag::Checkbox) {
                        assert!(pressed.is_empty() && released.is_empty());
                    } else if tag == Tag::Checkbox {
                        assert!(pressed.is_empty());
                        assert_eq!(released, [true]);
                    } else {
                        assert_eq!(pressed, [!disabled]);
                        assert!(released.is_empty());
                    }
                }
                if !disabled && tag == Tag::Checkbox {
                    let start = mouse::Cursor::Available(caption);
                    assert!(
                        input
                            .send(pointer_event(true, false, caption), start)
                            .is_empty()
                    );
                    let position = Point::new(40.0, 28.0);
                    let end = mouse::Cursor::Available(position);
                    let motion = iced::Event::Mouse(mouse::Event::CursorMoved { position });
                    assert!(input.send(motion, end).is_empty());
                    assert!(
                        input
                            .send(pointer_event(false, false, position), end)
                            .is_empty()
                    );
                }
            }
        }
    }

    #[test]
    fn standalone_controls_keep_value_type_and_width_without_borrowing_the_input() {
        fn controls() -> Vec<Element<'static, String>> {
            let value = String::from("Selected");
            let attrs = || {
                let mut attrs = Attrs::default();
                attrs.style.width = Length::Fixed(86.0);
                attrs
            };
            vec![
                editable_text(
                    attrs(),
                    &value,
                    "Location",
                    Some(String::from("Go")),
                    Some(String::from("Focus")),
                    |text| text,
                ),
                readonly_text(attrs(), &value),
                radio_input(
                    Attrs {
                        id: Some("choice".into()),
                        ..attrs()
                    },
                    &value,
                    true,
                    String::from("Ignored"),
                ),
                scalar_input(
                    attrs(),
                    100.0_f32,
                    48.0..=175.0,
                    None,
                    true,
                    (false, false),
                    None,
                    |v| v.to_string(),
                ),
                range_input(
                    attrs(),
                    1.0,
                    0.48..=1.75,
                    Some(0.01),
                    Some(String::from("Release")),
                    |v| v.to_string(),
                ),
            ]
        }
        for mut control in controls() {
            let mut tree = iced::advanced::widget::Tree::empty();
            tree.diff(control.as_widget_mut());
            assert_eq!(control.as_widget().size().width, Length::Fixed(86.0));
        }
    }

    #[test]
    fn text_focus_is_independent_of_edit_permission() {
        use crate::view::shared::transition::tests::{InputHarness, pointer_event, renderer};
        use iced::advanced::mouse;
        use iced_runtime::core::input_method;

        let renderer = renderer();
        let point = iced::Point::new(5.0, 5.0);
        let cursor = mouse::Cursor::Available(point);
        for touch in [false, true] {
            for disabled in [false, true] {
                let text = editable_text(
                    Attrs {
                        disabled,
                        ..product(Tag::TextInput)
                    },
                    "directory",
                    "Output",
                    None,
                    Some(true),
                    |_| false,
                );
                let mut input = InputHarness::new(text, &renderer);
                assert_eq!(
                    input.send(pointer_event(true, touch, point), cursor),
                    [true]
                );
                assert!(
                    input
                        .send(pointer_event(false, touch, point), cursor)
                        .is_empty()
                );
                let commit = iced::Event::InputMethod(input_method::Event::Commit("x".into()));
                let edits = input.send(commit, cursor);
                if disabled {
                    assert!(edits.is_empty());
                } else {
                    assert_eq!(edits, [false]);
                }
            }
        }
    }

    #[test]
    fn projected_epoch_input_reads_the_draft_and_retains_only_the_owned_edit() {
        let (mut input, edit) = {
            let model = crate::view_model::test_support::bootstrapped();
            let state = &model.settings_snapshot.as_ref().unwrap().settingsstate;
            let draft = TrainDraft::new(state, true, 42);
            let epochs = draft.bind(field_request::field_epochs::FIELD);
            assert_eq!(*epochs.value(), state.workflows.train.request.epochs);
            assert_eq!(epochs.id, epochs.constraint.stable_field_id);
            let input = number_input(
                product(Tag::Number),
                epochs,
                EditCadence::Debounced,
                false,
                (None, None),
                Change,
            );
            (input, epochs.editor())
        };
        let mut tree = iced::advanced::widget::Tree::empty();
        tree.diff(input.as_widget_mut());
        assert_eq!(input.as_widget().size().width, Length::Fixed(NUMBER_WIDTH));
        assert!(edit(0).is_err());
        let change = Change(EditCadence::Debounced, edit(1));
        assert_eq!(change.0, EditCadence::Debounced);
        assert!(change.1.is_ok());
    }

    #[test]
    fn projected_bound_controls_keep_cadence_and_do_not_accept_locked_edits() {
        let model = crate::view_model::test_support::bootstrapped();
        let state = &model.settings_snapshot.as_ref().unwrap().settingsstate;
        let draft = TrainDraft::new(state, false, 42);
        let enabled = draft.bind(field_request::field_gpu_augmentation::field_enabled::FIELD);
        assert!(!enabled.editable);
        let _toggle = checkbox_input(
            Attrs::default(),
            enabled,
            EditCadence::Immediate,
            "Enabled".into(),
            Change,
        );
        let batch = draft.bind(field_request::field_batch_size::FIELD);
        assert!(batch.edit((1_u64 << 53) + 1).is_err());
        let mut attrs = Attrs::default();
        attrs.style.width = Length::Fixed(140.0);
        let input = number_input(
            attrs,
            batch,
            EditCadence::Immediate,
            false,
            (None, None),
            Change,
        );
        assert_eq!(input.as_widget().size().width, Length::Fixed(140.0));
        let output = draft.bind(field_request::field_train_compiled_path::FIELD);
        let input = text_input(
            product(Tag::TextInput),
            output,
            EditCadence::Debounced,
            "",
            Change,
        );
        assert_eq!(input.as_widget().size().width, Length::Fill);
        let _caption =
            super::super::label::view(Attrs::<()>::default(), "Epochs".into(), "epochs".into());
    }
}
