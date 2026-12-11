//! One ordinary button, with a non-interactive, widget-local border decoration.
mod border;

use super::{Composition, PRIMARY_ACTION_HEIGHT, Region};
use crate::fluent_theme::{Element, Theme};
use crate::generated::FeatureId;
use crate::view::shared::controls::button;
use iced::advanced::{Layout, Shell, Widget, layout, mouse, renderer, widget};
use iced::widget::{container, text};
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

enum Capability {
    StartStop,
    SaveOnly,
}
struct Action<Message> {
    label: &'static str,
    danger: bool,
    on_press: Option<Message>,
}
impl<Message> Action<Message> {
    fn new(page: FeatureId, active: bool, start: Option<Message>, stop: Option<Message>) -> Self {
        let capability = if page == FeatureId::Annotate {
            Capability::SaveOnly
        } else {
            Capability::StartStop
        };
        let (danger, on_press) = match (capability, active) {
            (_, false) => (false, start),
            (Capability::StartStop, true) => (true, stop),
            (Capability::SaveOnly, true) => (false, None),
        };
        Self {
            label: label(page, active),
            danger,
            on_press,
        }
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
    let presentation = Action::new(page, active, start, stop);
    let enabled = presentation.on_press.is_some();
    let label = text(presentation.label)
        .font(crate::fluent_theme::HEADING_FONT)
        .width(Fill)
        .height(Length::Shrink.min(PRIMARY_ACTION_HEIGHT - 2.0 * FRAME_INSET))
        .align_x(iced::Center)
        .align_y(iced::Center);
    let frame_id = composition.stable_id(Region::PrimaryAction);
    let verb = if page == FeatureId::Annotate {
        "save"
    } else if active {
        "stop"
    } else {
        "start"
    };
    let action = button(label)
        .id(format!("{frame_id}.{verb}"))
        .focusable()
        .on_press_maybe(presentation.on_press)
        .style(if presentation.danger && activity == Activity::Preparing {
            crate::fluent_theme::button_workflow_preparing
        } else if presentation.danger {
            crate::fluent_theme::button_workflow_stop
        } else {
            crate::fluent_theme::button_workflow_primary
        })
        .padding(0)
        .width(Fill)
        .height(Length::Shrink);
    let decorated = Element::new(Decorated {
        child: action.into(),
        active,
        activity,
        enabled,
        page,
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
    child: Element<'a, Message>,
    active: bool,
    activity: Activity,
    enabled: bool,
    page: FeatureId,
}
impl<Message> Widget<Message, Theme, iced::Renderer> for Decorated<'_, Message> {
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
        tree.diff_children(std::slice::from_mut(&mut self.child));
    }
    // CLEANUP-IGNORE: Iced's single-child size/layout forwarding is required independently of each widget's decoration policy.
    fn size(&self) -> Size<Length> {
        // CLEANUP-IGNORE: This child-size call begins the same required Iced forwarding, not shared product behavior.
        self.child.as_widget().size()
    }
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        self.child
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits)
    }
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        self.child
            .as_widget_mut()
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
        self.child.as_widget_mut().update(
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
        self.child.as_widget().mouse_interaction(
            &tree.children[0],
            layout,
            cursor,
            viewport,
            renderer,
        )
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
        self.child.as_widget().draw(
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
            let status = if !self.enabled {
                iced::widget::button::Status::Disabled
            } else if cursor.is_over(layout.bounds()) {
                iced::widget::button::Status::Hovered
            } else {
                iced::widget::button::Status::Active
            };
            let button_style = match self.activity {
                Activity::Preparing => {
                    crate::fluent_theme::button_workflow_preparing(theme, status)
                }
                Activity::Running if self.page != FeatureId::Annotate => {
                    crate::fluent_theme::button_workflow_stop(theme, status)
                }
                _ => crate::fluent_theme::button_workflow_primary(theme, status),
            };
            let Some(iced::Background::Color(core)) = button_style.background else {
                return;
            };
            crate::integration_control::primary_action_draw(
                Composition::new(self.page, 0.0).stable_id(Region::PrimaryAction),
                label(self.page, self.active),
                self.active,
                theme.is_dark(),
                state.phase,
                layout.bounds(),
                *viewport,
                FRAME_INSET,
                renderer.scale_factor().unwrap_or(1.0),
                blue,
                core,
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
            let idle_action = Action::new(page, false, Some(1), Some(2));
            assert_eq!(idle_action.label, idle);
            assert_eq!(idle_action.on_press, Some(1));
            assert!(!idle_action.danger);
            let active_action = Action::new(page, true, Some(1), Some(2));
            assert_eq!(active_action.label, active);
            assert_eq!(active_action.danger, page != FeatureId::Annotate);
            assert_eq!(
                active_action.on_press,
                (page != FeatureId::Annotate).then_some(2)
            );
            assert!(
                Action::new(page, true, Some(1), None::<i32>)
                    .on_press
                    .is_none()
            );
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
