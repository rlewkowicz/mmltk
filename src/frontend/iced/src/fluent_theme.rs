use iced::{Border, Color, Shadow, Vector};

pub use iced_fluent_theme::Theme;

pub type Element<'a, Message> = iced::Element<'a, Message, Theme>;

pub fn app_theme(dark_mode: bool) -> Theme {
    let mut theme = if dark_mode {
        Theme::dark(None)
    } else {
        Theme::light(None)
    };
    let color = |light: u32, dark: u32| {
        let rgb = if dark_mode { dark } else { light };
        iced::Color::from_rgb8((rgb >> 16) as u8, (rgb >> 8) as u8, rgb as u8)
    };
    let tokens = match &mut theme {
        Theme::Light(tokens) | Theme::Dark(tokens) => tokens,
    };
    let foreground = color(0x24313d, 0xe4e9ed);
    let secondary = color(0x56616b, 0xadbac6);
    let surface = color(0xf8f8f5, 0x202a34);
    let hover = color(0xecefeb, 0x2c3946);
    let pressed = color(0xdce2e3, 0x354657);
    let selection = color(0xdde8ee, 0x293f53);
    let outline = color(0xb7bfc2, 0x4a5865);
    let accent = color(0x2b5c83, 0xa4cbed);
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
    tokens.neutral_foreground_disabled = color(0x707b83, 0x8d9ba8);
    tokens.neutral_background1 = surface;
    tokens.neutral_background1_hover = hover;
    tokens.neutral_background1_pressed = pressed;
    tokens.neutral_background1_selected = selection;
    tokens.neutral_background2 = color(0xe9eae6, 0x171e26);
    tokens.neutral_background3 = color(0xdde2e2, 0x19232e);
    tokens.neutral_background4 = tokens.neutral_background2;
    tokens.neutral_background5 = hover;
    tokens.neutral_background_disabled = color(0xe8ebe8, 0x26313c);
    tokens.neutral_stroke1 = outline;
    tokens.neutral_stroke1_hover = color(0x7e909b, 0x8195a6);
    tokens.neutral_stroke1_pressed = accent;
    tokens.neutral_stroke1_selected = accent;
    tokens.neutral_stroke2 = outline;
    tokens.neutral_stroke_disabled = outline.scale_alpha(0.5);
    tokens.neutral_stroke_accessible = color(0x73828d, 0x8295a6);
    tokens.neutral_stroke_accessible_hover = accent;
    tokens.neutral_stroke_accessible_pressed = accent;
    tokens.neutral_stroke_accessible_selected = color(0x7696ab, 0x587e9a);
    tokens.brand_background = color(0x35668c, 0x386a91);
    tokens.brand_background_hover = color(0x2b587c, 0x427ba5);
    tokens.brand_background_pressed = color(0x234a69, 0x305c7f);
    tokens.brand_background_selected = tokens.brand_background;
    tokens.brand_background2 = selection;
    tokens.brand_background2_hover = hover;
    tokens.brand_background2_pressed = pressed;
    tokens.brand_foreground1 = accent;
    tokens.brand_foreground2 = accent;
    tokens.brand_stroke1 = accent;
    tokens.brand_stroke2 = accent;
    tokens.compound_brand_background = tokens.brand_background;
    tokens.compound_brand_background_hover = tokens.brand_background_hover;
    tokens.compound_brand_background_pressed = tokens.brand_background_pressed;
    tokens.compound_brand_foreground1 = accent;
    tokens.compound_brand_stroke = accent;
    tokens.neutral_foreground_on_brand = Color::WHITE;
    tokens.subtle_background_hover = hover;
    tokens.subtle_background_pressed = pressed;
    tokens.subtle_background_selected = selection;
    tokens.stroke_focus2 = accent;
    theme
}

pub const HEADING_FONT: iced::Font = iced_fluent_theme::font::SEMIBOLD;
pub const CONTROL_RADIUS: f32 = 4.0;
pub const ACTIVE_BORDER_WIDTH: f32 = 2.0;

pub fn button_primary(
    theme: &Theme,
    status: iced::widget::button::Status,
) -> iced::widget::button::Style {
    let mut style = iced_fluent_theme::button::rounded::primary(theme, status);
    style.border.radius = CONTROL_RADIUS.into();
    if status == iced::widget::button::Status::Disabled {
        style.border.color = theme.tokens().neutral_stroke_accessible;
    }
    style
}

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

pub fn button_secondary(
    theme: &Theme,
    status: iced::widget::button::Status,
) -> iced::widget::button::Style {
    iced_fluent_theme::button::rounded::secondary(theme, status)
}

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
            radius: iced_fluent_theme::border_radius::MEDIUM,
        },
        snap: true,
        ..Default::default()
    }
}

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
            radius: iced_fluent_theme::border_radius::MEDIUM,
        },
        snap: true,
        ..Default::default()
    }
}

pub fn container_shell(theme: &Theme) -> iced::widget::container::Style {
    fill(
        theme.tokens().neutral_background2,
        theme.tokens().neutral_foreground1,
    )
}

pub fn container_card(theme: &Theme) -> iced::widget::container::Style {
    container_bordered_box(theme)
}

pub fn container_bordered_box(theme: &Theme) -> iced::widget::container::Style {
    iced::widget::container::Style {
        text_color: Some(theme.tokens().neutral_foreground1),
        background: Some(theme.tokens().neutral_background1.into()),
        border: Border {
            color: theme.tokens().neutral_stroke1,
            width: 1.0,
            radius: iced_fluent_theme::border_radius::MEDIUM,
        },
        ..Default::default()
    }
}

pub fn container_sidebar(theme: &Theme) -> iced::widget::container::Style {
    fill(
        theme.tokens().neutral_background2,
        theme.tokens().neutral_foreground1,
    )
}

pub fn container_header_shadow(theme: &Theme) -> iced::widget::container::Style {
    container_header(theme)
}

pub fn container_primary_frame(_theme: &Theme) -> iced::widget::container::Style {
    iced::widget::container::Style {
        border: Border {
            color: Color::TRANSPARENT,
            width: 0.0,
            radius: (CONTROL_RADIUS + 1.0).into(),
        },
        ..Default::default()
    }
}

pub fn scrollable_default(
    theme: &Theme,
    status: iced::widget::scrollable::Status,
) -> iced::widget::scrollable::Style {
    iced_fluent_theme::scrollable::default(theme, status)
}

pub fn container_header(theme: &Theme) -> iced::widget::container::Style {
    fill(
        theme.tokens().neutral_background3,
        theme.tokens().neutral_foreground1,
    )
}

fn inverse_rgb(color: Color) -> Color {
    Color::from_rgb(1.0 - color.r, 1.0 - color.g, 1.0 - color.b)
}

fn inverse_fill_border(style: iced::widget::container::Style) -> Border {
    let Some(iced::Background::Color(fill)) = style.background else {
        return Border::default();
    };
    Border::default().width(1).color(inverse_rgb(fill))
}

pub fn card_header_inner(theme: &Theme) -> iced::widget::container::Style {
    let mut style = container_header(theme);
    style.border = inverse_fill_border(style);
    style
}

pub fn card_header_outer(
    surround: iced::widget::container::Style,
) -> iced::widget::container::Style {
    iced::widget::container::Style {
        border: inverse_fill_border(surround),
        ..Default::default()
    }
}

pub fn container_modal(theme: &Theme) -> iced::widget::container::Style {
    let mut style = container_card(theme);
    style.border.width = 0.0;
    style.shadow = Shadow {
        color: Color::from_rgba(0.0, 0.0, 0.0, 0.30),
        offset: Vector::new(0.0, 8.0),
        blur_radius: 24.0,
    };
    style
}

pub fn container_workspace(_theme: &Theme) -> iced::widget::container::Style {
    fill(Color::from_rgb8(0x11, 0x11, 0x11), Color::WHITE)
}

pub fn text_secondary(theme: &Theme) -> iced::widget::text::Style {
    iced::widget::text::Style {
        color: Some(theme.tokens().neutral_foreground2),
    }
}

pub fn text_success(theme: &Theme) -> iced::widget::text::Style {
    iced::widget::text::Style {
        color: Some(theme.tokens().status_success_foreground1),
    }
}

pub fn text_warning(theme: &Theme) -> iced::widget::text::Style {
    iced::widget::text::Style {
        color: Some(theme.tokens().status_warning_foreground1),
    }
}

pub fn checkbox_benchmark(
    theme: &Theme,
    status: iced::widget::checkbox::Status,
) -> iced::widget::checkbox::Style {
    let accent = if theme.is_dark() {
        Color::from_rgb8(0xc5, 0xa0, 0xed)
    } else {
        Color::from_rgb8(0x8a, 0x2b, 0xe2)
    };
    let (is_checked, disabled, hovered) = match status {
        iced::widget::checkbox::Status::Active { is_checked } => (is_checked, false, false),
        iced::widget::checkbox::Status::Hovered { is_checked } => (is_checked, false, true),
        iced::widget::checkbox::Status::Disabled { is_checked } => (is_checked, true, false),
    };
    let mut style = iced_fluent_theme::checkbox::default(theme, status);
    let purple = if disabled {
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
    style.text_color = Some(purple);
    style.border.color = purple;
    if is_checked {
        style.background = purple.into();
        style.icon_color = if theme.is_dark() {
            theme.tokens().neutral_background1
        } else {
            Color::WHITE
        };
    }
    style
}

pub(crate) struct Conformance {
    pub dark: bool,
    pub navigation_border: f32,
    pub card_border: f32,
    pub primary_border: f32,
    pub primary_color: Color,
    pub benchmark_color: Color,
    pub resolved: bool,
}

pub(crate) fn conformance(theme: &Theme) -> Conformance {
    let navigation = button_selected(theme, iced::widget::button::Status::Active);
    let card = container_card(theme);
    let primary = button_primary(theme, iced::widget::button::Status::Active);
    let benchmark = checkbox_benchmark(
        theme,
        iced::widget::checkbox::Status::Active { is_checked: true },
    );
    let primary_color = match &primary.background {
        Some(iced::Background::Color(color)) => *color,
        _ => Color::TRANSPARENT,
    };
    let benchmark_color = benchmark.text_color.unwrap_or(Color::TRANSPARENT);
    Conformance {
        dark: theme.is_dark(),
        navigation_border: navigation.border.width,
        card_border: card.border.width,
        primary_border: primary.border.width,
        primary_color,
        benchmark_color,
        resolved: navigation.background.is_some()
            && card.background.is_some()
            && primary.background.is_some()
            && card.text_color.is_some(),
    }
}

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
                    assert_eq!(style.border.radius.top_left, CONTROL_RADIUS);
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
            assert_eq!(frame.border.radius.top_left, CONTROL_RADIUS + 1.0);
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
            assert_eq!(facts.card_border, 1.0);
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
            assert_eq!(card.border.color, tokens.neutral_stroke1);
            assert_eq!(card.shadow, Shadow::default());
            assert_eq!(container_header_shadow(&theme).shadow, Shadow::default());
            assert_eq!(container_modal(&theme).border.width, 0.0);
            let benchmark = checkbox_benchmark(
                &theme,
                iced::widget::checkbox::Status::Active { is_checked: true },
            );
            assert!(contrast(benchmark.text_color.unwrap(), tokens.neutral_background1) >= 4.5);
            let iced::Background::Color(background) = benchmark.background else {
                panic!("solid checkbox background")
            };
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

// Neutral spacing shared by ordinary cards and modal surfaces.
pub const CARD_PADDING: f32 = 10.0;
pub const FIELD_SPACING: f32 = 4.0;
pub const CONTROL_GAP: f32 = 6.0;
pub const SECONDARY_TEXT_SIZE: f32 = 12.0;
pub const MODAL_PADDING: f32 = 24.0;

pub fn card_section_divider(theme: &Theme) -> iced::widget::rule::Style {
    iced::widget::rule::Style {
        color: container_card(theme).border.color,
        radius: 0.0.into(),
        fill_mode: iced::widget::rule::FillMode::Full,
        snap: false,
    }
}
