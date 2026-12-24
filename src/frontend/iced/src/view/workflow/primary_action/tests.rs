use super::*;
use crate::fluent_theme::{self, Theme};
use crate::view::shared::transition::tests::renderer as test_renderer;
use iced::advanced::{mouse, renderer, widget};
use iced::time::{Duration, Instant};
use iced::widget::button::{Status, Style};
use iced::window::RedrawRequest;
use iced::{Event, Rectangle, Size};
use iced_runtime::{UserInterface, user_interface};
use std::cell::Cell;

struct Paint {
    id: String,
    label: String,
    active: bool,
    phase: f32,
    bounds: Rectangle,
    style: Style,
}

thread_local! {
    static DRAW: Cell<Option<Paint>> = const { Cell::new(None) };
}

type Ui = UserInterface<'static, i32, Theme, iced::Renderer>;

fn control(
    page: FeatureId,
    activity: Activity,
    admitted: bool,
    renderer: &mut iced::Renderer,
    cache: user_interface::Cache,
) -> Ui {
    let element = effect::inspect(
        |draw| {
            DRAW.set(Some(Paint {
                id: draw.id.to_owned(),
                label: draw.label.to_owned(),
                active: draw.active,
                phase: draw.phase,
                bounds: draw.bounds,
                style: draw.style,
            }))
        },
        || view(page, activity, admitted.then_some(1), admitted.then_some(2)),
    );
    let ui = UserInterface::build(element, Size::new(265.0, 200.0), cache, renderer);
    let bounds = ui.root_bounds();
    assert_eq!(bounds.width, 265.0);
    assert!(bounds.height > 0.0 && bounds.height < 200.0);
    ui
}

fn draw(ui: &mut Ui, renderer: &mut iced::Renderer, theme: &Theme, cursor: mouse::Cursor) -> Paint {
    ui.draw(renderer, theme, &renderer::Style::default(), cursor);
    DRAW.take().expect("measured site button paint")
}

fn send(
    ui: &mut Ui,
    renderer: &mut iced::Renderer,
    event: Event,
    cursor: mouse::Cursor,
    received: &mut Vec<i32>,
) -> RedrawRequest {
    let (state, _) = ui.update(
        &iced::window::Headless,
        &iced_runtime::core::shell::Waker::noop(),
        &[(event, cursor)],
        cursor,
        renderer,
        received,
    );
    let user_interface::State::Updated { redraw_request, .. } = state else {
        panic!("button invalidated the site tree")
    };
    redraw_request
}

fn redraw(now: Instant) -> Event {
    Event::Window(iced::window::Event::RedrawRequested(now))
}

#[test]
fn exact_labels_and_save_only_capability() {
    let mut renderer = test_renderer();
    for (page, frame, idle, active) in [
        (
            FeatureId::Train,
            "train.primary",
            "Start Training",
            "Stop Training",
        ),
        (
            FeatureId::Validate,
            "validate.primary",
            "Start Validation",
            "Stop Validation",
        ),
        (
            FeatureId::Predict,
            "predict.primary",
            "Run Predict",
            "Stop Predict",
        ),
        (
            FeatureId::Export,
            "export.primary",
            "Run Export",
            "Stop Export",
        ),
        (FeatureId::Live, "live.primary", "Start Live", "Stop Live"),
        (
            FeatureId::Annotate,
            "annotation.save",
            "Save Annotations",
            "Save Annotations",
        ),
    ] {
        for activity in [Activity::Idle, Activity::Preparing, Activity::Running] {
            let running = activity != Activity::Idle;
            let save = page == FeatureId::Annotate;
            let verb = if save {
                "save"
            } else if running {
                "stop"
            } else {
                "start"
            };
            let role: fn(&Theme, Status) -> Style = if !running || save {
                fluent_theme::button_primary
            } else if activity == Activity::Preparing {
                fluent_theme::button_workflow_preparing
            } else {
                fluent_theme::button_danger
            };
            for admitted in [false, true] {
                let enabled = admitted && !(running && save);
                let mut ui = control(page, activity, admitted, &mut renderer, Default::default());
                let cursor = mouse::Cursor::Available(ui.root_bounds().center());
                let now = Instant::now();
                let mut received = Vec::new();
                let press = Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left));
                let release = Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left));
                for (event, status, cursor) in [
                    (None, Status::Disabled, mouse::Cursor::Unavailable),
                    (
                        Some(redraw(now)),
                        Status::Active,
                        mouse::Cursor::Unavailable,
                    ),
                    (Some(redraw(now)), Status::Hovered, cursor),
                    (Some(press), Status::Hovered, cursor),
                    (Some(redraw(now)), Status::Pressed, cursor),
                    (Some(release), Status::Pressed, cursor),
                    (Some(redraw(now)), Status::Hovered, cursor),
                ] {
                    if let Some(event) = event {
                        send(&mut ui, &mut renderer, event, cursor, &mut received);
                    }
                    for dark in [false, true] {
                        let theme = fluent_theme::app_theme(dark);
                        let paint = draw(&mut ui, &mut renderer, &theme, cursor);
                        assert_eq!(paint.id, format!("{frame}.{verb}"));
                        assert_eq!(paint.label, if running { active } else { idle });
                        assert_eq!(paint.active, running);
                        // The action keeps the shared minimum and one pixel
                        // of space on each side for its progress perimeter.
                        assert!(paint.bounds.height >= 32.0);
                        assert_eq!(paint.bounds, ui.root_bounds().shrink(1.0));
                        assert_eq!(
                            paint.style,
                            role(&theme, if enabled { status } else { Status::Disabled })
                        );
                    }
                }
                assert_eq!(
                    received.as_slice(),
                    enabled.then_some(if running { 2 } else { 1 }).as_slice()
                );
            }
        }
    }
    assert!(!WorkflowAction::supports(FeatureId::Explore));
}

#[test]
fn execution_input_belongs_to_the_current_admitted_action() {
    use iced::keyboard::{self, key};
    let mut renderer = test_renderer();
    let mut cache = iced_runtime::user_interface::Cache::default();
    let mut send = |activity, enabled: bool, focus: Option<&'static str>, events: &[Event]| {
        let mut ui = control(
            FeatureId::Validate,
            activity,
            enabled,
            &mut renderer,
            std::mem::take(&mut cache),
        );
        if let Some(id) = focus {
            ui.operate(
                &renderer,
                &mut widget::operation::focusable::focus(id.into()),
            );
        }
        let cursor = mouse::Cursor::Available(ui.root_bounds().center());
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

fn sample(ui: &mut Ui, renderer: &mut iced::Renderer, now: Instant, request: RedrawRequest) -> f32 {
    let mut received = Vec::new();
    let cursor = mouse::Cursor::Unavailable;
    assert_eq!(
        send(ui, renderer, redraw(now), cursor, &mut received),
        request
    );
    assert!(received.is_empty());
    draw(ui, renderer, &fluent_theme::app_theme(false), cursor).phase
}

#[test]
fn capture_uses_the_real_perimeter_function_without_requesting_another_frame() {
    let mut renderer = test_renderer();
    let now = Instant::now();
    let mut ui = control(
        FeatureId::Train,
        Activity::Running,
        true,
        &mut renderer,
        Default::default(),
    );
    for ms in [0_u64, 600, 2399, 2400] {
        crate::gui_inspector::parity::at_sample(Duration::from_millis(ms), || {
            let first = sample(&mut ui, &mut renderer, now, RedrawRequest::Wait);
            assert!((first - (ms % 2400) as f32 / 2400.0).abs() < 0.00001);
            assert_eq!(
                sample(
                    &mut ui,
                    &mut renderer,
                    now + Duration::from_secs(13),
                    RedrawRequest::Wait
                ),
                first
            );
            let mut idle = control(
                FeatureId::Train,
                Activity::Idle,
                true,
                &mut renderer,
                Default::default(),
            );
            assert_eq!(
                sample(&mut idle, &mut renderer, now, RedrawRequest::Wait),
                0.0
            );
        });
    }
    assert_eq!(
        sample(&mut ui, &mut renderer, now, RedrawRequest::NextFrame),
        0.0
    );
}

#[test]
fn redraw_is_active_visible_and_has_a_continuous_clockwise_cycle() {
    let mut renderer = test_renderer();
    let now = Instant::now();
    for (page, request) in [
        (FeatureId::Validate, RedrawRequest::NextFrame),
        (FeatureId::Live, RedrawRequest::Wait),
    ] {
        let mut cache = user_interface::Cache::default();
        for (ms, activity, phase) in [
            (0, Activity::Idle, 0.0),
            (0, Activity::Preparing, 0.0),
            (600, Activity::Preparing, 0.25),
            (1200, Activity::Running, 0.5),
            (2400, Activity::Running, 0.0),
            (2700, Activity::Idle, 0.0),
            (3000, Activity::Running, 0.0),
        ] {
            let mut ui = control(
                page,
                activity,
                activity != Activity::Preparing,
                &mut renderer,
                cache,
            );
            let request = if activity == Activity::Idle {
                RedrawRequest::Wait
            } else {
                request
            };
            let sampled = sample(
                &mut ui,
                &mut renderer,
                now + Duration::from_millis(ms),
                request,
            );
            assert!((sampled - phase).abs() < 0.0001);
            cache = ui.into_cache();
        }
    }
}
