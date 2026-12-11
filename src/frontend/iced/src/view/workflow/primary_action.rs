//! One ordinary button, with a non-interactive, widget-local border decoration.
mod border;

use super::{Composition, PRIMARY_ACTION_HEIGHT, Region};
use crate::fluent_theme::{Element, Theme};
use crate::generated::FeatureId;
use crate::view::shared::controls::button;
use iced::advanced::{Layout, Shell, Widget, layout, mouse, renderer, widget};
use iced::widget::{
    Button,
    button::{Status, Style},
    container, text,
};
use iced::{Event, Fill, Length, Rectangle, Size};

const FRAME_INSET: f32 = 1.0;

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Activity {
    Idle,
    Running,
    Preparing,
}
impl From<bool> for Activity {
    fn from(active: bool) -> Self {
        if active { Self::Running } else { Self::Idle }
    }
}

fn label(page: FeatureId, active: bool) -> &'static str {
    match (page, active) {
        (FeatureId::Train, false) => "Start Training",
        (FeatureId::Train, true) => "Stop Training",
        (FeatureId::Validate, false) => "Start Validation",
        (FeatureId::Validate, true) => "Stop Validation",
        (FeatureId::Predict, false) => "Run Predict",
        (FeatureId::Predict, true) => "Stop Predict",
        (FeatureId::Export, false) => "Run Export",
        (FeatureId::Export, true) => "Stop Export",
        (FeatureId::Live, false) => "Start Live",
        (FeatureId::Live, true) => "Stop Live",
        (FeatureId::Annotate, _) => "Save Annotations",
        (FeatureId::Explore, _) => unreachable!("Explore has no workflow primary action"),
    }
}

struct Action<Message> {
    label: &'static str,
    verb: &'static str,
    style: fn(&Theme, Status) -> Style,
    on_press: Option<Message>,
}
impl<Message> Action<Message> {
    fn new(
        page: FeatureId,
        activity: Activity,
        start: Option<Message>,
        stop: Option<Message>,
    ) -> Self {
        use crate::fluent_theme::{button_danger, button_primary, button_workflow_preparing};
        let active = activity != Activity::Idle;
        let (verb, style, on_press): (_, fn(&Theme, Status) -> Style, _) = match (page, activity) {
            (FeatureId::Annotate, Activity::Idle) => ("save", button_primary, start),
            (FeatureId::Annotate, _) => ("save", button_primary, None),
            (_, Activity::Idle) => ("start", button_primary, start),
            (_, Activity::Running) => ("stop", button_danger, stop),
            (_, Activity::Preparing) => ("stop", button_workflow_preparing, stop),
        };
        Self {
            label: label(page, active),
            verb,
            style,
            on_press,
        }
    }

    fn button<'a>(self, frame_id: &str) -> Button<'a, Message, Theme>
    where
        Message: Clone + 'a,
    {
        let label = text(self.label)
            .font(crate::fluent_theme::HEADING_FONT)
            .width(Fill)
            .height(Length::Shrink.min(PRIMARY_ACTION_HEIGHT - 2.0 * FRAME_INSET))
            .align_x(iced::Center)
            .align_y(iced::Center);
        button(label)
            .id(format!("{frame_id}.{}", self.verb))
            .focusable()
            .on_press_maybe(self.on_press)
            .style(self.style)
            .padding(0)
            .width(Fill)
            .height(Length::Shrink)
    }
}

pub fn view<'a, Message: Clone + 'a>(
    page: FeatureId,
    activity: impl Into<Activity>,
    start: Option<Message>,
    stop: Option<Message>,
) -> Element<'a, Message> {
    let activity = activity.into();
    let active = activity != Activity::Idle;
    let composition = Composition::new(page, 0.0);
    let presentation = Action::new(page, activity, start, stop);
    let frame_id = composition.stable_id(Region::PrimaryAction);
    let decorated = Element::new(Decorated {
        label: presentation.label,
        child: presentation.button(frame_id),
        active,
        frame_id,
    });
    let framed = container(decorated)
        .id(frame_id)
        .padding(FRAME_INSET)
        .width(Fill)
        .height(Length::Shrink)
        .style(crate::fluent_theme::container_primary_frame);
    framed.into()
}

#[derive(Default)]
pub(super) struct Animation {
    origin: Option<iced::time::Instant>,
    phase: f32,
    resources: border::Resources,
}

impl Animation {
    fn redraw(&mut self, active: bool, visible: bool, now: iced::time::Instant) -> bool {
        if !active {
            self.origin = None;
            self.phase = 0.0;
            return false;
        }
        if !visible {
            return false;
        }
        let origin = *self.origin.get_or_insert(now);
        self.phase = (now.duration_since(origin).as_secs_f64() / 2.4).fract() as f32;
        true
    }
}

struct Decorated<'a, Message> {
    child: Button<'a, Message, Theme>,
    active: bool,
    frame_id: &'static str,
    label: &'static str,
}
impl<'a, Message: Clone + 'a> Widget<Message, Theme, iced::Renderer> for Decorated<'a, Message> {
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<Animation>()
    }
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(Animation::default())
    }
    fn diff(&mut self, tree: &mut widget::Tree) {
        if !self.active {
            let state = tree.state.downcast_mut::<Animation>();
            state.origin = None;
            state.phase = 0.0;
        }
        tree.diff_children(&mut [
            &mut self.child as &mut dyn Widget<Message, Theme, iced::Renderer>
        ]);
    }
    // CLEANUP-IGNORE: Iced's single-child size/layout forwarding is required independently of each widget's decoration policy.
    fn size(&self) -> Size<Length> {
        // CLEANUP-IGNORE: This child-size call begins the same required Iced forwarding, not shared product behavior.
        self.child.size()
    }
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        self.child.layout(&mut tree.children[0], renderer, limits)
    }
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        self.child
            .operate(&mut tree.children[0], layout, renderer, operation);
        // CLEANUP-IGNORE: Required child event forwarding precedes this button's distinct active-only animation policy.
    }
    // CLEANUP-IGNORE: Each Iced wrapper forwards events before applying its independently owned redraw behavior.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, Message>,
        viewport: &Rectangle,
    ) {
        self.child.update(
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );
        if let Event::Window(iced::window::Event::RedrawRequested(now)) = event {
            let visible = layout
                .bounds()
                .intersection(viewport)
                .is_some_and(|clip| clip.width > 0.0 && clip.height > 0.0);
            if tree
                .state
                .downcast_mut::<Animation>()
                .redraw(self.active, visible, *now)
            {
                shell.request_redraw();
            }
            // CLEANUP-IGNORE: Iced requires the following child interaction/draw forwarding; retained button state and workspace state remain distinct.
        }
    }
    // CLEANUP-IGNORE: Child interaction and draw forwarding are Iced trait obligations, not a shared rendering or resource owner.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.child
            .mouse_interaction(&tree.children[0], layout, cursor, viewport, renderer)
    }
    // CLEANUP-IGNORE: Iced requires this draw signature; the primary action owns its independent button animation.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        self.child.draw(
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            cursor,
            viewport,
        );
        let reporting = crate::integration_control::reporting_enabled();
        if !self.active && !reporting {
            return;
        }
        let state = tree.state.downcast_ref::<Animation>();
        let blue = theme
            .tokens()
            .brand_foreground1
            .mix(iced::Color::WHITE, 0.6);
        let Some(_clip) = layout
            .bounds()
            .intersection(viewport)
            .filter(|clip| clip.width > 0.0 && clip.height > 0.0)
        else {
            return;
        };
        if reporting {
            use iced::advanced::Renderer as _;
            let button_style = self.child.resolved_style(theme);
            crate::integration_control::primary_action_draw(
                self.frame_id,
                self.label,
                self.active,
                theme.is_dark(),
                state.phase,
                layout.bounds(),
                *viewport,
                FRAME_INSET,
                renderer.scale_factor().unwrap_or(1.0),
                blue,
                button_style,
            );
        }
        if !self.active {
            return;
        }
        // Stack-only Shader construction submits through Iced's public primitive API.
        // The tree and its GPU uniform owner survive ordinary view reconstruction.
        let shader = iced::widget::shader(border::Border {
            phase: state.phase,
            blue,
            resources: state.resources.clone(),
        });
        <_ as Widget<Message, Theme, iced::Renderer>>::draw(
            &shader, tree, renderer, theme, style, layout, cursor, viewport,
        );
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn exact_labels_and_save_only_capability() {
        for (page, idle, active) in [
            (FeatureId::Train, "Start Training", "Stop Training"),
            (FeatureId::Validate, "Start Validation", "Stop Validation"),
            (FeatureId::Predict, "Run Predict", "Stop Predict"),
            (FeatureId::Export, "Run Export", "Stop Export"),
            (FeatureId::Live, "Start Live", "Stop Live"),
            (FeatureId::Annotate, "Save Annotations", "Save Annotations"),
        ] {
            use crate::fluent_theme::{button_danger, button_primary, button_workflow_preparing};
            for activity in [Activity::Idle, Activity::Preparing, Activity::Running] {
                let running = activity != Activity::Idle;
                let save = page == FeatureId::Annotate;
                let role: fn(&Theme, Status) -> Style = if !running || save {
                    button_primary
                } else if activity == Activity::Preparing {
                    button_workflow_preparing
                } else {
                    button_danger
                };
                for admitted in [false, true] {
                    let action =
                        Action::new(page, activity, admitted.then_some(1), admitted.then_some(2));
                    assert_eq!(action.label, if running { active } else { idle });
                    assert_eq!(
                        action.verb,
                        if save {
                            "save"
                        } else if running {
                            "stop"
                        } else {
                            "start"
                        }
                    );
                    assert_eq!(
                        action.on_press,
                        (admitted && !(running && save)).then_some(if running { 2 } else { 1 })
                    );
                    for dark in [false, true] {
                        let theme = crate::fluent_theme::app_theme(dark);
                        for status in [
                            Status::Active,
                            Status::Hovered,
                            Status::Pressed,
                            Status::Disabled,
                        ] {
                            assert_eq!((action.style)(&theme, status), role(&theme, status));
                        }
                    }
                }
            }
        }
    }
    #[test]
    fn execution_input_belongs_to_the_current_admitted_action() {
        use iced::advanced::renderer::Headless;
        use iced::keyboard::{self, key};
        use iced_runtime::UserInterface;

        let mut renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("workflow input requires the container renderer");
        let mut stop = Action::new(FeatureId::Validate, Activity::Running, Some(1), Some(2))
            .button("validate.primary");
        let mut tree = widget::Tree::empty();
        tree.diff(&mut stop as &mut dyn Widget<i32, Theme, iced::Renderer>);
        let size = Size::new(200.0, 46.0);
        let node = stop.layout(&mut tree, &renderer, &layout::Limits::new(size, size));
        let layout = Layout::new(&node);
        let cursor = mouse::Cursor::Available(layout.bounds().center());
        let redraw = Event::Window(iced::window::Event::RedrawRequested(
            iced::time::Instant::now(),
        ));
        let mut received = Vec::new();
        for (event, status) in [
            (None, Status::Disabled),
            (Some(redraw.clone()), Status::Hovered),
            (
                Some(Event::Mouse(mouse::Event::ButtonPressed(
                    mouse::Button::Left,
                ))),
                Status::Hovered,
            ),
            (Some(redraw.clone()), Status::Pressed),
            (
                Some(Event::Mouse(mouse::Event::ButtonReleased(
                    mouse::Button::Left,
                ))),
                Status::Pressed,
            ),
            (Some(redraw), Status::Hovered),
        ] {
            if let Some(event) = event {
                stop.update(
                    &mut tree,
                    &event,
                    layout,
                    cursor,
                    &renderer,
                    &mut Shell::new(
                        &iced::window::Headless,
                        iced_runtime::core::shell::Waker::noop(),
                        &mut received,
                    ),
                    &layout.bounds(),
                );
            }
            for dark in [false, true] {
                let theme = crate::fluent_theme::app_theme(dark);
                assert_eq!(
                    stop.resolved_style(&theme),
                    crate::fluent_theme::button_danger(&theme, status)
                );
            }
        }
        assert_eq!(received, [2]);
        let mut cache = iced_runtime::user_interface::Cache::default();
        let mut send = |activity, enabled: bool, focus: Option<&'static str>, events: &[Event]| {
            let mut ui = UserInterface::build(
                view(
                    FeatureId::Validate,
                    activity,
                    enabled.then_some(1),
                    enabled.then_some(2),
                ),
                Size::new(200.0, PRIMARY_ACTION_HEIGHT),
                std::mem::take(&mut cache),
                &mut renderer,
            );
            if let Some(id) = focus {
                ui.operate(
                    &renderer,
                    &mut widget::operation::focusable::focus(id.into()),
                );
            }
            let cursor =
                mouse::Cursor::Available(iced::Point::new(100.0, PRIMARY_ACTION_HEIGHT / 2.0));
            let events = events
                .iter()
                .cloned()
                .map(|event| (event, cursor))
                .collect::<Vec<_>>();
            let mut messages = Vec::new();
            ui.update(
                &iced::window::Headless,
                &iced_runtime::core::shell::Waker::noop(),
                &events,
                cursor,
                &mut renderer,
                &mut messages,
            );
            cache = ui.into_cache();
            messages
        };
        let keypress = |name, code| {
            let key = keyboard::Key::Named(name);
            Event::Keyboard(keyboard::Event::KeyPressed {
                modified_key: key.clone(),
                key,
                physical_key: key::Physical::Code(code),
                location: keyboard::Location::Standard,
                modifiers: keyboard::Modifiers::empty(),
                text: None,
                repeat: false,
            })
        };
        let enter = keypress(key::Named::Enter, key::Code::Enter);
        let space = keypress(key::Named::Space, key::Code::Space);
        let press = Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left));
        let release = Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left));
        assert_eq!(
            send(
                Activity::Idle,
                true,
                Some("validate.primary.start"),
                &[enter.clone(), press.clone()]
            ),
            [1]
        );
        assert!(
            send(
                Activity::Preparing,
                true,
                None,
                &[release.clone(), enter.clone()]
            )
            .is_empty()
        );
        assert_eq!(
            send(
                Activity::Preparing,
                true,
                Some("validate.primary.stop"),
                std::slice::from_ref(&space)
            ),
            [2]
        );
        assert_eq!(
            send(Activity::Running, true, None, std::slice::from_ref(&enter)),
            [2]
        );
        assert!(
            send(
                Activity::Running,
                false,
                Some("validate.primary.stop"),
                &[press.clone(), release.clone(), space]
            )
            .is_empty()
        );
        assert!(
            send(
                Activity::Idle,
                false,
                Some("validate.primary.start"),
                &[enter]
            )
            .is_empty()
        );
        assert_eq!(send(Activity::Idle, true, None, &[press, release]), [1]);
    }

    #[test]
    fn redraw_is_active_visible_and_has_a_continuous_clockwise_cycle() {
        let mut animation = Animation::default();
        let now = iced::time::Instant::now();
        assert!(!animation.redraw(false, true, now));
        assert!(!animation.redraw(true, false, now));
        assert!(animation.redraw(true, true, now));
        assert!(animation.redraw(true, true, now + std::time::Duration::from_millis(600)));
        assert!((animation.phase - 0.25).abs() < 0.0001);
        animation.redraw(true, true, now + std::time::Duration::from_millis(2400));
        assert_eq!(animation.phase, 0.0);
        assert!(!animation.redraw(false, true, now));
        assert!(animation.origin.is_none());
    }
}
