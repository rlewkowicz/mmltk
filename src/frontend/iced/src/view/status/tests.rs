use super::*;
use crate::view_model::notices::{Origin, failure};
#[test]
fn hover_latch_click_leave_and_keyboard_touch_opening_have_independent_lifetimes() {
    let mut component = Component::default();
    component.hover(true, true);
    assert!(component.open);
    assert!(component.focus.is_none());
    component.close();
    component.hover(true, true);
    assert!(!component.open);
    component.hover(false, true);
    component.hover(true, true);
    assert!(component.open);
    component.activate(Opening::Mouse, true);
    component.hover(false, true);
    assert!(!component.open);
    for opening in [Opening::Keyboard, Opening::Touch] {
        component.activate(opening, true);
        component.hover(true, true);
        component.hover(false, true);
        assert!(component.open);
        component.close();
    }
}
#[test]
fn popup_dimensions_remain_inside_narrow_and_wide_viewports() {
    for width in [320.0, 700.0, 1020.0, 1500.0, 2200.0] {
        let trigger = iced::Rectangle {
            x: (width - STATUS_WIDTH) * 0.5,
            y: 9.0,
            width: STATUS_WIDTH,
            height: CONTROL_HEIGHT,
        };
        let rect = overlay::panel_bounds(iced::Size::new(width, 720.0), trigger);
        assert_eq!(rect.width, (0.6 * width).min(720.0).min(width - 24.0));
        assert!(rect.x >= 12.0 && rect.x + rect.width <= width - 12.0);
        assert!(rect.y >= 12.0 && rect.y + rect.height <= 708.0);
        let rail = iced::Rectangle {
            x: 6.0,
            y: 615.0,
            width: COMPACT_STATUS_WIDTH,
            ..trigger
        };
        let popup = overlay::panel_bounds(iced::Size::new(width, 720.0), rail);
        assert!(popup.height > 500.0 && popup.y >= 12.0 && popup.y + popup.height < rail.y);
    }
    assert!(COMPACT_STATUS_WIDTH < STATUS_WIDTH);
    assert_eq!(INFO_WIDTH, SETTINGS_WIDTH);
}
#[test]
fn healthy_and_alert_themes_preserve_exact_border_and_fill_rules() {
    for dark in [false, true] {
        let theme = crate::fluent_theme::app_theme(dark);
        let healthy = alert_style(&theme, 0.0, false);
        assert_eq!(healthy.border.width, 0.0);
        let alert = alert_style(&theme, 0.0, true);
        assert_eq!(alert.border.width, 1.0);
        assert_eq!(alert.border.color, iced::Color::WHITE);
        assert_ne!(alert.background, alert_style(&theme, 1.0, true).background);
        for state in [
            iced::widget::button::Status::Active,
            iced::widget::button::Status::Hovered,
            iced::widget::button::Status::Pressed,
        ] {
            let settings = Control::Settings.style(&theme, state, 0.0, false);
            let ordinary = crate::fluent_theme::button_navigation(&theme, state);
            assert_eq!(settings.border, ordinary.border);
            assert_eq!(settings.border.width, 1.0);
            assert_eq!(settings.background, ordinary.background);
        }
    }
}
#[test]
fn only_visible_controls_participate_in_status_traversal() {
    let mut component = Component::default();
    let mut notices = NoticeStore::default();
    notices.terminal(Origin::Provider, 0, 1, || Some(failure("one")));
    let id = notices.latest().unwrap().id;
    component.sync(&notices);
    assert!(component.controls(Surface::Page).eq([
        Control::Trigger,
        Control::SystemInfo,
        Control::Settings
    ]));
    for surface in [Surface::FileDialog, Surface::Settings, Surface::Reset] {
        assert!(component.controls(surface).eq([Control::Trigger]));
        assert!(!component.contains_control(surface, Control::Settings));
    }
    component.activate(Opening::Keyboard, true);
    assert!(component.controls(Surface::Status).eq([
        Control::Trigger,
        Control::Close,
        Control::Copy(id),
        Control::Detail(id),
        Control::Dismiss(id)
    ]));
    assert!(!component.contains_control(Surface::Status, Control::Settings));
    component.focus = Some(Control::Trigger);
    assert_eq!(component.traverse(false), Control::Close);
    assert_eq!(component.traverse(true), Control::Dismiss(id));
    notices.dismiss(id);
    component.close();
    assert!(component.controls(Surface::Page).eq([
        Control::Trigger,
        Control::SystemInfo,
        Control::Settings
    ]));
}

#[test]
fn detail_selection_is_retained_read_only_and_replaced_only_with_its_content_version() {
    let mut component = Component::default();
    let mut notices = NoticeStore::default();
    let origin = Origin::Interaction(crate::generated::ENDPOINT_Annotation_Input);
    for endpoint in [
        crate::generated::ENDPOINT_Explore_Input,
        crate::generated::ENDPOINT_Explore_UpdateViewport,
    ] {
        assert_eq!(source_label(Origin::Interaction(endpoint)), "Explore");
    }
    notices.terminal(origin, 0, 1, || Some(failure("first\n\nmiddle\nlast")));
    let row = notices.latest().unwrap();
    let id = row.id;
    assert_eq!(
        description(row),
        "Annotate · Error\nOperation failed\n\nfirst\n\nmiddle\nlast"
    );
    assert_eq!(row.copy_text(), "Operation failed\n\nfirst\n\nmiddle\nlast");
    component.sync(&notices);
    assert_eq!(
        component.copy_detail(id).as_deref(),
        Some("first\n\nmiddle\nlast")
    );
    component.select_detail(id, iced::widget::text_editor::Action::SelectAll);
    assert_eq!(
        component.details[&id].content.selection().as_deref(),
        Some("first\n\nmiddle\nlast")
    );
    component.select_detail(
        id,
        iced::widget::text_editor::Action::Edit(iced::widget::text_editor::Edit::Insert('x')),
    );
    assert_eq!(
        component.details[&id].content.text(),
        "first\n\nmiddle\nlast"
    );
    component.sync(&notices);
    assert_eq!(
        component.details[&id].content.selection().as_deref(),
        Some("first\n\nmiddle\nlast")
    );
    notices.terminal(origin, 0, 1, || Some(failure("updated")));
    component.sync(&notices);
    assert_eq!(component.details[&id].content.text(), "updated");
    component.select_detail(
        id,
        iced::widget::text_editor::Action::Move(iced::widget::text_editor::Motion::DocumentStart),
    );
    component.select_detail(
        id,
        iced::widget::text_editor::Action::Select(iced::widget::text_editor::Motion::Right),
    );
    assert_eq!(component.copy_detail(id).as_deref(), Some("u"));
    notices.dismiss(id);
    component.sync(&notices);
    assert!(component.details.is_empty());
    assert!(component.copy_detail(id).is_none());
}

#[test]
fn unrelated_interactions_copy_and_other_rows_preserve_the_retained_editor() {
    let mut component = Component::default();
    let mut notices = NoticeStore::default();
    notices.terminal(Origin::Provider, 0, 1, || {
        Some(failure("selected\ncomplete detail"))
    });
    let id = notices.latest().unwrap().id;
    component.sync(&notices);
    component.select_detail(id, iced::widget::text_editor::Action::SelectAll);
    let admission = component.presentation.clone();
    let editor = &component.details[&id].content as *const _;
    for opening in [Opening::Mouse, Opening::Keyboard, Opening::Touch] {
        component.activate(opening, true);
        component.environment.reduced_motion = !component.environment.reduced_motion;
        let copy = notices.begin_copy(id).unwrap();
        assert!(notices.finish_copy(copy, true));
        assert!(component.sync(&notices).is_none());
        assert_eq!(component.presentation, admission);
        assert_eq!(&component.details[&id].content as *const _, editor);
        component.close();
    }
    notices.terminal(Origin::Remote, 0, 1, || Some(failure("other row")));
    component.sync(&notices);
    assert_eq!(
        component.details[&id].content.selection().as_deref(),
        Some("selected\ncomplete detail")
    );
    let mut branch = notices.clone();
    notices.terminal(Origin::Provider, 0, 1, || Some(failure("original changed")));
    branch.terminal(Origin::Provider, 0, 1, || Some(failure("branch changed")));
    component.sync(&notices);
    component.sync(&branch);
    assert_eq!(component.details[&id].content.text(), "branch changed");
}

#[test]
fn retained_focus_follows_next_previous_and_trigger_when_rows_retire() {
    let mut component = Component::default();
    let mut notices = NoticeStore::default();
    for generation in 1..=3 {
        notices.terminal(Origin::Provider, 0, generation, || Some(failure("row")));
    }
    component.sync(&notices);
    let ids = component.order.clone();
    component.activate(Opening::Keyboard, true);
    component.focus = Some(Control::Detail(ids[1]));
    notices.dismiss(ids[1]);
    assert_eq!(component.sync(&notices), Some(Control::Copy(ids[2])));
    notices.dismiss(ids[2]);
    assert_eq!(component.sync(&notices), Some(Control::Copy(ids[0])));
    notices.dismiss(ids[0]);
    assert_eq!(component.sync(&notices), Some(Control::Trigger));
    assert!(!component.open);
}

#[test]
fn bounded_eviction_retains_surviving_selection_and_overflow_identity() {
    let mut component = Component::default();
    let mut notices = NoticeStore::default();
    for generation in 1..=crate::view_model::notices::CAPACITY as u64 + 1 {
        notices.terminal(Origin::Provider, 0, generation, || {
            Some(failure("retained"))
        });
    }
    component.sync(&notices);
    let ids = component.order.clone();
    let selected = ids[1];
    let overflow = *ids.last().unwrap();
    let summary = notices.get(overflow).unwrap();
    assert_eq!(
        description(summary),
        format!("Status history · Warning\n{}", summary.copy_text())
    );
    component.select_detail(selected, iced::widget::text_editor::Action::SelectAll);
    for generation in 130..=131 {
        notices.terminal(Origin::Provider, 0, generation, || Some(failure("added")));
        component.sync(&notices);
        assert_eq!(
            component.details.len(),
            crate::view_model::notices::CAPACITY + 1
        );
        assert_eq!(component.order.last(), Some(&overflow));
        if notices.get(selected).is_some() {
            assert_eq!(
                component.details[&selected].content.selection().as_deref(),
                Some("retained")
            );
        }
    }
    assert!(
        component.details[&overflow]
            .content
            .text()
            .starts_with("3 older notifications")
    );
}
