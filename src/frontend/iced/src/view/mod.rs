/// Presents annotation editing tools and image interaction.
pub mod annotation;
/// Maps workspace proportions to selector choices and display geometry.
pub mod aspect_ratio;
/// Displays optional diagnostics alongside the current page.
pub mod diagnostics;
/// Presents dataset browsing, sample filtering and export controls.
pub mod explore;
/// Provides the model export workflow and its configuration controls.
pub mod export;
/// Presents native file selection and handles picker input.
pub mod file_dialog;
pub mod image_viewer;
/// Coordinates capture, model routing and interactive sample collection.
pub mod live;
pub mod metrics;
pub(crate) mod modal;
/// Builds the workspace switcher from the application route catalog.
pub mod navigation;
/// Presents prediction inputs, output controls and visual results.
pub mod predict;
/// Maintains workspace components and directs page messages.
pub mod router;
/// Manages editable preferences and reset confirmation.
pub mod settings;
/// Collects reusable controls and presentation behavior for workspace views.
pub mod shared;
pub mod status;
pub mod system_info;
/// Presents training configuration, progress and output selection.
pub mod train;
/// Presents validation configuration, measurements and sample inspection.
pub mod validate;
/// Provides reusable model, device and action controls for workflow pages.
pub mod workflow;
/// Sizes image displays for available workspace geometry.
pub mod workspace;

use crate::fluent_theme::Element;
use crate::message::Message;
/// Reuse Studio's minimum logical page width in shell calculations.
pub(crate) use crate::studio::PAGE_MIN_WIDTH;
use crate::studio::layout::{Number, number};

use crate::studio;
use crate::view_model::ApplicationModel;
use shared::tooltip::responsive;

/// Scroll target for horizontal overflow of the application shell.
pub const HORIZONTAL_SCROLL_ID: &str = "application.horizontal.scroll";
/// Stable identifier for the application page scroll area.
pub const PAGE_SCROLL_ID: &str = "application.page.scroll";
/// Scroll target used to reveal workspace navigation entries.
pub(crate) const NAVIGATION_SCROLL_ID: &str = "navigation.scroll";

/// Return the viewport width in logical pixels subject to the Studio minimum.
pub fn page_width(viewport_width: f32) -> f32 {
    viewport_width.max(PAGE_MIN_WIDTH)
}

/// Supplies measured navigation and connection geometry to the shell template.
pub(crate) struct Shell {
    /// Logical width remaining for workspace routes after header controls or rail sizing.
    pub(crate) routes_width: f32,
    /// Whether the page currently owns input beneath application overlays.
    pub(crate) active: bool,
    /// Logical page width after subtracting the navigation rail.
    pub(crate) width: f32,
    /// Logical width allocated to the connection indicator.
    pub(crate) available: f32,
    /// Static caption for the current controller connection state.
    pub(crate) connection: &'static str,
    /// Secondary text size from the active typography settings.
    pub(crate) secondary: f32,
}

/// Compose the responsive shell and stacked overlays, directing input to the foreground surface.
pub fn view<'a>(
    model: &'a ApplicationModel,
    surface: Option<crate::presentation_surface::Surface>,
    diagnostics_component: &'a diagnostics::Component,
    router: &'a router::Router,
    settings_component: &'a settings::Component,
    status_component: &'a status::Component,
    picker: &'a file_dialog::Component,
) -> Element<'a, Message> {
    settings_component.activate_layout();
    let _frame = router.locals.enter();
    let _appearance =
        shared::tooltip::appearance(settings_component.draft().map(|draft| &draft.ui));
    let foreground = status_component.foreground(model, settings_component);
    let page_active = foreground == modal::Surface::Page;
    let base = responsive(move |size| {
        let rail = number(Number::RailWidth).min(size.width * 0.5);
        let page_width = page_width(size.width) - rail;
        let body: Element<'_, Message> = responsive(move |body_size| -> Element<'_, Message> {
            studio::local::page(router.active(), || {
                studio::motion::page(router.active(), || {
                    router.view(
                        model,
                        settings_component,
                        surface,
                        page_width,
                        body_size.height.max(1.0),
                    )
                })
            })
        })
        .into();
        let typography = settings_component.state().typography(model.typography());
        let compact_status = rail > 0.0 || size.width < PAGE_MIN_WIDTH + 160.0;
        let status_width = if compact_status {
            status::COMPACT_STATUS_WIDTH
        } else {
            status::STATUS_WIDTH
        };
        let connection_width = if rail > 0.0 {
            rail
        } else {
            (size.width - PAGE_MIN_WIDTH + 64.0).clamp(0.0, 152.0)
        };
        let routes_width = if rail > 0.0 {
            rail
        } else {
            let group = number(Number::MastGap);
            let controls =
                studio::INFO_WIDTH + studio::SETTINGS_WIDTH + status_width + connection_width;
            (size.width - controls - 2.0 * number(Number::MastPadding) - 4.0 * group).max(0.0)
        };
        let header = |control| status_component.header(control).map(Message::Status);
        let diagnostics = settings_component.state().diagnostics_visible().then(|| {
            modal::layer(
                page_active,
                diagnostics::view(model, diagnostics_component).map(Message::Diagnostics),
            )
            .into()
        });
        studio::shell::view(
            Shell {
                active: page_active,
                routes_width,
                width: page_width,
                available: connection_width,
                connection: model.connection.label(),
                secondary: typography.secondary,
            },
            HORIZONTAL_SCROLL_ID.into(),
            NAVIGATION_SCROLL_ID.into(),
            router
                .navigation(typography, routes_width)
                .map(Message::Workspace),
            status_component
                .trigger(&model.notices, compact_status)
                .map(Message::Status),
            header(status::Control::SystemInfo),
            header(status::Control::Settings),
            body,
            diagnostics,
        )
    });

    let layer = |surface, content| {
        modal::layer(
            foreground == surface
                && (surface != modal::Surface::FileDialog || model.dialog_stop_available()),
            studio::modal_layer::view(content),
        )
    };
    let dialog = picker.view(model).map(|content| {
        layer(modal::Surface::FileDialog, content.map(Message::FileDialog))
            .on_key_press(move |key, focused| {
                file_dialog::key_pressed(model, key, focused).map(Message::FileDialog)
            })
            .into()
    });
    let preferences = settings_component.is_open().then(|| {
        if settings_component.info_open() {
            layer(
                modal::Surface::Settings,
                system_info::view(model, settings_component.state()).map(Message::SystemInfo),
            )
            .on_key_press(|key, _| {
                matches!(key, iced::keyboard::key::Named::Escape)
                    .then_some(Message::SystemInfo(system_info::Message::Close))
            })
            .into()
        } else {
            layer(
                modal::Surface::Settings,
                settings_component.view(model).map(Message::Settings),
            )
            .into()
        }
    });
    let reset = settings_component.reset_confirmation().then(|| {
        layer(
            modal::Surface::Reset,
            settings::reset_confirmation(
                !settings_component.has_local_edits() && model.settings_reset_available(),
            )
            .map(Message::Settings),
        )
        .into()
    });
    status_component.wrap(
        studio::overlay_stack::view(base.into(), dialog, preferences, reset),
        &model.notices,
        foreground,
        foreground.fallback(model),
    )
}

#[cfg(test)]
mod tests {
    use crate::view_model::ApplicationModel;

    #[test]
    fn header_layout_preserves_button_height_and_status_connection_order() {
        use iced::advanced::{Layout, layout, widget};
        use iced::{Rectangle, Size};
        use std::collections::HashMap;

        #[derive(Default)]
        struct Bounds(HashMap<widget::Id, Rectangle>);
        impl widget::Operation for Bounds {
            fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
                operate(self);
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                if let Some(id) = id {
                    self.0.insert(id.clone(), bounds);
                }
            }
            fn scrollable(
                &mut self,
                id: Option<&widget::Id>,
                bounds: Rectangle,
                _: Rectangle,
                _: iced::Vector,
                _: &mut dyn widget::operation::Scrollable,
            ) {
                self.container(id, bounds);
            }
        }

        let renderer = crate::test_support::widgets::renderer();
        let model = crate::view_model::test_support::bootstrapped();
        let router = super::router::Router::default();
        let settings = super::settings::Component::default();
        let status = super::status::Component::default();
        let diagnostics = super::diagnostics::Component::default();
        let picker = super::file_dialog::Component::default();
        for width in [320.0, 360.0, 700.0, 1020.0, 1479.0, 2200.0] {
            let mut view = super::view(
                &model,
                None,
                &diagnostics,
                &router,
                &settings,
                &status,
                &picker,
            );
            let mut tree = widget::Tree::new(&view);
            tree.diff(&mut view);
            let node = view.as_widget_mut().layout(
                &mut tree,
                &renderer,
                &layout::Limits::new(Size::ZERO, Size::new(width, 720.0)),
            );
            let mut bounds = Bounds::default();
            view.as_widget_mut()
                .operate(&mut tree, Layout::new(&node), &renderer, &mut bounds);
            let control = |id| bounds.0[&widget::Id::from(id)];
            let train = control("navigation.train");
            assert!(train.height >= 32.0, "width {width}: {train:?}");
            let status = control(super::status::TRIGGER_ID);
            let settings = control("navigation.settings");
            let info = control(super::status::INFO_ID);
            let navigation = control(super::NAVIGATION_SCROLL_ID);
            assert!(navigation.x + navigation.width <= status.x);
            assert!(status.x >= 0.0 && status.x + status.width <= info.x);
            assert!(info.x + info.width <= settings.x);
            assert!(settings.x + settings.width <= width);
            // Short captions share the action minimum. The compact status
            // label uses a different font size and can round fractionally.
            for button in [status, info, settings] {
                assert!(button.height >= 32.0, "width {width}: {button:?}");
                assert!(button.height <= train.height);
                assert!(
                    (button.center_y() - train.center_y()).abs() <= 1.0,
                    "width {width}: {train:?} {button:?}"
                );
            }
            if width == 320.0 {
                assert_eq!(control("navigation.connection").width, 0.0);
                continue;
            }
            let connection = control("navigation.connection");
            assert!(status.x + status.width <= connection.x);
            assert!(connection.x + connection.width < settings.x);
            if width >= super::PAGE_MIN_WIDTH {
                let explore = control("navigation.explore");
                assert!(
                    explore.x + explore.width <= navigation.x + navigation.width + 1.0,
                    "width {width}: final tab {explore:?} outside {navigation:?}"
                );
                let gap = connection.x - (status.x + status.width);
                assert!(
                    gap <= info.x - (connection.x + connection.width) + 1.0,
                    "width {width}: Status {status:?}, Explore {explore:?}, Connected {connection:?}"
                );
            }
        }
    }

    #[test]
    fn focused_routes_construct_at_narrow_and_wide_shell_widths() {
        let snapshots = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|snapshot| snapshot.value)
            .collect();
        let mut model = ApplicationModel::default();
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, snapshots)
            .unwrap();
        let mut router = super::router::Router::default();
        let settings = super::settings::Component::default();
        for feature in crate::generated::FEATURE_ID_VALUES {
            router.select(*feature);
            drop(router.view(&model, &settings, None, 700.0, 720.0));
            drop(router.view(&model, &settings, None, 1200.0, 720.0));
        }

        assert_eq!(super::HORIZONTAL_SCROLL_ID, "application.horizontal.scroll");
        assert_eq!(super::PAGE_SCROLL_ID, "application.page.scroll");
        assert_eq!(super::workspace::STABLE_ID, "workflow.visual.workspace");
    }

    #[test]
    fn canvas_grows_with_the_viewport_above_the_desktop_minimum() {
        assert_eq!(super::PAGE_MIN_WIDTH, 1020.0);
        for width in [700.0, 1019.0, 1020.0, 1500.0, 1920.0, 2560.0] {
            assert_eq!(super::page_width(width), width.max(super::PAGE_MIN_WIDTH));
        }
    }
}
