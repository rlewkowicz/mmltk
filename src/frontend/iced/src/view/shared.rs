pub(crate) mod controls;
pub(crate) mod deployment;
pub(crate) mod icons;
pub(crate) mod image_assist;
pub(crate) mod scroll;
pub(crate) mod separator;
pub mod status_text;
pub(crate) mod tooltip;
pub use status_text::status_text;
pub mod transition;
pub use transition::disclosure;

use crate::fluent_theme::Element;
use iced::widget::{column, container, text};
use iced::{Fill, Length};

pub fn card<'a, Message: 'a>(
    title: &'a str,
    subtitle: &'a str,
    content: impl Into<Element<'a, Message>>,
) -> Element<'a, Message> {
    let header = column![text(title).size(14).font(crate::fluent_theme::HEADING_FONT)].push(
        (!subtitle.is_empty()).then(|| {
            text(subtitle)
                .size(crate::fluent_theme::SECONDARY_TEXT_SIZE)
                .style(crate::fluent_theme::text_secondary)
        }),
    );
    card_with_header(header.spacing(4), content)
}

pub fn card_with_header<'a, Message: 'a>(
    header: impl Into<Element<'a, Message>>,
    content: impl Into<Element<'a, Message>>,
) -> Element<'a, Message> {
    container(column![
        card_header(header),
        container(content.into())
            .padding(crate::fluent_theme::CARD_PADDING)
            .width(Fill)
    ])
    .width(Fill)
    .style(crate::fluent_theme::container_card)
    .into()
}

pub fn card_header<'a, Message: 'a>(
    content: impl Into<Element<'a, Message>>,
) -> Element<'a, Message> {
    header_frame(
        container(content).padding([5, 9]).width(Fill),
        crate::fluent_theme::container_card,
    )
}

pub fn header_frame<'a, Message: 'a>(
    content: impl Into<Element<'a, Message>>,
    surround: fn(&crate::fluent_theme::Theme) -> iced::widget::container::Style,
) -> Element<'a, Message> {
    container(
        container(content)
            .width(Fill)
            .style(crate::fluent_theme::card_header_inner),
    )
    .padding(1)
    .width(Fill)
    .style(move |theme| crate::fluent_theme::card_header_outer(surround(theme)))
    .into()
}

pub fn identified<'a, Message: 'a>(
    id: &'static str,
    content: impl Into<Element<'a, Message>>,
) -> Element<'a, Message> {
    container(content).id(id).width(Fill).into()
}

pub fn modal<'a, Message: 'a>(
    id: &'static str,
    width: f32,
    content: impl Into<Element<'a, Message>>,
) -> Element<'a, Message> {
    container(
        container(content)
            .id(id)
            .padding(crate::fluent_theme::MODAL_PADDING)
            .width(Length::Fixed(width))
            .style(crate::fluent_theme::container_modal),
    )
    .center(Fill)
    .width(Fill)
    .height(Fill)
    .into()
}

pub enum CardHeading {
    H2,
    H3,
}

pub fn card_section<'a, Message: 'a>(
    title: &'a str,
    heading: CardHeading,
    content: impl Into<Element<'a, Message>>,
) -> Element<'a, Message> {
    let (size, spacing) = match heading {
        CardHeading::H2 => (14, 2.0 * crate::fluent_theme::FIELD_SPACING),
        CardHeading::H3 => (13, 1.5 * crate::fluent_theme::FIELD_SPACING),
    };
    column![
        card_header(
            text(title)
                .size(size)
                .font(crate::fluent_theme::HEADING_FONT)
        ),
        content.into()
    ]
    .spacing(spacing)
    .into()
}

/// A section break defaults to four pixels of vertical padding on each side.
pub fn card_section_divider<'a, Message: 'a>()
-> iced::widget::Container<'a, Message, crate::fluent_theme::Theme> {
    container(iced::widget::rule::horizontal(1).style(crate::fluent_theme::card_section_divider))
        .padding([4, 0])
        .width(Fill)
}

#[cfg(test)]
mod tests {
    #[test]
    fn divider_uses_the_current_panel_outline_and_full_width() {
        for dark in [false, true] {
            let theme = crate::fluent_theme::app_theme(dark);
            let style = crate::fluent_theme::card_section_divider(&theme);
            assert_eq!(
                style.color,
                crate::fluent_theme::container_card(&theme).border.color
            );
            for width in [160.0, 240.0] {
                assert_eq!(style.fill_mode.fill(width), (0.0, width));
            }
        }
    }
}

// A mapped subscription identifies each editor independently, even when its
// generation and deadline equal another editor's. Replacing or removing the
// recipe drops its timeout. An unrelated update keeps the same trailing edge.
pub(crate) fn trailing_timer(pending: Option<(u64, u32)>) -> iced::Subscription<u64> {
    let Some(key) = pending else {
        return iced::Subscription::none();
    };
    iced::Subscription::run_with(key, |&(generation, delay_ms)| {
        iced::futures::stream::once(async move {
            #[cfg(target_arch = "wasm32")]
            gloo_timers::future::TimeoutFuture::new(delay_ms).await;
            #[cfg(not(target_arch = "wasm32"))]
            {
                let _ = delay_ms;
                std::future::pending::<()>().await;
            }
            generation
        })
    })
}
