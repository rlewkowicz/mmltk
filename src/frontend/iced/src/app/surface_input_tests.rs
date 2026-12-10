use super::*;
use crate::view::{file_dialog, settings, status, workflow::model_card};
use iced::advanced::{mouse, renderer::Headless, widget};
use iced::futures::{StreamExt, executor::block_on};
use iced::keyboard::{self, key::Named};
use iced::{Event, Rectangle, Size};
use iced_runtime::{Action, UserInterface, user_interface::Cache};

/// Rebuild the real shell against its Iced cache between messages, just as the
/// window runtime does. Apply widget tasks to that tree, including chained Tab
/// operations and asynchronous focus observations.
struct Shell {
    width: f32,
    renderer: iced::Renderer,
    cache: Cache,
    cursor: mouse::Cursor,
    surface: Option<Surface>,
}
impl Shell {
    fn ui<R>(
        &mut self,
        app: &App,
        visit: impl FnOnce(
            &mut UserInterface<'_, Message, Theme, iced::Renderer>,
            &mut iced::Renderer,
        ) -> R,
    ) -> R {
        let mut ui = UserInterface::build(
            crate::view::view(
                &app.model,
                self.surface.or_else(|| app.presentation.surface()),
                &app.diagnostics,
                &app.workspace,
                &app.settings,
                &app.status,
            ),
            Size::new(self.width, 1100.0),
            std::mem::take(&mut self.cache),
            &mut self.renderer,
        );
        let result = visit(&mut ui, &mut self.renderer);
        self.cache = ui.into_cache();
        result
    }
    fn effects(&mut self, app: &mut App, task: Task<Message>) {
        if let Some(mut stream) = iced_runtime::task::into_stream(task) {
            while let Some(action) = block_on(stream.next()) {
                match action {
                    Action::Widget(mut op) => self.ui(app, |ui, renderer| {
                        loop {
                            ui.operate(renderer, &mut *op);
                            match op.finish() {
                                widget::operation::Outcome::Chain(next) => op = next,
                                _ => break,
                            }
                        }
                    }),
                    Action::Output(message) => {
                        let next = update(app, message);
                        self.effects(app, next);
                    }
                    _ => {}
                }
            }
        }
    }
    fn event(&mut self, app: &mut App, event: Event) -> Vec<Message> {
        self.events(app, &[(event, self.cursor)])
    }
    fn events(&mut self, app: &mut App, events: &[(Event, mouse::Cursor)]) -> Vec<Message> {
        let messages = self.widget_input(app, events);
        for message in messages.iter().cloned() {
            let task = update(app, message);
            self.effects(app, task);
        }
        messages
    }
    fn widget_input(&mut self, app: &App, events: &[(Event, mouse::Cursor)]) -> Vec<Message> {
        self.cursor = events.last().map_or(self.cursor, |(_, cursor)| *cursor);
        let cursor = self.cursor;
        let mut messages = Vec::new();
        self.ui(app, |ui, renderer| {
            ui.update(
                &iced::window::Headless,
                &iced_runtime::core::shell::Waker::noop(),
                events,
                cursor,
                renderer,
                &mut messages,
            );
        });
        messages
    }
    fn key(&mut self, app: &mut App, named: Named, shift: bool) -> Vec<Message> {
        self.event(app, Self::named_key(named, shift))
    }
    fn named_key(named: Named, shift: bool) -> Event {
        let code = match named {
            Named::Enter => keyboard::key::Code::Enter,
            Named::Space => keyboard::key::Code::Space,
            Named::Tab => keyboard::key::Code::Tab,
            Named::Escape => keyboard::key::Code::Escape,
            Named::ArrowLeft => keyboard::key::Code::ArrowLeft,
            _ => unreachable!(),
        };
        let key = keyboard::Key::Named(named);
        Event::Keyboard(keyboard::Event::KeyPressed {
            modified_key: key.clone(),
            key,
            physical_key: keyboard::key::Physical::Code(code),
            location: keyboard::Location::Standard,
            modifiers: if shift {
                keyboard::Modifiers::SHIFT
            } else {
                keyboard::Modifiers::empty()
            },
            text: None,
            repeat: false,
        })
    }
    fn type_char(&mut self, app: &mut App, c: char) -> Vec<Message> {
        let text = c.to_string();
        let key = keyboard::Key::Character(text.as_str().into());
        self.event(
            app,
            Event::Keyboard(keyboard::Event::KeyPressed {
                modified_key: key.clone(),
                key,
                physical_key: keyboard::key::Physical::Code(keyboard::key::Code::KeyX),
                location: keyboard::Location::Standard,
                modifiers: keyboard::Modifiers::empty(),
                text: Some(text.into()),
                repeat: false,
            }),
        )
    }
    fn inspect(&mut self, app: &App) -> crate::gui_inspector::Snapshot {
        use crate::gui_inspector as inspector;
        let task = inspector::update(inspector::Message::Inspect(1), 1.0, 0);
        let mut stream = iced_runtime::task::into_stream(task).unwrap();
        let Some(Action::Widget(mut operation)) = block_on(stream.next()) else {
            panic!("inspect operation");
        };
        self.ui(app, |ui, renderer| ui.operate(renderer, &mut *operation));
        let _ = operation.finish();
        drop(operation);
        let Some(Action::Output(inspector::Message::Layout(1, snapshot))) = block_on(stream.next())
        else {
            panic!("completed inspection");
        };
        snapshot
    }
    fn focus(&mut self, app: &App, id: impl Into<widget::Id>) {
        self.ui(app, |ui, r| {
            ui.operate(r, &mut widget::operation::focusable::focus(id.into()))
        });
    }
    fn focused(&mut self, app: &App) -> Vec<Option<widget::Id>> {
        #[derive(Default)]
        struct Focus(Vec<Option<widget::Id>>);
        impl widget::Operation for Focus {
            fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
                visit(self);
            }
            fn focusable(
                &mut self,
                id: Option<&widget::Id>,
                _: Rectangle,
                state: &mut dyn widget::operation::Focusable,
            ) {
                if state.is_focused() {
                    self.0.push(id.cloned());
                }
            }
        }
        let mut result = Focus::default();
        self.ui(app, |ui, r| ui.operate(r, &mut result));
        result.0
    }
    fn bounds(&mut self, app: &App, id: &'static str) -> Rectangle {
        use widget::Operation;
        let mut find = crate::view::shared::scroll::FindControl::new(id.into());
        self.ui(app, |ui, r| {
            ui.operate(r, &mut widget::operation::black_box(&mut find))
        });
        let widget::operation::Outcome::Some(bounds) = find.finish() else {
            panic!("missing {id}")
        };
        assert!(
            bounds.target.width > 0.0 && bounds.target.height > 0.0,
            "missing {id}"
        );
        bounds.target
    }
    fn reveal(&mut self, app: &mut App, id: &'static str) {
        use crate::view::shared::scroll::{measure_control, reveal_measured};
        self.effects(
            app,
            measure_control(id.into())
                .then(move |bounds| reveal_measured(id.into(), bounds, |b| Some(b.target))),
        );
    }
    fn move_to(&mut self, app: &mut App, id: &'static str) {
        let position = self.bounds(app, id).center();
        self.motion(app, position);
    }
    fn motion(&mut self, app: &mut App, position: iced::Point) -> Vec<Message> {
        self.cursor = mouse::Cursor::Available(position);
        self.event(app, Event::Mouse(mouse::Event::CursorMoved { position }))
    }
    fn click(&mut self, app: &mut App, id: &'static str) -> Vec<Message> {
        self.move_to(app, id);
        self.event(
            app,
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
        );
        self.event(
            app,
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
        )
    }
    fn tab(&mut self, app: &mut App, reverse: bool, expected: &'static str) {
        self.key(app, Named::Tab, reverse);
        assert_eq!(self.focused(app), [Some(widget::Id::new(expected))]);
    }
}

fn fixture(feature: FeatureId) -> (App, Shell, crate::transport_connection::Capture) {
    let mut app = super::route_tests::installed_app();
    app.workspace.select(feature);
    app.model.set_foreground_feature(feature);
    let (connection, records) = Connection::test_channel();
    app.workspace
        .set_workspace_connection(Some(connection.clone()));
    app.connection = Some(connection);
    app.model
        .notices
        .terminal(crate::view_model::notices::Origin::Provider, 0, 1, || {
            Some(crate::view_model::notices::failure("Details"))
        });
    app.status.sync(&app.model.notices);
    let shell = Shell {
        width: 1500.0,
        renderer: block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("shell input requires the container renderer"),
        surface: None,
        cache: Cache::new(),
        cursor: mouse::Cursor::Unavailable,
    };
    (app, shell, records)
}

#[test]
fn shell_routes_activation_to_the_foreground_and_restores_focus() {
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    let chooser = model_card::chooser_id(FeatureId::Train);
    shell.focus(&app, chooser);
    shell.move_to(&mut app, status::TRIGGER_ID);
    assert!(app.status.open);
    for key in [Named::Enter, Named::Space] {
        let messages = shell.key(&mut app, key, false);
        assert!(!messages.iter().any(|m| matches!(
            m,
            Message::Workspace(_) | Message::Status(status::Message::Activate(..))
        )));
    }
    shell.tab(&mut app, false, status::CLOSE_ID);
    shell.tab(&mut app, true, status::TRIGGER_ID);
    shell.key(&mut app, Named::Escape, false);
    assert!(!app.status.open);
    assert_eq!(shell.focused(&app), [Some(widget::Id::new(chooser))]);

    shell.click(&mut app, status::SETTINGS_ID);
    assert!(app.settings.is_open());
    assert_eq!(
        shell.focused(&app),
        [Some(widget::Id::new(settings::CLOSE_ID))]
    );
    shell.tab(&mut app, false, status::TRIGGER_ID);
    shell.tab(&mut app, true, settings::CLOSE_ID);
    shell.tab(&mut app, true, settings::RESET_ID);
    let messages = shell.key(&mut app, Named::Enter, false);
    assert_eq!(
        messages
            .iter()
            .filter(|m| matches!(m, Message::Settings(settings::Message::ResetRequested)))
            .count(),
        1
    );
    assert!(!messages.iter().any(|m| matches!(m, Message::Workspace(_))));
    assert!(app.settings.reset_confirmation());
    assert_eq!(
        shell.focused(&app),
        [Some(widget::Id::new(settings::CANCEL_RESET_ID))]
    );
    shell.tab(&mut app, true, status::TRIGGER_ID);
    shell.tab(&mut app, true, settings::CONFIRM_RESET_ID);
    shell.tab(&mut app, true, settings::CANCEL_RESET_ID);
    let messages = shell.key(&mut app, Named::Space, false);
    assert_eq!(
        messages
            .iter()
            .filter(|m| matches!(m, Message::Settings(settings::Message::ResetCancelled)))
            .count(),
        1
    );
    assert!(!messages.iter().any(|m| matches!(m, Message::Workspace(_))));
    assert!(app.settings.is_open() && !app.settings.reset_confirmation());
    assert_eq!(
        shell.focused(&app),
        [Some(widget::Id::new(settings::RESET_ID))]
    );
    shell.tab(&mut app, false, settings::CLOSE_ID);
    shell.key(&mut app, Named::Enter, false);
    assert!(!app.settings.is_open());
    assert_eq!(
        shell.focused(&app),
        [Some(widget::Id::new(status::SETTINGS_ID))]
    );

    // The accepted mouse press transfers focus away from the keyboard-focused
    // header. A following Space toggles the chooser once and leaves Settings shut.
    shell.click(&mut app, chooser);
    assert_eq!(shell.focused(&app), [Some(widget::Id::new(chooser))]);
    let messages = shell.key(&mut app, Named::Space, false);
    assert_eq!(
        messages
            .iter()
            .filter(|m| matches!(
                m,
                Message::Workspace(crate::view::router::Message::Train(
                    crate::view::train::Message::Model(model_card::Message::TogglePresets)
                ))
            ))
            .count(),
        1
    );
    assert!(!app.settings.is_open());
    let pending = app.model.pending_count();

    // Native admission and snapshot arrival are separate transitions. Only the
    // trigger participates until Stop is available.
    let mut dialog = crate::view_model::test_support::selected_model_dialog(
        app.settings.draft().unwrap(),
        FeatureId::Train,
        "/tmp/weights",
        1,
    );
    app.model.register_model_dialog(&dialog.target).unwrap();
    shell.tab(&mut app, false, status::TRIGGER_ID);
    shell.tab(&mut app, true, status::TRIGGER_ID);
    dialog.active = true;
    dialog.selection = None;
    app.model.file_dialog = Some(dialog);
    assert_eq!(
        shell.focused(&app),
        [Some(widget::Id::new(file_dialog::STOP_STABLE_ID))]
    );
    shell.tab(&mut app, false, status::TRIGGER_ID);
    shell.tab(&mut app, false, file_dialog::STOP_STABLE_ID);
    let messages = shell.key(&mut app, Named::Enter, false);
    assert_eq!(
        messages
            .iter()
            .filter(|m| matches!(m, Message::FileDialog(file_dialog::Message::StopRequested)))
            .count(),
        1
    );
    assert!(!messages.iter().any(|m| matches!(m, Message::Workspace(_))));
    assert_eq!(app.model.pending_count(), pending + 1);
    shell.tab(&mut app, true, status::TRIGGER_ID);
    app.model.clear_dialog_context();
    assert_eq!(shell.focused(&app), [Some(widget::Id::new(chooser))]);
}

#[test]
fn cover_settles_the_scale_slider_and_cancels_the_live_pointer_and_pan_once() {
    use crate::generated::{PresentationSourceKind, WorkspaceMouseKind, WorkspacePoint};
    use crate::presentation_surface::SurfaceGestureKind;
    use crate::view::{live, router, workspace};
    let (mut app, mut shell, _records) = fixture(FeatureId::Live);
    shell.click(&mut app, status::SETTINGS_ID);
    for (fraction, hover) in [(0.8, true), (0.05, false)] {
        let scale = shell.bounds(&app, "settings.ui_scale");
        shell.motion(
            &mut app,
            iced::Point::new(
                scale.x + scale.width * fraction,
                scale.y + scale.height - 6.0,
            ),
        );
        let start = app.settings.applied_scale();
        let press = shell.event(
            &mut app,
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
        );
        assert!(
            press
                .iter()
                .any(|m| matches!(m, Message::Settings(settings::Message::UiScaleChanged(_))))
        );
        assert_ne!(start, app.settings.draft().unwrap().ui.uiscale);
        // Transfer the same held slider through each entry point. Explicit
        // keyboard opening leaves the pointer physically over the slider.
        let mut messages = if hover {
            let trigger = shell.bounds(&app, status::TRIGGER_ID).center();
            shell.motion(&mut app, trigger)
        } else {
            shell.focus(&app, status::TRIGGER_ID);
            shell.key(&mut app, Named::Enter, false)
        };
        assert!(app.status.open);
        messages.extend(shell.event(
            &mut app,
            Event::Window(iced::window::Event::RedrawRequested(
                iced::time::Instant::now(),
            )),
        ));
        messages.extend(shell.event(
            &mut app,
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
        ));
        assert_eq!(
            messages
                .iter()
                .filter(|m| matches!(m, Message::Settings(settings::Message::UiScaleReleased)))
                .count(),
            1
        );
        assert_eq!(
            app.settings.applied_scale(),
            app.settings.draft().unwrap().ui.uiscale
        );
        shell.key(&mut app, Named::Escape, false);
    }
    shell.click(&mut app, settings::CLOSE_ID);

    shell.surface = Some(crate::view_model::test_support::live_surface(
        &crate::view_model::test_support::live_image(
            &crate::view_model::test_support::screen_editing(),
            1,
            false,
        ),
        1,
    ));
    let center = shell.bounds(&app, workspace::STABLE_ID).center();
    let shifted = center + iced::Vector::new(8.0, 6.0);
    let trigger = shell.bounds(&app, status::TRIGGER_ID).center();
    let over_trigger = mouse::Cursor::Available(trigger);
    let gesture = |m: &Message| match m {
        Message::Workspace(router::Message::Live(
            live::Message::Workspace(workspace::Message::Gesture(g))
            | live::Message::ImageGesture { gesture: g, .. },
        )) => Some(*g),
        _ => None,
    };
    let wire = |kind, point, modifiers| {
        let mut record = crate::workspace_input::record(kind, point);
        record.source = PresentationSourceKind::Live;
        record.peerepoch = 1;
        record.modifiers = modifiers;
        crate::generated::encode_workspace_mouse(record)
            .unwrap()
            .encode()
            .unwrap()
    };
    let records = |app: &App| {
        let mut output = Vec::new();
        app.connection
            .as_ref()
            .unwrap()
            .flush(|bytes| {
                output.push(bytes.to_vec());
                Ok(())
            })
            .unwrap();
        output
    };
    for close in [
        None,
        Some((Shell::named_key(Named::Escape, false), over_trigger)),
        Some((
            Event::Mouse(mouse::Event::CursorLeft),
            mouse::Cursor::Unavailable,
        )),
    ] {
        shell.motion(&mut app, center);
        shell.event(
            &mut app,
            Event::Keyboard(keyboard::Event::ModifiersChanged(keyboard::Modifiers::CTRL)),
        );
        for button in [mouse::Button::Left, mouse::Button::Right] {
            shell.event(&mut app, Event::Mouse(mouse::Event::ButtonPressed(button)));
        }
        shell.motion(&mut app, shifted);
        let _ = records(&app);
        // The runtime still has its old page tree for this entire batch.
        let release_cursor = close.as_ref().map_or(over_trigger, |(_, cursor)| *cursor);
        let stays_open = close.is_none();
        let mut batch = vec![(
            Event::Mouse(mouse::Event::CursorMoved { position: trigger }),
            over_trigger,
        )];
        batch.extend(close);
        batch.push((
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
            release_cursor,
        ));
        let messages = shell.events(&mut app, &batch);
        assert_eq!(app.status.open, stays_open);
        let gestures = messages.iter().filter_map(gesture).collect::<Vec<_>>();
        assert_eq!(gestures.len(), 1);
        assert_eq!(gestures[0].kind, SurfaceGestureKind::Cancel);
        assert!(!gestures[0].sample.pressed);
        assert!(
            !messages
                .iter()
                .any(|m| matches!(m, Message::Status(status::Message::Activate(..))))
        );
        // Check the complete event-boundary output. A successful Release
        // from the old press would be a second, distinct wire record.
        let cancel = wire(WorkspaceMouseKind::Cancel, None, 2);
        assert_eq!(records(&app), [cancel.clone()]);
        let later = shell.event(
            &mut app,
            Event::Window(iced::window::Event::RedrawRequested(
                iced::time::Instant::now(),
            )),
        );
        assert!(later.iter().filter_map(gesture).next().is_none());
        assert!(records(&app).is_empty());
        shell.event(
            &mut app,
            Event::Keyboard(keyboard::Event::ModifiersChanged(
                keyboard::Modifiers::empty(),
            )),
        );
        shell.event(
            &mut app,
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Right)),
        );
        if stays_open {
            shell.key(&mut app, Named::Escape, false);
        }
        let moved = shell.motion(&mut app, shifted);
        let g = moved
            .iter()
            .find_map(gesture)
            .expect("unpressed motion after the pan");
        assert_eq!(g.kind, SurfaceGestureKind::Viewport);
        assert!(!g.sample.pressed);
        let output = records(&app);
        assert!(!output.contains(&cancel));
        assert!(
            output.contains(&wire(
                WorkspaceMouseKind::Motion,
                Some(WorkspacePoint {
                    x: g.sample.content_x,
                    y: g.sample.content_y
                }),
                0
            )),
            "physical modifier release must reach native input"
        );
    }
}

#[test]
fn hover_owns_activation_in_the_same_window_batch_until_latched_closed() {
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    let chooser = model_card::chooser_id(FeatureId::Train);
    shell.focus(&app, chooser);
    let position = shell.bounds(&app, status::TRIGGER_ID).center();
    let cursor = mouse::Cursor::Available(position);
    let events = [
        (Event::Mouse(mouse::Event::CursorMoved { position }), cursor),
        (Shell::named_key(Named::Enter, false), cursor),
        (Shell::named_key(Named::Space, false), cursor),
    ];
    let messages = shell.events(&mut app, &events);
    assert!(app.status.open);
    assert!(!messages.iter().any(|m| matches!(m, Message::Workspace(_))));
    shell.key(&mut app, Named::Escape, false);
    assert!(!app.status.open);
    let messages = shell.events(&mut app, &events[..2]);
    assert!(!app.status.open);
    assert_eq!(
        messages
            .iter()
            .filter(|m| matches!(
                m,
                Message::Workspace(crate::view::router::Message::Train(
                    crate::view::train::Message::Model(model_card::Message::TogglePresets)
                ))
            ))
            .count(),
        1
    );

    for (opening, press_first) in [
        (status::Opening::Mouse, false),
        (status::Opening::Mouse, true),
        (status::Opening::Touch, false),
    ] {
        shell.move_to(&mut app, chooser);
        let (press, release) = match opening {
            status::Opening::Mouse => (
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
            ),
            status::Opening::Touch => (
                Event::Touch(iced::touch::Event::FingerPressed {
                    id: iced::touch::Finger(1),
                    position,
                }),
                Event::Touch(iced::touch::Event::FingerLifted {
                    id: iced::touch::Finger(1),
                    position,
                }),
            ),
            _ => unreachable!(),
        };
        let mut click = [events[0].clone(), (press, cursor), (release, cursor)];
        if press_first {
            click.swap(0, 1);
        }
        let messages = shell.events(&mut app, &click);
        let activations = messages
            .iter()
            .filter_map(|m| match m {
                Message::Status(status::Message::Activate(control, kind)) => {
                    Some((*control, *kind))
                }
                _ => None,
            })
            .collect::<Vec<_>>();
        assert_eq!(activations, [(status::Control::Trigger, opening)]);
        assert!(!messages.iter().any(|m| matches!(m, Message::Workspace(_))));
        assert!(app.status.open);
        shell.key(&mut app, Named::Escape, false);
    }
}

#[test]
fn passive_status_retains_anonymous_text_focus_and_named_field_selection() {
    use crate::view::{live, router};
    let (mut app, mut shell, _records) = fixture(FeatureId::Live);
    let apply = shell.bounds(&app, "live.rate.apply");
    shell.motion(&mut app, iced::Point::new(apply.x - 14.0, apply.center_y()));
    for event in [
        mouse::Event::ButtonPressed(mouse::Button::Left),
        mouse::Event::ButtonReleased(mouse::Button::Left),
    ] {
        shell.event(&mut app, Event::Mouse(event));
    }
    assert_eq!(shell.focused(&app), [None]);
    let before = shell
        .type_char(&mut app, '3')
        .into_iter()
        .find_map(|m| match m {
            Message::Workspace(router::Message::Live(live::Message::CustomRate(value))) => {
                Some(value)
            }
            _ => None,
        })
        .unwrap();
    shell.move_to(&mut app, status::TRIGGER_ID);
    assert!(app.status.open);
    shell.key(&mut app, Named::Escape, false);
    assert_eq!(shell.focused(&app), [None]);
    assert!(shell.type_char(&mut app, '2').iter().any(|m| matches!(m, Message::Workspace(router::Message::Live(live::Message::CustomRate(value))) if *value == format!("{before}2"))));

    const PROFILE: &str = "live.profile.name";
    let bounds = shell.inspect(&app).private_field_bounds(PROFILE).unwrap();
    shell.click(&mut app, PROFILE);
    for c in "abcdef".chars() {
        shell.type_char(&mut app, c);
    }
    shell.event(
        &mut app,
        Event::Keyboard(keyboard::Event::ModifiersChanged(
            keyboard::Modifiers::SHIFT,
        )),
    );
    for _ in 0..2 {
        shell.key(&mut app, Named::ArrowLeft, true);
    }
    shell.event(
        &mut app,
        Event::Keyboard(keyboard::Event::ModifiersChanged(
            keyboard::Modifiers::empty(),
        )),
    );
    shell.move_to(&mut app, status::TRIGGER_ID);
    assert!(app.status.open);
    assert_eq!(
        shell.inspect(&app).private_field_bounds(PROFILE),
        Some(bounds)
    );
    // A delayed edit operation aimed at the background must see no eligible field.
    shell.ui(&app, |ui, r| {
        ui.operate(
            r,
            &mut widget::operation::text_input::select_all::<()>(PROFILE.into()),
        )
    });
    shell.tab(&mut app, false, status::CLOSE_ID);
    shell.key(&mut app, Named::Escape, false);
    assert_eq!(shell.focused(&app), [Some(widget::Id::new(PROFILE))]);
    shell.type_char(&mut app, 'x');
    struct ProfileText(String);
    impl widget::Operation for ProfileText {
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            visit(self);
        }
        fn field(
            &mut self,
            id: Option<&widget::Id>,
            _: Rectangle,
            field: widget::operation::Field<'_>,
        ) {
            if id == Some(&widget::Id::new(PROFILE))
                && let widget::operation::Field::TextInput(state) = field
            {
                self.0 = state.text().to_owned();
            }
        }
    }
    let mut text = ProfileText(String::new());
    shell.ui(&app, |ui, r| ui.operate(r, &mut text));
    assert_eq!(text.0, "abcdx");
}

#[test]
fn workflow_radios_keep_keyboard_focus_only_for_the_same_editable_choice() {
    use crate::generated::ComputePrecision;
    use crate::view::{router, train, workflow::gpu};
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    shell.focus(&app, "train.precision.fp32");
    shell.tab(&mut app, false, "train.precision.fp16");
    shell.tab(&mut app, true, "train.precision.fp32");
    shell.width = 1020.0;
    assert_eq!(
        shell.focused(&app),
        [Some(widget::Id::new("train.precision.fp32"))]
    );
    assert_eq!(shell.cursor, mouse::Cursor::Unavailable);

    let activations = |messages: &[Message]| {
        messages
            .iter()
            .filter(|m| {
                matches!(
                    m,
                    Message::Workspace(router::Message::Train(train::Message::Gpu(
                        gpu::Message::Precision(ComputePrecision::Float32)
                    )))
                )
            })
            .count()
    };
    for key in [Named::Enter, Named::Space] {
        let first = Shell::named_key(key, false);
        let mut repeated = first.clone();
        let Event::Keyboard(keyboard::Event::KeyPressed { repeat, .. }) = &mut repeated else {
            unreachable!()
        };
        *repeat = true;
        let Event::Keyboard(keyboard::Event::KeyPressed {
            key,
            modified_key,
            physical_key,
            location,
            modifiers,
            ..
        }) = &first
        else {
            unreachable!()
        };
        let release = Event::Keyboard(keyboard::Event::KeyReleased {
            key: key.clone(),
            modified_key: modified_key.clone(),
            physical_key: *physical_key,
            location: *location,
            modifiers: *modifiers,
        });
        let cycle = [first, repeated, release].map(|event| (event, mouse::Cursor::Unavailable));
        assert_eq!(activations(&shell.widget_input(&app, &cycle)), 1);
    }
    app.model.workflow.training.as_mut().unwrap().local.active = true;
    assert!(shell.focused(&app).is_empty());
    shell.focus(&app, "train.precision.fp32");
    assert!(shell.focused(&app).is_empty());
    assert_eq!(activations(&shell.key(&mut app, Named::Space, false)), 0);
    app.model.workflow.training.as_mut().unwrap().local.active = false;
    assert!(shell.focused(&app).is_empty());
    shell.focus(&app, "train.precision.bf16");
    app.workspace.select(FeatureId::Predict);
    app.model.set_foreground_feature(FeatureId::Predict);
    assert!(shell.focused(&app).is_empty());
    assert!(
        !shell
            .key(&mut app, Named::Enter, false)
            .iter()
            .any(|m| matches!(m, Message::Workspace(_)))
    );
}

#[test]
fn replacing_or_disabling_a_radio_in_the_same_slot_retires_its_focus() {
    let (_, mut shell, _records) = fixture(FeatureId::Train);
    let mut cache = Cache::new();
    for (id, enabled, set_focus, expected) in [
        ("first", true, true, vec!["first"]),
        ("first", true, false, vec!["first"]),
        ("replacement", true, false, vec![]),
        ("replacement", true, true, vec!["replacement"]),
        ("replacement", false, false, vec![]),
        ("replacement", true, false, vec![]),
    ] {
        let radio = crate::view::shared::controls::radio_choice(
            id,
            "Choice",
            false,
            enabled.then_some(id),
            "ignored",
        );
        let mut ui =
            UserInterface::build(radio, Size::new(200.0, 40.0), cache, &mut shell.renderer);
        if set_focus {
            ui.operate(
                &shell.renderer,
                &mut widget::operation::focusable::focus(id.into()),
            );
        }
        let mut messages = Vec::new();
        ui.update(
            &iced::window::Headless,
            &iced_runtime::core::shell::Waker::noop(),
            &[(
                Shell::named_key(Named::Enter, false),
                mouse::Cursor::Unavailable,
            )],
            mouse::Cursor::Unavailable,
            &mut shell.renderer,
            &mut messages,
        );
        assert_eq!(messages, expected);
        cache = ui.into_cache();
    }
}

#[test]
fn explore_detail_reserves_gallery_layout_and_excludes_covered_focus() {
    use crate::view::explore;
    let (mut app, mut shell, _records) = fixture(FeatureId::Explore);
    crate::presentation_surface::reset_test_releases();
    let (model, frame) = crate::view_model::test_support::explore_presentation();
    app.model = model;
    let gpu = crate::generated::constraint_workflowsexploredeviceid()
        .stable_field_id
        .to_string();
    let before = shell.bounds(&app, explore::DATASET_PANE_ID);
    shell.focus(&app, gpu.clone());
    assert_eq!(shell.focused(&app), [Some(widget::Id::from(gpu.clone()))]);
    assert!(crate::presentation_surface::accept_publication(frame));
    shell.surface = crate::presentation_surface::metadata::surface(frame);
    assert_eq!(shell.bounds(&app, explore::DATASET_PANE_ID), before);
    shell.focus(&app, gpu.clone());
    assert!(shell.focused(&app).is_empty());
    shell.focus(&app, explore::DETAIL_CLOSE_ID);
    shell.tab(&mut app, false, explore::DETAIL_FIT_ID);
    shell.tab(&mut app, true, explore::DETAIL_CLOSE_ID);
    shell.surface = None;
    crate::presentation_surface::retire_publication(frame);
    assert_eq!(shell.bounds(&app, explore::DATASET_PANE_ID), before);
    shell.focus(&app, gpu.clone());
    assert_eq!(shell.focused(&app), [Some(widget::Id::from(gpu))]);
}

#[test]
fn keyboard_assist_preview_waits_for_explicit_apply_or_discard() {
    use crate::application_codec::IntoApplicationValue;
    use crate::generated::LiveClassEditOrLiveRegionEditOrLiveLayerEditOrLiveSeedEditOrLiveGainEditOrLivePolicyResetOrLiveCropRuleEditVariant as Mutation;
    use crate::generated::*;
    use crate::transport_connection::CapturedRecord;
    for (action, delivery) in [
        ("live.assist.apply", LiveEditDelivery::Apply),
        ("live.assist.cancel", LiveEditDelivery::Cancel),
    ] {
        let (mut app, mut shell, mut records) = fixture(FeatureId::Live);
        let snapshot = app.model.settings_snapshot.as_mut().unwrap();
        snapshot.livepolicyversion = 1;
        let version = snapshot.livepolicyversion;
        let mut layer = default_liveassistlayer().unwrap();
        layer.id.value = 3;
        layer.recipe.connected = true;
        layer.recipe.brushhardness = 0.5;
        snapshot.settingsstate.workflows.live.policy.layers = vec![layer.clone()];
        app.settings.install(snapshot);
        for id in ["live.panel.Assist", "live.assist.layer.3"] {
            shell.focus(&app, "live.assist.layer.3.brush-hardness.value");
            assert!(shell.focused(&app).is_empty());
            shell.focus(&app, id);
            shell.key(&mut app, Named::Enter, false);
        }
        shell.focus(&app, "live.assist.layer.3.brush-radius.value");
        shell.tab(&mut app, false, "live.assist.layer.3.brush-hardness.value");
        assert_eq!(shell.cursor, mouse::Cursor::Unavailable);
        shell.type_char(&mut app, '7');
        shell.key(&mut app, Named::Enter, false);
        let mut policy_message = || {
            while let Ok(record) = records.try_recv() {
                if let CapturedRecord::Intent(intent) = record
                    && decode_application_intent_endpoint(intent.endpoint_id)
                        == Some(ApplicationIntentEndpoint::LiveEditPolicy)
                {
                    return Some(intent);
                }
            }
            None
        };
        let preview = policy_message().expect("typed assist preview");
        layer.recipe.brushhardness = 0.57;
        assert_eq!(
            preview,
            encode_live_EditPolicy(
                preview.correlation,
                LivePolicyEdit {
                    version,
                    delivery: LiveEditDelivery::Preview,
                    mutation: Mutation::LiveLayerEdit(LiveLayerEdit {
                        operation: LiveListOperation::Replace,
                        index: 0,
                        destination: 0,
                        value: Some(layer)
                    })
                }
            )
            .record
        );
        let result = Ok(app
            .model
            .live_snapshot
            .as_ref()
            .unwrap()
            .clone()
            .into_application_transport_value());
        app.reduce_reply(IntentReply {
            correlation: preview.correlation,
            result,
        });
        assert!(policy_message().is_none());
        let installed = &app
            .model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live;
        assert_eq!(installed.policy.layers[0].recipe.brushhardness, 0.5);
        shell.focus(&app, action);
        shell.key(&mut app, Named::Enter, false);
        let settled = policy_message().expect("explicit assist action");
        assert_eq!(
            settled,
            encode_live_EditPolicy(
                settled.correlation,
                LivePolicyEdit {
                    version,
                    delivery,
                    mutation: Mutation::LivePolicyReset(LivePolicyReset {})
                }
            )
            .record
        );
    }
}

#[test]
fn annotation_source_and_output_actions_activate_by_keyboard() {
    use crate::generated::{
        ExploreMode, PresentationSourceKind, constraint_workflowsannotateoutputdir,
    };
    use crate::view::{annotation, router};
    let (mut app, mut shell, _) = fixture(FeatureId::Annotate);
    let explore = app.model.explore.snapshot.as_mut().unwrap();
    explore.mode = ExploreMode::Detail;
    explore.selectedimage = Some(0);
    explore.frame =
        crate::view_model::test_support::visual_frame(PresentationSourceKind::Explore, 1);
    let snapshot = app.model.annotation.snapshot.as_mut().unwrap();
    snapshot.ready = true;
    snapshot.ui.documentrevision = 1;
    let output = constraint_workflowsannotateoutputdir().stable_field_id;
    let mut activate = |id: widget::Id| {
        shell.focus(&app, id.clone());
        assert_eq!(shell.focused(&app), [Some(id)]);
        let events = [(
            Shell::named_key(Named::Enter, false),
            mouse::Cursor::Unavailable,
        )];
        let mut messages = shell
            .widget_input(&app, &events)
            .into_iter()
            .filter_map(|message| match message {
                Message::Workspace(router::Message::Annotation(m)) => Some(m),
                _ => None,
            });
        let action = messages.next().expect("keyboard action");
        assert!(messages.next().is_none());
        action
    };
    assert!(
        matches!(activate(format!("dialog.{output}").into()), annotation::Message::DialogRequested(id) if id == output)
    );
    assert!(matches!(
        activate("annotation.open".into()),
        annotation::Message::OpenRequested
    ));
    assert!(matches!(
        activate("annotation.load".into()),
        annotation::Message::LoadRequested
    ));
}

#[test]
fn contextual_annotation_commands_retire_an_accepted_press_with_its_owner() {
    use crate::generated::AnnotationSidebarCommand;
    use crate::view::{annotation, router};
    use crate::view_model::test_support::annotation_object;
    let assist = "annotation.command.Assist";
    let delete = "annotation.command.Delete";
    let command = |message: &Message| match message {
        Message::Workspace(router::Message::Annotation(annotation::Message::Sidebar(
            annotation::sidebar::Message::Sidebar(command),
        ))) => Some(*command),
        _ => None,
    };
    let (mut app, mut shell, _) = fixture(FeatureId::Annotate);
    let snapshot = app.model.annotation.snapshot.as_mut().unwrap();
    snapshot.ready = true;
    snapshot.ui.documentrevision = 24;
    snapshot.ui.scene.objects = vec![annotation_object(0)];
    snapshot.ui.editor.selectedobject = Some(0);
    app.workspace.rebase_annotation(&app.model);
    for touch in [false, true] {
        app.model
            .annotation
            .snapshot
            .as_mut()
            .unwrap()
            .ui
            .editor
            .assistavailable = true;
        shell.reveal(&mut app, assist);
        shell.move_to(&mut app, assist);
        let position = shell.bounds(&app, assist).center();
        let press = if touch {
            Event::Touch(iced::touch::Event::FingerPressed {
                id: iced::touch::Finger(1),
                position,
            })
        } else {
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
        };
        assert!(
            shell
                .event(&mut app, press)
                .iter()
                .all(|m| command(m).is_none())
        );
        assert_eq!(shell.focused(&app), [Some(widget::Id::new(assist))]);
        app.model
            .annotation
            .snapshot
            .as_mut()
            .unwrap()
            .ui
            .editor
            .assistavailable = false;
        let replacement = shell.bounds(&app, delete);
        assert!(
            replacement.contains(position),
            "replacement command must occupy the pressed cell"
        );
        let release = if touch {
            Event::Touch(iced::touch::Event::FingerLifted {
                id: iced::touch::Finger(1),
                position,
            })
        } else {
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left))
        };
        assert!(
            shell
                .event(&mut app, release)
                .iter()
                .all(|m| command(m).is_none())
        );
        assert!(shell.focused(&app).is_empty());
        assert!(
            shell
                .key(&mut app, Named::Enter, false)
                .iter()
                .all(|m| command(m).is_none())
        );
    }
    shell.focus(&app, delete);
    shell.width = 1020.0;
    assert_eq!(shell.focused(&app), [Some(widget::Id::new(delete))]);
    assert_eq!(
        shell
            .key(&mut app, Named::Space, false)
            .iter()
            .filter_map(command)
            .collect::<Vec<_>>(),
        [AnnotationSidebarCommand::Delete]
    );
    app.model.annotation.snapshot.as_mut().unwrap().ready = false;
    assert!(shell.focused(&app).is_empty());
    assert!(
        shell
            .key(&mut app, Named::Enter, false)
            .iter()
            .all(|m| command(m).is_none())
    );
}

#[test]
fn annotation_traversal_reveals_each_focused_list_choice() {
    use crate::generated::{AnnotationColor, ClassName};
    use crate::view::{annotation, router, shared::scroll::FindControl};
    use crate::view_model::test_support::annotation_object;
    for width in [1500.0, 1020.0] {
        let (mut app, mut shell, _) = fixture(FeatureId::Annotate);
        shell.width = width;
        let snapshot = app.model.annotation.snapshot.as_mut().unwrap();
        snapshot.ready = true;
        snapshot.ui.documentrevision = 24;
        snapshot.ui.scene.objects = (0..50).map(|i| annotation_object(i % 6)).collect();
        snapshot.ui.scene.categories = (0..12)
            .map(|i| ClassName {
                value: format!("Class {i}"),
            })
            .collect();
        snapshot.ui.scene.palette = vec![
            AnnotationColor {
                hue: 30.0,
                saturation: 1.0,
                value: 1.0
            };
            12
        ];
        let visible_focus = |shell: &mut Shell, app: &App, id: widget::Id| {
            assert_eq!(shell.focused(app), vec![Some(id.clone())]);
            let mut find = FindControl::new(id);
            shell.ui(app, |ui, renderer| {
                ui.operate(renderer, &mut widget::operation::black_box(&mut find))
            });
            use widget::Operation;
            let widget::operation::Outcome::Some(bounds) = find.finish() else {
                panic!("missing focused row")
            };
            let clip = bounds.visible().unwrap();
            assert!(
                (clip.width - bounds.target.width).abs() < 0.1
                    && (clip.height - bounds.target.height).abs() < 0.1
            );
        };
        shell.focus(&app, "annotation.class.0");
        for i in 1..12 {
            shell.key(&mut app, Named::Tab, false);
            visible_focus(&mut shell, &app, format!("annotation.class.{i}").into());
        }
        for i in (0..11).rev() {
            shell.key(&mut app, Named::Tab, true);
            visible_focus(&mut shell, &app, format!("annotation.class.{i}").into());
        }
        shell.focus(&app, "annotation.object.0");
        for i in 1..50 {
            shell.key(&mut app, Named::Tab, false);
            visible_focus(&mut shell, &app, format!("annotation.object.{i}").into());
        }
        assert_eq!(
            app.model
                .annotation
                .snapshot
                .as_ref()
                .unwrap()
                .ui
                .documentrevision,
            24
        );
        let activation = shell.key(&mut app, Named::Enter, false);
        assert!(activation.iter().any(|message| matches!(
            message,
            Message::Workspace(router::Message::Annotation(annotation::Message::Sidebar(
                annotation::sidebar::Message::ObjectSelected(49)
            )))
        )));
    }
}
