use crate::studio::layout::{ColorToken, Number, number};
use iced::{Border, Color, Shadow, Vector};

/// Expose the shared Fluent theme used by Iced widgets.
pub use iced_fluent_theme::Theme;

/// Widget element specialized to the application theme and caller's message type.
pub type Element<'a, Message> = iced::Element<'a, Message, Theme>;

/// Build a light or dark application theme from the configured palette.
pub fn app_theme(dark_mode: bool) -> Theme {
    let mut theme = if dark_mode {
        Theme::dark(None)
    } else {
        Theme::light(None)
    };
    let color = |name| crate::studio::layout::color(name, dark_mode);
    let tokens = match &mut theme {
        Theme::Light(tokens) | Theme::Dark(tokens) => tokens,
    };
    let foreground = color(ColorToken::Ink);
    let secondary = color(ColorToken::Secondary);
    let surface = color(ColorToken::Panel);
    let hover = color(ColorToken::Hover);
    let pressed = color(ColorToken::Pressed);
    let selection = color(ColorToken::Tint);
    let outline = color(ColorToken::Edge);
    let accent = color(ColorToken::Primary);
    tokens.neutral_foreground1 = foreground;
    tokens.neutral_foreground1_hover = foreground;
    tokens.neutral_foreground1_pressed = foreground;
    tokens.neutral_foreground1_selected = foreground;
    tokens.neutral_foreground2 = secondary;
    tokens.neutral_foreground2_hover = foreground;
    tokens.neutral_foreground2_pressed = foreground;
    tokens.neutral_foreground2_selected = accent;
    tokens.neutral_foreground3 = secondary;
    tokens.neutral_foreground4 = secondary;
    tokens.neutral_foreground_disabled = color(ColorToken::Disabled);
    tokens.neutral_background1 = surface;
    tokens.neutral_background1_hover = hover;
    tokens.neutral_background1_pressed = pressed;
    tokens.neutral_background1_selected = selection;
    tokens.neutral_background2 = color(ColorToken::Ground);
    tokens.neutral_background3 = color(ColorToken::Well);
    tokens.neutral_background4 = color(ColorToken::Raised);
    tokens.neutral_background5 = hover;
    tokens.neutral_background_disabled = color(ColorToken::DisabledPanel);
    tokens.neutral_stroke1 = outline;
    tokens.neutral_stroke1_hover = color(ColorToken::HoverEdge);
    tokens.neutral_stroke1_pressed = accent;
    tokens.neutral_stroke1_selected = accent;
    tokens.neutral_stroke2 = outline;
    tokens.neutral_stroke_disabled = outline.scale_alpha(0.5);
    tokens.neutral_stroke_accessible = color(ColorToken::Strong);
    tokens.neutral_stroke_accessible_hover = accent;
    tokens.neutral_stroke_accessible_pressed = accent;
    tokens.neutral_stroke_accessible_selected = color(ColorToken::SelectedEdge);
    tokens.brand_background = color(ColorToken::Action);
    tokens.brand_background_hover = color(ColorToken::ActionHover);
    tokens.brand_background_pressed = color(ColorToken::ActionPressed);
    tokens.brand_background_selected = tokens.brand_background;
    tokens.brand_background2 = selection;
    tokens.brand_background2_hover = hover;
    tokens.brand_background2_pressed = pressed;
    tokens.brand_foreground1 = accent;
    tokens.brand_foreground2 = accent;
    tokens.brand_stroke1 = accent;
    tokens.brand_stroke2 = accent;
    tokens.compound_brand_background = accent;
    tokens.compound_brand_background_hover = accent.mix(tokens.neutral_foreground1, 0.12);
    tokens.compound_brand_background_pressed = accent.mix(tokens.neutral_foreground1, 0.22);
    tokens.compound_brand_foreground1 = accent;
    tokens.compound_brand_stroke = accent;
    tokens.neutral_foreground_on_brand = color(ColorToken::OnAction);
    tokens.status_danger_background3 = color(ColorToken::Danger);
    tokens.status_success_foreground1 = color(ColorToken::Success);
    tokens.subtle_background_hover = hover;
    tokens.subtle_background_pressed = pressed;
    tokens.subtle_background_selected = selection;
    tokens.stroke_focus2 = accent;
    theme
}

/// Read the shared control corner radius in logical pixels.
pub fn control_radius() -> f32 {
    number(Number::ControlRadius)
}
/// Stroke thickness in logical pixels for emphasized controls.
pub const ACTIVE_BORDER_WIDTH: f32 = 2.0;

/// Style a primary action with the shared radius and accessible disabled outline.
pub fn button_primary(
    theme: &Theme,
    status: iced::widget::button::Status,
) -> iced::widget::button::Style {
    let mut style = iced_fluent_theme::button::rounded::primary(theme, status);
    style.border.radius = control_radius().into();
    if status == iced::widget::button::Status::Disabled {
        style.border.color = theme.tokens().neutral_stroke_accessible;
    } else {
        style.text_color = theme.tokens().neutral_foreground_on_brand;
    }
    style
}

/// Tint a preparing workflow action with warning colors and pointer feedback.
pub fn button_workflow_preparing(
    theme: &Theme,
    status: iced::widget::button::Status,
) -> iced::widget::button::Style {
    let mut style = button_primary(theme, status);
    let tokens = theme.tokens();
    style.background = Some(
        match status {
            iced::widget::button::Status::Hovered => tokens.status_warning_background2,
            iced::widget::button::Status::Pressed => tokens
                .status_warning_background2
                .mix(tokens.status_warning_foreground2, 0.1),
            _ => tokens.status_warning_background1,
        }
        .into(),
    );
    style.text_color = tokens.status_warning_foreground2;
    style.border.color = tokens.status_warning_border_active;
    style
}

/// Use neutral fill and accessible borders for idle secondary buttons.
pub fn button_secondary(
    theme: &Theme,
    status: iced::widget::button::Status,
) -> iced::widget::button::Style {
    let mut style = iced_fluent_theme::button::rounded::secondary(theme, status);
    style.border.radius = control_radius().into();
    if status == iced::widget::button::Status::Active {
        style.background = Some(theme.tokens().neutral_background4.into());
        style.border.color = theme.tokens().neutral_stroke_accessible;
    }
    style
}

/// Style navigation actions for the current pointer and enabled state.
pub fn button_navigation(
    theme: &Theme,
    status: iced::widget::button::Status,
) -> iced::widget::button::Style {
    let mut style = button_secondary(theme, status);
    style.border.color = Color::TRANSPARENT;
    if status == iced::widget::button::Status::Active {
        style.background = Some(Color::TRANSPARENT.into());
        style.text_color = theme.tokens().neutral_foreground2;
    }
    style
}

/// Emphasize the selected button while retaining state-dependent feedback.
pub fn button_selected(
    theme: &Theme,
    status: iced::widget::button::Status,
) -> iced::widget::button::Style {
    let tokens = theme.tokens();
    let background = match status {
        iced::widget::button::Status::Active => tokens.neutral_background1_selected,
        iced::widget::button::Status::Hovered => tokens.neutral_background1_hover,
        iced::widget::button::Status::Pressed => tokens.neutral_background1_pressed,
        iced::widget::button::Status::Disabled => tokens.neutral_background_disabled,
    };
    iced::widget::button::Style {
        background: Some(background.into()),
        text_color: if status == iced::widget::button::Status::Disabled {
            tokens.neutral_foreground_disabled
        } else {
            tokens.brand_foreground1
        },
        border: Border {
            color: tokens.neutral_stroke_accessible_selected,
            width: 1.0,
            radius: control_radius().into(),
        },
        snap: true,
        ..Default::default()
    }
}

/// Use destructive-action colors for controls that can discard work.
pub fn button_danger(
    theme: &Theme,
    status: iced::widget::button::Status,
) -> iced::widget::button::Style {
    let tokens = theme.tokens();
    let background = match status {
        iced::widget::button::Status::Active => tokens.status_danger_background3,
        iced::widget::button::Status::Hovered => {
            tokens.status_danger_background3.mix(Color::WHITE, 0.12)
        }
        iced::widget::button::Status::Pressed => {
            tokens.status_danger_background3.mix(Color::BLACK, 0.14)
        }
        iced::widget::button::Status::Disabled => tokens.neutral_background_disabled,
    };
    iced::widget::button::Style {
        background: Some(background.into()),
        text_color: if status == iced::widget::button::Status::Disabled {
            tokens.neutral_foreground_disabled
        } else {
            Color::WHITE
        },
        border: Border {
            color: if status == iced::widget::button::Status::Disabled {
                tokens.neutral_stroke_accessible
            } else {
                background
            },
            width: 1.0,
            radius: control_radius().into(),
        },
        snap: true,
        ..Default::default()
    }
}

/// Apply the neutral shell background and primary foreground.
pub fn container_shell(theme: &Theme) -> iced::widget::container::Style {
    fill(
        theme.tokens().neutral_background2,
        theme.tokens().neutral_foreground1,
    )
}

/// Create a square, borderless panel using the standard box colors.
pub fn container_card(theme: &Theme) -> iced::widget::container::Style {
    let mut panel = container_bordered_box(theme);
    panel.border.width = 0.0;
    panel.border.radius = 0.0.into();
    panel
}

/// Style a rounded panel with a one-pixel neutral stroke.
pub fn container_bordered_box(theme: &Theme) -> iced::widget::container::Style {
    iced::widget::container::Style {
        text_color: Some(theme.tokens().neutral_foreground1),
        background: Some(theme.tokens().neutral_background1.into()),
        border: Border {
            color: theme.tokens().neutral_stroke1,
            width: 1.0,
            radius: control_radius().into(),
        },
        ..Default::default()
    }
}

/// Use the card surface for sidebar content.
pub fn container_sidebar(theme: &Theme) -> iced::widget::container::Style {
    container_card(theme)
}

/// Use the header surface for its surrounding layer.
pub fn container_header_shadow(theme: &Theme) -> iced::widget::container::Style {
    container_header(theme)
}

#[cfg(test)]
pub fn container_primary_frame(_theme: &Theme) -> iced::widget::container::Style {
    iced::widget::container::Style {
        border: Border {
            color: Color::TRANSPARENT,
            width: 0.0,
            radius: (control_radius() + 1.0).into(),
        },
        ..Default::default()
    }
}

/// Style both scrollbar thumbs with the neutral stroke while idle.
pub fn scrollable_default(
    theme: &Theme,
    status: iced::widget::scrollable::Status,
) -> iced::widget::scrollable::Style {
    let mut style = iced_fluent_theme::scrollable::default(theme, status);
    if matches!(status, iced::widget::scrollable::Status::Active { .. }) {
        let rest = theme.tokens().neutral_stroke1.into();
        style.vertical_rail.scroller.background = rest;
        style.horizontal_rail.scroller.background = rest;
    }
    style
}

/// Set the neutral header fill and primary text color.
pub fn container_header(theme: &Theme) -> iced::widget::container::Style {
    fill(
        theme.tokens().neutral_background3,
        theme.tokens().neutral_foreground1,
    )
}

/// Return the opaque complement of the supplied RGB channels.
fn inverse_rgb(color: Color) -> Color {
    Color::from_rgb(1.0 - color.r, 1.0 - color.g, 1.0 - color.b)
}

/// Derive a one-pixel contrasting border from a solid fill or use the default border.
fn inverse_fill_border(style: iced::widget::container::Style) -> Border {
    let Some(iced::Background::Color(fill)) = style.background else {
        return Border::default();
    };
    Border::default().width(1).color(inverse_rgb(fill))
}

/// Outline the inside of a card heading against its own fill.
pub fn card_header_inner(theme: &Theme) -> iced::widget::container::Style {
    let mut style = container_header(theme);
    style.border = inverse_fill_border(style);
    style
}

/// Outline a heading against the surrounding panel's solid fill.
pub fn card_header_outer(
    surround: iced::widget::container::Style,
) -> iced::widget::container::Style {
    iced::widget::container::Style {
        border: inverse_fill_border(surround),
        ..Default::default()
    }
}

/// Apply a borderless floating surface with a downward shadow for dialogs.
pub fn container_modal(theme: &Theme) -> iced::widget::container::Style {
    let mut style = container_bordered_box(theme);
    style.border.width = 0.0;
    style.shadow = Shadow {
        color: Color::from_rgba(0.0, 0.0, 0.0, 0.30),
        offset: Vector::new(0.0, 8.0),
        blur_radius: 24.0,
    };
    style
}

/// Fill the workspace from the theme-specific Studio viewport token.
pub fn container_workspace(theme: &Theme) -> iced::widget::container::Style {
    fill(
        crate::studio::layout::color(ColorToken::Viewport, theme.is_dark()),
        theme.tokens().neutral_foreground1,
    )
}

/// Color text for successful outcomes using the active theme.
pub fn text_success(theme: &Theme) -> iced::widget::text::Style {
    iced::widget::text::Style {
        color: Some(theme.tokens().status_success_foreground1),
    }
}

/// Color warning text using the active theme.
pub fn text_warning(theme: &Theme) -> iced::widget::text::Style {
    iced::widget::text::Style {
        color: Some(theme.tokens().status_warning_foreground1),
    }
}

/// Resolve checkbox styling from selection and interaction state.
pub fn checkbox_accent(
    theme: &Theme,
    status: iced::widget::checkbox::Status,
    accent: Color,
) -> iced::widget::checkbox::Style {
    let (is_checked, disabled, hovered) = match status {
        iced::widget::checkbox::Status::Active { is_checked } => (is_checked, false, false),
        iced::widget::checkbox::Status::Hovered { is_checked } => (is_checked, false, true),
        iced::widget::checkbox::Status::Disabled { is_checked } => (is_checked, true, false),
    };
    let mut style = iced_fluent_theme::checkbox::default(theme, status);
    let ink = if disabled {
        accent.mix(theme.tokens().neutral_foreground_disabled, 0.55)
    } else if hovered {
        accent.mix(
            if theme.is_dark() {
                Color::WHITE
            } else {
                Color::BLACK
            },
            0.08,
        )
    } else {
        accent
    };
    style.text_color = Some(ink);
    style.border.color = ink;
    if is_checked {
        style.background = ink.into();
        style.icon_color = if theme.is_dark() {
            theme.tokens().neutral_background1
        } else {
            Color::WHITE
        };
    }
    style
}

#[cfg(test)]
pub(crate) struct Conformance {
    pub dark: bool,
    pub navigation_border: f32,
    pub card_border: f32,
    pub primary_border: f32,
    pub primary_color: Color,
    pub resolved: bool,
}

#[cfg(test)]
pub(crate) fn conformance(theme: &Theme) -> Conformance {
    let navigation = button_selected(theme, iced::widget::button::Status::Active);
    let card = container_card(theme);
    let primary = button_primary(theme, iced::widget::button::Status::Active);
    let primary_color = match &primary.background {
        Some(iced::Background::Color(color)) => *color,
        _ => Color::TRANSPARENT,
    };
    Conformance {
        dark: theme.is_dark(),
        navigation_border: navigation.border.width,
        card_border: card.border.width,
        primary_border: primary.border.width,
        primary_color,
        resolved: navigation.background.is_some()
            && card.background.is_some()
            && primary.background.is_some()
            && card.text_color.is_some(),
    }
}

/// Build a container style with explicit background and text colors.
fn fill(background: Color, foreground: Color) -> iced::widget::container::Style {
    iced::widget::container::Style {
        text_color: Some(foreground),
        background: Some(background.into()),
        ..Default::default()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use iced::widget::button::Status;

    fn contrast(a: Color, b: Color) -> f32 {
        let luminance = |color: Color| {
            let linear = color.into_linear();
            0.2126 * linear[0] + 0.7152 * linear[1] + 0.0722 * linear[2]
        };
        let a = luminance(a);
        let b = luminance(b);
        (a.max(b) + 0.05) / (a.min(b) + 0.05)
    }

    #[test]
    fn workflow_states_preserve_geometry_and_distinct_admission_in_both_themes() {
        for dark in [false, true] {
            let theme = app_theme(dark);
            for status in [
                Status::Active,
                Status::Hovered,
                Status::Pressed,
                Status::Disabled,
            ] {
                let idle = button_primary(&theme, status);
                let stop = button_danger(&theme, status);
                let preparing = button_workflow_preparing(&theme, status);
                for style in [idle, stop, preparing] {
                    assert_eq!(style.border.width, 1.0);
                    assert_eq!(style.border.radius.top_left, control_radius());
                    assert_eq!(style.shadow, Shadow::default());
                }
                assert_eq!(
                    idle.background == stop.background,
                    status == Status::Disabled
                );
                assert_ne!(preparing.background, stop.background);
                assert_ne!(preparing.background, idle.background);
                assert_eq!(
                    preparing.border.color,
                    theme.tokens().status_warning_border_active
                );
            }
            assert_ne!(
                button_primary(&theme, Status::Active).background,
                button_primary(&theme, Status::Disabled).background
            );
            let frame = container_primary_frame(&theme);
            assert_eq!(frame.border.width, 0.0);
            assert_eq!(frame.border.radius.top_left, control_radius() + 1.0);
            assert_eq!(frame.shadow, Shadow::default());
        }
    }

    #[test]
    fn fluent_light_and_dark_themes_preserve_the_requested_mode() {
        assert!(!app_theme(false).is_dark());
        assert!(app_theme(true).is_dark());
    }

    #[test]
    fn studio_panels_and_controls_preserve_hierarchy_and_readable_text() {
        for dark in [false, true] {
            let theme = app_theme(dark);
            let tokens = theme.tokens();
            let facts = conformance(&theme);
            assert_eq!(facts.dark, dark);
            assert_eq!(facts.navigation_border, 1.0);
            assert_eq!(facts.card_border, 0.0);
            assert_eq!(facts.primary_border, 1.0);
            assert!(facts.resolved);
            let selected = button_selected(&theme, Status::Active);
            assert_eq!(
                selected.background,
                Some(tokens.neutral_background1_selected.into())
            );
            assert_eq!(selected.text_color, tokens.brand_foreground1);
            assert_ne!(
                selected.background,
                button_primary(&theme, Status::Active).background
            );
            for status in [Status::Active, Status::Hovered, Status::Pressed] {
                for style in [
                    button_primary(&theme, status),
                    button_secondary(&theme, status),
                    button_selected(&theme, status),
                ] {
                    let Some(iced::Background::Color(background)) = style.background else {
                        panic!("opaque control");
                    };
                    assert!(
                        contrast(style.text_color, background) >= 4.5,
                        "dark={dark} status={status:?}"
                    );
                }
            }
            for background in [
                tokens.neutral_background1,
                tokens.neutral_background2,
                tokens.neutral_background3,
            ] {
                assert!(contrast(tokens.neutral_foreground1, background) >= 4.5);
                assert!(contrast(tokens.neutral_foreground2, background) >= 4.5);
            }
            let card = container_card(&theme);
            assert_eq!(card.background, Some(tokens.neutral_background1.into()));
            assert_eq!(card_section_divider(&theme).color, tokens.neutral_stroke1);
            assert_eq!(card.shadow, Shadow::default());
            assert_eq!(container_header_shadow(&theme).shadow, Shadow::default());
            assert_eq!(container_modal(&theme).border.width, 0.0);
            let accent = tokens.brand_foreground1;
            let benchmark = checkbox_accent(
                &theme,
                iced::widget::checkbox::Status::Active { is_checked: true },
                accent,
            );
            assert_eq!(benchmark.text_color, Some(accent));
            assert_eq!(benchmark.border.color, accent);
            assert!(contrast(benchmark.text_color.unwrap(), tokens.neutral_background1) >= 4.5);
            let iced::Background::Color(background) = benchmark.background else {
                panic!("solid checkbox background")
            };
            assert_eq!(background, accent);
            assert!(contrast(benchmark.icon_color, background) >= 4.5);
            assert_eq!(
                text_success(&theme).color,
                Some(tokens.status_success_foreground1)
            );
            assert_eq!(
                text_warning(&theme).color,
                Some(tokens.status_warning_foreground1)
            );
        }
    }
}

/// Logical pixel size for secondary interface text.
pub const SECONDARY_TEXT_SIZE: f32 = 12.0;

/// Draw a full-width neutral divider between card sections.
pub fn card_section_divider(theme: &Theme) -> iced::widget::rule::Style {
    iced::widget::rule::Style {
        color: theme.tokens().neutral_stroke1,
        radius: 0.0.into(),
        fill_mode: iced::widget::rule::FillMode::Full,
        snap: false,
    }
}
