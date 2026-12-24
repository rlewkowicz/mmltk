use super::*;

mod epochs;
mod gallery;
mod train;
mod workflows;
use crate::generated::{
    ApplicationEvent, FileDialogAction, FileDialogBrowse, FileDialogMode, FileDialogSnapshot,
};
use crate::transport_connection::{Capture, CapturedRecord};
use crate::view::{file_dialog, settings, status, workflow::model_card};
use iced::advanced::{mouse, renderer::Headless, widget};
use iced::futures::{StreamExt, executor::block_on};
use iced::keyboard::{self, key::Named};
use iced::{Event, Rectangle, Size};
use iced_runtime::{Action, UserInterface, user_interface::Cache};

fn expect_request<I: crate::generated::request::Intent>(capture: &mut Capture, expected: I) -> u64 {
    let Ok(CapturedRecord::Intent(actual)) = capture.try_recv() else {
        panic!("missing {:?} request", I::ENDPOINT)
    };
    let correlation = actual.correlation;
    let expected = expected.encode(correlation);
    // Captures have traversed CBOR, where a positive i32 and the same
    // unsigned integer share the same representation. Compare full records
    // at that boundary, including the reflected field and operation IDs.
    assert_eq!(actual.encode().unwrap(), expected.record.encode().unwrap());
    assert!(capture.try_recv().is_err());
    correlation
}

/// Retain the real shell's Iced cache across rebuilds. Widget tasks run against
/// that tree, including operations deferred until a window batch is reduced.
struct Shell {
    width: f32,
    height: f32,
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
                &app.picker,
            ),
            Size::new(self.width, self.height),
            std::mem::take(&mut self.cache),
            &mut self.renderer,
        );
        let result = visit(&mut ui, &mut self.renderer);
        self.cache = ui.into_cache();
        result
    }
    fn present(&mut self, app: &App, offered: Surface) {
        use crate::presentation_surface as surface;
        self.surface = Some(offered);
        let frame = offered.frame.unwrap();
        surface::complete_sample(frame);
        surface::reconcile_completed(offered, &app.model);
        self.screenshot(app);
        surface::reconcile_completed(offered, &app.model);
        assert_eq!(surface::retained_surface().unwrap().frame, Some(frame));
    }
    fn screenshot(&mut self, app: &App) -> Vec<u8> {
        let size = Size::new(self.width as u32, self.height as u32);
        self.ui(app, |ui, renderer| {
            ui.draw(
                renderer,
                &theme(app),
                &Default::default(),
                mouse::Cursor::Unavailable,
            );
            renderer.screenshot(
                &iced::widget::shader::Viewport::with_physical_size(size, 1.0),
                iced::Color::BLACK,
            )
        })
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
                    Action::Output(message) => self.reduce(app, message),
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
            self.reduce(app, message);
        }
        messages
    }
    fn reduce(&mut self, app: &mut App, message: Message) {
        let task = update(app, message);
        self.effects(app, task);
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
            Named::Backspace => keyboard::key::Code::Backspace,
            Named::Space => keyboard::key::Code::Space,
            Named::Tab => keyboard::key::Code::Tab,
            Named::Escape => keyboard::key::Code::Escape,
            Named::ArrowLeft => keyboard::key::Code::ArrowLeft,
            Named::ArrowDown => keyboard::key::Code::ArrowDown,
            Named::ArrowUp => keyboard::key::Code::ArrowUp,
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
            text: (named == Named::Tab).then(|| "\t".into()),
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
        let task = inspector::update(inspector::Message::Inspect(1), 1.0, 0, &app.model);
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
    fn measured(
        &mut self,
        app: &App,
        id: widget::Id,
    ) -> crate::view::shared::scroll::ControlBounds {
        use widget::Operation;
        let mut find = crate::view::shared::scroll::FindControl::new(id.clone());
        self.ui(app, |ui, r| {
            ui.operate(r, &mut widget::operation::black_box(&mut find))
        });
        let widget::operation::Outcome::Some(Some(bounds)) = find.finish() else {
            panic!("missing {id:?}")
        };
        assert!(
            bounds.target.width > 0.0 && bounds.target.height > 0.0,
            "empty {id:?}: {bounds:?}"
        );
        bounds
    }
    fn label(&mut self, app: &App, id: &'static str) -> String {
        use widget::Operation;

        #[derive(Default)]
        struct Text(String);
        impl widget::Operation<String> for Text {
            fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation<String>)) {
                visit(self);
            }
            fn text(&mut self, _: Option<&widget::Id>, _: Rectangle, content: &str) {
                self.0.push_str(content);
            }
            fn finish(&self) -> widget::operation::Outcome<String> {
                widget::operation::Outcome::Some(self.0.clone())
            }
        }

        let mut read = widget::operation::scope(id.into(), Text::default());
        self.ui(app, |ui, renderer| {
            ui.operate(renderer, &mut widget::operation::black_box(&mut read))
        });
        let widget::operation::Outcome::Some(text) = read.finish() else {
            panic!("missing label at {id}")
        };
        text
    }
    fn field(&mut self, app: &App, id: impl Into<widget::Id>) -> String {
        struct FieldText(widget::Id, Option<String>);
        impl widget::Operation for FieldText {
            fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
                visit(self);
            }
            fn field(
                &mut self,
                id: Option<&widget::Id>,
                _: Rectangle,
                field: widget::operation::Field<'_>,
            ) {
                if id == Some(&self.0)
                    && let widget::operation::Field::TextInput(state) = field
                {
                    self.1 = Some(state.text().to_owned());
                }
            }
        }
        let mut text = FieldText(id.into(), None);
        self.ui(app, |ui, r| ui.operate(r, &mut text));
        text.1.expect("missing text field")
    }
    fn bounds(&mut self, app: &App, id: &'static str) -> Rectangle {
        self.measured(app, id.into()).target
    }
    fn visible_focus(&mut self, app: &App, id: widget::Id, panes: &[&'static str]) {
        assert_eq!(self.focused(app), [Some(id.clone())]);
        let bounds = self.measured(app, id);
        let measured: Vec<_> = bounds
            .ancestors
            .iter()
            .filter_map(|pane| pane.id.clone())
            .collect();
        let expected: Vec<_> = panes.iter().copied().map(widget::Id::new).collect();
        assert_eq!(
            measured, expected,
            "scroll ancestors from the shell to the focused control"
        );
        let screen = Rectangle::with_size(Size::new(self.width, self.height));
        assert_eq!(bounds.root, screen);
        // Nested f32 translations can differ by less than a thousandth of a
        // logical pixel at a clamped edge. Check the root and each ancestor
        // independently with the same arithmetic tolerance.
        const EPSILON: f32 = 0.001;
        assert!(
            bounds.target.is_within(&screen.expand(EPSILON)),
            "focused control must fit the window: {bounds:?}"
        );
        for (depth, pane) in bounds.ancestors.iter().enumerate() {
            assert!(
                bounds.target.is_within(&pane.bounds.expand(EPSILON)),
                "focused control {:?} exceeds scroll ancestor {depth} {:?} at {:?}",
                bounds.target,
                pane.id,
                pane.bounds,
            );
        }
        let visible = bounds
            .visible()
            .expect("focused control is visible through its ancestor clips");
        assert!(
            (visible.width - bounds.target.width).abs() < EPSILON
                && (visible.height - bounds.target.height).abs() < EPSILON,
            "focused control {:?} must fit its exposed rectangle {visible:?}",
            bounds.target
        );
    }
    fn reveal(&mut self, app: &mut App, id: impl Into<widget::Id>) {
        use crate::view::shared::scroll::{measure_control, reveal_measured};
        let id = id.into();
        self.effects(
            app,
            measure_control(id.clone())
                .and_then(move |bounds| reveal_measured(id.clone(), &bounds, |b| Some(b.target))),
        );
    }
    fn move_to(&mut self, app: &mut App, id: impl Into<widget::Id>) {
        let position = self.measured(app, id.into()).target.center();
        self.motion(app, position);
    }
    fn motion(&mut self, app: &mut App, position: iced::Point) -> Vec<Message> {
        self.cursor = mouse::Cursor::Available(position);
        self.event(app, Event::Mouse(mouse::Event::CursorMoved { position }))
    }
    fn click(&mut self, app: &mut App, id: impl Into<widget::Id>) -> Vec<Message> {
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

fn shell() -> Shell {
    Shell {
        width: 1500.0,
        height: 1100.0,
        renderer: block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("shell input requires the container renderer"),
        surface: None,
        cache: Cache::new(),
        cursor: mouse::Cursor::Unavailable,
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
    let shell = shell();
    (app, shell, records)
}

#[test]
fn each_visible_workspace_owns_its_redraw_demand() {
    use crate::generated::{LiveCaptureMode, LiveHoldPhase};
    use crate::presentation_surface::{self as surface, labels::SELF_REQUESTS};
    use crate::view_model::test_support::{
        explore_presentation, gallery_layout, live_image, live_surface, screen_editing,
    };
    let _renderer_cleanup = surface::TestRendererCleanup;
    surface::reset_test_releases();
    let (mut app, mut shell, _records) = fixture(FeatureId::Export);
    app.settings
        .state_mut()
        .draft
        .as_mut()
        .unwrap()
        .ui
        .showworkspaceperformance = false;
    let next_frame = |app: &App, shell: &mut Shell, expected| {
        SELF_REQUESTS.set(0);
        let event = Event::Window(iced::window::Event::RedrawRequested(
            iced::time::Instant::now(),
        ));
        shell.widget_input(app, &[(event, mouse::Cursor::Unavailable)]);
        assert_eq!(
            SELF_REQUESTS.get(),
            expected,
            "{:?}",
            app.workspace.active()
        );
    };

    for feature in [
        FeatureId::Export,
        FeatureId::Predict,
        FeatureId::Annotate,
        FeatureId::Validate,
        FeatureId::Explore,
        FeatureId::Live,
    ] {
        app.workspace.select(feature);
        app.model.set_foreground_feature(feature);
        next_frame(&app, &mut shell, 0);
        next_frame(&app, &mut shell, 0);
    }
    // Picker and following feeds wake when their graphics offers arrive.
    app.model.live_snapshot = Some(screen_editing());
    next_frame(&app, &mut shell, 0);
    app.model.live_snapshot.as_mut().unwrap().capture.mode = LiveCaptureMode::Processing;
    next_frame(&app, &mut shell, 0);
    app.model.live_snapshot.as_mut().unwrap().hold = LiveHoldPhase::Held;
    next_frame(&app, &mut shell, 0);
    app.model.live_snapshot.as_mut().unwrap().running = false;
    next_frame(&app, &mut shell, 0);
    app.settings
        .state_mut()
        .draft
        .as_mut()
        .unwrap()
        .ui
        .showworkspaceperformance = true;
    // The meter schedules a deadline rather than another animation frame.
    next_frame(&app, &mut shell, 0);
    app.settings
        .state_mut()
        .draft
        .as_mut()
        .unwrap()
        .ui
        .showworkspaceperformance = false;
    next_frame(&app, &mut shell, 0);

    let state = app.model.live_snapshot.as_mut().unwrap();
    state.running = true;
    state.heldselection = 7;
    let mut held = live_image(state, 1, false);
    held.analyzed = true;
    state.heldframe = Some(held.frame.clone());
    let incumbent = live_surface(&held, 1);
    assert!(surface::accept_publication(incumbent.frame.unwrap()));
    shell.present(&app, incumbent);
    next_frame(&app, &mut shell, 0);
    app.model.live_snapshot.as_mut().unwrap().assistpending = true;
    next_frame(&app, &mut shell, 1);
    let state = app.model.live_snapshot.as_mut().unwrap();
    state.assistpending = false;
    state.view.revision += 1;
    // The accepted edit has not produced a different graphics authorization yet.
    next_frame(&app, &mut shell, 1);
    app.model.live_snapshot.as_mut().unwrap().viewfailure = "Held view refused".into();
    next_frame(&app, &mut shell, 0);
    let state = app.model.live_snapshot.as_mut().unwrap();
    state.viewfailure.clear();
    state.view.revision += 1;
    next_frame(&app, &mut shell, 1);
    let state = app.model.live_snapshot.as_mut().unwrap();
    let mut result = live_image(state, 2, false);
    result.analyzed = true;
    state.heldframe = Some(result.frame.clone());
    let replacement = live_surface(&result, 2);
    assert!(surface::accept_publication(replacement.frame.unwrap()));
    shell.present(&app, replacement);
    next_frame(&app, &mut shell, 0);
    let state = app.model.live_snapshot.as_mut().unwrap();
    state.view.revision += 1;
    state.cancellationrequested = true;
    next_frame(&app, &mut shell, 0);
    let state = app.model.live_snapshot.as_mut().unwrap();
    state.cancellationrequested = false;
    state.heldselection += 1;
    let mut replacement = result.frame.clone();
    replacement.revision += 1;
    state.heldframe = Some(replacement);
    next_frame(&app, &mut shell, 0);

    surface::retire_samples();
    surface::reset_test_releases();
    let (model, frame) = explore_presentation();
    app.workspace.select(FeatureId::Explore);
    app.model = model;
    assert!(crate::presentation_surface::accept_publication(frame));
    shell.surface = crate::presentation_surface::metadata::surface(frame);
    next_frame(&app, &mut shell, 0);
    app.model.explore.snapshot.as_mut().unwrap().renderpending = true;
    next_frame(&app, &mut shell, 1);
    app.model.explore.snapshot.as_mut().unwrap().renderpending = false;
    shell.width = 1220.0;
    next_frame(&app, &mut shell, 0);
    surface::retire_publication(frame);

    // Alternate a covered gallery and a visible gallery. In both cases a new
    // offer is authorized while the previous atlas is still physically drawable.
    let mut previous = None;
    for (sequence, count) in [(2, 0), (3, 1), (4, 0)] {
        let snapshot = app.model.explore.snapshot.as_mut().unwrap();
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.order.matchingcount = count;
        snapshot.order.visibleindices = (0..count).collect();
        snapshot.gallery.slots = vec![true; count as usize];
        snapshot.dataset.imagecount = 1;
        let source = crate::view_model::test_support::visual_frame(
            crate::generated::PresentationSourceKind::Explore,
            sequence,
        );
        snapshot.viewport.extent = source.extent.clone();
        snapshot.viewport.columns = 4;
        snapshot.viewport.rowcount = 3;
        snapshot.viewport.firstrow = 0;
        gallery_layout(snapshot);
        let image = crate::generated::ExploreImageMetadata::fixture(snapshot, source);
        let candidate = surface::FrameReady {
            content_sequence: sequence,
            presentation_revision: frame.presentation_revision + sequence,
            slot: (sequence % 2) as u32,
            ..frame
        };
        surface::metadata::install_explore(candidate, &image);
        assert!(surface::accept_publication(candidate));
        let offered = surface::metadata::surface(candidate).unwrap();
        shell.surface = Some(offered);
        surface::authorize_draw(Some(candidate));
        if let Some((prior, prior_count)) = previous {
            let (shown, content) = surface::gallery::displayed().unwrap();
            assert_eq!(shown.frame, Some(prior));
            assert_eq!(content.metadata.order.matchingcount, prior_count);
            assert!(!surface::has_live_read(candidate));
            next_frame(&app, &mut shell, usize::from(prior_count != 0));
        }
        shell.present(&app, offered);
        let (shown, content) = surface::gallery::displayed().unwrap();
        assert_eq!(shown.frame, Some(candidate));
        assert_eq!(content.metadata.order.matchingcount, count);
        next_frame(&app, &mut shell, 0);
        previous = Some((candidate, count));
    }
}

#[test]
fn ordinary_form_restores_its_absolute_scroll_after_each_bounded_editor() {
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    shell.height = 310.0;
    let initial = shell.measured(&app, "train.card.model".into()).target.y;
    shell.effects(
        &mut app,
        iced::widget::operation::scroll_by(
            crate::view::PAGE_SCROLL_ID,
            iced::widget::operation::AbsoluteOffset { x: 0.0, y: 164.0 },
        ),
    );
    let scrolled = shell.measured(&app, "train.card.model".into()).target.y;
    assert!(initial - scrolled >= 160.0);
    for editor in [FeatureId::Live, FeatureId::Annotate] {
        app.workspace.select(editor);
        let pane = shell.measured(&app, "workflow.setup.scroll".into());
        assert!(pane.named_clip(crate::view::PAGE_SCROLL_ID).is_none());
        assert!((pane.target.y - initial).abs() < 1.0);
        app.workspace.select(FeatureId::Train);
        assert_eq!(
            shell.measured(&app, "train.card.model".into()).target.y,
            scrolled
        );
    }
}

#[test]
fn workspace_choices_keep_the_active_route_and_existing_preferences() {
    use crate::studio::layout;
    use crate::view::navigation;
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    let saved = app.settings.draft().unwrap().ui.clone();
    assert_eq!(
        layout::resolve("retired/layout").key,
        layout::choices()[0].key
    );
    for choice in layout::choices() {
        shell.click(&mut app, status::SETTINGS_ID);
        shell.click(&mut app, format!("settings.layout.{}", choice.key));
        shell.bounds(&app, settings::CLOSE_ID);
        assert_eq!(layout::active().key, choice.key);
        let current = &app.settings.draft().unwrap().ui;
        assert_eq!(current.layoutkey, choice.key);
        assert_eq!(current.uiscale, saved.uiscale);
        assert_eq!(current.darkmode, saved.darkmode);
        assert_eq!(current.fontsize, saved.fontsize);
        shell.click(&mut app, settings::CLOSE_ID);
        assert!(!app.settings.is_open());
        assert_eq!(app.workspace.active(), FeatureId::Train);
        for feature in navigation::order() {
            let tab = shell.bounds(&app, navigation::stable_id(feature));
            assert!(
                tab.center_x() >= 0.0 && tab.center_x() < shell.width,
                "{feature:?} {tab:?}"
            );
            assert!(
                tab.center_y() >= 0.0 && tab.center_y() < shell.height,
                "{feature:?} {tab:?}"
            );
        }
        let drawer = layout::number(layout::Number::DrawerWidth) > 0.0;
        if drawer {
            shell.click(&mut app, "workspace.setup.toggle");
        }
        shell.bounds(&app, "train.card.model");
        if drawer {
            shell.click(&mut app, "workspace.setup.close");
        }
        shell.bounds(&app, "workflow.workspace");
    }
    layout::activate("");
}

#[test]
fn scale_steps_resize_the_existing_workspace_after_release() {
    use crate::studio::layout;
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    for choice in layout::choices() {
        use_layout(&mut app, choice);
        shell.click(&mut app, status::SETTINGS_ID);
        let initial = app.settings.applied_scale();
        for delta in [-0.01, 0., 0.01, 0.] {
            let scale = initial + delta;
            let previous = app.settings.applied_scale();
            shell.reduce(
                &mut app,
                Message::Settings(settings::Message::UiScaleChanged(scale)),
            );
            assert_eq!(app.settings.applied_scale(), previous);
            shell.reduce(
                &mut app,
                Message::Settings(settings::Message::UiScaleReleased),
            );
            let applied = app.settings.applied_scale();
            assert!((applied - scale).abs() < 0.0001);
            shell.width = 1500.0 / applied;
            shell.height = 950.0 / applied;
            let panel = shell.bounds(&app, "settings.modal");
            let button = shell.bounds(&app, settings::CLOSE_ID);
            assert!(button.is_within(&panel));
            let inspector = shell.measured(&app, "workflow.diagnostics".into());
            assert!(inspector.visible().is_some());
            assert!((inspector.target.x + inspector.target.width - shell.width).abs() <= 1.0);
        }
        shell.click(&mut app, settings::CLOSE_ID);
    }
    layout::activate("");
}

fn drawer_choices() -> impl Iterator<Item = &'static crate::studio::layout::Choice> {
    crate::studio::layout::choices().iter().filter(|choice| {
        choice
            .values
            .number(crate::studio::layout::Number::DrawerWidth)
            > 0.
    })
}

fn use_layout(app: &mut App, choice: &crate::studio::layout::Choice) {
    let draft = app.settings.state_mut().draft.as_mut().unwrap();
    draft.ui.layoutkey.clone_from(&choice.key);
}

const SETUP_TRIGGER: &str = "workspace.setup.toggle";
const SETUP_CLOSE: &str = "workspace.setup.close";

#[test]
fn setup_uses_the_innermost_escape_and_remains_available_during_a_job() {
    use crate::generated::RFDETR_PRESET_CATALOG;
    for drawer in drawer_choices() {
        let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
        use_layout(&mut app, drawer);
        let chooser = model_card::chooser_id(FeatureId::Train);
        let trigger = Some(widget::Id::new(SETUP_TRIGGER));
        shell.focus(&app, SETUP_TRIGGER);
        shell.key(&mut app, Named::Enter, false);
        assert!(
            shell
                .inspect(&app)
                .within(chooser, "workspace.setup.drawer")
        );
        shell.focus(&app, chooser);
        shell.key(&mut app, Named::Enter, false);
        let preset = model_card::preset_id(FeatureId::Train, &RFDETR_PRESET_CATALOG[0]);
        shell.focus(&app, preset);
        let messages = shell.key(&mut app, Named::Escape, false);
        assert!(matches!(
            messages.as_slice(),
            [Message::ModelSelection(
                FeatureId::Train,
                model_card::Message::Dismiss
            )]
        ));
        assert_eq!(shell.focused(&app), [Some(widget::Id::new(chooser))]);
        shell.key(&mut app, Named::Escape, false);
        assert_eq!(shell.focused(&app), [trigger.clone()]);
        let closed = shell.inspect(&app);
        assert!(closed.region_width("workspace.setup.drawer").is_none());
        assert!(
            !closed
                .focusable_ids()
                .iter()
                .any(|id| id == chooser || id == SETUP_CLOSE)
        );
        shell.key(&mut app, Named::Tab, false);
        assert!(!shell.focused(&app).contains(&trigger));
        app.model.workflow.training.as_mut().unwrap().local.active = true;
        shell.click(&mut app, SETUP_TRIGGER);
        shell.bounds(&app, "train.card.model");
        shell.click(&mut app, SETUP_CLOSE);
        assert_eq!(shell.focused(&app), [trigger]);
        assert!(app.model.workflow.training.as_ref().unwrap().local.active);
        assert!(!app.settings.has_local_edits());
        assert!(capture.try_recv().is_err());
    }
    crate::studio::layout::activate("");
}

#[test]
fn setup_retains_explore_input_and_delivers_changed_measurements_after_reveal() {
    use crate::studio::layout;
    use crate::view::{explore, router};
    const SEARCH: &str = "explore.dataset.classes.search";
    const ANCHOR: &str = "explore.dataset.loading.toggle";
    let position = |shell: &mut Shell, app: &App| {
        shell.bounds(app, ANCHOR).y - shell.bounds(app, explore::DATASET_SCROLL_ID).y
    };
    let redraw = |shell: &mut Shell, app: &App| {
        let event = Event::Window(iced::window::Event::RedrawRequested(
            iced::time::Instant::now(),
        ));
        shell
            .widget_input(app, &[(event, mouse::Cursor::Unavailable)])
            .into_iter()
            .find_map(|message| match message {
                Message::Workspace(router::Message::Explore(
                    measured @ explore::Message::Gallery(explore::gallery::Message::Measured {
                        ..
                    }),
                )) => Some(measured),
                _ => None,
            })
    };
    for drawer in drawer_choices() {
        let (mut app, mut shell, mut capture) = fixture(FeatureId::Explore);
        let snapshot = app.model.explore.snapshot.as_mut().unwrap();
        snapshot.ready = true;
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.dataset.identity = 1;
        snapshot.dataset.imagecount = 40;
        snapshot.order.matchingcount = 40;
        snapshot.maximumatlasextent = crate::generated::VisualExtent {
            width: 2048,
            height: 2048,
        };
        let draft = app.settings.state_mut().draft.as_mut().unwrap();
        draft.ui.layoutkey.clone_from(&drawer.key);
        draft.workflows.explore.gridwidth = 4;
        shell.height = 570.;
        let first = redraw(&mut shell, &app).expect("first visible measurement");
        app.workspace
            .explore_editor()
            .update(&mut app.model, app.settings.state_mut(), first)
            .unwrap();
        // Inspection keeps immutable field geometry under a cover. Query
        // the actual focus operation that Tab and keyboard actions use.
        let options_eligible = |shell: &mut Shell, app: &App| {
            use widget::Operation;
            let mut target =
                widget::operation::focusable::is_focused(explore::GALLERY_OPTIONS_ID.into());
            shell.ui(app, |ui, r| {
                ui.operate(r, &mut widget::operation::black_box(&mut target));
            });
            matches!(target.finish(), widget::operation::Outcome::Some(_))
        };
        assert!(options_eligible(&mut shell, &app));
        shell.click(&mut app, SETUP_TRIGGER);
        assert!(!options_eligible(&mut shell, &app));
        let initial = position(&mut shell, &app);
        shell.effects(
            &mut app,
            iced::widget::operation::scroll_by(
                explore::DATASET_SCROLL_ID,
                iced::widget::operation::AbsoluteOffset { x: 0., y: 100. },
            ),
        );
        shell.reveal(&mut app, SEARCH);
        shell.focus(&app, SEARCH);
        shell.type_char(&mut app, 'a');
        shell.type_char(&mut app, 'b');
        assert_eq!(shell.field(&app, SEARCH), "ab");
        let scrolled = position(&mut shell, &app);
        assert!(scrolled < initial);
        shell.ui(&app, |ui, r| {
            ui.operate(
                r,
                &mut widget::operation::text_input::select_all::<()>(SEARCH.into()),
            )
        });
        // Settings temporarily covers an already focused, selected field.
        app.settings.open();
        for design in [&layout::choices()[0], drawer] {
            use_layout(&mut app, design);
            shell.bounds(&app, settings::CLOSE_ID);
        }
        shell.click(&mut app, settings::CLOSE_ID);
        assert_eq!(shell.focused(&app), [Some(widget::Id::new(SEARCH))]);
        shell.type_char(&mut app, 'x');
        assert_eq!(shell.field(&app, SEARCH), "x");
        assert!((position(&mut shell, &app) - scrolled).abs() < 1.);
        shell.width -= 150.;
        app.model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .dataset
            .identity += 1;
        app.settings
            .state_mut()
            .draft
            .as_mut()
            .unwrap()
            .workflows
            .explore
            .gridwidth = 3;
        assert!(redraw(&mut shell, &app).is_none());
        shell.click(&mut app, SETUP_CLOSE);
        assert!(options_eligible(&mut shell, &app));
        assert!(
            shell
                .inspect(&app)
                .private_field_bounds(Some(SEARCH))
                .is_none()
        );
        let measured =
            redraw(&mut shell, &app).expect("sensor observes the current key and size on reveal");
        let result = app
            .workspace
            .explore_editor()
            .update(&mut app.model, app.settings.state_mut(), measured)
            .unwrap();
        let Some(explore::Outcome::ViewportChanged(request)) = result else {
            panic!("missing visible request")
        };
        assert_eq!(request.viewport.columns, 3);
        assert!(request.viewport.rowcount > 0 && request.viewport.extent.width > 0);
        assert!(redraw(&mut shell, &app).is_none());
        shell.click(&mut app, SETUP_TRIGGER);
        assert_eq!(shell.field(&app, SEARCH), "x");
        assert!((position(&mut shell, &app) - scrolled).abs() < 1.);
        assert!(capture.try_recv().is_err());
    }
    layout::activate("");
}

#[test]
fn settings_preferences_accept_tab_and_typed_values_away_from_the_sliders() {
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    shell.height = 310.0;
    shell.width = 900.0;
    shell.effects(
        &mut app,
        iced::widget::operation::scroll_by(
            crate::view::HORIZONTAL_SCROLL_ID,
            iced::widget::operation::AbsoluteOffset { x: 80.0, y: 0.0 },
        ),
    );
    shell.effects(
        &mut app,
        iced::widget::operation::scroll_by(
            crate::view::PAGE_SCROLL_ID,
            iced::widget::operation::AbsoluteOffset { x: 0.0, y: 140.0 },
        ),
    );
    let covered_page = shell.measured(&app, "train.card.model".into());
    assert!(covered_page.target.x < 0.0 && covered_page.target.y < 0.0);
    assert!(
        covered_page
            .named_clip(crate::view::HORIZONTAL_SCROLL_ID)
            .is_some()
    );
    assert!(
        covered_page
            .named_clip(crate::view::PAGE_SCROLL_ID)
            .is_some()
    );
    shell.click(&mut app, status::SETTINGS_ID);
    shell.cursor = mouse::Cursor::Unavailable;
    let pane = &[settings::PREFERENCES_SCROLL_ID];
    let last_input = "settings.text_input_font_size.input";
    let last_before = shell.bounds(&app, last_input);
    let clip = shell.bounds(&app, settings::PREFERENCES_SCROLL_ID);
    assert!(last_before.y + last_before.height > clip.y + clip.height);
    shell.tab(&mut app, false, status::TRIGGER_ID);
    for choice in crate::studio::layout::choices() {
        shell.key(&mut app, Named::Tab, false);
        shell.visible_focus(&app, format!("settings.layout.{}", choice.key).into(), pane);
    }
    for id in [
        "settings.dark_mode",
        "settings.show_fps",
        "settings.show_tooltips",
    ] {
        shell.tab(&mut app, false, id);
    }
    shell.key(&mut app, Named::Space, false);
    assert!(!app.settings.draft().unwrap().ui.showtooltips);
    shell.tab(&mut app, false, "settings.ui_scale.input");
    shell.tab(&mut app, true, "settings.show_tooltips");
    shell.key(&mut app, Named::Space, false);
    assert!(app.settings.draft().unwrap().ui.showtooltips);
    let delay_id = widget::Id::from(
        crate::generated::constraint_uitooltipdelayms()
            .stable_field_id
            .to_string(),
    );
    shell.key(&mut app, Named::Tab, false);
    shell.visible_focus(&app, delay_id.clone(), pane);
    shell.tab(&mut app, false, "settings.ui_scale.input");
    shell.visible_focus(&app, "settings.ui_scale.input".into(), pane);
    let scale = app.settings.applied_scale();
    shell.type_char(&mut app, '.');
    shell.type_char(&mut app, '5');
    assert!((app.settings.draft().unwrap().ui.uiscale - scale - 0.005).abs() < 0.0001);
    assert_eq!(app.settings.applied_scale(), scale);
    shell.key(&mut app, Named::Enter, false);
    assert_eq!(
        app.settings.applied_scale(),
        app.settings.draft().unwrap().ui.uiscale
    );
    let old = app.settings.draft().unwrap().ui.clone();
    for id in [
        "settings.font_size.input",
        "settings.secondary_font_size.input",
        "settings.mono_font_size.input",
        "settings.text_input_font_size.input",
    ] {
        shell.tab(&mut app, false, id);
        shell.visible_focus(&app, id.into(), pane);
        shell.type_char(&mut app, '.');
        shell.type_char(&mut app, '5');
        shell.key(&mut app, Named::Enter, false);
    }
    let edited = &app.settings.draft().unwrap().ui;
    for (actual, original) in [
        (edited.fontsize, old.fontsize),
        (edited.secondaryfontsize, old.secondaryfontsize),
        (edited.monofontsize, old.monofontsize),
        (edited.textinputfontsize, old.textinputfontsize),
    ] {
        assert_eq!(actual, original + 0.5);
    }
    assert!(app.settings.has_local_edits());
    shell.tab(&mut app, false, settings::CLOSE_ID);
    for id in [
        last_input,
        "settings.mono_font_size.input",
        "settings.secondary_font_size.input",
        "settings.font_size.input",
        "settings.ui_scale.input",
    ] {
        shell.tab(&mut app, true, id);
        shell.visible_focus(&app, id.into(), pane);
    }
    shell.key(&mut app, Named::Tab, true);
    shell.visible_focus(&app, delay_id, pane);
    for id in [
        "settings.show_tooltips",
        "settings.show_fps",
        "settings.dark_mode",
    ] {
        shell.tab(&mut app, true, id);
        shell.visible_focus(&app, id.into(), pane);
    }
    for choice in crate::studio::layout::choices().iter().rev() {
        shell.key(&mut app, Named::Tab, true);
        shell.visible_focus(&app, format!("settings.layout.{}", choice.key).into(), pane);
    }
    shell.tab(&mut app, true, status::TRIGGER_ID);
    shell.visible_focus(&app, status::TRIGGER_ID.into(), &[]);
    assert_eq!(
        shell.bounds(&app, "train.card.model").position(),
        covered_page.target.position()
    );
    shell.focus(&app, model_card::chooser_id(FeatureId::Train));
    assert!(
        !shell
            .focused(&app)
            .contains(&Some(widget::Id::from(model_card::chooser_id(
                FeatureId::Train
            ))))
    );
    assert_eq!(
        shell.bounds(&app, "train.card.model").position(),
        covered_page.target.position()
    );
}

#[test]
fn settings_footer_follows_queued_saving_failure_and_reset_settlement() {
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    shell.click(&mut app, status::SETTINGS_ID);
    let snapshot = app.model.settings_snapshot.clone().unwrap();
    let mut footer = |app: &App| shell.label(app, "settings.save_state");
    assert_eq!(footer(&app), "Settings saved");
    app.settings
        .update(settings::Message::FontSizeChanged(17.0))
        .unwrap();
    assert_eq!(footer(&app), "Changes queued");
    app.settings.state_mut().take_request([true; 3]).unwrap();
    assert_eq!(footer(&app), "Saving changes…");
    app.settings.settle_failure(Some(&snapshot));
    assert_eq!(footer(&app), "Save failed · see Status");
    app.settings.settle_reset(Some(&snapshot));
    assert_eq!(footer(&app), "Settings saved");
}

#[test]
fn confirmed_reset_surfaces_local_refusals_and_settles_a_successful_retry() {
    use crate::application_codec::IntoApplicationValue;
    use crate::transport_connection::{CapturedRecord, OutboundSendError};
    use crate::view_model::notices::Origin;
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    let endpoint = ApplicationIntentEndpoint::SettingsReset;
    shell.click(&mut app, status::SETTINGS_ID);
    shell.click(&mut app, settings::RESET_ID);
    let mut channel = app.connection.clone().unwrap();
    let mut queued = 0_u64;
    loop {
        assert!(queued < 1024, "outbound queue must reach bounded capacity");
        let reset =
            crate::generated::encode_settings_Reset(queued + 1, SettingsResetRequest {}).record;
        match channel.send_intent(reset) {
            Ok(_) => queued += 1,
            Err(OutboundSendError::Capacity) => break,
            Err(error) => panic!("unexpected queue refusal: {error}"),
        }
    }
    shell.click(&mut app, settings::CONFIRM_RESET_ID);
    assert!(!app.settings.reset_confirmation() && !app.model.has_pending(endpoint));
    assert_eq!(
        shell.label(&app, "settings.save_state"),
        "Save failed · see Status"
    );
    let notice = app.model.notices.latest().unwrap();
    assert_eq!(notice.origin, Origin::Admission(endpoint));
    assert_eq!(notice.detail, OutboundSendError::Capacity.to_string());
    for _ in 0..queued {
        assert!(matches!(capture.try_recv(), Ok(CapturedRecord::Intent(_))));
    }
    assert!(capture.try_recv().is_err());

    // A pending edit can appear between confirmation and dispatch. Its draft
    // and queued request belong to the edit, even when reset is refused.
    let saved = app.model.settings_snapshot.clone().unwrap();
    shell.click(&mut app, settings::RESET_ID);
    let changed = !saved.settingsstate.ui.showworkspaceperformance;
    let Some(settings::Outcome::SettingsEdited(EditSchedule::Debounce(generation))) = app
        .settings
        .update(settings::Message::PerformanceChanged(changed))
        .unwrap()
    else {
        panic!("expected the independent edit to arm its deadline");
    };
    let task = update(
        &mut app,
        Message::Settings(settings::Message::ResetConfirmed),
    );
    shell.effects(&mut app, task);
    assert!(app.settings.has_local_edits() && !app.model.has_pending(endpoint));
    assert_eq!(
        app.settings.draft().unwrap().ui.showworkspaceperformance,
        changed
    );
    assert_eq!(
        shell.label(&app, "settings.save_state"),
        "Save failed · see Status"
    );
    assert!(capture.try_recv().is_err());
    app.flush_settings_edits();
    assert!(capture.try_recv().is_err());
    drop(app.on_settings(settings::Message::DebounceElapsed(generation)));
    let Ok(CapturedRecord::Intent(edit)) = capture.try_recv() else {
        panic!("independent edit was dropped")
    };
    assert_eq!(
        crate::generated::decode_application_intent_endpoint(edit.endpoint_id),
        Some(ApplicationIntentEndpoint::SettingsUpdate)
    );
    let mut applied = saved.clone();
    applied.revision += 1;
    applied.settingsstate.ui.showworkspaceperformance = changed;
    app.reduce_reply(IntentReply {
        correlation: edit.correlation,
        result: Ok(applied.into_application_transport_value()),
    });
    assert_eq!(shell.label(&app, "settings.save_state"), "Settings saved");

    shell.click(&mut app, settings::RESET_ID);
    shell.click(&mut app, settings::CONFIRM_RESET_ID);
    assert!(app.model.has_pending(endpoint));
    assert_eq!(
        shell.label(&app, "settings.save_state"),
        "Restoring defaults…"
    );
    let Ok(CapturedRecord::Intent(reset)) = capture.try_recv() else {
        panic!("reset retry missing")
    };
    assert_eq!(
        crate::generated::decode_application_intent_endpoint(reset.endpoint_id),
        Some(endpoint)
    );
    let mut defaults = saved;
    defaults.revision += 2;
    app.reduce_reply(IntentReply {
        correlation: reset.correlation,
        result: Ok(defaults.into_application_transport_value()),
    });
    assert!(!app.model.has_pending(endpoint));
    assert_eq!(
        app.settings.draft().unwrap().ui.showworkspaceperformance,
        !changed
    );
    assert_eq!(shell.label(&app, "settings.save_state"), "Settings saved");
}

#[test]
fn system_info_header_opens_one_read_only_request_and_keeps_settings_edits_separate() {
    use crate::transport_connection::CapturedRecord;
    for width in [320.0, 1024.0] {
        let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
        shell.width = width;
        let info = shell.bounds(&app, status::INFO_ID);
        let preferences = shell.bounds(&app, status::SETTINGS_ID);
        assert!(info.width > 0.0 && info.x >= 0.0 && info.x + info.width <= preferences.x);
        assert!(preferences.x + preferences.width <= width);
        shell.focus(&app, status::TRIGGER_ID);
        shell.tab(&mut app, false, status::INFO_ID);
        shell.key(&mut app, Named::Enter, false);
        assert!(app.settings.info_open());
        let Ok(CapturedRecord::Intent(inspection)) = capture.try_recv() else {
            panic!("System Info inspection missing")
        };
        assert_eq!(
            crate::generated::decode_application_intent_endpoint(inspection.endpoint_id),
            Some(ApplicationIntentEndpoint::SettingsSetup)
        );
        assert!(!app.settings.has_local_edits());
        shell.key(&mut app, Named::Escape, false);
        assert!(!app.settings.info_open());
        assert_eq!(
            shell.focused(&app),
            [Some(widget::Id::new(status::INFO_ID))]
        );
        shell.click(&mut app, status::INFO_ID);
        assert!(app.settings.info_open());
        assert!(capture.try_recv().is_err());
        shell.click(&mut app, settings::CLOSE_ID);
        assert!(!app.settings.is_open());
    }
}

fn idle_system_info(revision: u64) -> crate::generated::SystemInfo {
    use crate::generated::{DataLoadingOptions, DmaState, SetupAction, SetupPhase, SourceTransfer};
    crate::generated::SystemInfo {
        revision,
        operation: 0,
        action: SetupAction::Inspect,
        phase: SetupPhase::Idle,
        detail: String::new(),
        kernel: String::new(),
        driver: String::new(),
        package: String::new(),
        boot: String::new(),
        nonce: String::new(),
        graphicssession: String::new(),
        installed: false,
        liveverified: false,
        rebootrequired: false,
        restartrequired: false,
        applicationenrolled: false,
        runningtrial: false,
        armedtrial: false,
        restored: false,
        usbproof: DmaState::Unavailable,
        desktopproof: DmaState::Unavailable,
        slotcount: 1,
        slotbytes: 4096,
        devices: vec![],
        readers: vec![],
        readerstruncated: false,
        sourceoverride: None,
        savedexplore: DataLoadingOptions {
            numanode: -1,
            sourcetransfer: SourceTransfer::Auto,
            legacypreference: SourceTransfer::H2d,
        },
        volumes: vec![],
        storagerefusal: String::new(),
        recoveryrefusal: String::new(),
        pending: 0,
        published: 0,
        previous: 0,
        damaged: 0,
    }
}

#[test]
fn system_info_cancel_tracks_the_active_operation_and_pending_request() {
    use crate::application_codec::IntoApplicationValue;
    use crate::generated::{
        EventDelivery, SetupAction, SetupChanged, SetupPhase, SetupRequest, SystemInfo,
        request::SettingsSetup,
    };
    const CANCEL: &str = "system_info.cancel";
    let (mut app, mut shell, mut records) = fixture(FeatureId::Train);
    let mut expect_setup = |action, revision, operation| {
        expect_request(
            &mut records,
            SettingsSetup(SetupRequest {
                action,
                revision,
                operation,
            }),
        )
    };
    let enabled = |shell: &mut Shell, app: &App| {
        shell
            .inspect(app)
            .focusable_ids()
            .into_iter()
            .filter(|id| id.starts_with("system_info."))
            .collect::<Vec<_>>()
    };
    let progress = |app: &mut App, info: &mut SystemInfo, phase| {
        info.revision += 1;
        info.phase = phase;
        app.reduce_event(SystemEvent {
            state_revision: info.revision,
            delivery: EventDelivery::Critical,
            event: ApplicationEvent::SettingsSetupChanged(SetupChanged { info: info.clone() }),
        });
    };

    shell.click(&mut app, status::INFO_ID);
    let mut info = idle_system_info(41);
    app.reduce_reply(IntentReply {
        correlation: expect_setup(SetupAction::Inspect, 0, 0),
        result: Ok(info.clone().into_application_transport_value()),
    });
    for (control, action, phase) in [
        (
            "system_info.Check",
            SetupAction::Check,
            SetupPhase::Checking,
        ),
        (
            "system_info.Install",
            SetupAction::Install,
            SetupPhase::Authorizing,
        ),
    ] {
        assert!(shell.inspect(&app).region_width(CANCEL).is_none());
        shell.click(&mut app, control);
        let correlation = expect_setup(action, info.revision, info.operation);
        assert!(enabled(&mut shell, &app).is_empty());
        info.revision += 1;
        info.operation += 1;
        info.action = action;
        info.phase = phase;
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(info.clone().into_application_transport_value()),
        });
        assert_eq!(enabled(&mut shell, &app), [CANCEL]);
        if action == SetupAction::Install {
            for phase in [SetupPhase::Authorizing, SetupPhase::Running] {
                progress(&mut app, &mut info, phase);
                assert_eq!(enabled(&mut shell, &app), [CANCEL]);
            }
        }
        shell.click(&mut app, CANCEL);
        let correlation = expect_setup(SetupAction::Cancel, info.revision, info.operation);
        assert_eq!(shell.label(&app, CANCEL), "Cancel request");
        assert!(enabled(&mut shell, &app).is_empty());
        assert!(shell.click(&mut app, CANCEL).is_empty());

        // The worker can publish cancellation before the request reply arrives.
        let reply = info.clone().into_application_transport_value();
        progress(&mut app, &mut info, SetupPhase::Cancelled);
        assert!(shell.inspect(&app).region_width(CANCEL).is_none());
        assert!(enabled(&mut shell, &app).is_empty());
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(reply),
        });
        assert_eq!(
            enabled(&mut shell, &app),
            [
                "system_info.Check",
                "system_info.Install",
                "system_info.Restore",
            ]
        );
    }
    assert!(records.try_recv().is_err());
    assert!(!app.settings.has_local_edits());
}

#[test]
fn system_info_shows_one_next_step_only_for_completed_host_checks() {
    use crate::application_codec::IntoApplicationValue;
    use crate::generated::{
        SetupAction, SetupPhase, SetupRequest, SystemInfo, request::SettingsSetup,
    };

    let (mut app, mut shell, mut records) = fixture(FeatureId::Train);
    let mut info = idle_system_info(0);
    info.action = SetupAction::Check;
    info.phase = SetupPhase::Complete;
    // Each opening reads a newer host result without requesting a host action.
    let mut inspect = |info: &mut SystemInfo, advice: Option<&str>| {
        shell.click(&mut app, status::INFO_ID);
        let correlation = expect_request(
            &mut records,
            SettingsSetup(SetupRequest {
                action: SetupAction::Inspect,
                revision: info.revision,
                operation: info.operation,
            }),
        );
        info.revision += 1;
        info.operation += 1;
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(info.clone().into_application_transport_value()),
        });

        // The two completion labels sit between two named rows.
        let tree = shell.inspect(&app);
        let result = tree.text_under("system_info.result").unwrap();
        let routes = tree.text_under("system_info.routes").unwrap();
        let mut rows = tree.texts().skip_while(|line| *line != result).skip(1);
        if let Some(advice) = advice {
            assert_eq!(result, "Check · Complete");
            assert_eq!(
                rows.next().unwrap(),
                format!(
                    "Reboot required {} Restart application {}",
                    info.rebootrequired, info.restartrequired
                )
            );
            assert_eq!(rows.next(), Some(advice));
        } else {
            assert_eq!(result, "Check · Uncertain");
        }
        assert_eq!(rows.next(), Some(routes));
        for id in ["system_info.result", "system_info.routes"] {
            let bounds = shell.measured(&app, id.into());
            assert!(bounds.target.is_within(&bounds.viewport().unwrap()), "{id}");
        }
        shell.click(&mut app, settings::CLOSE_ID);
    };

    let automatic = "Auto tries DMA first and uses host memory when unavailable.";
    inspect(&mut info, Some(automatic));
    info.installed = true;
    info.rebootrequired = true;
    inspect(
        &mut info,
        Some("A boot change is pending. Restart manually when ready."),
    );
    info.restartrequired = true;
    inspect(
        &mut info,
        Some("Restart the application to reopen the GPU."),
    );
    info.restartrequired = false;
    info.rebootrequired = false;
    info.runningtrial = true;
    inspect(&mut info, Some(automatic));
    info.liveverified = true;
    inspect(&mut info, Some(automatic));
    info.phase = SetupPhase::Uncertain;
    inspect(&mut info, None);
    assert!(records.try_recv().is_err());
    assert!(!app.settings.has_local_edits());
}

#[test]
fn system_info_routes_transfer_and_capture_edits_to_their_native_fields_during_inspection() {
    use crate::generated::{SourceChannels, SourceTransfer, capture_binding, data_loading_binding};
    use crate::view::system_info::{Edit, Message as Info};
    let (mut app, mut shell, mut records) = fixture(FeatureId::Export);
    shell.click(&mut app, status::INFO_ID);
    let Ok(CapturedRecord::Intent(inspection)) = records.try_recv() else {
        panic!("System Info inspection missing")
    };
    let measure = |shell: &mut Shell, app: &App| {
        let panel = shell.measured(app, "system_info.modal".into());
        let scroll = shell.bounds(app, "system_info.scroll");
        let close = shell.bounds(app, "settings.close");
        assert!(
            panel.target.is_within(&panel.root),
            "panel={panel:?}, scroll={scroll:?}, close={close:?}"
        );
        assert!(close.is_within(&panel.target));
        assert!(scroll.is_within(&panel.target));
        assert!(close.y + close.height <= scroll.y);
        (panel.target, scroll, close)
    };
    let (panel, scroll, _) = measure(&mut shell, &app);
    let original = (shell.width, shell.height);
    // The desktop dialog stops growing at its authored limits. A short
    // viewport must give space back via the content scroller, keeping Close.
    shell.width *= 1.5;
    shell.height *= 1.5;
    assert_eq!(measure(&mut shell, &app).0.size(), panel.size());
    shell.width = original.0;
    shell.height = panel.height * 0.5;
    let (short, pane, close) = measure(&mut shell, &app);
    assert_eq!(short.width, panel.width);
    assert!(short.height < panel.height && pane.height < scroll.height);
    let copy = shell.label(&app, "system_info.modal");
    assert!(copy.contains("Waiting for the native session…"));
    assert!(copy.contains("Live capture") && copy.contains("Training placement"));
    assert!(!copy.contains("Host setup"));

    let draft = app.settings.draft().unwrap();
    let source = data_loading_binding(FeatureId::Train, draft)
        .unwrap()
        .sourcetransfer;
    let order = capture_binding(FeatureId::Live, draft).unwrap().cleanorder;
    let source_id = format!("{}.H2d", source.constraint.stable_field_id);
    let order_id = format!("{}.Rgb", order.constraint.stable_field_id);
    let first = shell.measured(&app, source_id.clone().into());
    let last = shell.measured(&app, order_id.clone().into());
    assert!(first.target.y < last.target.y);
    assert_eq!(last.named_clip("system_info.scroll"), Some(pane));
    assert!(!last.target.is_within(&pane));
    shell.reveal(&mut app, order_id.clone());
    let revealed = shell.measured(&app, order_id.clone().into());
    assert!(revealed.target.y < last.target.y);
    assert!(revealed.target.is_within(&pane.expand(0.5)));
    assert_eq!(measure(&mut shell, &app), (short, pane, close));
    shell.height = original.1;
    shell.reveal(&mut app, source_id.clone());
    let messages = shell.click(&mut app, source_id.clone());
    assert!(matches!(
        messages.as_slice(),
        [Message::SystemInfo(Info::Edit(Edit::Source(
            FeatureId::Train,
            SourceTransfer::H2d
        )))]
    ));
    assert!(
        app.model
            .has_pending(ApplicationIntentEndpoint::SettingsSetup)
    );
    // The Settings owner rejects another request while inspection is pending.
    assert_eq!(
        app.model.notices.latest().unwrap().origin,
        crate::view_model::notices::Origin::Admission(ApplicationIntentEndpoint::SettingsUpdate)
    );
    assert!(records.try_recv().is_err());
    assert!(!app.settings.has_local_edits());
    app.reduce_reply(IntentReply {
        correlation: inspection.correlation,
        result: Err(crate::protocol::ApplicationError {
            category: crate::generated::ApplicationErrorCategory::Failed,
            detail: "inspection unavailable".into(),
        }),
    });
    shell.click(&mut app, source_id);
    assert!(
        app.model
            .has_pending(ApplicationIntentEndpoint::SettingsUpdate)
    );

    shell.reveal(&mut app, order_id.clone());
    shell.focus(&app, order_id);
    let messages = shell.key(&mut app, Named::Enter, false);
    assert!(matches!(
        messages.as_slice(),
        [Message::SystemInfo(Info::Edit(Edit::Order(
            SourceChannels::Rgb
        )))]
    ));
    let draft = app.settings.draft().unwrap();
    assert_eq!(
        data_loading_binding(FeatureId::Train, draft)
            .unwrap()
            .sourcetransfer
            .value,
        SourceTransfer::H2d
    );
    assert_eq!(
        data_loading_binding(FeatureId::Explore, draft)
            .unwrap()
            .sourcetransfer
            .value,
        SourceTransfer::Auto
    );
    assert_eq!(
        capture_binding(FeatureId::Live, draft)
            .unwrap()
            .cleanorder
            .value,
        SourceChannels::Rgb
    );
}

#[test]
fn reconnect_requests_only_current_confirmation_facts() {
    use crate::generated::{SetupAction, SetupRequest, encode_settings_Setup};
    let (mut app, mut shell, mut records) = fixture(FeatureId::Train);
    shell.click(&mut app, status::INFO_ID);
    assert!(app.settings.info_open());
    assert!(matches!(records.try_recv(), Ok(CapturedRecord::Intent(_))));
    const CONNECTION: &str = "navigation.connection";
    app.retire_peer(UiError::transport("reconnect"));
    assert_eq!(shell.label(&app, CONNECTION), "Reconnecting");
    let (connection, mut records) = Connection::test_channel_with_epoch(2);
    drop(app.on_transport(TransportEvent::Connected(connection)));
    assert_eq!(shell.label(&app, CONNECTION), "Awaiting bootstrap");
    app.install_bootstrap(Bootstrap {
        input_epoch: 2,
        schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
        snapshots: crate::view_model::test_support::bootstrap_snapshots(),
    });
    assert_eq!(shell.label(&app, CONNECTION), "Connected");
    let mut refreshes = 0;
    while let Ok(record) = records.try_recv() {
        if let CapturedRecord::Intent(intent) = record
            && crate::generated::decode_application_intent_endpoint(intent.endpoint_id)
                == Some(ApplicationIntentEndpoint::SettingsSetup)
        {
            assert_eq!(
                intent,
                encode_settings_Setup(
                    intent.correlation,
                    SetupRequest {
                        action: SetupAction::Inspect,
                        revision: 0,
                        operation: 0,
                    }
                )
                .record
            );
            refreshes += 1;
        }
    }
    assert_eq!(refreshes, 1);
    assert!(!app.settings.has_local_edits());
}

#[test]
fn navigation_traverses_the_visible_strip_in_both_directions() {
    use crate::{studio::layout, view::navigation};
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    shell.width = 680.0;
    shell.height = 340.0;
    for choice in layout::choices() {
        use_layout(&mut app, choice);
        let routes = navigation::order();
        for (index, (feature, reverse)) in routes
            .iter()
            .map(|f| (f, false))
            .chain(routes.iter().rev().skip(1).map(|f| (f, true)))
            .enumerate()
        {
            let id = navigation::stable_id(*feature);
            if index == 0 {
                shell.focus(&app, id);
            } else {
                shell.tab(&mut app, reverse, id);
            }
            shell.visible_focus(&app, id.into(), &["navigation.scroll"]);
            assert_eq!(shell.label(&app, id), navigation::label(*feature));
        }
    }
    layout::activate("");
}

#[test]
fn status_hover_connects_the_trigger_and_panel_but_gap_clicks_dismiss() {
    use crate::studio::layout;
    let (mut app, mut shell, _records) = fixture(FeatureId::Train);
    for choice in layout::choices() {
        use_layout(&mut app, choice);
        let trigger = shell.bounds(&app, status::TRIGGER_ID);
        shell.move_to(&mut app, status::TRIGGER_ID);
        assert!(app.status.open);
        let panel = shell.bounds(&app, status::PANEL_ID);
        let x =
            (trigger.x.max(panel.x) + (trigger.x + trigger.width).min(panel.x + panel.width)) * 0.5;
        let (near, far) = if trigger.y < panel.y {
            (trigger.y + trigger.height, panel.y)
        } else {
            (trigger.y, panel.y + panel.height)
        };
        let gap = iced::Point::new(x, (near + far) * 0.5);
        assert!(!panel.contains(gap) && !trigger.contains(gap));
        for point in [
            gap,
            iced::Point::new(x, panel.center_y()),
            gap,
            trigger.center(),
            gap,
        ] {
            shell.motion(&mut app, point);
            assert!(
                app.status.open,
                "lost {} Status at {point:?} between {trigger:?} and {panel:?}",
                choice.key
            );
        }
        let messages = shell.event(
            &mut app,
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
        );
        assert!(!app.status.open);
        assert!(
            messages
                .iter()
                .any(|m| matches!(m, Message::Status(status::Message::Outside)))
        );
        shell.event(
            &mut app,
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
        );
        shell.motion(&mut app, iced::Point::ORIGIN);
    }
    layout::activate("");
}

#[test]
fn modal_layers_keep_status_interactive_and_the_underlying_route_inert() {
    use crate::studio::layout;
    for choice in layout::choices() {
        let (mut app, mut shell, _records) = fixture(FeatureId::Train);
        use_layout(&mut app, choice);
        let route = shell.bounds(&app, "navigation.predict").center();
        let check = |shell: &mut Shell, app: &mut App| {
            shell.motion(app, route);
            shell.event(
                app,
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            );
            shell.event(
                app,
                Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
            );
            assert_eq!(app.workspace.active(), FeatureId::Train);
            shell.move_to(app, status::TRIGGER_ID);
            assert!(app.status.open);
            shell.motion(app, route);
            assert!(!app.status.open);
        };
        shell.click(&mut app, status::SETTINGS_ID);
        check(&mut shell, &mut app);
        assert!(app.settings.is_open());
        shell.click(&mut app, settings::RESET_ID);
        check(&mut shell, &mut app);
        assert!(app.settings.reset_confirmation());
        shell.click(&mut app, settings::CANCEL_RESET_ID);
        shell.click(&mut app, settings::CLOSE_ID);
        shell.click(&mut app, status::INFO_ID);
        check(&mut shell, &mut app);
        assert!(app.settings.info_open());
        shell.click(&mut app, settings::CLOSE_ID);
        let dialog = active_picker(&app, 8, FileDialogMode::OpenFile, 3);
        app.model.register_model_dialog(&dialog.target).unwrap();
        picker_changed(&mut shell, &mut app, &dialog);
        check(&mut shell, &mut app);
        shell.bounds(&app, file_dialog::STOP_STABLE_ID);
    }
    layout::activate("");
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
            Message::Workspace(_)
                | Message::ModelSelection(..)
                | Message::Status(status::Message::Activate(..))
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
    assert!(
        !messages
            .iter()
            .any(|m| matches!(m, Message::Workspace(_) | Message::ModelSelection(..)))
    );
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
    assert!(
        !messages
            .iter()
            .any(|m| matches!(m, Message::Workspace(_) | Message::ModelSelection(..)))
    );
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
                Message::ModelSelection(FeatureId::Train, model_card::Message::ToggleList)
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
    dialog.page = Some(picker_page(crate::generated::FileDialogMode::OpenFile, 0));
    app.model.file_dialog = Some(dialog);
    assert_eq!(
        shell.focused(&app),
        [Some(widget::Id::new(file_dialog::STOP_STABLE_ID))]
    );
    shell.tab(&mut app, false, status::TRIGGER_ID);
    shell.tab(&mut app, false, "dialog.file.close");
    shell.focus(&app, file_dialog::STOP_STABLE_ID);
    let messages = shell.key(&mut app, Named::Enter, false);
    assert_eq!(
        messages
            .iter()
            .filter(|m| matches!(m, Message::FileDialog(_)))
            .count(),
        1
    );
    assert!(
        !messages
            .iter()
            .any(|m| matches!(m, Message::Workspace(_) | Message::ModelSelection(..)))
    );
    assert_eq!(app.model.pending_count(), pending + 1);
    shell.tab(&mut app, true, status::TRIGGER_ID);
    app.model.clear_dialog_context();
    assert_eq!(shell.focused(&app), [Some(widget::Id::new(chooser))]);
}

#[test]
fn each_catalog_model_uses_the_ordinary_selector_on_every_model_workflow() {
    use crate::generated::{ModelArtifactInputKind, ModelSelectionSource, RFDETR_PRESET_CATALOG};
    for workflow in [
        FeatureId::Train,
        FeatureId::Validate,
        FeatureId::Predict,
        FeatureId::Export,
        FeatureId::Live,
    ] {
        let (mut app, mut shell, _records) = fixture(workflow);
        let chooser = model_card::chooser_id(workflow);
        shell.focus(&app, chooser);
        for (index, row) in RFDETR_PRESET_CATALOG.iter().enumerate() {
            let messages = shell.key(&mut app, Named::Enter, false);
            assert!(
                matches!(messages.as_slice(),
                    [Message::ModelSelection(owner, model_card::Message::ToggleList)] if *owner == workflow
                ),
                "{workflow:?} {messages:?}"
            );
            shell.focus(&app, model_card::preset_id(workflow, row));
            let messages = shell.key(&mut app, Named::Enter, false);
            assert!(
                matches!(messages.as_slice(),
                    [Message::ModelSelection(owner, model_card::Message::Choose(selected))]
                        if *owner == workflow && *selected == index
                ),
                "{workflow:?} {messages:?}"
            );
            assert_eq!(shell.focused(&app), [Some(widget::Id::new(chooser))]);
            let selected = crate::view_model::model_settings_projection(
                app.settings.draft().unwrap(),
                workflow,
            )
            .unwrap();
            assert_eq!(selected.selection.key.preset, row.presetname.as_ref());
            assert_eq!(selected.selection.key.resolution, row.resolution);
            assert_eq!(
                selected.selection.key.source,
                ModelSelectionSource::Canonical
            );
            assert_eq!(
                selected.selection.key.input,
                ModelArtifactInputKind::Weights
            );
            assert!(selected.selection.key.classlayoutpath.is_empty());
            assert_eq!(app.settings.state().queued_len(), 5);
            assert!(matches!(
                app.settings.state().debounce.pending(),
                Some((_, 450))
            ));
        }
    }
}

#[test]
fn drawing_the_same_catalog_twice_submits_no_commands() {
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    shell.click(&mut app, model_card::chooser_id(FeatureId::Train));
    let choices = &crate::generated::RFDETR_PRESET_CATALOG[..2];
    for _ in 0..2 {
        for preset in choices {
            let id = model_card::preset_id(FeatureId::Train, preset);
            let bounds = shell.measured(&app, id.into()).target;
            assert!(bounds.width > 0.0 && bounds.height > 0.0);
        }
        shell.ui(&app, |ui, renderer| {
            ui.draw(
                renderer,
                &theme(&app),
                &Default::default(),
                mouse::Cursor::Unavailable,
            );
        });
        assert!(!app.settings.has_local_edits());
        assert_eq!(app.model.pending_count(), 0);
        assert!(!app.connection.as_ref().unwrap().is_closed());
        assert!(capture.try_recv().is_err());
    }
}

#[test]
fn dismissing_presets_preserves_the_next_click_in_the_same_window_batch() {
    use crate::view::train;
    let chooser = model_card::chooser_id(FeatureId::Train);
    let field = crate::generated::constraint_workflowstraindatasetsourcedir()
        .stable_field_id
        .to_string();
    for settings in [false, true] {
        let (mut app, mut shell, _) = fixture(FeatureId::Train);
        shell.height = 6000.0;
        shell.click(&mut app, train::dataset::OPTIONS_ID);
        assert!(app.workspace.train.compile_options_visible());
        // Mount the same open disclosure at a new width so layout reaches its
        // endpoint; this case exercises the following input batch, not animation.
        shell.width -= 1.0;
        shell.click(&mut app, chooser);
        let target = if settings {
            status::SETTINGS_ID
        } else {
            field.as_str()
        };
        let point = shell
            .measured(&app, widget::Id::from(target.to_owned()))
            .target
            .center();
        let cursor = mouse::Cursor::Available(point);
        let messages = shell.events(
            &mut app,
            &[
                (
                    Shell::named_key(Named::Escape, false),
                    mouse::Cursor::Unavailable,
                ),
                (
                    Event::Mouse(mouse::Event::CursorMoved { position: point }),
                    cursor,
                ),
                (
                    Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                    cursor,
                ),
                (
                    Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
                    cursor,
                ),
            ],
        );
        assert!(messages.iter().any(|m| matches!(
            m,
            Message::ModelSelection(FeatureId::Train, model_card::Message::Dismiss)
        )));
        assert_eq!(app.settings.is_open(), settings);
        if !settings {
            assert_eq!(shell.focused(&app), [Some(widget::Id::from(field.clone()))]);
        }
        assert!(
            !shell
                .key(&mut app, Named::Space, false)
                .iter()
                .any(|m| matches!(
                    m,
                    Message::ModelSelection(FeatureId::Train, model_card::Message::ToggleList)
                ))
        );
    }
}

fn picker_page(
    mode: crate::generated::FileDialogMode,
    count: usize,
) -> crate::generated::FileDialogPage {
    crate::generated::FileDialogPage {
        root: "/fixture".into(),
        location: "/fixture".into(),
        mode,
        title: "Select weights".into(),
        filter: "Weights".into(),
        allfiles: false,
        showhidden: false,
        previous: false,
        next: true,
        loading: false,
        overwrite: String::new(),
        error: String::new(),
        entries: (0..count)
            .map(|i| crate::generated::FileDialogEntry {
                name: format!("model-{i:02}.pt"),
                directory: false,
            })
            .collect(),
    }
}

fn active_picker(
    app: &App,
    generation: u64,
    mode: FileDialogMode,
    rows: usize,
) -> FileDialogSnapshot {
    let mut dialog = crate::view_model::test_support::selected_model_dialog(
        app.settings.draft().unwrap(),
        FeatureId::Train,
        "/fixture/old.pt",
        generation,
    );
    dialog.active = true;
    dialog.selection = None;
    dialog.revision = 2;
    dialog.page = Some(picker_page(mode, rows));
    dialog
}

fn picker_changed(shell: &mut Shell, app: &mut App, snapshot: &FileDialogSnapshot) {
    shell.reduce(
        app,
        Message::Transport(TransportEvent::SystemEvent(Box::new(SystemEvent {
            state_revision: snapshot.revision,
            delivery: crate::generated::EventDelivery::LatestState,
            event: ApplicationEvent::FileDialogFileDialogChanged(
                crate::generated::FileDialogChanged {
                    snapshot: snapshot.clone(),
                },
            ),
        }))),
    );
}

fn picker_listing(
    shell: &mut Shell,
    app: &mut App,
    snapshot: &mut FileDialogSnapshot,
    correlation: u64,
) {
    use crate::application_codec::IntoApplicationValue;
    snapshot.revision += 1;
    snapshot.page.as_mut().unwrap().loading = true;
    shell.reduce(
        app,
        Message::Transport(TransportEvent::IntentReply(IntentReply {
            correlation,
            result: Ok(snapshot.clone().into_application_transport_value()),
        })),
    );
    assert!(!app.model.dialog_browse_available() && app.model.dialog_stop_available());
}

fn picker_intents(outbound: &mut Capture) -> Vec<Intent> {
    let mut intents = Vec::new();
    while let Ok(record) = outbound.try_recv() {
        if let CapturedRecord::Intent(intent) = record
            && crate::generated::decode_application_intent_endpoint(intent.endpoint_id).is_some_and(
                |ep| {
                    crate::generated::application_intent_system(ep)
                        == crate::generated::ApplicationSystem::FileDialog
                },
            )
        {
            intents.push(intent);
        }
    }
    intents
}

fn expect_browse(
    outbound: &mut Capture,
    snapshot: &FileDialogSnapshot,
    action: FileDialogAction,
    path: &str,
) -> u64 {
    let actual = picker_intents(outbound);
    let [record] = actual.as_slice() else {
        panic!("expected one {action:?} request, got {actual:?}")
    };
    assert_eq!(
        record,
        &crate::generated::encode_filedialog_Browse(
            record.correlation,
            FileDialogBrowse {
                generation: snapshot.generation,
                revision: snapshot.revision,
                action,
                path: path.into(),
            }
        )
        .record
    );
    record.correlation
}

fn expect_stop(outbound: &mut Capture, generation: u64) {
    let intents = picker_intents(outbound);
    let [stop] = intents.as_slice() else {
        panic!("expected one Stop, got {intents:?}")
    };
    assert_eq!(
        stop,
        &crate::generated::encode_filedialog_Stop(
            stop.correlation,
            crate::generated::FileDialogStop { generation }
        )
        .record
    );
}

#[test]
fn file_picker_rows_keep_identity_and_reveal_through_the_modal_without_scrolling_the_page() {
    use iced::widget::operation::{AbsoluteOffset, scroll_by};
    let (mut app, mut shell, mut outbound) = fixture(FeatureId::Train);
    shell.width = 900.0;
    shell.height = 410.0;
    shell.effects(
        &mut app,
        scroll_by(
            crate::view::HORIZONTAL_SCROLL_ID,
            AbsoluteOffset { x: 80.0, y: 0.0 },
        ),
    );
    shell.effects(
        &mut app,
        scroll_by(
            crate::view::PAGE_SCROLL_ID,
            AbsoluteOffset { x: 0.0, y: 140.0 },
        ),
    );
    let covered = shell.measured(&app, "train.card.model".into());
    let column = covered.named_clip(crate::view::PAGE_SCROLL_ID).unwrap();
    assert!(column.x < 0.0 && covered.target.y < column.y);

    let mut dialog = active_picker(&app, 8, FileDialogMode::OpenFile, 36);
    app.model.register_model_dialog(&dialog.target).unwrap();
    picker_changed(&mut shell, &mut app, &dialog);
    let location_bounds = shell
        .inspect(&app)
        .private_field_bounds(Some("dialog.file.location"))
        .unwrap();
    shell.move_to(&mut app, status::TRIGGER_ID);
    assert!(app.status.open);
    assert_eq!(
        shell
            .inspect(&app)
            .private_field_bounds(Some("dialog.file.location")),
        Some(location_bounds)
    );
    shell.key(&mut app, Named::Escape, false);
    assert!(!app.status.open);
    shell.cursor = mouse::Cursor::Unavailable;
    let entry = |index| {
        widget::Id::from(file_dialog::entry_id(
            8,
            "/fixture",
            &format!("model-{index:02}.pt"),
        ))
    };
    shell.focus(&app, entry(0));
    for index in 1..36 {
        shell.key(&mut app, Named::Tab, false);
        shell.visible_focus(&app, entry(index), &[file_dialog::LIST_ID]);
    }
    for index in (0..35).rev() {
        shell.key(&mut app, Named::Tab, true);
        shell.visible_focus(&app, entry(index), &[file_dialog::LIST_ID]);
    }
    // Focus an offscreen row without revealing it. The arrow operation must
    // expose the destination in the picker's scroller alone.
    let end_before = shell.measured(&app, entry(35));
    assert!(end_before.visible().is_none());
    shell.focus(&app, entry(34));
    shell.key(&mut app, Named::ArrowDown, false);
    shell.visible_focus(&app, entry(35), &[file_dialog::LIST_ID]);
    shell.focus(&app, entry(2));
    shell.key(&mut app, Named::ArrowUp, false);
    shell.visible_focus(&app, entry(1), &[file_dialog::LIST_ID]);
    let after = shell.measured(&app, "train.card.model".into());
    assert_eq!(
        after.named_clip(crate::view::PAGE_SCROLL_ID).unwrap().x,
        column.x
    );
    assert_eq!(after.target.y, covered.target.y);
    let point = shell.measured(&app, entry(1)).target.center();
    shell.motion(&mut app, point);
    shell.event(
        &mut app,
        Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
    );
    dialog.page.as_mut().unwrap().entries[1].name = "replacement.pt".into();
    dialog.revision += 1;
    picker_changed(&mut shell, &mut app, &dialog);
    let released = shell.event(
        &mut app,
        Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
    );
    assert!(
        !released
            .iter()
            .any(|msg| matches!(msg, Message::FileDialog(_)))
    );
    assert!(!shell.focused(&app).contains(&Some(
        file_dialog::entry_id(8, "/fixture", "replacement.pt").into()
    )));
    // A listing reply can be outstanding while its worker is still enumerating.
    // Cancel uses this dialog's generation, independently of the page revision.
    let browse = app
        .model
        .begin_intent(ApplicationIntentEndpoint::FileDialogBrowse)
        .unwrap();
    assert!(app.model.dialog_stop_available());
    assert!(!app.model.dialog_browse_available());
    let cancelled = shell.key(&mut app, Named::Escape, false);
    assert!(
        cancelled
            .iter()
            .any(|msg| matches!(msg, Message::FileDialog(_)))
    );
    assert!(
        app.model
            .has_pending(ApplicationIntentEndpoint::FileDialogStop)
    );
    expect_stop(&mut outbound, dialog.generation);
    assert_eq!(
        app.model.pending_intent(browse),
        Some(ApplicationIntentEndpoint::FileDialogBrowse)
    );
}

#[test]
fn picker_refresh_starts_a_new_filename_visit_under_a_stationary_pointer() {
    let (mut app, mut shell, _) = fixture(FeatureId::Train);
    let mut dialog = active_picker(&app, 8, FileDialogMode::OpenFile, 3);
    app.model.register_model_dialog(&dialog.target).unwrap();
    picker_changed(&mut shell, &mut app, &dialog);
    let entry = file_dialog::entry_id(8, "/fixture", "model-00.pt");
    let point = shell
        .inspect(&app)
        .visible_text_bounds(&entry)
        .expect("visible filename")
        .center();
    shell.cursor = mouse::Cursor::Available(point);
    let start = iced::time::Instant::now();
    let frame = |ms| {
        Event::Window(iced::window::Event::RedrawRequested(
            start + iced::time::Duration::from_millis(ms),
        ))
    };
    let copies = |shell: &mut Shell, app: &App, value: &str| {
        shell
            .inspect(app)
            .texts()
            .filter(|text| *text == value)
            .count()
    };

    shell.event(&mut app, frame(0));
    assert_eq!(copies(&mut shell, &app, "model-00.pt"), 1);
    shell.event(&mut app, frame(1000));
    assert_eq!(copies(&mut shell, &app, "model-00.pt"), 2);

    dialog.revision += 1;
    dialog.page.as_mut().unwrap().entries[0].name = "changed-name.pt".into();
    picker_changed(&mut shell, &mut app, &dialog);
    assert_eq!(copies(&mut shell, &app, "changed-name.pt"), 1);
    shell.event(&mut app, frame(1001));
    shell.event(&mut app, frame(2000));
    assert_eq!(copies(&mut shell, &app, "changed-name.pt"), 1);
    shell.event(&mut app, frame(2001));
    assert_eq!(copies(&mut shell, &app, "changed-name.pt"), 2);
}

#[test]
fn file_picker_deferred_arrows_preserve_the_incoming_focus_and_list_offset() {
    let (mut app, mut shell, mut outbound) = fixture(FeatureId::Train);
    shell.height = 410.0;
    let mut snapshot = active_picker(&app, 8, FileDialogMode::OpenFile, 36);
    app.model.register_model_dialog(&snapshot.target).unwrap();
    picker_changed(&mut shell, &mut app, &snapshot);
    let from = widget::Id::from(file_dialog::entry_id(
        snapshot.generation,
        "/fixture",
        "model-34.pt",
    ));
    let to = widget::Id::from(file_dialog::entry_id(
        snapshot.generation,
        "/fixture",
        "model-35.pt",
    ));
    let keyboard = |key| (Shell::named_key(key, false), mouse::Cursor::Unavailable);
    // Collect the real messages from one input batch, then reduce every one
    // before executing the accumulated widget effects against the rebuilt UI.
    let deferred = |shell: &mut Shell, app: &mut App, keys: &[Named]| {
        let events = keys.iter().copied().map(keyboard).collect::<Vec<_>>();
        let batch = shell.widget_input(app, &events);
        assert_eq!(batch.len(), keys.len());
        batch
            .into_iter()
            .map(|message| {
                assert!(matches!(message, Message::FileDialog(_)));
                update(app, message)
            })
            .collect::<Vec<_>>()
    };

    shell.focus(&app, from.clone());
    let before = shell.measured(&app, to.clone());
    assert!(before.visible().is_none());
    let arrow = deferred(&mut shell, &mut app, &[Named::ArrowDown]);
    snapshot.revision += 1;
    picker_changed(&mut shell, &mut app, &snapshot);
    for task in arrow {
        shell.effects(&mut app, task);
    }
    assert_eq!(shell.focused(&app), [Some(from.clone())]);
    assert_eq!(shell.measured(&app, to.clone()).target, before.target);

    let arrow = deferred(&mut shell, &mut app, &[Named::ArrowDown]);
    shell.move_to(&mut app, status::TRIGGER_ID);
    assert!(app.status.open);
    shell.tab(&mut app, false, status::CLOSE_ID);
    for task in arrow {
        shell.effects(&mut app, task);
    }
    assert_eq!(shell.focused(&app), [Some(status::CLOSE_ID.into())]);
    assert_eq!(shell.measured(&app, to.clone()).target, before.target);
    shell.key(&mut app, Named::Escape, false);
    assert!(!app.status.open);
    shell.focus(&app, from);
    let actions = deferred(&mut shell, &mut app, &[Named::ArrowDown, Named::Escape]);
    expect_stop(&mut outbound, snapshot.generation);
    assert_eq!(shell.focused(&app), [Some(status::TRIGGER_ID.into())]);
    for task in actions {
        shell.effects(&mut app, task);
    }
    assert_eq!(shell.focused(&app), [Some(status::TRIGGER_ID.into())]);
    assert_eq!(shell.measured(&app, to).target, before.target);
}

#[test]
fn file_picker_directory_click_and_enter_settle_navigation_and_later_edits() {
    for keyboard in [false, true] {
        let (mut app, mut shell, mut outbound) = fixture(FeatureId::Train);
        let mut snapshot = active_picker(&app, 8, FileDialogMode::OpenFile, 1);
        let entry = &mut snapshot.page.as_mut().unwrap().entries[0];
        entry.name = "sub".into();
        entry.directory = true;
        app.model.register_model_dialog(&snapshot.target).unwrap();
        picker_changed(&mut shell, &mut app, &snapshot);
        shell.click(&mut app, "dialog.file.new");
        shell.focus(&app, "dialog.file.location");
        shell.type_char(&mut app, 'x');
        assert_eq!(shell.field(&app, "dialog.file.location"), "/fixturex");

        let row = file_dialog::entry_id(snapshot.generation, "/fixture", "sub");
        if keyboard {
            shell.focus(&app, row);
            shell.key(&mut app, Named::Enter, false);
        } else {
            shell.click(&mut app, row);
        }
        let correlation =
            expect_browse(&mut outbound, &snapshot, FileDialogAction::Navigate, "sub");
        picker_listing(&mut shell, &mut app, &mut snapshot, correlation);
        for field in ["dialog.file.filename", "dialog.file.new_name"] {
            shell.focus(&app, field);
            shell.type_char(&mut app, 'n');
        }
        snapshot.revision += 1;
        let page = snapshot.page.as_mut().unwrap();
        page.loading = false;
        page.location = "/fixture/sub".into();
        picker_changed(&mut shell, &mut app, &snapshot);
        assert_eq!(shell.field(&app, "dialog.file.location"), "/fixture/sub");
        assert_eq!(shell.field(&app, "dialog.file.filename"), "n");
        assert_eq!(shell.field(&app, "dialog.file.new_name"), "n");

        shell.click(&mut app, "dialog.file.back");
        let back = expect_browse(
            &mut outbound,
            &snapshot,
            FileDialogAction::Navigate,
            "/fixture",
        );
        picker_listing(&mut shell, &mut app, &mut snapshot, back);
        shell.focus(&app, "dialog.file.location");
        shell.type_char(&mut app, 'y');
        snapshot.revision += 1;
        let page = snapshot.page.as_mut().unwrap();
        page.loading = false;
        page.location = page.root.clone();
        picker_changed(&mut shell, &mut app, &snapshot);
        assert_eq!(shell.field(&app, "dialog.file.location"), "/fixture/suby");
        shell.key(&mut app, Named::Enter, false);
        expect_browse(
            &mut outbound,
            &snapshot,
            FileDialogAction::Navigate,
            "/fixture/suby",
        );
    }
}

#[test]
fn file_picker_breadcrumbs_navigate_to_the_scoped_root_and_parent_directory() {
    const ROOT: &str = "dialog.file.root";
    const ANCESTOR: &str = "dialog.file.ancestor";
    const NESTED: &str = "/fixture/saved/weights";
    let (mut app, mut shell, mut outbound) = fixture(FeatureId::Train);
    let mut snapshot = active_picker(&app, 8, FileDialogMode::OpenFile, 1);
    snapshot.page.as_mut().unwrap().location = NESTED.into();
    app.model.register_model_dialog(&snapshot.target).unwrap();
    picker_changed(&mut shell, &mut app, &snapshot);
    assert_eq!(shell.label(&app, ROOT), "Root");
    assert_eq!(shell.label(&app, ANCESTOR), "saved");

    for (control, path, crumbs) in [
        (ANCESTOR, "/fixture/saved", &[ROOT][..]),
        ("dialog.file.back", NESTED, &[ROOT, ANCESTOR][..]),
        (ROOT, "/fixture", &[][..]),
    ] {
        if control == ANCESTOR {
            shell.focus(&app, control);
            shell.key(&mut app, Named::Enter, false);
        } else {
            shell.click(&mut app, control);
        }
        let correlation = expect_browse(&mut outbound, &snapshot, FileDialogAction::Navigate, path);
        assert!(shell.click(&mut app, ROOT).is_empty());
        picker_listing(&mut shell, &mut app, &mut snapshot, correlation);
        let listing = shell.inspect(&app);
        assert!(listing.region_width(ROOT).is_some());
        assert!(
            listing
                .focusable_ids()
                .iter()
                .all(|id| id != ROOT && id != ANCESTOR)
        );
        assert!(picker_intents(&mut outbound).is_empty());

        snapshot.revision += 1;
        let page = snapshot.page.as_mut().unwrap();
        page.loading = false;
        page.location = path.into();
        picker_changed(&mut shell, &mut app, &snapshot);
        assert_eq!(shell.field(&app, "dialog.file.location"), path);
        assert_eq!(shell.inspect(&app).region_order(&[ROOT, ANCESTOR]), crumbs);
    }
}

#[test]
fn file_picker_queued_row_actions_and_cancel_keep_their_rendered_identity() {
    let (mut app, mut shell, mut outbound) = fixture(FeatureId::Train);
    let mut snapshot = active_picker(&app, 8, FileDialogMode::OpenFile, 2);
    app.model.register_model_dialog(&snapshot.target).unwrap();
    picker_changed(&mut shell, &mut app, &snapshot);
    let row = file_dialog::entry_id(snapshot.generation, "/fixture", "model-00.pt");
    let queued = |shell: &mut Shell, app: &App, key| {
        let event = Shell::named_key(key, false);
        let messages = shell.widget_input(app, &[(event, mouse::Cursor::Unavailable)]);
        assert!(
            matches!(messages.as_slice(), [Message::FileDialog(_)]),
            "{messages:?}"
        );
        messages.into_iter().next().unwrap()
    };
    shell.focus(&app, row.clone());
    let step = queued(&mut shell, &app, Named::ArrowDown);
    let open = queued(&mut shell, &app, Named::Enter);
    let pick = queued(&mut shell, &app, Named::Space);
    let row_cancel = queued(&mut shell, &app, Named::Escape);
    shell.click(&mut app, "dialog.file.refresh");
    let refresh = expect_browse(&mut outbound, &snapshot, FileDialogAction::Refresh, "");
    shell.focus(&app, "dialog.file.location");
    for unavailable in [&step, &open, &pick] {
        shell.reduce(&mut app, unavailable.clone());
        assert_eq!(shell.focused(&app), [Some("dialog.file.location".into())]);
        assert_eq!(
            shell.field(&app, "dialog.file.filename"),
            "Filename or path"
        );
    }
    assert!(picker_intents(&mut outbound).is_empty());
    picker_listing(&mut shell, &mut app, &mut snapshot, refresh);
    snapshot.page.as_mut().unwrap().loading = false;
    snapshot.revision += 1;
    picker_changed(&mut shell, &mut app, &snapshot);
    shell.focus(&app, row.clone());
    for stale in [step, open, pick] {
        shell.reduce(&mut app, stale);
        shell.visible_focus(&app, row.clone().into(), &[file_dialog::LIST_ID]);
        assert_eq!(
            shell.field(&app, "dialog.file.filename"),
            "Filename or path"
        );
    }
    assert!(picker_intents(&mut outbound).is_empty());
    // Space selects the displayed name. Enter on the same file issues Select.
    shell.key(&mut app, Named::Space, false);
    assert_eq!(shell.field(&app, "dialog.file.filename"), "model-00.pt");
    assert!(picker_intents(&mut outbound).is_empty());
    shell.focus(&app, "dialog.file.location");
    let field_cancel = queued(&mut shell, &app, Named::Escape);
    shell.focus(&app, status::TRIGGER_ID);
    for key in [Named::Enter, Named::Space] {
        shell.key(&mut app, key, false);
        assert!(app.status.open);
        shell.key(&mut app, Named::Escape, false);
        assert!(!app.status.open && app.model.dialog_stop_available());
        shell.focus(&app, status::TRIGGER_ID);
    }
    let header_cancel = queued(&mut shell, &app, Named::Escape);
    let cancel = mouse::Cursor::Available(shell.bounds(&app, file_dialog::STOP_STABLE_ID).center());
    let clicks = shell.widget_input(
        &app,
        &[
            (
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                cancel,
            ),
            (
                Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
                cancel,
            ),
        ],
    );
    assert!(matches!(clicks.as_slice(), [Message::FileDialog(_)]));
    let pointer_cancel = clicks.into_iter().next().unwrap();
    shell.focus(&app, row);
    shell.key(&mut app, Named::Enter, false);
    let open = expect_browse(
        &mut outbound,
        &snapshot,
        FileDialogAction::Select,
        "model-00.pt",
    );
    let terminal = crate::view_model::test_support::dialog_completion(
        snapshot.target.clone(),
        snapshot.generation,
        snapshot.revision + 1,
        None,
    );
    use crate::application_codec::IntoApplicationValue;
    shell.reduce(
        &mut app,
        Message::Transport(TransportEvent::IntentReply(IntentReply {
            correlation: open,
            result: Ok(terminal.into_application_transport_value()),
        })),
    );
    assert!(app.model.dialog_context().is_none());
    snapshot.generation += 1;
    snapshot.revision += 2;
    app.model.register_model_dialog(&snapshot.target).unwrap();
    picker_changed(&mut shell, &mut app, &snapshot);
    shell.focus(&app, "dialog.file.location");
    for stale in [row_cancel, field_cancel, header_cancel, pointer_cancel] {
        shell.reduce(&mut app, stale);
        assert!(app.model.dialog_stop_available());
        assert_eq!(shell.focused(&app), [Some("dialog.file.location".into())]);
    }
    assert!(picker_intents(&mut outbound).is_empty());
}

#[test]
fn save_picker_submits_the_typed_name_and_requires_the_native_overwrite_prompt() {
    for edit_during_listing in [false, true] {
        let (mut app, mut shell, mut outbound) = fixture(FeatureId::Train);
        let mut snapshot = active_picker(&app, 12, FileDialogMode::SaveFile, 0);
        app.model.register_model_dialog(&snapshot.target).unwrap();
        picker_changed(&mut shell, &mut app, &snapshot);
        shell.focus(&app, "dialog.file.filename");
        for c in "old.pt".chars() {
            shell.type_char(&mut app, c);
        }
        assert_eq!(shell.label(&app, "dialog.file.select"), "Save");
        shell.key(&mut app, Named::Enter, false);
        let selection = expect_browse(&mut outbound, &snapshot, FileDialogAction::Select, "old.pt");
        picker_listing(&mut shell, &mut app, &mut snapshot, selection);
        if edit_during_listing {
            shell.type_char(&mut app, 'x');
        }
        snapshot.revision += 1;
        let loaded = snapshot.page.as_mut().unwrap();
        loaded.loading = false;
        loaded.overwrite = "/fixture/old.pt".into();
        picker_changed(&mut shell, &mut app, &snapshot);
        let (name, label, action, path) = if edit_during_listing {
            ("old.ptx", "Save", FileDialogAction::Select, "old.ptx")
        } else {
            ("old.pt", "Replace", FileDialogAction::ConfirmOverwrite, "")
        };
        assert_eq!(shell.field(&app, "dialog.file.filename"), name);
        assert_eq!(shell.label(&app, "dialog.file.select"), label);
        shell.click(&mut app, "dialog.file.select");
        expect_browse(&mut outbound, &snapshot, action, path);
    }
}

#[test]
fn save_picker_recovered_overwrite_accepts_one_explicit_replace() {
    let (mut app, mut shell, mut outbound) = fixture(FeatureId::Train);
    let mut active = active_picker(&app, 21, FileDialogMode::SaveFile, 0);
    active.revision = 11;
    active.page.as_mut().unwrap().overwrite = "/fixture/existing.pt".into();
    let snapshots = crate::generated::application_snapshot_defaults()
        .unwrap()
        .into_iter()
        .map(|fact| match fact.value {
            crate::generated::ApplicationSnapshot::FileDialog(_) => {
                crate::generated::ApplicationSnapshot::FileDialog(active.clone())
            }
            other => other,
        })
        .collect();
    shell.reduce(
        &mut app,
        Message::Transport(TransportEvent::Bootstrap(Bootstrap {
            input_epoch: 1,
            schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
            snapshots,
        })),
    );
    assert_eq!(app.model.dialog_context().unwrap().target, active.target);
    assert_eq!(shell.label(&app, "dialog.file.select"), "Replace");
    assert_eq!(
        shell.field(&app, "dialog.file.filename"),
        "/fixture/existing.pt"
    );
    assert!(picker_intents(&mut outbound).is_empty());
    shell.click(&mut app, "dialog.file.select");
    shell.click(&mut app, "dialog.file.select");
    expect_browse(
        &mut outbound,
        &active,
        FileDialogAction::ConfirmOverwrite,
        "",
    );
}

#[test]
fn cover_settles_the_scale_slider_and_cancels_the_live_pointer_and_pan_once() {
    use crate::generated::{PresentationSourceKind, WorkspaceMouseKind, WorkspacePoint};
    use crate::presentation_surface::SurfaceGestureKind;
    use crate::view::{live, router, workspace};
    let (mut app, mut shell, _records) = fixture(FeatureId::Live);
    shell.click(&mut app, status::SETTINGS_ID);
    for (fraction, hover) in [(0.8, true), (0.05, false)] {
        let track = shell.measured(&app, "settings.ui_scale.track".into());
        let scale = track.visible().expect("UI scale track must be reachable");
        assert!(track.target.is_within(&scale.expand(0.001)));
        assert!(scale.is_within(&shell.bounds(&app, "settings.ui_scale")));
        shell.motion(
            &mut app,
            iced::Point::new(scale.x + scale.width * fraction, scale.center_y()),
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
            .capture_output(&mut output)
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
    assert!(
        !messages
            .iter()
            .any(|m| matches!(m, Message::Workspace(_) | Message::ModelSelection(..)))
    );
    shell.key(&mut app, Named::Escape, false);
    assert!(!app.status.open);
    let messages = shell.events(&mut app, &events[..2]);
    assert!(!app.status.open);
    assert_eq!(
        messages
            .iter()
            .filter(|m| matches!(
                m,
                Message::ModelSelection(FeatureId::Train, model_card::Message::ToggleList)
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
        assert!(
            !messages
                .iter()
                .any(|m| matches!(m, Message::Workspace(_) | Message::ModelSelection(..)))
        );
        assert!(app.status.open);
        shell.key(&mut app, Named::Escape, false);
    }
}

#[test]
fn live_profile_label_anchors_pointer_focus_and_keyboard_traversal_at_the_picker() {
    const LABEL: &str = "live.profile.label";
    const SELECT: &str = "live.profile.select";
    const NAME: &str = "live.profile.name";
    let (mut app, mut shell, _records) = fixture(FeatureId::Live);
    shell.reveal(&mut app, NAME);
    shell.reveal(&mut app, LABEL);
    shell.focus(&app, NAME);
    let bounds = shell
        .inspect(&app)
        .visible_text_bounds(LABEL)
        .expect("visible Profile label");
    let picker = shell.measured(&app, SELECT.into());
    assert!(
        picker.visible().is_some(),
        "hidden Profile picker: {picker:?}"
    );
    // A block caption can occupy the entire row. Hit the leading glyph,
    // leaving the trailing whitespace outside the activation gesture.
    let leading = (bounds.height * 0.25).min(bounds.width / 2.0);
    shell.motion(
        &mut app,
        iced::Point::new(bounds.x + leading, bounds.center_y()),
    );
    for event in [mouse::Event::ButtonPressed, mouse::Event::ButtonReleased] {
        shell.event(&mut app, Event::Mouse(event(mouse::Button::Left)));
    }
    assert_eq!(
        shell.focused(&app),
        [Some(widget::Id::new(SELECT))],
        "label text at {bounds:?}, picker at {picker:?}"
    );
    shell.tab(&mut app, false, NAME);
    shell.tab(&mut app, true, SELECT);
}

#[test]
fn passive_status_retains_anonymous_text_focus_and_named_field_selection() {
    use crate::view::{annotation, router};
    let (mut app, mut shell, _records) = fixture(FeatureId::Annotate);
    shell.height = 4000.0;
    let field = shell
        .inspect(&app)
        .private_field_bounds(None)
        .expect("anonymous category field");
    shell.motion(&mut app, field.center());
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
            Message::Workspace(router::Message::Annotation(annotation::Message::Sidebar(
                annotation::sidebar::Message::CategoryDraftChanged(value),
            ))) => Some(value),
            _ => None,
        })
        .unwrap();
    shell.move_to(&mut app, status::TRIGGER_ID);
    assert!(app.status.open);
    shell.key(&mut app, Named::Escape, false);
    assert_eq!(shell.focused(&app), [None]);
    assert!(shell.type_char(&mut app, '2').iter().any(|m| matches!(m, Message::Workspace(router::Message::Annotation(annotation::Message::Sidebar(annotation::sidebar::Message::CategoryDraftChanged(value)))) if *value == format!("{before}2"))));

    let (mut app, mut shell, _records) = fixture(FeatureId::Live);
    shell.reveal(&mut app, "live.profile.name");
    const PROFILE: &str = "live.profile.name";
    let bounds = shell
        .inspect(&app)
        .private_field_bounds(Some(PROFILE))
        .unwrap();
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
        shell.inspect(&app).private_field_bounds(Some(PROFILE)),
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
    assert_eq!(shell.field(&app, PROFILE), "abcdx");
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
            .any(|m| matches!(m, Message::Workspace(_) | Message::ModelSelection(..)))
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
        let radio =
            crate::studio::radio_choice(id, "Choice", false, enabled.then_some(id), "ignored");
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
    let task = update(
        &mut app,
        Message::Workspace(crate::view::router::Message::Explore(
            explore::Message::LoadingOptions(true),
        )),
    );
    shell.effects(&mut app, task);
    let gpu = crate::generated::constraint_workflowsexploredeviceid()
        .stable_field_id
        .to_string();
    shell.reveal(&mut app, gpu.clone());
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
    for width in [1020.0, 1920.0, 2560.0, 1500.0] {
        shell.width = width;
        assert!(
            (shell.bounds(&app, explore::DATASET_PANE_ID).width
                - crate::view::workflow::PaneLayout::new(width).setup)
                .abs()
                < 0.1
        );
        assert_eq!(
            shell.focused(&app),
            [Some(widget::Id::new(explore::DETAIL_CLOSE_ID))]
        );
    }
    shell.surface = None;
    crate::presentation_surface::retire_publication(frame);
    assert_eq!(shell.bounds(&app, explore::DATASET_PANE_ID), before);
    shell.reveal(&mut app, gpu.clone());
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
        let edited = shell.type_char(&mut app, '7');
        let submitted = shell.key(&mut app, Named::Enter, false);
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
        let preview = policy_message().unwrap_or_else(|| {
            panic!(
                "typed assist preview: edits={edited:?}, submit={submitted:?}, field={}",
                shell.field(&app, "live.assist.layer.3.brush-hardness.value")
            )
        });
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
    use crate::generated::{ExploreMode, constraint_workflowsannotateoutputdir};
    use crate::view::{annotation, router};
    crate::presentation_surface::reset_test_releases();
    let (mut app, mut shell, _) = fixture(FeatureId::Annotate);
    let explore = app.model.explore.snapshot.as_mut().unwrap();
    explore.mode = ExploreMode::Detail;
    explore.selectedimage = Some(0);
    explore.dataset.identity = 1;
    let image = crate::generated::ExploreImageMetadata::fixture(
        explore,
        crate::view_model::test_support::visual_frame(
            crate::generated::PresentationSourceKind::Explore,
            1,
        ),
    );
    let offered = crate::view_model::test_support::offer_explore(&image, 1);
    app.model.observe_explore_action(offered.frame.unwrap());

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
fn explore_class_rows_reveal_through_each_list_and_sidebar_in_both_directions() {
    use crate::view::explore;
    let (mut app, mut shell, _records) = fixture(FeatureId::Explore);
    shell.height = 380.0;
    let snapshot = app.model.explore.snapshot.as_mut().unwrap();
    snapshot.ready = true;
    snapshot.dataset.classcatalogidentity = 27;
    snapshot.dataset.classnames = (0..32)
        .map(|i| crate::generated::ClassName {
            value: format!("Category {i}"),
        })
        .collect();
    for (list, sidebar) in [
        (explore::FILTER_CLASSES_ID, explore::DATASET_SCROLL_ID),
        (explore::OVERLAY_CLASSES_ID, explore::DETAILS_SCROLL_ID),
    ] {
        let first = format!("{list}.27.0");
        let last = format!("{list}.27.31");
        let before = shell.measured(&app, last.clone().into()).target;
        let clip = shell.bounds(&app, list);
        assert!(before.y + before.height > clip.y + clip.height);
        shell.focus(&app, first);
        for (reverse, row) in (1..32)
            .map(|i| (false, i))
            .chain((0..31).rev().map(|i| (true, i)))
        {
            shell.key(&mut app, Named::Tab, reverse);
            shell.visible_focus(
                &app,
                format!("{list}.27.{row}").into(),
                &[crate::view::HORIZONTAL_SCROLL_ID, sidebar, list],
            );
        }
    }

    shell.effects(
        &mut app,
        iced::widget::operation::snap_to(
            explore::DATASET_SCROLL_ID,
            iced::widget::operation::RelativeOffset::START,
        ),
    );
    let shuffled = explore::ORDER_SHUFFLED_ID;
    let before = shell.measured(&app, shuffled.into());
    let sidebar = before.named_clip(explore::DATASET_SCROLL_ID).unwrap();
    assert!(before.target.y >= sidebar.y + sidebar.height);
    shell.reveal(&mut app, shuffled);
    let after = shell.measured(&app, shuffled.into());
    assert!(after.target.y < before.target.y);
    assert!(after.target.is_within(&after.viewport().unwrap()));
    assert!(
        shell
            .click(&mut app, shuffled)
            .iter()
            .any(|message| matches!(
                message,
                Message::Workspace(crate::view::router::Message::Explore(
                    explore::Message::Dataset(explore::dataset::Message::OrderSelected(
                        crate::generated::ExploreOrder::Shuffled
                    ))
                ))
            ))
    );
}

#[test]
fn annotation_traversal_reveals_each_focused_list_choice() {
    use crate::generated::{AnnotationColor, ClassName};
    use crate::view::{annotation, router};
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
        shell.focus(&app, "annotation.class.0");
        for i in 1..12 {
            shell.key(&mut app, Named::Tab, false);
            shell.visible_focus(
                &app,
                format!("annotation.class.{i}").into(),
                &[
                    crate::view::HORIZONTAL_SCROLL_ID,
                    "workflow.inspector.scroll",
                    annotation::CLASS_LIST_ID,
                ],
            );
        }
        for i in (0..11).rev() {
            shell.key(&mut app, Named::Tab, true);
            shell.visible_focus(
                &app,
                format!("annotation.class.{i}").into(),
                &[
                    crate::view::HORIZONTAL_SCROLL_ID,
                    "workflow.inspector.scroll",
                    annotation::CLASS_LIST_ID,
                ],
            );
        }
        shell.focus(&app, "annotation.object.0");
        for i in 1..50 {
            shell.key(&mut app, Named::Tab, false);
            shell.visible_focus(
                &app,
                format!("annotation.object.{i}").into(),
                &[
                    crate::view::HORIZONTAL_SCROLL_ID,
                    "workflow.setup.scroll",
                    annotation::OBJECT_LIST_ID,
                ],
            );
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

fn annotation_surface() -> Surface {
    Surface {
        high: 1,
        low: 1,
        width: 640,
        height: 480,
        ..Surface::empty()
    }
}

pub(super) fn annotation_pointer(app: &mut App, pressed: bool) {
    let mut shell = shell();
    shell.surface = Some(crate::view_model::test_support::physical_surface(
        crate::view_model::test_support::physical_frame(
            crate::generated::presentation_source_session(
                crate::generated::PresentationSourceKind::Annotation,
            ),
            1,
            1,
            640,
            480,
        ),
    ));
    shell.move_to(app, crate::view::workspace::STABLE_ID);
    let event = if pressed {
        mouse::Event::ButtonPressed(mouse::Button::Left)
    } else {
        mouse::Event::ButtonReleased(mouse::Button::Left)
    };
    assert!(
        !shell
            .event(app, Event::Mouse(event))
            .iter()
            .any(|message| matches!(message, Message::Workspace(_)))
    );
}

#[test]
fn unavailable_and_non_pointer_workspace_gestures_remain_local() {
    use crate::view_model::ApplicationIntentEndpoint;
    for configuration in 0..5 {
        crate::presentation_surface::reset_test_releases();
        let (mut app, mut shell, _records) = fixture(FeatureId::Annotate);
        if configuration == 0 {
            app.model = ApplicationModel::default();
        } else {
            let annotation = app.model.annotation.snapshot.as_mut().unwrap();
            annotation.ready = true;
            annotation.busy = false;
            annotation.revision = 1;
            annotation.uirevision = 1;
            annotation.inputdocumentepoch = 1;
            annotation.ui.documentrevision = 1;
            crate::view_model::test_support::annotation_offer(annotation, 1);
            match configuration {
                1 => annotation.ui.documentrevision = 0,
                2 => annotation.cancellationrequested = true,
                3 => {
                    let _ = app
                        .model
                        .begin_intent(ApplicationIntentEndpoint::AnnotationEdit)
                        .unwrap();
                }
                _ => {}
            }
        }
        shell.surface = Some(annotation_surface());
        let pending = app.model.pending_count();
        shell.move_to(&mut app, crate::view::workspace::STABLE_ID);
        let event = if configuration == 4 {
            let _ = shell.event(
                &mut app,
                Event::Keyboard(keyboard::Event::ModifiersChanged(keyboard::Modifiers::CTRL)),
            );
            Event::Mouse(mouse::Event::WheelScrolled {
                delta: mouse::ScrollDelta::Lines { x: 0.0, y: 1.0 },
            })
        } else {
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
        };
        assert!(
            !shell
                .event(&mut app, event)
                .iter()
                .any(|message| matches!(message, Message::Workspace(_)))
        );
        assert_eq!(app.model.pending_count(), pending);
    }
}
