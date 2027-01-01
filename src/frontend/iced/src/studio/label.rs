//! Label gestures belong to live elements, independent of the control's
//! inspection ID and the order of the two elements in the widget tree.
use super::{Attrs, element};
use crate::decoration::{Decoration, Input};
use crate::fluent_theme::Element;
use iced::advanced::widget::{Activation, Id};
use iced::advanced::{Shell, mouse, text, widget};
use iced::{Event, Point, keyboard, touch, window};
use std::panic::Location;

#[cfg_attr(not(test), allow(dead_code))] // Sites may omit associated labels.
/// Associate a styled text fragment with a control at the current call site.
#[track_caller]
pub(super) fn view<'a, M: 'a>(
    attrs: Attrs<M>,
    text: text::Fragment<'a>,
    association: String,
) -> Element<'a, M> {
    Caption {
        target: association.into(),
        site: Location::caller(),
    }
    .wrap(element::span(attrs, text))
}

#[cfg_attr(not(test), allow(dead_code))] // Sites may omit associated labels.
/// Wrap a control so it can accept activation from its associated caption.
#[track_caller]
pub(super) fn target<'a, M: 'a>(
    element: Element<'a, M>,
    association: String,
    disabled: bool,
) -> Element<'a, M> {
    Control {
        id: association.into(),
        site: Location::caller(),
        disabled,
    }
    .wrap(element)
}

/// Static call location used to distinguish otherwise identical bindings.
type Site = &'static Location<'static>;

/// Text decoration translating eligible label gestures into associated control activation.
struct Caption {
    /// Identity of the control to receive the gesture.
    target: Id,
    /// Creation location retained to invalidate presses after remounting.
    site: Site,
}

/// In-progress label activation bound to one control and input source.
struct Press {
    /// Caption call site at the start of the press.
    site: Site,
    /// Control identity captured when the gesture began.
    target: Id,
    /// Unique ID pairing the press with its eventual release.
    token: Id,
    /// Touch finger owning the gesture, absent for a mouse press.
    finger: Option<touch::Finger>,
    /// Initial pointer position used to distinguish clicks from drags.
    start: Point,
}

impl Press {
    /// Treat movement exceeding two logical pixels on either axis as a drag.
    fn dragged(&self, point: Point) -> bool {
        // HTMLLabelElement uses two pixels on either axis.
        (point.x - self.start.x).abs() > 2.0 || (point.y - self.start.y).abs() > 2.0
    }
}

/// Modifier, click history and outstanding press retained for a caption.
#[derive(Default)]
struct Gesture {
    /// Current modifier state used to reject modified activation.
    modifiers: keyboard::Modifiers,
    /// Previous click used to distinguish repeated clicks.
    click: Option<mouse::Click>,
    /// Active caption press awaiting a matching release.
    press: Option<Press>,
}

/// Hit-test the visible shaped text leaf through its single-child wrappers. Only text and label
/// wrappers participate in the walk.
fn fragment(input: &Input<'_>) -> Option<Point> {
    /// Renderer paragraph type used to inspect the actual text geometry.
    type Paragraph = <iced::Renderer as text::Renderer>::Paragraph;
    if !input.cursor.is_over(*input.viewport) {
        return None;
    }
    let mut tree = input.child;
    while let [child] = tree.children.as_slice() {
        tree = child;
    }
    let widget::tree::State::Some(state) = &tree.state else {
        return None;
    };
    let text = state.downcast_ref::<widget::text::State<Paragraph>>()?;
    input
        .cursor
        .position()
        .filter(|_| text.hit(input.bounds, input.cursor))
}

impl Decoration for Caption {
    /// Retain gesture history across updates of the same caption.
    type State = Gesture;

    /// Discard click history and a pending press if the caption changes site or target.
    fn reconcile(&self, state: &mut Gesture) {
        if state
            .press
            .as_ref()
            .is_some_and(|p| p.site != self.site || p.target != self.target)
        {
            state.press = None;
            state.click = None;
        }
    }

    /// Track unmodified press and release gestures and cancel on drag or lost focus.
    fn input<'e, M>(
        &self,
        state: &mut Gesture,
        input: Input<'_>,
        event: &'e Event,
        shell: &mut Shell<'_, M>,
    ) -> Option<&'e Event> {
        match event {
            Event::Window(window::Event::Unfocused) => *state = Gesture::default(),
            Event::Keyboard(keyboard::Event::ModifiersChanged(modifiers)) => {
                state.modifiers = *modifiers;
                if !modifiers.is_empty() {
                    state.press = None;
                }
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerPressed { .. }) => {
                state.press = None;
                if !shell.is_event_captured()
                    && state.modifiers.is_empty()
                    && let Some(start) = fragment(&input)
                {
                    let token = Id::unique();
                    let finger = match event {
                        Event::Touch(touch::Event::FingerPressed { id, .. }) => Some(*id),
                        _ => None,
                    };
                    shell.request_activation(Activation::Press {
                        target: self.target.clone(),
                        token: token.clone(),
                    });
                    state.press = Some(Press {
                        site: self.site,
                        target: self.target.clone(),
                        token,
                        finger,
                        start,
                    });
                }
            }
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerLifted { .. }) => {
                let finger = match event {
                    Event::Touch(touch::Event::FingerLifted { id, .. }) => Some(*id),
                    _ => None,
                };
                if let Some(press) = state.press.take()
                    && press.finger == finger
                    && !shell.is_event_captured()
                    && let Some(end) = fragment(&input)
                    && !press.dragged(end)
                {
                    let click = mouse::Click::new(end, mouse::Button::Left, state.click);
                    state.click = Some(click);
                    shell.request_activation(Activation::Release {
                        target: press.target,
                        token: press.token,
                        focus: click.kind() == mouse::click::Kind::Single,
                    });
                }
            }
            Event::Mouse(mouse::Event::CursorMoved { .. })
            | Event::Touch(touch::Event::FingerMoved { .. }) => {
                if state.press.as_ref().is_some_and(|press| {
                    input
                        .cursor
                        .position()
                        .is_none_or(|position| press.dragged(position))
                }) {
                    state.press = None;
                }
            }
            Event::Mouse(mouse::Event::CursorLeft)
            | Event::Touch(touch::Event::FingerLost { .. }) => state.press = None,
            _ => {}
        }
        Some(event)
    }
}

/// Decoration validating activation messages on behalf of the labeled widget.
struct Control {
    /// Association ID matched by incoming label gestures.
    id: Id,
    /// Control creation location used to detect replacement.
    site: Site,
    /// Whether activation must be refused.
    disabled: bool,
}

/// Activation claim awaiting a release from the same label gesture.
struct Armed {
    /// Control ID that accepted the press.
    id: Id,
    /// Call site at which the control was armed.
    site: Site,
    /// Underlying widget type at the time of the press.
    tag: widget::tree::Tag,
    /// Press identity required on the corresponding release.
    token: Id,
}

impl Decoration for Control {
    /// Optional active press retained by the target decoration.
    type State = Option<Armed>;

    /// Disarm a disabled control or one whose identity or creation site has changed.
    fn reconcile(&self, state: &mut Option<Armed>) {
        if self.disabled
            || state
                .as_ref()
                .is_some_and(|a| a.id != self.id || a.site != self.site)
        {
            *state = None;
        }
    }

    /// Forward direct activation only to a visible enabled target with a matching token and widget
    /// type.
    fn input<'e, M>(
        &self,
        state: &mut Option<Armed>,
        input: Input<'_>,
        event: &'e Event,
        shell: &mut Shell<'_, M>,
    ) -> Option<&'e Event> {
        let Event::Activation(activation) = event else {
            if matches!(
                event,
                Event::Window(window::Event::Unfocused)
                    | Event::Touch(touch::Event::FingerLost { .. })
            ) {
                *state = None;
            }
            return Some(event);
        };
        let armed = state.take();
        if shell.is_event_captured()
            || self.disabled
            || input.bounds.intersection(input.viewport).is_none()
        {
            return None;
        }
        match activation {
            Activation::Press { target, token } if *target == self.id => {
                *state = Some(Armed {
                    id: target.clone(),
                    site: self.site,
                    tag: input.child.tag,
                    token: token.clone(),
                });
                shell.capture_event();
                None
            }
            Activation::Release {
                target,
                token,
                focus,
            } if *target == self.id
                && armed.is_some_and(|a| a.token == *token && a.tag == input.child.tag) =>
            {
                /// Direct activation requesting keyboard focus on the target.
                const FOCUS: Event = Event::Activation(Activation::Direct { focus: true });
                /// Direct activation leaving focus unchanged.
                const CLICK: Event = Event::Activation(Activation::Direct { focus: false });
                Some(if *focus { &FOCUS } else { &CLICK })
            }
            _ => None,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::studio::field;
    use crate::test_support::widgets::{InputHarness, pointer_event, renderer};
    use crate::view::modal;
    use iced::advanced::widget::{Operation, operation};
    use iced::widget::{column, container};

    type Item = Element<'static, bool>;

    fn label() -> Item {
        let mut attrs = Attrs::default();
        attrs.style.width = iced::Length::Fill;
        view(attrs, "Choose".into(), "row.2".into()).map(|value| value)
    }

    fn checkbox(association: &str, disabled: bool) -> Item {
        let control = iced::widget::checkbox(false)
            .id("chosen")
            .focusable()
            .on_toggle(|value| value);
        target(control.into(), association.into(), disabled)
    }

    fn invoke(input: &mut InputHarness<'_>, pressed: bool, touch: bool, point: Point) -> Vec<bool> {
        input.send(
            pointer_event(pressed, touch, point),
            mouse::Cursor::Available(point),
        )
    }

    fn read<T>(input: &mut InputHarness<'_>, mut op: impl Operation<T>) -> T {
        input.operate(&mut operation::black_box(&mut op));
        let operation::Outcome::Some(value) = op.finish() else {
            panic!("missing observation")
        };
        value
    }

    #[test]
    fn mapped_label_activates_one_control_in_either_order_and_adds_no_tab_stop() {
        let renderer = renderer();
        for first in [true, false] {
            for touch in [true, false] {
                let other = target(
                    iced::widget::checkbox(false)
                        .focusable()
                        .on_toggle(|_| false)
                        .into(),
                    "row.1".into(),
                    false,
                );
                let control = container(checkbox("row.2", false)).height(48);
                let root: Item = if first {
                    column![label(), control, other].into()
                } else {
                    column![control, label(), other].into()
                };
                let mut input = InputHarness::new(root, &renderer);
                let point = Point::new(5.0, if first { 8.0 } else { 56.0 });
                assert!(invoke(&mut input, true, touch, point).is_empty());
                assert_eq!(invoke(&mut input, false, touch, point), [true]);
                assert_eq!(
                    read(&mut input, operation::focusable::find_focused()),
                    Id::new("chosen")
                );
                let count = read(&mut input, operation::focusable::count());
                assert_eq!((count.focused, count.total), (Some(0), 2));
                assert!(invoke(&mut input, false, touch, point).is_empty());
            }
        }
    }

    #[test]
    fn text_activation_keeps_the_selection_and_delivers_only_the_real_focus_callback() {
        let renderer = renderer();
        for readonly in [true, false] {
            let attrs = Attrs {
                id: Some("field".into()),
                ..Default::default()
            };
            let field = if readonly {
                field::readonly_text(attrs, "abcdef")
            } else {
                field::editable_text(attrs, "abcdef", "", Some(false), Some(true), |_| false)
            };
            let root = column![label(), target(field, "row.2".into(), false)];
            let mut input = InputHarness::new(root.into(), &renderer);
            input.operate(&mut operation::text_input::select_range(
                Id::new("field"),
                1,
                4,
            ));
            let point = Point::new(5.0, 8.0);
            assert!(invoke(&mut input, true, false, point).is_empty());
            let messages = invoke(&mut input, false, false, point);
            assert_eq!(messages, if readonly { vec![] } else { vec![true] });
            assert_eq!(
                read(&mut input, operation::focusable::find_focused()),
                Id::new("field")
            );
            assert_eq!(
                read(
                    &mut input,
                    operation::text_input::selected_text(Id::new("field"))
                )
                .as_deref(),
                Some("bcd")
            );
        }
    }

    #[test]
    fn indirect_click_uses_the_control_action_and_focus_policy() {
        let renderer = renderer();
        let attrs = || Attrs {
            id: Some("field".into()),
            ..Default::default()
        };
        let number =
            field::scalar_input(attrs(), 3, 0..=9, None, false, (false, false), None, |_| {
                false
            });
        let range = field::range_input(attrs(), 1., 0.0..=3.0, None, None, |_| false);
        let radio = field::radio_input(
            Attrs {
                press: Some(true),
                ..attrs()
            },
            "",
            false,
            false,
        );
        let checkbox = field::checkbox(
            Attrs {
                focusable: false,
                ..attrs()
            },
            String::new(),
            false,
            |value| value,
        );
        for (field, action, focus) in [
            (radio, true, true),
            (number, false, true),
            (range, false, true),
            (checkbox, true, false),
        ] {
            let root = column![label(), target(field, "row.2".into(), false)];
            let mut input = InputHarness::new(root.into(), &renderer);
            let point = Point::new(5.0, 8.0);
            assert!(invoke(&mut input, true, false, point).is_empty());
            let messages = invoke(&mut input, false, false, point);
            assert_eq!(messages, if action { vec![true] } else { vec![] });
            let count = read(&mut input, operation::focusable::count());
            assert_eq!(
                (count.total, count.focused),
                (usize::from(focus), focus.then_some(0))
            );
        }
    }

    #[test]
    fn only_an_uninterrupted_click_on_a_visible_fragment_commits() {
        let renderer = renderer();
        let form = || column![label(), checkbox("row.2", false)].into();
        let point = Point::new(5.0, 8.0);
        let gap = Point::new(170.0, 8.0);
        for (start, end) in [(gap, point), (point, gap), (gap, gap)] {
            let mut input = InputHarness::new(form(), &renderer);
            assert!(invoke(&mut input, true, false, start).is_empty());
            assert!(invoke(&mut input, false, false, end).is_empty());
        }
        for event in [
            Event::Mouse(mouse::Event::CursorMoved { position: gap }),
            Event::Window(window::Event::Unfocused),
            Event::Touch(touch::Event::FingerLost {
                id: touch::Finger(1),
                position: point,
            }),
            Event::Keyboard(keyboard::Event::ModifiersChanged(
                keyboard::Modifiers::SHIFT,
            )),
        ] {
            let touch = matches!(event, Event::Touch(_));
            let mut input = InputHarness::new(form(), &renderer);
            assert!(invoke(&mut input, true, touch, point).is_empty());
            let cursor = if matches!(event, Event::Mouse(_)) {
                gap
            } else {
                point
            };
            assert!(
                input
                    .send(event, mouse::Cursor::Available(cursor))
                    .is_empty()
            );
            assert!(invoke(&mut input, false, touch, point).is_empty());
        }
    }

    #[test]
    fn target_must_remain_mounted_enabled_and_in_the_active_surface() {
        let renderer = renderer();
        let point = Point::new(5.0, 8.0);
        let form = |active, child| column![label(), modal::layer(active, child)].into();
        let enabled = || form(true, checkbox("row.2", false));
        for replacement in [
            form(false, checkbox("row.2", false)),
            form(true, checkbox("row.2", true)),
            form(true, checkbox("row.1", false)),
            form(true, label()),
        ] {
            let mut input = InputHarness::new(enabled(), &renderer);
            assert!(invoke(&mut input, true, false, point).is_empty());
            input.replace(replacement);
            assert!(invoke(&mut input, false, false, point).is_empty());
            assert!(invoke(&mut input, true, false, point).is_empty());
            input.replace(enabled());
            assert!(invoke(&mut input, false, false, point).is_empty());
        }
    }
}
